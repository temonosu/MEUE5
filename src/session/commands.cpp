// The command table: every operation of the tool as a named command with a JSON schema.
// These are exposed 1:1 as MCP tools (docs/spec/11-mcp.md) and used by the GUI and the CLI.
#include "core/expr.h"
#include "core/image_io.h"
#include "render/render.h"
#include "session/command_util.h"
#include "session/session.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <unordered_map>

namespace vfx {
namespace {

using namespace cmd; // schema and argument helpers, node addressing (command_util.h)

Vec3 jsonVec3(const json& v, const char* what) {
    if (!v.is_array() || v.size() != 3 || !v[0].is_number() || !v[1].is_number() || !v[2].is_number())
        throw CommandError(std::string(what) + " must be an array of 3 numbers");
    return {v[0].get<float>(), v[1].get<float>(), v[2].get<float>()};
}

// ---------------------------------------------------------------- graph helpers
std::string suggestTypes(const std::string& wanted) {
    const std::string w = lower(wanted);
    const std::string tail = w.substr(w.rfind('.') == std::string::npos ? 0 : w.rfind('.') + 1);
    std::string out;
    int count = 0;
    for (const NodeTypeDef* d : NodeRegistry::instance().all()) {
        const std::string n = lower(d->name), l = lower(d->label);
        if (tail.empty() || (n.find(tail) == std::string::npos && l.find(tail) == std::string::npos && tail.find(n.substr(n.rfind('.') + 1)) == std::string::npos)) continue;
        out += (out.empty() ? "" : ", ") + d->name;
        if (++count >= 8) break;
    }
    return out;
}

const NodeTypeDef& requireType(const std::string& type) {
    const NodeTypeDef* d = NodeRegistry::instance().find(type);
    if (d) return *d;
    const std::string s = suggestTypes(type);
    throw CommandError("unknown node type '" + type + "'" + (s.empty() ? "" : " (did you mean: " + s + "?)") + ". Use list_node_types to see all types.");
}

bool isAssetType(const std::string& type) { return type.rfind("asset.", 0) == 0; }

// Connections stay inside one graph; data crosses a container's boundary through its ports.
void requireSameGraph(const Node& from, const Node& to) {
    if (from.graph == to.graph) return;
    throw CommandError("cannot connect '" + Graph::pathOf(from) + "' to '" + Graph::pathOf(to) + "': the nodes are in different graphs. Connections stay inside one graph; "
                       "data enters a subnet through an input node inside it (edit_interface {inputs} creates one) and leaves through an output node");
}

int resolvePort(const Node& n, const json* spec, bool input) {
    const auto& ports = input ? n.def->inputs : n.def->outputs;
    const char* kind = input ? "input" : "output";
    if (ports.empty()) throw CommandError("node '" + n.name + "' (" + n.def->name + ") has no " + kind + "s");
    if (!spec) return 0;
    int idx = -1;
    if (spec->is_number_integer()) idx = spec->get<int>();
    else if (spec->is_string()) {
        const std::string s = spec->get<std::string>();
        idx = input ? n.def->inputIndex(s) : n.def->outputIndex(s);
        if (idx < 0 && !s.empty() && std::all_of(s.begin(), s.end(), [](char c) { return std::isdigit((unsigned char)c); })) idx = std::stoi(s);
    } else throw CommandError(std::string(kind) + " must be a port name or index");
    if (idx < 0 || (size_t)idx >= ports.size()) {
        std::string names;
        for (const auto& p : ports) names += (names.empty() ? "" : ", ") + p.name;
        throw CommandError("node '" + n.name + "' (" + n.def->name + ") has no " + kind + " " + spec->dump() + " (" + kind + "s: " + names + ")");
    }
    return idx;
}

// "node", "node.output" or {"node": ..., "output": ...}
// A source given by a plain name is looked up in the consumer's graph `g`. When it only exists in a
// graph around it, the error explains the boundary instead of "no node named ...".
Node& resolveSource(Graph& g, const std::string& ref) {
    if (ref.find('/') == std::string::npos && !g.findByName(ref) && g.owner())
        for (Graph* up = g.parent(); up; up = up->parent())
            if (const Node* outer = up->findByName(ref))
                throw CommandError("cannot connect '" + Graph::pathOf(*outer) + "' to a node inside '" + Graph::pathOf(*g.owner()) + "': the nodes are in different graphs. Connections stay "
                                   "inside one graph; data enters a subnet through an input node inside it (edit_interface {inputs} creates one) and leaves through an output node");
    return resolveIn(g, ref);
}

std::pair<Node*, int> parseSource(Graph& g, const json& src, const json* outputSpec = nullptr) {
    if (src.is_object()) {
        Node& n = resolveSource(g, argStr(src, "node"));
        return {&n, resolvePort(n, arg(src, "output"), false)};
    }
    if (src.is_number_integer()) {
        Node& n = g.resolve(std::to_string(src.get<int>()));
        return {&n, resolvePort(n, outputSpec, false)};
    }
    if (!src.is_string()) throw CommandError("a connection source must be \"node\", \"node.output\" or {\"node\":..., \"output\":...}");
    const std::string s = src.get<std::string>();
    const size_t dot = s.find('.');
    if (dot == std::string::npos) {
        Node& n = resolveSource(g, s);
        return {&n, resolvePort(n, outputSpec, false)};
    }
    Node& n = resolveSource(g, s.substr(0, dot));
    const json out = s.substr(dot + 1);
    return {&n, resolvePort(n, &out, false)};
}

void setParams(Node& n, const json& params) {
    Graph& g = *n.graph;
    if (!params.is_object()) throw CommandError("params must be an object of {parameter: value}");
    for (auto it = params.begin(); it != params.end(); ++it) {
        if (n.def->paramIndex(it.key()) < 0) {
            std::string names;
            for (const ParamDef& p : n.def->params) names += (names.empty() ? "" : ", ") + p.name;
            throw CommandError("node '" + n.name + "' (" + n.def->name + ") has no parameter '" + it.key() + "'. Parameters: " + (names.empty() ? "(none)" : names));
        }
        try {
            g.setParam(n.id, it.key(), it.value());
        } catch (const std::exception& e) {
            throw CommandError("cannot set '" + n.name + "." + it.key() + "': " + e.what());
        }
    }
}

void connectInputs(Node& n, const json& inputs) {
    Graph& g = *n.graph;
    if (!inputs.is_object()) throw CommandError("inputs must be an object of {input_port: \"source_node\"}");
    for (auto it = inputs.begin(); it != inputs.end(); ++it) {
        const json key = it.key();
        const int port = resolvePort(n, &key, true);
        auto one = [&](const json& src) {
            auto [from, out] = parseSource(g, src);
            requireSameGraph(*from, n);
            g.connect(from->id, out, n.id, port);
        };
        if (it.value().is_null()) g.disconnect(n.id, port);
        else if (it.value().is_array()) {
            g.disconnect(n.id, port);
            for (const json& src : it.value()) one(src);
        } else one(it.value());
    }
}

bool overlaps(const Graph& g, const Node& n) {
    for (const auto& o : g.nodes())
        if (o.get() != &n && std::fabs(o->x - n.x) < 150 && std::fabs(o->y - n.y) < 70) return true;
    return false;
}

// Puts a new node to the right of its inputs (the graph flows left to right).
void placeNode(Graph& g, Node& n) {
    float x = 0, y = 0;
    bool hasSrc = false;
    for (const auto& port : n.inputs)
        for (const Link& l : port)
            if (const Node* s = g.find(l.node)) {
                x = hasSrc ? std::max(x, s->x + 200) : s->x + 200;
                if (!hasSrc) y = s->y;
                hasSrc = true;
            }
    n.x = x;
    n.y = y;
    for (int guard = 0; guard < 200 && overlaps(g, n); ++guard) n.y += 90;
}

void layoutGraph(Graph& g) {
    std::unordered_map<NodeId, int> depth;
    std::function<int(const Node&)> depthOf = [&](const Node& n) -> int {
        auto it = depth.find(n.id);
        if (it != depth.end()) return it->second;
        int d = 0;
        for (const auto& port : n.inputs)
            for (const Link& l : port)
                if (const Node* s = g.find(l.node)) d = std::max(d, depthOf(*s) + 1);
        return depth[n.id] = d;
    };
    std::unordered_map<int, int> rows;
    for (const auto& n : g.nodes()) {
        const int d = depthOf(*n);
        n->x = (float)d * 220.0f;
        n->y = (float)(rows[d]++) * 100.0f;
    }
    g.touch();
}

// Node positions are canvas coordinates; anything non-numeric or absurdly far away is a mistake (and a
// value that overflows float would be written to the project file as null).
void setPosition(Node& n, const json& pos) {
    constexpr double kLimit = 1e7;
    if (!pos.is_array() || pos.size() != 2 || !pos[0].is_number() || !pos[1].is_number()) throw CommandError("position must be [x, y] (two numbers)");
    const double x = pos[0].get<double>(), y = pos[1].get<double>();
    if (!(std::fabs(x) <= kLimit && std::fabs(y) <= kLimit)) throw CommandError("position must be within +-1e7");
    n.x = (float)x;
    n.y = (float)y;
}

// Operations take the top-level graph; 'parent' (a container) selects the graph plain names refer to.
Node& opCreate(Graph& root, const json& a) {
    Graph& g = contextGraph(root, a);
    const std::string type = argStr(a, "type");
    if (isAssetType(type)) requireAssetType(root, type);
    else requireType(type);
    Node& n = g.addNode(type, argStr(a, "name", ""));
    if (const json* p = arg(a, "params")) setParams(n, *p);
    if (const json* in = arg(a, "inputs")) connectInputs(n, *in);
    if (const json* pos = arg(a, "position")) {
        setPosition(n, *pos);
    } else placeNode(g, n);
    if (arg(a, "comment")) n.comment = argStr(a, "comment");
    if (argBool(a, "bypass", false)) n.bypass = true;
    if (argBool(a, "display", false)) g.displayNode = n.id;
    g.touch();
    return n;
}

Node& opUpdate(Graph& root, const json& a) {
    Node& n = resolveIn(contextGraph(root, a), argStr(a, "node"));
    Graph& g = *n.graph;
    g.requireEditable();
    if (arg(a, "name")) g.rename(n.id, argStr(a, "name"));
    if (arg(a, "bypass")) n.bypass = argBool(a, "bypass", false);
    if (arg(a, "comment")) n.comment = argStr(a, "comment");
    if (arg(a, "display")) {
        if (argBool(a, "display", false)) g.displayNode = n.id;
        else if (g.displayNode == n.id) g.displayNode = 0;
    }
    if (const json* pos = arg(a, "position")) {
        setPosition(n, *pos);
    }
    g.touch();
    return n;
}

Node& opConnect(Graph& root, const json& a) {
    const json* from = arg(a, "from");
    if (!from) throw CommandError("missing required argument 'from'");
    Node& dst = resolveIn(contextGraph(root, a), argStr(a, "to"));
    Graph& g = *dst.graph;
    auto [src, out] = parseSource(g, *from, arg(a, "from_output"));
    requireSameGraph(*src, dst);
    const int port = resolvePort(dst, arg(a, "to_input"), true);
    if (argBool(a, "replace", false)) g.disconnect(dst.id, port);
    g.connect(src->id, out, dst.id, port);
    return dst;
}

Node& opDisconnect(Graph& root, const json& a) {
    Node& dst = resolveIn(contextGraph(root, a), argStr(a, "to"));
    Graph& g = *dst.graph;
    const bool onePort = arg(a, "to_input") != nullptr;
    const int port = onePort ? resolvePort(dst, arg(a, "to_input"), true) : 0;
    if (const json* from = arg(a, "from")) {
        // Remove only the connections that come from one source (a node, or "node.output").
        const bool exactOutput = arg(a, "from_output") || (from->is_string() && from->get<std::string>().find('.') != std::string::npos) || from->is_object();
        auto [src, out] = parseSource(g, *from, arg(a, "from_output"));
        int removed = 0;
        for (size_t p = 0; p < dst.inputs.size(); ++p) {
            if (onePort && (int)p != port) continue;
            for (int k = (int)dst.inputs[p].size() - 1; k >= 0; --k) {
                const Link& l = dst.inputs[p][(size_t)k];
                if (l.node != src->id || (exactOutput && l.output != out)) continue;
                g.disconnect(dst.id, (int)p, k);
                ++removed;
            }
        }
        if (!removed) throw CommandError("'" + src->name + "' is not connected to '" + dst.name + "'" + (onePort ? " on that input" : ""));
        return dst;
    }
    if (onePort) g.disconnect(dst.id, port, (int)argNum(a, "index", -1));
    else
        for (size_t p = 0; p < dst.inputs.size(); ++p) g.disconnect(dst.id, (int)p);
    return dst;
}

void opDelete(Graph& root, const json& a) {
    std::vector<std::string> names = argStrList(a, "nodes");
    if (arg(a, "node")) names.push_back(argStr(a, "node"));
    if (names.empty()) throw CommandError("missing required argument 'nodes'");
    Graph& ctx = contextGraph(root, a);
    for (const std::string& name : names) {
        Node& n = resolveIn(ctx, name);
        n.graph->removeNode(n.id);
    }
}

// 'iteration': which iteration of the enclosing loop(s) the inner node `n` is cooked for.
std::vector<int> iterationsArg(const json& a, const Node& n) {
    std::vector<int> out;
    const json* v = arg(a, "iteration");
    if (!v) return out;
    int loops = 0;
    for (const Graph* g = n.graph; g && g->owner(); g = g->parent())
        if (g->owner()->def->container == ContainerKind::Loop) ++loops;
    if (loops == 0)
        throw CommandError("'" + Graph::pathOf(n) + "' is not inside a loop: 'iteration' only applies to nodes inside flow.repeat / flow.foreach (leave it out)");
    auto one = [&](const json& e) {
        if (!e.is_number_integer() || e.get<long long>() < 0 || e.get<long long>() > 1000000000)
            throw CommandError("iteration must be a whole number >= 0 (or an array of them, one per enclosing loop from the outermost)");
        out.push_back(e.get<int>());
    };
    if (v->is_array()) {
        if (v->size() > (size_t)loops)
            throw CommandError("'" + Graph::pathOf(n) + "' is inside " + std::to_string(loops) + (loops == 1 ? " loop" : " loops") + ": iteration takes at most " + std::to_string(loops) +
                               (loops == 1 ? " value" : " values, the outermost loop first"));
        for (const json& e : *v) one(e);
    } else one(*v);
    return out;
}

double frameArg(Session& s, const json& a) {
    const double f = argNum(a, "frame", s.frame());
    if (!(std::fabs(f) <= kMaxFrame)) throw CommandError("frame must be within +-" + std::to_string(kMaxFrame));
    return f;
}

DataPtr cookNode(Session& s, const Node& n, int output, double frame, const std::vector<int>& iterations = {}) {
    try {
        return s.cook(n, output, frame, iterations);
    } catch (const CookError& e) {
        throw CommandError("cook failed at node '" + e.nodeName + "': " + e.what());
    }
}

const Node& targetNode(Session& s, const json& a) {
    if (arg(a, "node")) return resolveIn(s.graph(), argStr(a, "node"));
    if (const Node* d = s.graph().find(s.graph().displayNode)) return *d;
    throw CommandError("missing argument 'node' (and the project has no display node)");
}

// The renderer preference and what it resolves to. `probe` starts the GPU (creates its off-screen
// context) to report the device; without it only the preference is reported for a CPU preference.
json rendererJson(bool probe) {
    json j;
    j["backend"] = renderBackendName(renderBackend());
    if (probe || renderBackend() != RenderBackend::Cpu) {
        const GpuInfo g = gpuInfo();
        j["active"] = renderBackend() != RenderBackend::Cpu && g.available ? "gpu" : "cpu";
        json gpu;
        gpu["available"] = g.available;
        if (!g.device.empty()) gpu["device"] = g.device;
        if (!g.api.empty()) gpu["api"] = g.api;
        if (!g.reason.empty()) gpu["reason"] = g.reason;
        j["gpu"] = std::move(gpu);
    } else {
        j["active"] = "cpu";
    }
    return j;
}

json projectJson(Session& s) {
    const ProjectSettings& st = s.graph().settings;
    json j;
    j["name"] = st.name;
    j["path"] = s.projectPath();
    j["dirty"] = s.dirty();
    j["fps"] = st.fps;
    j["frame_start"] = st.frameStart;
    j["frame_end"] = st.frameEnd;
    j["frame"] = s.frame();
    j["export_dir"] = st.exportDir;
    j["ue_content_path"] = st.ueContentPath;
    json globals = json::object();
    for (const auto& [k, v] : st.globals) globals[k] = v;
    j["globals"] = std::move(globals);
    j["node_count"] = s.graph().nodes().size();
    if (const Node* d = s.graph().find(s.graph().displayNode)) j["display_node"] = d->name;
    j["can_undo"] = s.canUndo();
    j["can_redo"] = s.canRedo();
    j["renderer"] = rendererJson(false);
    return j;
}

void applySettings(Graph& g, const json& a) {
    ProjectSettings& st = g.settings;
    if (arg(a, "name")) st.name = argStr(a, "name");
    if (arg(a, "fps")) {
        st.fps = argNum(a, "fps", 30);
        if (!(st.fps > 0 && st.fps <= 1000)) throw CommandError("fps must be between 0 and 1000");
    }
    for (const char* key : {"frame_start", "frame_end"}) {
        if (!arg(a, key)) continue;
        const double f = argNum(a, key, 0);
        if (!(std::fabs(f) <= kMaxFrame)) throw CommandError(std::string(key) + " must be within +-" + std::to_string(kMaxFrame));
        (std::string(key) == "frame_start" ? st.frameStart : st.frameEnd) = (int)std::llround(f);
    }
    if (st.frameEnd < st.frameStart) throw CommandError("frame_end must be >= frame_start");
    if (arg(a, "export_dir")) st.exportDir = argStr(a, "export_dir");
    if (arg(a, "ue_content_path")) {
        st.ueContentPath = argStr(a, "ue_content_path");
        if (st.ueContentPath.rfind("/Game", 0) != 0) throw CommandError("ue_content_path must start with /Game (e.g. /Game/VFX/Generated)");
    }
    if (a.is_object() && a.contains("globals")) {
        const json& gl = a["globals"];
        if (!gl.is_object()) throw CommandError("globals must be an object of {NAME: number}");
        for (auto it = gl.begin(); it != gl.end(); ++it) {
            if (it.value().is_null()) st.globals.erase(it.key());
            else if (it.value().is_number()) st.globals[it.key()] = it.value().get<double>();
            else throw CommandError("global '" + it.key() + "' must be a number (or null to remove it)");
        }
    }
    g.touch();
}

std::vector<double> framesArg(const json& v) {
    std::vector<double> frames;
    if (v.is_array()) {
        for (const json& f : v) {
            if (!f.is_number()) throw CommandError("frames must be numbers");
            frames.push_back(f.get<double>());
        }
    } else if (v.is_object()) {
        const double start = argNum(v, "start", 0), end = argNum(v, "end", start), step = std::max(1e-3, argNum(v, "step", 1));
        for (double f = start; f <= end + 1e-9 && frames.size() < 256; f += step) frames.push_back(f);
    } else throw CommandError("frames must be an array of frame numbers or {start, end, step}");
    if (frames.empty()) throw CommandError("frames is empty");
    if (frames.size() > 64) throw CommandError("at most 64 frames per contact sheet (got " + std::to_string(frames.size()) + "); increase step");
    return frames;
}

std::string fmtFrame(double f) {
    char buf[32];
    if (f == std::floor(f)) std::snprintf(buf, sizeof(buf), "%d", (int)f);
    else std::snprintf(buf, sizeof(buf), "%.2f", f);
    return buf;
}

// ---------------------------------------------------------------- command implementations

void cmdListNodeTypes(Session& s, const json& a, CommandResult& out) {
    const std::string category = lower(argStr(a, "category", "")), search = lower(argStr(a, "search", ""));
    auto wanted = [&](const std::string& name, const std::string& label, const std::string& cat, const std::string& description) {
        if (!category.empty() && lower(cat).find(category) == std::string::npos && lower(name).rfind(category, 0) != 0) return false;
        return search.empty() || lower(name).find(search) != std::string::npos || lower(label).find(search) != std::string::npos ||
               lower(description).find(search) != std::string::npos;
    };
    json types = json::array();
    for (const NodeTypeDef* d : NodeRegistry::instance().all()) {
        if (!wanted(d->name, d->label, d->category, d->description)) continue;
        json e;
        e["type"] = d->name;
        e["category"] = d->category;
        e["description"] = d->description;
        auto ports = [](const std::vector<PortDef>& ps) {
            std::string s;
            for (const PortDef& p : ps) s += (s.empty() ? "" : ", ") + p.name + ":" + dataTypeName(p.type) + (p.multi ? "*" : "") + (p.optional ? "?" : "");
            return s;
        };
        if (!d->inputs.empty()) e["inputs"] = ports(d->inputs);
        e["outputs"] = d->container != ContainerKind::None ? std::string("(the output nodes inside)") : ports(d->outputs);
        types.push_back(std::move(e));
    }
    // Assets (asset.<name>): from the asset library and the definitions this project embeds.
    for (json& e : assetTypeList(s.graph(), false)) {
        if (!wanted(e["type"].get<std::string>(), e["label"].get<std::string>(), e["category"].get<std::string>(), e["description"].get<std::string>())) continue;
        e.erase("label");
        types.push_back(std::move(e));
    }
    out.data["count"] = types.size();
    out.data["types"] = std::move(types);
    out.data["note"] = "inputs/outputs are 'port:datatype' ('?' optional, '*' accepts many). Call describe_node_type for parameters. "
                       "Types named asset.<name> are reusable assets (list_assets).";
}

void cmdDescribeNodeType(Session& s, const json& a, CommandResult& out) {
    std::vector<std::string> names = argStrList(a, "types");
    if (arg(a, "type")) names.push_back(argStr(a, "type"));
    if (names.empty()) throw CommandError("missing required argument 'type'");
    json types = json::array();
    for (const std::string& n : names) types.push_back(isAssetType(n) ? assetTypeJson(s.graph(), n) : requireType(n).toJson());
    out.data["types"] = std::move(types);
}

void cmdGetGuide(Session&, const json& a, CommandResult& out) {
    const std::string topic = argStr(a, "topic", "overview");
    out.data["topic"] = topic;
    out.text = Session::guide(topic);
    json topics = json::array();
    for (const auto& [name, title] : Session::guideTopics()) topics.push_back(name);
    out.data["topics"] = std::move(topics);
}

void cmdGetProject(Session& s, const json&, CommandResult& out) { out.data = projectJson(s); }

void cmdNewProject(Session& s, const json& a, CommandResult& out) {
    {
        Graph probe; // reject bad settings before the current project is thrown away
        applySettings(probe, a);
    }
    s.newProject();
    applySettings(s.graph(), a);
    s.setFrame(s.graph().settings.frameStart);
    out.data = projectJson(s);
}

void cmdOpenProject(Session& s, const json& a, CommandResult& out) {
    s.openProject(argStr(a, "path"));
    out.data = projectJson(s);
}

void cmdSaveProject(Session& s, const json& a, CommandResult& out) {
    s.saveProject(argStr(a, "path", ""));
    out.data["path"] = s.projectPath();
}

void cmdSetProjectSettings(Session& s, const json& a, CommandResult& out) {
    s.mutate("Project settings", [&](Graph& g) { applySettings(g, a); });
    out.data = projectJson(s);
}

void cmdGetGraph(Session& s, const json& a, CommandResult& out) {
    const bool all = argBool(a, "all_params", false);
    const std::vector<std::string> names = argStrList(a, "nodes");
    Graph& g = contextGraph(s.graph(), a);
    json nodes = json::array();
    if (names.empty())
        for (const auto& n : g.nodes()) nodes.push_back(s.nodeToJson(*n, all));
    else
        for (const std::string& n : names) nodes.push_back(s.nodeToJson(resolveIn(g, n), all));
    out.data["project"] = s.graph().settings.name;
    out.data["frame"] = s.frame();
    out.data["frame_range"] = json::array({s.graph().settings.frameStart, s.graph().settings.frameEnd});
    if (const Node* c = g.owner()) {
        // The inside of a container: say what it is the inside of.
        out.data["parent"] = Graph::pathOf(*c);
        out.data["parent_type"] = c->def->name;
        if (Session::isReadOnly(g))
            out.data["read_only"] = "this is the inside of a locked asset instance: it can be inspected but not edited (unlock_asset makes the instance editable)";
    }
    if (const Node* d = g.find(g.displayNode)) out.data["display_node"] = d->name;
    out.data["nodes"] = std::move(nodes);
    if (!all) out.data["note"] = "params lists only values that differ from the defaults";
}

void cmdCreateNode(Session& s, const json& a, CommandResult& out) {
    NodeId id = 0;
    s.mutate("Create " + argStr(a, "type"), [&](Graph& g) { id = opCreate(g, a).id; });
    out.data = s.nodeToJson(*s.graph().findDeep(id), false);
}

void cmdSetParams(Session& s, const json& a, CommandResult& out) {
    const std::string name = argStr(a, "node");
    const json* params = arg(a, "params");
    if (!params) throw CommandError("missing required argument 'params'");
    NodeId id = 0;
    s.mutate("Set parameters", [&](Graph& g) {
        Node& n = resolveIn(g, name);
        id = n.id;
        setParams(n, *params);
    });
    out.data = s.nodeToJson(*s.graph().findDeep(id), false);
}

void cmdConnect(Session& s, const json& a, CommandResult& out) {
    NodeId id = 0;
    s.mutate("Connect", [&](Graph& g) { id = opConnect(g, a).id; });
    out.data = s.nodeToJson(*s.graph().findDeep(id), false);
}

void cmdDisconnect(Session& s, const json& a, CommandResult& out) {
    NodeId id = 0;
    s.mutate("Disconnect", [&](Graph& g) { id = opDisconnect(g, a).id; });
    out.data = s.nodeToJson(*s.graph().findDeep(id), false);
}

void cmdDeleteNodes(Session& s, const json& a, CommandResult& out) {
    s.mutate("Delete nodes", [&](Graph& g) { opDelete(g, a); });
    out.data["node_count"] = s.graph().nodes().size();
}

void cmdUpdateNode(Session& s, const json& a, CommandResult& out) {
    NodeId id = 0;
    s.mutate("Update node", [&](Graph& g) { id = opUpdate(g, a).id; });
    out.data = s.nodeToJson(*s.graph().findDeep(id), false);
}

void cmdEditGraph(Session& s, const json& a, CommandResult& out) {
    const json* ops = arg(a, "operations");
    if (!ops || !ops->is_array() || ops->empty()) throw CommandError("operations must be a non-empty array");
    json results = json::array();
    s.mutate("Edit graph", [&](Graph& g) {
        size_t index = 0;
        for (const json& op : *ops) {
            const std::string kind = op.is_object() ? argStr(op, "op", "") : "";
            try {
                if (kind == "create") results.push_back({{"op", kind}, {"node", Graph::pathOf(opCreate(g, op))}});
                else if (kind == "set_params") {
                    const json* p = arg(op, "params");
                    if (!p) throw CommandError("missing 'params'");
                    Node& n = resolveIn(contextGraph(g, op), argStr(op, "node"));
                    setParams(n, *p);
                    results.push_back({{"op", kind}, {"node", Graph::pathOf(n)}});
                } else if (kind == "connect") { opConnect(g, op); results.push_back({{"op", kind}}); }
                else if (kind == "disconnect") { opDisconnect(g, op); results.push_back({{"op", kind}}); }
                else if (kind == "delete") { opDelete(g, op); results.push_back({{"op", kind}}); }
                else if (kind == "update") { opUpdate(g, op); results.push_back({{"op", kind}}); }
                else if (kind == "layout") { layoutGraph(contextGraph(g, op)); results.push_back({{"op", kind}}); }
                else if (kind == "collapse" || kind == "expand" || kind == "promote" || kind == "interface") {
                    json r = kind == "collapse" ? opCollapse(g, op) : kind == "expand" ? opExpand(g, op) : kind == "promote" ? opPromote(g, op) : opInterface(g, op);
                    r["op"] = kind;
                    results.push_back(std::move(r));
                } else
                    throw CommandError("unknown op '" + kind + "' (use create, set_params, connect, disconnect, delete, update, layout, collapse, expand, promote or interface)");
            } catch (const std::exception& e) {
                throw CommandError("operation " + std::to_string(index) + " (" + (kind.empty() ? "?" : kind) + ") failed: " + e.what() + " — no changes were applied");
            }
            ++index;
        }
    });
    out.data["applied"] = results.size();
    out.data["results"] = std::move(results);
    out.data["node_count"] = s.graph().nodes().size();
    if (arg(a, "inspect")) {
        // The edit is already applied: a problem with 'inspect' (unknown node, cook error) is reported
        // inside the result, never as a failure of the whole call - a retry would apply the edit twice.
        json insp;
        insp["node"] = argStr(a, "inspect");
        try {
            const Node& n = resolveIn(s.graph(), argStr(a, "inspect"));
            insp["output"] = Session::summarize(cookNode(s, n, 0, s.frame()));
        } catch (const std::exception& e) {
            insp["error"] = e.what();
        }
        out.data["inspect"] = std::move(insp);
    }
}

void cmdLayoutGraph(Session& s, const json& a, CommandResult& out) {
    size_t count = 0;
    s.mutate("Layout graph", [&](Graph& g) {
        Graph& target = contextGraph(g, a);
        target.requireEditable();
        layoutGraph(target);
        count = target.nodes().size();
    });
    out.data["node_count"] = count;
}

void cmdUndo(Session& s, const json&, CommandResult& out) { out.data["undone"] = s.undo(); }
void cmdRedo(Session& s, const json&, CommandResult& out) { out.data["redone"] = s.redo(); }

void cmdSetFrame(Session& s, const json& a, CommandResult& out) {
    if (!arg(a, "frame")) throw CommandError("missing required argument 'frame'");
    s.setFrame(frameArg(s, a));
    out.data["frame"] = s.frame();
    out.data["time"] = s.frame() / s.graph().settings.fps;
}

void cmdSetRenderer(Session& s, const json& a, CommandResult& out) {
    const json* b = arg(a, "backend");
    if (b) {
        RenderBackend rb;
        if (!b->is_string() || !parseRenderBackend(b->get<std::string>(), rb)) throw CommandError("'backend' must be \"cpu\", \"gpu\" or \"auto\"");
        if (rb != renderBackend()) {
            setRenderBackend(rb);
            s.evaluator().clearCache(); // rendered images in the cache came from the other backend
        }
    }
    out.data = rendererJson(true);
    if (renderBackend() == RenderBackend::Gpu && out.data["active"] == "cpu")
        out.data["warning"] = "the GPU renderer is unavailable; rendering continues on the CPU";
}

void cmdInspectNode(Session& s, const json& a, CommandResult& out) {
    const Node& n = targetNode(s, a);
    const double frame = frameArg(s, a);
    const int output = resolvePort(n, arg(a, "output"), false);
    const std::vector<int> iterations = iterationsArg(a, n);
    out.data["node"] = Graph::pathOf(n);
    out.data["type"] = n.def->name;
    out.data["frame"] = frame;
    if (!iterations.empty()) out.data["iteration"] = iterations;
    if (n.def->outputs.size() > 1) {
        json names = json::array();
        for (const PortDef& p : n.def->outputs) names.push_back(p.name);
        out.data["outputs"] = std::move(names);
        out.data["output_name"] = n.def->outputs[(size_t)output].name;
    }
    DataPtr data = cookNode(s, n, output, frame, iterations);
    out.data["output"] = Session::summarize(data);
    json st = s.nodeStatus(n);
    if (!st.empty()) out.data["status"] = std::move(st);
}

void cmdGetGeometryData(Session& s, const json& a, CommandResult& out) {
    const Node& n = targetNode(s, a);
    DataPtr data = cookNode(s, n, resolvePort(n, arg(a, "output"), false), frameArg(s, a), iterationsArg(a, n));
    if (!data || data->type() != DataType::Geometry) throw CommandError("node '" + n.name + "' does not output geometry");
    const Geometry& g = static_cast<const Geometry&>(*data);
    AttribOwner owner = AttribOwner::Point;
    const std::string cls = argStr(a, "class", "point");
    if (!parseAttribOwner(cls, owner)) throw CommandError("class must be point, vertex, primitive or detail");
    const AttributeSet& set = g.attribs(owner);
    const std::vector<std::string> wanted = argStrList(a, "attributes");
    std::vector<const Attribute*> attrs;
    if (wanted.empty())
        for (const Attribute& at : set.all()) attrs.push_back(&at);
    else
        for (const std::string& w : wanted) {
            const Attribute* at = set.find(w);
            if (!at) throw CommandError("no " + cls + " attribute '" + w + "' on node '" + n.name + "'");
            attrs.push_back(at);
        }
    const size_t count = owner == AttribOwner::Detail ? 1 : set.size();
    const size_t offset = (size_t)std::max(0.0, argNum(a, "offset", 0));
    const size_t limit = (size_t)std::clamp(argNum(a, "limit", 50), 1.0, 500.0);
    json columns = json::array({"index"});
    if (owner == AttribOwner::Vertex) columns.push_back("point");
    if (owner == AttribOwner::Primitive) { columns.push_back("vertex_count"); columns.push_back("closed"); }
    for (const Attribute* at : attrs) columns.push_back(at->name);
    json rows = json::array();
    for (size_t k = offset; k < count && k < offset + limit; ++k) {
        json row = json::array({k});
        if (owner == AttribOwner::Vertex) row.push_back(g.vertexPoint[k]);
        if (owner == AttribOwner::Primitive) { row.push_back(g.primVertexCount(k)); row.push_back(g.primClosed[k] != 0); }
        for (const Attribute* at : attrs) {
            if (at->type == AttribType::Float) {
                if (at->tupleSize == 1) row.push_back(jsonFloat(at->getFloat(k)));
                else {
                    json v = json::array();
                    for (int c = 0; c < at->tupleSize; ++c) v.push_back(jsonFloat(at->getFloat(k, c)));
                    row.push_back(std::move(v));
                }
            } else if (at->type == AttribType::Int) row.push_back(at->i[k]);
            else row.push_back(at->s[k]);
        }
        rows.push_back(std::move(row));
    }
    out.data["node"] = Graph::pathOf(n);
    out.data["class"] = cls;
    out.data["count"] = count;
    out.data["offset"] = offset;
    out.data["columns"] = std::move(columns);
    out.data["rows"] = std::move(rows);
}

void cmdSampleImage(Session& s, const json& a, CommandResult& out) {
    const Node& n = targetNode(s, a);
    DataPtr data = cookNode(s, n, resolvePort(n, arg(a, "output"), false), frameArg(s, a), iterationsArg(a, n));
    if (!data || data->type() != DataType::Image) throw CommandError("node '" + n.name + "' does not output an image");
    const Image& img = static_cast<const Image&>(*data);
    const json* uvs = arg(a, "uvs");
    if (!uvs || !uvs->is_array() || uvs->empty() || uvs->size() > 256) throw CommandError("uvs must be an array of 1..256 [u, v] pairs");
    json values = json::array();
    for (const json& uv : *uvs) {
        if (!uv.is_array() || uv.size() != 2 || !uv[0].is_number() || !uv[1].is_number()) throw CommandError("each uv must be [u, v]");
        const Vec4 c = img.sample(uv[0].get<float>(), uv[1].get<float>(), WrapMode::Clamp);
        values.push_back(json::array({jsonFloat(c.x), jsonFloat(c.y), jsonFloat(c.z), jsonFloat(c.w)}));
    }
    out.data["node"] = Graph::pathOf(n);
    out.data["width"] = img.width;
    out.data["height"] = img.height;
    out.data["values"] = std::move(values);
    out.data["note"] = "linear RGBA, bilinear; uv (0,0) is the top-left corner";
}

void cmdRenderPreview(Session& s, const json& a, CommandResult& out) {
    const Node& n = targetNode(s, a);
    PreviewOptions po;
    po.frame = frameArg(s, a);
    po.output = resolvePort(n, arg(a, "output"), false);
    po.iterations = iterationsArg(a, n);
    if (const json* cam = arg(a, "camera")) {
        if (!cam->is_object()) throw CommandError("camera must be an object {yaw, pitch, distance, target, fov, ortho}");
        po.yaw = (float)argNum(*cam, "yaw", po.yaw);
        po.pitch = (float)argNum(*cam, "pitch", po.pitch);
        po.distance = (float)argNum(*cam, "distance", -1);
        po.fov = (float)argNum(*cam, "fov", po.fov);
        po.ortho = argBool(*cam, "ortho", false);
        if (const json* t = arg(*cam, "target")) {
            po.target = jsonVec3(*t, "camera.target");
            po.hasTarget = true;
        }
    }
    po.shading = argStr(a, "shading", po.shading);
    po.blend = argStr(a, "blend", po.blend);
    po.wireframe = argBool(a, "wireframe", false);
    po.grid = argBool(a, "grid", true);
    po.textureNode = argStr(a, "texture", "");
    {
        const std::string ta = argStr(a, "texture_alpha", "alpha");
        if (ta != "alpha" && ta != "luminance") throw CommandError("texture_alpha must be 'alpha' or 'luminance'");
        po.textureAlphaFromLuminance = ta == "luminance";
    }
    po.channels = argStr(a, "channels", po.channels);
    po.tile = (int)argNum(a, "tile", 1);
    po.exposure = (float)argNum(a, "exposure", 0);
    po.densityScale = (float)argNum(a, "density_scale", po.densityScale);
    if (const json* bg = arg(a, "background")) {
        const Vec3 c = jsonVec3(*bg, "background");
        po.background = Vec4(c.x, c.y, c.z, 1);
        po.hasBackground = true;
    }
    out.data["node"] = Graph::pathOf(n);
    std::shared_ptr<Image> image;
    if (const json* fr = arg(a, "frames")) {
        const std::vector<double> frames = framesArg(*fr);
        po.size = (int)std::clamp(argNum(a, "size", 192), 32.0, 512.0);
        std::vector<ImagePtr> cells;
        std::vector<std::string> labels;
        json info;
        for (double f : frames) {
            po.frame = f;
            cells.push_back(s.renderPreview(n, po, &info));
            labels.push_back("f" + fmtFrame(f));
        }
        int columns = (int)argNum(a, "columns", 0);
        if (columns <= 0) columns = (int)std::ceil(std::sqrt((double)frames.size()));
        columns = std::min(columns, (int)frames.size());
        image = makeContactSheet(cells, columns, po.size, labels);
        out.data["frames"] = frames;
        out.data["columns"] = columns;
        out.data.update(info);
    } else {
        po.size = (int)std::clamp(argNum(a, "size", 512), 32.0, 1568.0);
        json info;
        image = s.renderPreview(n, po, &info);
        out.data["frame"] = po.frame;
        out.data.update(info);
    }
    out.data["image_width"] = image->width;
    out.data["image_height"] = image->height;
    CommandImage img;
    img.bytes = encodePreviewPng(*image);
    out.images.push_back(std::move(img));
    if (arg(a, "save_path")) {
        const std::string path = argStr(a, "save_path");
        std::string err;
        std::error_code ec;
        std::filesystem::path p = std::filesystem::absolute(path, ec);
        if (p.has_parent_path()) std::filesystem::create_directories(p.parent_path(), ec);
        if (!writeFileBytes(p.string(), out.images[0].bytes.data(), out.images[0].bytes.size(), &err)) throw CommandError("cannot write '" + path + "': " + err);
        out.data["saved"] = p.string();
    }
}

void cmdEvaluateExpression(Session& s, const json& a, CommandResult& out) {
    const std::string src = argStr(a, "expression");
    const double frame = frameArg(s, a);
    out.data["expression"] = src;
    out.data["frame"] = frame;
    const double value = s.evaluator().evalExpression(src, frame);
    if (!std::isfinite(value)) throw CommandError(std::string("the expression evaluates to ") + (std::isnan(value) ? "NaN" : value > 0 ? "+infinity" : "-infinity"));
    out.data["value"] = value;
}

void cmdExportAssets(Session& s, const json& a, CommandResult& out) {
    out.data = s.exportAssets(argStrList(a, "nodes"), argStr(a, "directory", ""), frameArg(s, a));
}

void cmdListRecipes(Session&, const json&, CommandResult& out) {
    json list = json::array();
    for (const RecipeInfo& r : Session::recipes()) list.push_back({{"name", r.name}, {"title", r.title}, {"category", r.category}, {"description", r.description}});
    out.data["recipes"] = std::move(list);
    out.data["note"] = "apply_recipe builds the node network; then tweak parameters with set_params and check with render_preview.";
}

void cmdApplyRecipe(Session& s, const json& a, CommandResult& out) {
    const std::string mode = argStr(a, "mode", s.graph().nodes().empty() ? "replace" : "merge");
    json info = json::object();
    const std::vector<std::string> created = s.applyRecipe(argStr(a, "name"), mode, argStr(a, "prefix", ""), &info);
    out.data = std::move(info);
    out.data["mode"] = mode;
    out.data["created"] = created;
    if (const Node* d = s.graph().find(s.graph().displayNode)) out.data["display_node"] = d->name;
    json outs = json::array();
    for (const auto& n : s.graph().nodes())
        if (n->def->exportFn && std::find(created.begin(), created.end(), n->name) != created.end()) outs.push_back(n->name);
    out.data["export_nodes"] = std::move(outs);
}

// ---------------------------------------------------------------- table

std::vector<CommandDef> buildCommands() {
    std::vector<CommandDef> c;
    auto add = [&](const char* name, const char* title, const char* desc, json sch, bool readOnly, bool destructive, bool idempotent,
                   void (*fn)(Session&, const json&, CommandResult&)) {
        CommandDef d;
        d.name = name;
        d.title = title;
        d.description = desc;
        d.inputSchema = std::move(sch);
        d.readOnly = readOnly;
        d.destructive = destructive;
        d.idempotent = idempotent;
        d.run = fn;
        c.push_back(std::move(d));
    };
    const json nodeRef = sStr("Node name, path into a container (\"subnet1/noise1\") or numeric id.");
    const json parentRef = sStr("Container (subnet, loop or asset instance) whose inner graph is meant; plain node names refer to it. Default: the top level.");
    const json iterRef = sAny("For nodes inside a loop: the iteration to cook (0-based; default 0, the first pass). An array gives one per enclosing loop, outermost first.");
    const json frameRef = sNum("Frame number to evaluate at. Defaults to the session's current frame.");
    const json outputRef = sAny("Output port name or index for nodes with several outputs (default: first).");
    const json paramsRef = sObjFree(
        "Parameter values {name: value}. Number, bool, string, [x,y,z] vectors, menu item names; any numeric component can be an "
        "expression written as \"=expr\" (e.g. \"=$F*0.1\" or [0, \"=sin($T)\", 0]); ramps are "
        "{\"interp\":\"linear|smooth|constant\",\"keys\":[{\"pos\":0,\"value\":0}, ...]} (colour ramps use value [r,g,b,a]).");
    const json inputsRef = sObjFree(
        "Connections {input_port: source}. source is \"node\" (its first output), \"node.output_name\", or an array of sources "
        "for multi inputs. Ports can be given by name or index (\"0\").");

    // --- discovery
    add("list_node_types", "List node types",
        "Lists the available node types (the building blocks of an effect) with a one-line description and their ports. "
        "Filter with 'category' (geo, img, vol, sim, fx, flow, out, asset, or a menu path like 'Image/Filter') and/or 'search'. Reusable assets "
        "appear as asset.<name>. Start here, then call describe_node_type for the parameters of the types you want to use.",
        schema({{"category", sStr("Prefix (geo | img | vol | sim | fx | flow | out | asset) or part of the category path.")},
                {"search", sStr("Substring matched against name, label and description.")}}),
        true, false, true, cmdListNodeTypes);
    add("describe_node_type", "Describe node types",
        "Returns the full definition of one or more node types: ports, every parameter with type, default, range, menu items and help. "
        "Call this before creating a node so that parameter names and values are right. Works for assets too (asset.<name>: the promoted "
        "parameters and ports of the asset).",
        schema({{"type", sStr("Node type, e.g. \"img.noise\" or \"asset.wispy_noise\".")}, {"types", sArr(sStr("Node type."), "Several node types at once.")}}),
        true, false, true, cmdDescribeNodeType);
    add("get_guide", "Read the built-in guide",
        "Returns reference documentation written for agents. Topics: 'overview' (data model, conventions, how to work), 'expressions' "
        "(the expression/snippet language for parameters and wrangle nodes), 'workflows' (how to build common game VFX assets: "
        "flipbooks, dissolve maps, flow maps, effect meshes, external/AI-generated images, external meshes, vector fields, VAT, rigid bodies, liquids, complete-effect preview, quality, GPU renderer), 'subnets' (subnetworks, reusable assets, repeat and "
        "for-each loops), 'export' (getting assets into Unreal Engine 5).",
        schema({{"topic", sEnum({"overview", "expressions", "workflows", "subnets", "export"}, "Guide topic (default overview).")}}), true, false, true, cmdGetGuide);

    // --- project
    add("get_project", "Get project info", "Returns project settings (fps, frame range, export directory, UE content path, globals), file path, current frame and undo state.",
        schema({}), true, false, true, cmdGetProject);
    add("new_project", "New project", "Discards the current project and starts an empty one. Optional settings can be given directly.",
        schema({{"name", sStr("Project name.")}, {"fps", sNum("Frames per second (default 30).")}, {"frame_start", sInt("First frame (default 0).")},
                {"frame_end", sInt("Last frame (default 63).")}, {"export_dir", sStr("Export directory.")}, {"ue_content_path", sStr("UE content path, e.g. /Game/VFX/Generated.")}}),
        false, true, false, cmdNewProject);
    add("open_project", "Open project", "Loads a project file (.vfxproj, JSON), replacing the current project.", schema({{"path", sStr("Path of the project file.")}}, {"path"}),
        false, true, false, cmdOpenProject);
    add("save_project", "Save project", "Saves the project. Pass 'path' the first time (extension .vfxproj is added when missing).",
        schema({{"path", sStr("File path; omit to save to the current file.")}}), false, false, true, cmdSaveProject);
    add("set_project_settings", "Change project settings",
        "Changes project settings. 'globals' defines user variables usable in every expression as $NAME (null removes one). "
        "The frame range drives flipbooks, simulations and exports.",
        schema({{"name", sStr("Project name.")}, {"fps", sNum("Frames per second.")}, {"frame_start", sInt("First frame.")}, {"frame_end", sInt("Last frame.")},
                {"export_dir", sStr("Export directory (relative paths resolve against the project file).")},
                {"ue_content_path", sStr("Destination content path in Unreal, must start with /Game.")}, {"globals", sObjFree("{NAME: number} variables for expressions.")}}),
        false, false, true, cmdSetProjectSettings);

    // --- graph
    add("get_graph", "Get the node graph",
        "Returns the nodes of the project: type, connections, parameters that differ from their defaults, flags and cook status "
        "(errors / warnings). Use it to understand an existing network before editing it. Containers (subnets, loops, asset instances) "
        "are listed as one node with a 'subnet' summary; pass 'parent' to see the nodes inside one.",
        schema({{"nodes", sArr(nodeRef, "Only these nodes (default: all).")}, {"all_params", sBool("Include parameters that still have default values.")}, {"parent", parentRef}}),
        true, false, true, cmdGetGraph);
    add("create_node", "Create a node",
        "Creates one node, optionally setting parameters and connecting its inputs in the same call. Returns the node (its name may be "
        "made unique). For building a whole network prefer edit_graph (one atomic call). With 'parent' the node is created inside that "
        "container; type asset.<name> creates an instance of an asset (list_assets).",
        schema({{"type", sStr("Node type, e.g. \"geo.sphere\".")}, {"name", sStr("Node name (letters, digits, '_').")}, {"params", paramsRef}, {"inputs", inputsRef},
                {"parent", parentRef},
                {"position", sArr(sNum("coordinate"), "[x, y] in the graph editor; placed automatically when omitted.")},
                {"display", sBool("Make this the display node (shown in the viewport).")}, {"comment", sStr("Note shown on the node.")},
                {"bypass", sBool("Create the node bypassed (it passes its first input through).")}},
               {"type"}),
        false, false, false, cmdCreateNode);
    add("set_params", "Set node parameters", "Sets one or more parameters of a node. Unknown names fail and list the valid parameters.",
        schema({{"node", nodeRef}, {"params", paramsRef}}, {"node", "params"}), false, false, true, cmdSetParams);
    add("connect", "Connect nodes",
        "Connects an output of 'from' to an input of 'to'. Single inputs are replaced; multi inputs (e.g. geo.merge) append unless 'replace' is true. "
        "To swap one source of a multi input, disconnect it with disconnect {to, from} and connect the new one. Types must match and cycles are rejected. "
        "Both nodes must be in the same graph ('from' given as a plain name is looked up next to 'to').",
        schema({{"from", sStr("Source node, or \"node.output\".")}, {"from_output", sAny("Output port name or index (default first).")}, {"to", nodeRef},
                {"to_input", sAny("Input port name or index (default first).")}, {"replace", sBool("Multi inputs: drop the existing connections of that input first (default false).")}},
               {"from", "to"}),
        false, false, false, cmdConnect);
    add("disconnect", "Disconnect an input",
        "Removes connections from the inputs of 'to': everything (default), one input ('to_input'), one connection of a multi input ('index'), or only those coming from the node 'from'.",
        schema({{"to", nodeRef}, {"to_input", sAny("Input port name or index.")}, {"index", sInt("For multi inputs: which connection (default all).")},
                {"from", sStr("Only remove connections coming from this node (or \"node.output\").")}, {"from_output", sAny("With 'from': output port name or index.")}},
               {"to"}),
        false, false, true, cmdDisconnect);
    add("delete_nodes", "Delete nodes", "Deletes nodes and their connections. Give 'nodes' (a list) or 'node' (a single one).",
        schema({{"nodes", sArr(nodeRef, "Nodes to delete.")}, {"node", sStr("A single node to delete (alternative to 'nodes').")}}, {}), false, true, false,
        cmdDeleteNodes);
    add("update_node", "Rename / flag a node", "Renames a node or changes its flags: bypass (pass input through), display (viewport node), comment, position.",
        schema({{"node", nodeRef}, {"name", sStr("New name.")}, {"bypass", sBool("Bypass the node.")}, {"display", sBool("Show this node in the viewport.")},
                {"comment", sStr("Note shown on the node.")}, {"position", sArr(sNum("coordinate"), "[x, y]")}},
               {"node"}),
        false, false, true, cmdUpdateNode);
    add("edit_graph", "Edit the graph (batch)",
        "Applies several graph operations atomically (all or nothing) — the efficient way to build or rewire a network. Each operation is an "
        "object with 'op': create {type, name?, params?, inputs?, display?, comment?} | set_params {node, params} | connect {from, to, "
        "from_output?, to_input?} | disconnect {to, to_input?} | delete {nodes} | update {node, name?, bypass?, display?, comment?} | layout {} | "
        "collapse {nodes, name?, type?} | expand {node} | promote {node, param, name?, label?} | interface {node, params?, rename?, remove?, "
        "order?, inputs?, outputs?} (the last four as in collapse_nodes, expand_subnet, promote_param, edit_interface). Every operation accepts "
        "'parent' (a container: plain names then refer to its inner graph); nodes can also be given as paths (\"subnet1/noise1\"). "
        "Later operations can reference nodes created earlier by the 'name' you gave them. Set 'inspect' to cook a node afterwards and get its summary.",
        schema({{"operations", sArr(sObjFree("One operation, see the tool description."), "Operations applied in order.")},
                {"inspect", sStr("Node to cook after the edit; its output summary (or error) is returned.")}},
               {"operations"}),
        false, false, false, cmdEditGraph);
    add("layout_graph", "Auto-layout the graph", "Arranges all nodes of the top level (or of the container 'parent') left-to-right by dependency depth.",
        schema({{"parent", parentRef}}), false, false, true, cmdLayoutGraph);
    registerSubnetCommands(c);
    registerAssetCommands(c);
    add("undo", "Undo", "Undoes the last graph change (edits made by the user in the GUI and by agents share one history).", schema({}), false, false, false, cmdUndo);
    add("redo", "Redo", "Redoes the last undone change.", schema({}), false, false, false, cmdRedo);
    add("set_renderer", "Choose the CPU or GPU renderer",
        "Selects the renderer used by previews, the viewport and the render nodes (img.render, img.rendervolume, scene renders): \"cpu\" is the deterministic "
        "software renderer, \"gpu\" the hardware renderer (much faster for volumes and effect scenes; falls back to the CPU when no GPU is usable), \"auto\" picks "
        "the GPU when available. Without 'backend' it only reports the current choice and the GPU device. The choice belongs to the running application, not to the project file.",
        schema({{"backend", sEnum({"cpu", "gpu", "auto"}, "Renderer to use.")}}), false, false, true, cmdSetRenderer);
    add("set_frame", "Set the current frame", "Moves the timeline. Tools that take 'frame' default to this value.", schema({{"frame", sNum("Frame number.")}}, {"frame"}), false, false, true,
        cmdSetFrame);

    // --- evaluation
    add("inspect_node", "Cook and inspect a node",
        "Cooks a node and returns a numeric summary of its output: geometry (point/primitive counts, bounds, attributes with value ranges), "
        "image (resolution, per-channel min/max/mean) or volume (resolution, bounds, value range), plus warnings and cook time. "
        "Use it to verify a result without spending tokens on an image. Nodes inside containers are given as a path (\"loop1/blur1\"); "
        "inside a loop 'iteration' selects which pass is shown.",
        schema({{"node", nodeRef}, {"frame", frameRef}, {"output", outputRef}, {"iteration", iterRef}}), true, false, true, cmdInspectNode);
    add("render_preview", "Render a preview image",
        "Renders what a node produces and returns it as a PNG so you can SEE the result. Images are shown directly (choose 'channels', "
        "'tile' = 2 to check seams); geometry and volumes are rendered with an orbit camera (auto-framed unless camera.distance is given). "
        "Pass 'frames' for a contact sheet of an animation (labelled cells). Defaults to the display node. Keep 'size' modest (256-512) to save tokens.",
        schema({{"node", nodeRef},
                {"frame", frameRef},
                {"frames", sAny("Contact sheet: array of frames or {start, end, step} (max 64 frames).")},
                {"columns", sInt("Contact sheet columns (default: square-ish).")},
                {"size", sInt("Longest edge in pixels (default 512; contact sheet cell default 192).")},
                {"camera", sObjFree("{yaw, pitch (degrees), distance (omit to auto-frame), target [x,y,z], fov, ortho}. yaw 0 looks from +Z; Y is up.")},
                {"shading", sEnum({"lit", "unlit", "uv", "normals"}, "Geometry shading (default lit; 'uv' shows a UV checker).")},
                {"blend", sEnum({"opaque", "alpha", "additive"}, "Geometry blending; use alpha/additive to preview effect meshes with Cd/Alpha.")},
                {"texture", sStr("Image node applied to the geometry through its uv attribute.")},
                {"texture_alpha", sEnum({"alpha", "luminance"}, "Opacity of the texture with blend alpha/additive: its A channel (default) or its luminance (greyscale masks).")},
                {"wireframe", sBool("Overlay polygon edges.")},
                {"grid", sBool("Show the ground grid (default true).")},
                {"channels", sEnum({"rgba", "rgb", "r", "g", "b", "a"}, "Image channels to show (default rgba over a checkerboard).")},
                {"tile", sInt("Repeat an image NxN times to check tiling (1-4).")},
                {"exposure", sNum("Exposure in stops for images and effect scenes (scenes: applied before bloom and tone mapping).")},
                {"density_scale", sNum("Volume opacity multiplier (default 8).")},
                {"background", sArr(sNum("component"), "[r, g, b] background colour (images: replaces the transparency checkerboard).")},
                {"output", outputRef},
                {"iteration", iterRef},
                {"save_path", sStr("Also write the PNG to this file.")}}),
        true, false, true, cmdRenderPreview);
    add("get_geometry_data", "Read geometry attributes",
        "Returns rows of attribute values (a geometry spreadsheet) for points, vertices, primitives or detail. Paged with offset/limit.",
        schema({{"node", nodeRef}, {"frame", frameRef}, {"class", sEnum({"point", "vertex", "primitive", "detail"}, "Element class (default point).")},
                {"attributes", sArr(sStr("Attribute name."), "Attributes to return (default all).")}, {"offset", sInt("First element (default 0).")},
                {"limit", sInt("Number of elements (default 50, max 500).")}, {"output", outputRef}, {"iteration", iterRef}}),
        true, false, true, cmdGetGeometryData);
    add("sample_image", "Sample image pixels", "Returns linear RGBA values of an image node at the given UV positions ((0,0) = top-left).",
        schema({{"node", nodeRef}, {"frame", frameRef}, {"uvs", sArr(sArr(sNum("u or v"), "[u, v]"), "UV positions (max 256).")}, {"output", outputRef}, {"iteration", iterRef}},
               {"uvs"}),
        true, false, true, cmdSampleImage);
    add("evaluate_expression", "Evaluate an expression", "Evaluates a parameter-style expression (e.g. \"sin($T*2)*0.5+0.5\") at a frame. Handy for checking animation curves.",
        schema({{"expression", sStr("Expression source.")}, {"frame", frameRef}}, {"expression"}), true, false, true, cmdEvaluateExpression);

    // --- output
    add("export_assets", "Export assets for Unreal Engine",
        "Runs the export nodes (out.texture, out.flipbook, out.mesh, out.vat, out.vectorfield, out.pointcache; all of them when 'nodes' is "
        "omitted), writing the files plus export_manifest.json and import_to_unreal.py into the export directory. Returns the written "
        "files, what the export nodes warn about ('warnings', only when there is something) and how to import them into UE5.",
        schema({{"nodes", sArr(nodeRef, "Export nodes to run (default: every out.* node).")}, {"directory", sStr("Target directory (default: the project's export_dir).")},
                {"frame", frameRef}}),
        false, false, true, cmdExportAssets);
    add("list_recipes", "List effect recipes", "Lists ready-made effect networks (fire flipbook, shockwave, slash mesh, vector field, ...). A recipe is the fastest way to start.",
        schema({}), true, false, true, cmdListRecipes);
    add("apply_recipe", "Apply an effect recipe",
        "Adds a recipe's node network to the project ('merge', default when the graph is not empty) or replaces the project with it ('replace'). "
        "Returns the created nodes; customise them with set_params. A merge also adds the project globals the recipe's expressions use "
        "('globals_added'); globals the project already defines keep its value ('globals_kept'). The project's frame range and fps are not changed by a merge.",
        schema({{"name", sStr("Recipe name from list_recipes.")}, {"mode", sEnum({"merge", "replace"}, "merge adds to the graph, replace starts over.")},
                {"prefix", sStr("Prefix for the names of the created nodes (merge).")}},
               {"name"}),
        false, false, false, cmdApplyRecipe);
    return c;
}

} // namespace

const std::vector<CommandDef>& Session::commands() {
    static const std::vector<CommandDef> table = buildCommands();
    return table;
}

const CommandDef* Session::findCommand(std::string_view name) {
    for (const CommandDef& c : commands())
        if (c.name == name) return &c;
    return nullptr;
}

CommandResult Session::execute(const std::string& command, const json& args, const std::string& source) {
    const CommandDef* def = findCommand(command);
    if (!def) throw CommandError("unknown command '" + command + "'");
    CommandResult out;
    std::string error;
    try {
        if (!args.is_null() && !args.is_object()) throw CommandError("arguments must be a JSON object");
        // A misspelt argument must not be silently ignored (the schemas say additionalProperties: false).
        if (args.is_object() && def->inputSchema.contains("properties")) {
            const json& props = def->inputSchema["properties"];
            for (auto it = args.begin(); it != args.end(); ++it) {
                if (props.contains(it.key())) continue;
                std::string valid;
                for (auto p = props.begin(); p != props.end(); ++p) valid += (valid.empty() ? "" : ", ") + p.key();
                throw CommandError("unknown argument '" + it.key() + "' for " + command + (valid.empty() ? " (it takes no arguments)" : " (valid: " + valid + ")"));
            }
        }
        def->run(*this, args.is_null() ? json::object() : args, out);
    } catch (const CookError& e) {
        error = "cook failed at node '" + e.nodeName + "': " + e.what();
    } catch (const json::exception& e) {
        error = std::string("invalid arguments: ") + e.what();
    } catch (const std::exception& e) {
        error = e.what();
    }
    std::string summary = args.is_null() ? std::string() : args.dump();
    if (summary.size() > 140) summary = summary.substr(0, 137) + "...";
    if (!error.empty()) {
        log(source, command, error, true);
        throw CommandError(error);
    }
    log(source, command, summary, false);
    return out;
}

} // namespace vfx

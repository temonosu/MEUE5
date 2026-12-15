#include "core/graph.h"

#include <cmath>
#include <unordered_map>
#include <unordered_set>
#include <algorithm>
#include <charconv>

namespace vfx {

// ---------------------------------------------------------------- NodeTypeDef / registry

const ParamDef* NodeTypeDef::findParam(std::string_view n) const {
    for (const auto& p : params)
        if (p.name == n) return &p;
    return nullptr;
}
int NodeTypeDef::paramIndex(std::string_view n) const {
    for (size_t k = 0; k < params.size(); ++k)
        if (params[k].name == n) return (int)k;
    return -1;
}
int NodeTypeDef::inputIndex(std::string_view n) const {
    for (size_t k = 0; k < inputs.size(); ++k)
        if (inputs[k].name == n) return (int)k;
    return -1;
}
int NodeTypeDef::outputIndex(std::string_view n) const {
    for (size_t k = 0; k < outputs.size(); ++k)
        if (outputs[k].name == n) return (int)k;
    return -1;
}

json NodeTypeDef::toJson() const {
    json j;
    j["type"] = name;
    j["label"] = label;
    j["category"] = category;
    j["description"] = description;
    auto ports = [](const std::vector<PortDef>& ps, bool in) {
        json a = json::array();
        for (const auto& p : ps) {
            json e;
            e["name"] = p.name;
            e["data"] = dataTypeName(p.type);
            if (in && p.optional) e["optional"] = true;
            if (in && p.multi) e["multi"] = true;
            if (!p.help.empty()) e["help"] = p.help;
            a.push_back(std::move(e));
        }
        return a;
    };
    j["inputs"] = ports(inputs, true);
    j["outputs"] = ports(outputs, false);
    json ps = json::array();
    for (const auto& p : params) ps.push_back(paramDefToJson(p));
    j["params"] = std::move(ps);
    j["time"] = time == TimeBehavior::Dependent ? "dependent" : time == TimeBehavior::Independent ? "independent" : "inherit";
    if (exportFn) j["exports_files"] = true;
    return j;
}

NodeRegistry& NodeRegistry::instance() {
    static NodeRegistry r;
    return r;
}

void NodeRegistry::add(NodeTypeDef def) {
    if (def.name.empty() || !def.cook) throw std::logic_error("node type '" + def.name + "' needs a name and a cook function");
    if (find(def.name)) throw std::logic_error("duplicate node type '" + def.name + "'");
    for (size_t a = 0; a < def.params.size(); ++a)
        for (size_t b = a + 1; b < def.params.size(); ++b)
            if (def.params[a].name == def.params[b].name)
                throw std::logic_error("node type '" + def.name + "' has duplicate parameter '" + def.params[a].name + "'");
    if (def.label.empty()) def.label = def.name;
    defs_.push_back(std::make_unique<NodeTypeDef>(std::move(def)));
}

const NodeTypeDef* NodeRegistry::find(std::string_view name) const {
    for (const auto& d : defs_)
        if (d->name == name) return d.get();
    return nullptr;
}

std::vector<const NodeTypeDef*> NodeRegistry::all() const {
    std::vector<const NodeTypeDef*> r;
    for (const auto& d : defs_) r.push_back(d.get());
    std::sort(r.begin(), r.end(), [](const NodeTypeDef* a, const NodeTypeDef* b) { return a->name < b->name; });
    return r;
}

// ---------------------------------------------------------------- Node

ParamValue& Node::param(std::string_view n) {
    int k = def->paramIndex(n);
    if (k < 0) throw GraphError("node '" + name + "' (" + def->name + ") has no parameter '" + std::string(n) + "'");
    return params[(size_t)k];
}
const ParamValue& Node::param(std::string_view n) const { return const_cast<Node*>(this)->param(n); }

// ---------------------------------------------------------------- Graph

namespace {

bool validName(std::string_view n) {
    if (n.empty() || !(std::isalpha((unsigned char)n[0]) || n[0] == '_')) return false;
    for (char c : n)
        if (!(std::isalnum((unsigned char)c) || c == '_')) return false;
    return true;
}

std::string sanitizeName(std::string_view n) {
    std::string out;
    for (char c : n) out += (std::isalnum((unsigned char)c) || c == '_') ? c : '_';
    if (out.empty() || std::isdigit((unsigned char)out[0])) out = "n" + out;
    return out;
}

} // namespace

std::string Graph::uniqueName(std::string_view base) const {
    std::string b = sanitizeName(base);
    if (!findByName(b) && !b.empty() && std::isdigit((unsigned char)b.back())) return b;
    // Strip trailing digits, then append the first free number.
    std::string stem = b;
    while (!stem.empty() && std::isdigit((unsigned char)stem.back())) stem.pop_back();
    if (stem.empty()) stem = "node";
    // One pass over the nodes collects the numbers already used with this stem (probing name by name
    // is quadratic per call, cubic for a batch of unnamed nodes).
    std::unordered_set<long long> used;
    for (const auto& n : nodes_) {
        const std::string& nm = n->name;
        if (nm.size() <= stem.size() || nm.size() > stem.size() + 9 || nm.compare(0, stem.size(), stem) != 0) continue;
        if (nm[stem.size()] == '0') continue; // "stem01" is a different name from "stem1"
        long long v = 0;
        bool digits = true;
        for (size_t k = stem.size(); k < nm.size() && digits; ++k) {
            digits = std::isdigit((unsigned char)nm[k]) != 0;
            v = v * 10 + (nm[k] - '0');
        }
        if (digits) used.insert(v);
    }
    for (long long k = 1;; ++k)
        if (!used.count(k)) return stem + std::to_string(k);
}

Node& Graph::addNode(std::string_view type, std::string_view nameHint) {
    const NodeTypeDef* def = NodeRegistry::instance().find(type);
    if (!def) throw GraphError("unknown node type '" + std::string(type) + "' (use list_node_types to see available types)");
    auto n = std::make_unique<Node>();
    n->id = nextId_++;
    n->def = def;
    std::string base(nameHint);
    if (base.empty()) {
        size_t dot = def->name.rfind('.');
        base = dot == std::string::npos ? def->name : def->name.substr(dot + 1);
    }
    // Uniqueness is decided on the cleaned-up name: "a b" and "a_b" are the same node name.
    const std::string clean = sanitizeName(base);
    n->name = nameHint.empty() || findByName(clean) ? uniqueName(clean) : clean;
    for (const auto& p : def->params) n->params.push_back(paramDefault(p));
    n->inputs.resize(def->inputs.size());
    nodes_.push_back(std::move(n));
    touch();
    return *nodes_.back();
}

void Graph::removeNode(NodeId id) {
    auto it = std::find_if(nodes_.begin(), nodes_.end(), [&](const auto& n) { return n->id == id; });
    if (it == nodes_.end()) throw GraphError("no node with id " + std::to_string(id));
    for (auto& n : nodes_)
        for (auto& port : n->inputs)
            port.erase(std::remove_if(port.begin(), port.end(), [&](const Link& l) { return l.node == id; }), port.end());
    nodes_.erase(it);
    if (displayNode == id) displayNode = 0;
    touch();
}

Node* Graph::find(NodeId id) {
    for (auto& n : nodes_)
        if (n->id == id) return n.get();
    return nullptr;
}
const Node* Graph::find(NodeId id) const { return const_cast<Graph*>(this)->find(id); }
Node* Graph::findByName(std::string_view name) {
    for (auto& n : nodes_)
        if (n->name == name) return n.get();
    return nullptr;
}
const Node* Graph::findByName(std::string_view name) const { return const_cast<Graph*>(this)->findByName(name); }

Node& Graph::resolve(std::string_view nameOrId) {
    if (Node* n = findByName(nameOrId)) return *n;
    int id = 0;
    auto res = std::from_chars(nameOrId.data(), nameOrId.data() + nameOrId.size(), id);
    if (res.ec == std::errc() && res.ptr == nameOrId.data() + nameOrId.size())
        if (Node* n = find(id)) return *n;
    std::string names;
    for (const auto& n : nodes_) {
        if (names.size() > 200) { names += ", ..."; break; }
        names += (names.empty() ? "" : ", ") + n->name;
    }
    std::string hint;
    if (const size_t sep = nameOrId.find_first_of(":/"); sep != std::string_view::npos && sep > 0)
        if (findByName(nameOrId.substr(0, sep))) hint = "; to pick an output write \"" + std::string(nameOrId.substr(0, sep)) + "." + std::string(nameOrId.substr(sep + 1)) + "\"";
    throw GraphError("no node named '" + std::string(nameOrId) + "'" + (names.empty() ? " (the graph is empty)" : " (nodes: " + names + ")") + hint);
}
const Node& Graph::resolve(std::string_view nameOrId) const { return const_cast<Graph*>(this)->resolve(nameOrId); }

void Graph::rename(NodeId id, std::string_view newName) {
    Node* n = find(id);
    if (!n) throw GraphError("no node with id " + std::to_string(id));
    if (!validName(newName)) throw GraphError("invalid node name '" + std::string(newName) + "' (use letters, digits and '_', not starting with a digit)");
    if (n->name == newName) return;
    if (findByName(newName)) throw GraphError("a node named '" + std::string(newName) + "' already exists");
    n->name = std::string(newName);
    touch();
}

bool Graph::dependsOn(NodeId node, NodeId upstream) const {
    // Iterative and visiting each node once: a recursive walk revisits shared inputs, which is
    // exponential in the depth of a diamond-shaped network, and overflows the stack on long chains.
    if (node == upstream) return true;
    std::unordered_map<NodeId, const Node*> byId; // find() is a linear search
    byId.reserve(nodes_.size());
    for (const auto& n : nodes_) byId.emplace(n->id, n.get());
    std::vector<NodeId> todo{node};
    std::unordered_set<NodeId> seen{node};
    while (!todo.empty()) {
        const NodeId id = todo.back();
        todo.pop_back();
        if (id == upstream) return true;
        const auto it = byId.find(id);
        const Node* n = it == byId.end() ? nullptr : it->second;
        if (!n) continue;
        for (const auto& port : n->inputs)
            for (const Link& l : port)
                if (seen.insert(l.node).second) todo.push_back(l.node);
    }
    return false;
}

std::vector<NodeId> Graph::downstreamOf(NodeId id) const {
    std::vector<NodeId> r;
    for (const auto& n : nodes_)
        for (const auto& port : n->inputs)
            for (const Link& l : port)
                if (l.node == id && std::find(r.begin(), r.end(), n->id) == r.end()) r.push_back(n->id);
    return r;
}

void Graph::connect(NodeId from, int fromOutput, NodeId to, int toInput) {
    Node* src = find(from);
    Node* dst = find(to);
    if (!src || !dst) throw GraphError("connect: node not found");
    if (fromOutput < 0 || fromOutput >= (int)src->def->outputs.size())
        throw GraphError("node '" + src->name + "' has no output " + std::to_string(fromOutput));
    if (toInput < 0 || toInput >= (int)dst->def->inputs.size())
        throw GraphError("node '" + dst->name + "' (" + dst->def->name + ") has no input " + std::to_string(toInput));
    const PortDef& op = src->def->outputs[(size_t)fromOutput];
    const PortDef& ip = dst->def->inputs[(size_t)toInput];
    if (op.type != ip.type)
        throw GraphError("cannot connect " + src->name + "." + op.name + " (" + dataTypeName(op.type) + ") to " + dst->name + "." + ip.name +
                         " (" + dataTypeName(ip.type) + "): data types differ");
    if (dependsOn(from, to)) throw GraphError("connecting " + src->name + " -> " + dst->name + " would create a cycle");
    auto& port = dst->inputs[(size_t)toInput];
    Link l{from, fromOutput};
    if (ip.multi) {
        for (const Link& e : port)
            if (e.node == from && e.output == fromOutput) return;
        port.push_back(l);
    } else {
        port.assign(1, l);
    }
    touch();
}

void Graph::disconnect(NodeId to, int toInput, int index) {
    Node* dst = find(to);
    if (!dst) throw GraphError("disconnect: node not found");
    if (toInput < 0 || toInput >= (int)dst->inputs.size()) throw GraphError("node '" + dst->name + "' has no input " + std::to_string(toInput));
    auto& port = dst->inputs[(size_t)toInput];
    if (index < 0) port.clear();
    else if (index < (int)port.size()) port.erase(port.begin() + index);
    touch();
}

void Graph::setParam(NodeId id, std::string_view name, const json& value) {
    Node* n = find(id);
    if (!n) throw GraphError("no node with id " + std::to_string(id));
    int k = n->def->paramIndex(name);
    if (k < 0) {
        std::string names;
        for (const auto& p : n->def->params) names += (names.empty() ? "" : ", ") + p.name;
        throw GraphError("node '" + n->name + "' (" + n->def->name + ") has no parameter '" + std::string(name) + "' (parameters: " + names + ")");
    }
    ParamValue v = n->params[(size_t)k];
    try {
        paramFromJson(n->def->params[(size_t)k], value, v);
    } catch (const std::exception& e) {
        throw GraphError("node '" + n->name + "': " + e.what());
    }
    n->params[(size_t)k] = std::move(v);
    touch();
}

json Graph::getParam(NodeId id, std::string_view name) const {
    const Node* n = find(id);
    if (!n) throw GraphError("no node with id " + std::to_string(id));
    int k = n->def->paramIndex(name);
    if (k < 0) throw GraphError("node '" + n->name + "' has no parameter '" + std::string(name) + "'");
    return paramToJson(n->def->params[(size_t)k], n->params[(size_t)k]);
}

void Graph::clear() {
    nodes_.clear();
    nextId_ = 1;
    displayNode = 0;
    settings = ProjectSettings();
    touch();
}

json Graph::toJson() const {
    json j;
    j["vfxtool"] = "project";
    j["version"] = kProjectFormatVersion;
    json s;
    s["name"] = settings.name;
    s["fps"] = settings.fps;
    s["frame_start"] = settings.frameStart;
    s["frame_end"] = settings.frameEnd;
    s["export_dir"] = settings.exportDir;
    s["ue_content_path"] = settings.ueContentPath;
    json g = json::object();
    for (const auto& [k, v] : settings.globals) g[k] = v;
    s["globals"] = std::move(g);
    j["settings"] = std::move(s);
    if (const Node* d = find(displayNode)) j["display_node"] = d->name;
    json arr = json::array();
    for (const auto& n : nodes_) {
        json e;
        e["id"] = n->id;
        e["name"] = n->name;
        e["type"] = n->def->name;
        e["pos"] = {n->x, n->y};
        if (n->bypass) e["bypass"] = true;
        if (!n->comment.empty()) e["comment"] = n->comment;
        json ps = json::object();
        for (size_t k = 0; k < n->params.size(); ++k) ps[n->def->params[k].name] = paramToJson(n->def->params[k], n->params[k]);
        e["params"] = std::move(ps);
        json ins = json::object();
        for (size_t p = 0; p < n->inputs.size(); ++p) {
            if (n->inputs[p].empty()) continue;
            json links = json::array();
            for (const Link& l : n->inputs[p]) {
                const Node* src = find(l.node);
                if (!src) continue;
                links.push_back({{"node", src->name}, {"output", src->def->outputs[(size_t)l.output].name}});
            }
            ins[n->def->inputs[p].name] = std::move(links);
        }
        e["inputs"] = std::move(ins);
        arr.push_back(std::move(e));
    }
    j["nodes"] = std::move(arr);
    return j;
}

void Graph::fromJson(const json& j) {
    if (!j.is_object() || j.value("vfxtool", "") != "project") throw GraphError("not a VFXTool project (missing \"vfxtool\":\"project\")");
    int ver = j.value("version", 0);
    if (ver > kProjectFormatVersion) throw GraphError("project was saved by a newer version (format " + std::to_string(ver) + ")");
    // Build into a temporary graph so a failed load leaves this graph untouched.
    Graph tmp;
    try {
        if (j.contains("settings")) {
            const json& s = j["settings"];
            tmp.settings.name = s.value("name", tmp.settings.name);
            tmp.settings.fps = s.value("fps", tmp.settings.fps);
            tmp.settings.frameStart = s.value("frame_start", tmp.settings.frameStart);
            tmp.settings.frameEnd = s.value("frame_end", tmp.settings.frameEnd);
            tmp.settings.exportDir = s.value("export_dir", tmp.settings.exportDir);
            tmp.settings.ueContentPath = s.value("ue_content_path", tmp.settings.ueContentPath);
            if (s.contains("globals") && s["globals"].is_object())
                for (auto it = s["globals"].begin(); it != s["globals"].end(); ++it) tmp.settings.globals[it.key()] = it.value().get<double>();
            // The same rules set_project_settings enforces: a hand-edited file must not get around them.
            const ProjectSettings& st = tmp.settings;
            if (!(st.fps > 0 && st.fps <= 1000)) throw GraphError("invalid project settings: fps must be between 0 and 1000");
            if (st.frameStart < -kMaxFrame || st.frameEnd > kMaxFrame || st.frameEnd < st.frameStart)
                throw GraphError("invalid project settings: need -" + std::to_string(kMaxFrame) + " <= frame_start <= frame_end <= " + std::to_string(kMaxFrame));
        }
        const json empty = json::array();
        const json& nodes = j.contains("nodes") ? j["nodes"] : empty;
        NodeId maxId = 0;
        std::unordered_set<NodeId> usedIds;
        std::vector<Node*> needId; // nodes whose file id is missing, invalid or already taken
        for (const auto& e : nodes) {
            std::string type = e.at("type").get<std::string>();
            std::string name = e.at("name").get<std::string>();
            if (!validName(name)) throw GraphError("invalid node name '" + name + "'");
            if (tmp.findByName(name)) throw GraphError("duplicate node name '" + name + "'");
            Node& n = tmp.addNode(type, name);
            n.name = name;
            const NodeId fileId = e.contains("id") && e["id"].is_number_integer() ? e["id"].get<NodeId>() : 0;
            if (fileId > 0 && usedIds.insert(fileId).second) {
                n.id = fileId;
                maxId = std::max(maxId, fileId);
            } else {
                n.id = 0;
                needId.push_back(&n);
            }
            if (e.contains("pos") && e["pos"].is_array() && e["pos"].size() == 2 && e["pos"][0].is_number() && e["pos"][1].is_number()) {
                const float x = e["pos"][0].get<float>(), y = e["pos"][1].get<float>();
                if (std::isfinite(x) && std::isfinite(y)) {
                    n.x = x;
                    n.y = y;
                }
            }
            n.bypass = e.value("bypass", false);
            n.comment = e.value("comment", "");
            if (e.contains("params") && e["params"].is_object())
                for (auto it = e["params"].begin(); it != e["params"].end(); ++it) {
                    int k = n.def->paramIndex(it.key());
                    if (k < 0) continue; // parameter removed in a newer version: ignore
                    try {
                        paramFromJson(n.def->params[(size_t)k], it.value(), n.params[(size_t)k]);
                    } catch (const std::exception& ex) {
                        throw GraphError("node '" + name + "': " + ex.what());
                    }
                }
        }
        for (Node* n : needId) n->id = ++maxId; // fresh ids, above every id the file uses
        tmp.nextId_ = maxId + 1;
        for (const auto& e : nodes) {
            if (!e.contains("inputs") || !e["inputs"].is_object()) continue;
            Node& dst = tmp.resolve(e.at("name").get<std::string>());
            for (auto it = e["inputs"].begin(); it != e["inputs"].end(); ++it) {
                int port = dst.def->inputIndex(it.key());
                if (port < 0) throw GraphError("node '" + dst.name + "' has no input '" + it.key() + "'");
                for (const auto& l : it.value()) {
                    Node& src = tmp.resolve(l.at("node").get<std::string>());
                    int out = 0;
                    if (l.contains("output")) {
                        if (l["output"].is_string()) out = src.def->outputIndex(l["output"].get<std::string>());
                        else out = l["output"].get<int>();
                    }
                    if (out < 0) throw GraphError("node '" + src.name + "' has no output '" + l["output"].dump() + "'");
                    tmp.connect(src.id, out, dst.id, port);
                }
            }
        }
        if (j.contains("display_node") && j["display_node"].is_string())
            if (const Node* d = tmp.findByName(j["display_node"].get<std::string>())) tmp.displayNode = d->id;
    } catch (const GraphError&) {
        throw;
    } catch (const std::exception& e) {
        throw GraphError(std::string("malformed project file: ") + e.what());
    }
    nodes_ = std::move(tmp.nodes_);
    // Ids are not handed out twice by one Graph object (undo, redo, rollback): anything keyed by node id
    // outside the graph - cook status, simulation state, a GUI drag - can then never meet a different node.
    nextId_ = std::max(nextId_, tmp.nextId_);
    settings = std::move(tmp.settings);
    displayNode = tmp.displayNode;
    touch();
}

} // namespace vfx

// Subnet editing: node addressing through containers and the operations collapse_nodes,
// expand_subnet, promote_param and edit_interface. Spec: docs/spec/16-subnets-assets-loops.md §3.5.
#include "session/command_util.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <functional>
#include <regex>
#include <unordered_map>
#include <unordered_set>

namespace vfx::cmd {

Graph& contextGraph(Graph& root, const json& a) {
    if (!arg(a, "parent")) return root;
    const std::string p = argStr(a, "parent");
    if (p.empty() || p == "/") return root;
    Node& c = root.resolve(p);
    if (!c.sub)
        throw CommandError("'" + Graph::pathOf(c) + "' (" + c.def->name + ") has no inner graph: 'parent' must name a container (flow.subnet, flow.repeat, flow.foreach or an asset instance)");
    return *c.sub;
}

Node& resolveIn(Graph& context, const std::string& ref) {
    if (ref.find('/') != std::string::npos) return context.root().resolve(ref);
    return context.resolve(ref);
}

std::string describeNode(const Node& n) { return "'" + Graph::pathOf(n) + "' (" + n.def->name + ")"; }

namespace {

const char* interfaceSuffix(DataType t) {
    switch (t) {
        case DataType::Geometry: return "geo";
        case DataType::Image: return "image";
        case DataType::Volume: return "volume";
        default: return "scene";
    }
}

bool parseDataType(const std::string& s, DataType& out) {
    if (s == "geometry" || s == "geo") out = DataType::Geometry;
    else if (s == "image" || s == "img") out = DataType::Image;
    else if (s == "volume" || s == "vol") out = DataType::Volume;
    else if (s == "scene") out = DataType::Scene;
    else return false;
    return true;
}

bool isNumeric(ParamType t) {
    return t == ParamType::Float || t == ParamType::Int || t == ParamType::Vec2 || t == ParamType::Vec3 || t == ParamType::Vec4 || t == ParamType::Color;
}

bool sameLink(const Link& a, const Link& b) { return a.node == b.node && a.output == b.output; }

std::string numberText(double v) {
    char buf[40];
    std::snprintf(buf, sizeof(buf), "%.9g", v);
    return v < 0 ? "(" + std::string(buf) + ")" : std::string(buf);
}

int componentIndex(char c) {
    switch (c) {
        case 'x': case 'r': return 0;
        case 'y': case 'g': return 1;
        case 'z': case 'b': return 2;
        default: return 3;
    }
}

// A reference to a container parameter inside an expression: ch("../name"), ch("../../name.x"), also
// followed by a single-component swizzle. Either quote (the expression lexer accepts ' and "). Groups:
// 1 quote, 2 the "../" run, 3 name, 4 component inside the quotes, 5 swizzle after the call.
const std::regex& chRefRe() {
    static const std::regex re(R"re(ch\(\s*(["'])((?:\.\./)+)([A-Za-z_][A-Za-z0-9_]*)(?:\.([xyzwrgba]))?\1\s*\)(?:\.([xyzwrgba])(?![A-Za-z0-9_]))?)re");
    return re;
}

// Any string literal that names a container parameter ("../name", '../../name.x'): links in snippets,
// ch() and chramp() calls. Groups: 1 quote, 2 the "../" run, 3 name.
const std::regex& anyRefRe() {
    static const std::regex re(R"re((["'])((?:\.\./)+)([A-Za-z_][A-Za-z0-9_]*)(?:\.[xyzwrgba])?\1)re");
    return re;
}

// ch( / chramp( with a literal that does not start with "../": reads a parameter of the node itself.
const std::regex& ownRefRe() {
    static const std::regex re(R"re(ch(ramp)?\(\s*["'](?!\.\./))re");
    return re;
}

// Rewrites every ch("../...") reference of an expression with `fn(levels, name, component)`; fn returns
// the replacement text for the whole reference. A reference written with single quotes keeps them.
std::string rewriteChRefs(const std::string& expr, const std::function<std::string(int, const std::string&, const std::string&, const std::string&)>& fn) {
    std::string out;
    auto begin = std::sregex_iterator(expr.begin(), expr.end(), chRefRe());
    size_t last = 0;
    for (auto it = begin; it != std::sregex_iterator(); ++it) {
        const std::smatch& m = *it;
        out.append(expr, last, (size_t)m.position() - last);
        std::string text = fn((int)m[2].length() / 3, m[3].str(), m[4].str(), m[5].str());
        if (m[1].str() == "'" && text.rfind("ch(\"", 0) == 0) {
            // chRefText writes ch("..."): the name between the quotes never contains a quote.
            const size_t close = text.find('"', 4);
            if (close != std::string::npos) {
                text[3] = '\'';
                text[close] = '\'';
            }
        }
        out += text;
        last = (size_t)(m.position() + m.length());
    }
    out.append(expr, last, std::string::npos);
    return out;
}

std::string chRefText(int levels, const std::string& name, const std::string& inner, const std::string& post) {
    std::string s = "ch(\"";
    for (int k = 0; k < levels; ++k) s += "../";
    s += name + (inner.empty() ? "" : "." + inner) + "\")";
    return s + (post.empty() ? "" : "." + post);
}

int linkLevels(const std::string& link, std::string* name = nullptr) {
    int levels = 0;
    size_t pos = 0;
    while (link.compare(pos, 3, "../") == 0) {
        ++levels;
        pos += 3;
    }
    if (name) *name = link.substr(pos);
    return levels;
}

std::string linkText(int levels, const std::string& name) {
    std::string s;
    for (int k = 0; k < levels; ++k) s += "../";
    return s + name;
}

// The value a linked parameter of `n` ends up reading (links followed outwards), or nullptr when a link
// does not resolve.
const ParamValue* linkedValue(const Node& n, size_t k) {
    const Node* at = &n;
    const ParamValue* pv = &n.params[k];
    for (int hop = 0; hop < 32 && !pv->link.empty(); ++hop) {
        std::string name;
        const int levels = linkLevels(pv->link, &name);
        const Node* c = at;
        for (int l = 0; l < levels && c; ++l) c = c->graph ? c->graph->owner() : nullptr;
        if (!c || c == at) return nullptr;
        const int idx = c->def->paramIndex(name);
        if (idx < 0) return nullptr;
        at = c;
        pv = &c->params[(size_t)idx];
    }
    return pv->link.empty() ? pv : nullptr;
}

// A snippet that reaches `n` through a link runs in `n`: its ch("../x") count from `n`, but the text
// lives on another node, so moving `n` one level cannot rewrite them. Returns the first reference of
// the linked snippet that reaches further up than `depth` levels (out of the nodes that move), or "".
std::string linkedSnippetReach(const Node& n, size_t k, int depth) {
    if (n.def->params[k].type != ParamType::Code || n.params[k].link.empty()) return {};
    const ParamValue* lv = linkedValue(n, k);
    if (!lv) return {};
    for (auto it = std::sregex_iterator(lv->s.begin(), lv->s.end(), anyRefRe()); it != std::sregex_iterator(); ++it)
        if ((int)(*it)[2].length() / 3 > depth) return (*it)[2].str() + (*it)[3].str();
    return {};
}

// Visits every node below `g` with its depth (0 = the nodes of g). Locked asset instances are not entered:
// their inside is a copy of a definition and never refers to something outside the instance.
void forEachInner(Graph& g, int depth, const std::function<void(Node&, int)>& fn) {
    for (const auto& n : g.nodes()) {
        fn(*n, depth);
        if (n->sub && !n->locked) forEachInner(*n->sub, depth + 1, fn);
    }
}

// Calls fn(levels, name, text) for every reference to a container parameter in the node's values:
// links, expressions and snippets (Code parameters). levels counts the "../".
void forEachRef(const Node& n, const std::function<void(const ParamDef&, int levels, const std::string& name, bool snippet)>& fn) {
    const std::regex& anyRef = anyRefRe();
    for (size_t k = 0; k < n.params.size(); ++k) {
        const ParamValue& v = n.params[k];
        const ParamDef& d = n.def->params[k];
        if (!v.link.empty()) {
            std::string name;
            const int levels = linkLevels(v.link, &name);
            fn(d, levels, name, false);
            // A linked snippet runs here: what its text reads counts from this node.
            if (d.type == ParamType::Code)
                if (const ParamValue* lv = linkedValue(n, k))
                    for (auto it = std::sregex_iterator(lv->s.begin(), lv->s.end(), anyRef); it != std::sregex_iterator(); ++it) fn(d, (int)(*it)[2].length() / 3, (*it)[3].str(), true);
            continue;
        }
        for (const std::string& e : v.expr)
            for (auto it = std::sregex_iterator(e.begin(), e.end(), anyRef); it != std::sregex_iterator(); ++it) fn(d, (int)(*it)[2].length() / 3, (*it)[3].str(), false);
        if (d.type == ParamType::Code)
            for (auto it = std::sregex_iterator(v.s.begin(), v.s.end(), anyRef); it != std::sregex_iterator(); ++it) fn(d, (int)(*it)[2].length() / 3, (*it)[3].str(), true);
    }
}

// Adds `delta` to the number of "../" of every reference of `n` that reaches more than `depth` levels
// up (i.e. out of the group of nodes that is being moved one level in or out).
void shiftRefs(Node& n, int depth, int delta) {
    bool changed = false;
    for (size_t k = 0; k < n.params.size(); ++k) {
        ParamValue& v = n.params[k];
        if (!v.link.empty()) {
            std::string name;
            const int levels = linkLevels(v.link, &name);
            if (levels > depth) {
                v.link = linkText(levels + delta, name);
                changed = true;
            }
            continue;
        }
        auto rewrite = [&](std::string& text) {
            if (!mayReadOuter(text)) return;
            const std::string before = text;
            text = rewriteChRefs(text, [&](int levels, const std::string& name, const std::string& inner, const std::string& post) {
                return chRefText(levels > depth ? levels + delta : levels, name, inner, post);
            });
            changed = changed || text != before;
        };
        for (std::string& e : v.expr) rewrite(e);
        if (n.def->params[k].type == ParamType::Code) rewrite(v.s);
    }
    if (changed) n.graph->touch();
}

} // namespace

// ---------------------------------------------------------------- collapse

json opCollapse(Graph& root, const json& a) {
    const std::vector<std::string> refs = argStrList(a, "nodes");
    if (refs.empty()) throw CommandError("missing required argument 'nodes' (the nodes to move into the new subnet)");
    Graph& ctx = contextGraph(root, a);
    std::vector<Node*> sel;
    for (const std::string& ref : refs) {
        Node& n = resolveIn(ctx, ref);
        if (std::find(sel.begin(), sel.end(), &n) == sel.end()) sel.push_back(&n);
    }
    Graph& g = *sel[0]->graph;
    for (const Node* n : sel)
        if (n->graph != &g)
            throw CommandError("'" + Graph::pathOf(*sel[0]) + "' and '" + Graph::pathOf(*n) + "' are in different graphs: collapse_nodes takes nodes of one graph (pass the nodes of one level)");
    g.requireEditable();
    const std::string type = argStr(a, "type", "flow.subnet");
    const NodeTypeDef* containerType = NodeRegistry::instance().find(type);
    if (!containerType || containerType->container == ContainerKind::None)
        throw CommandError("type must be a container node type: flow.subnet (default), flow.repeat or flow.foreach (got '" + type + "')");
    for (const Node* n : sel) {
        if (n->def->interfaceRole != InterfaceRole::None)
            throw CommandError("'" + n->name + "' (" + n->def->name + ") is an interface node: it is a port of the subnet it is in and cannot move into another one. Leave it out of the selection");
        if (n->def->exportFn)
            throw CommandError("'" + n->name + "' (" + n->def->name + ") is an export node: export nodes only work at the top level. Leave it out of the selection; it stays connected to the new subnet's output");
    }
    std::unordered_set<NodeId> selIds;
    for (const Node* n : sel) selIds.insert(n->id);
    // Snippets that arrive through a link and read containers around the selection (see linkedSnippetReach).
    {
        std::function<void(const Node&, int)> check = [&](const Node& n, int depth) {
            for (size_t k = 0; k < n.params.size(); ++k)
                if (const std::string ref = linkedSnippetReach(n, k, depth); !ref.empty())
                    throw CommandError("parameter '" + n.def->params[k].name + "' of '" + Graph::pathOf(n) + "' is linked to \"" + n.params[k].link + "\", a snippet that reads \"" + ref +
                                       "\" from where '" + n.name + "' is; one level deeper it would read something else. Give '" + n.name +
                                       "' its own code (set the parameter to the text) before collapsing");
            if (n.sub && !n.locked)
                for (const auto& m : n.sub->nodes()) check(*m, depth + 1);
        };
        for (const Node* n : sel) check(*n, 0);
    }

    // The selection must not have an outside node between its members (the subnet would feed itself).
    {
        std::unordered_map<NodeId, std::vector<NodeId>> consumers;
        for (const auto& n : g.nodes())
            for (const auto& port : n->inputs)
                for (const Link& l : port) consumers[l.node].push_back(n->id);
        std::unordered_set<NodeId> up, down, seen;
        std::vector<NodeId> todo(selIds.begin(), selIds.end());
        while (!todo.empty()) {
            const Node* n = g.find(todo.back());
            todo.pop_back();
            if (!n) continue;
            for (const auto& port : n->inputs)
                for (const Link& l : port) {
                    if (!seen.insert(l.node).second) continue;
                    if (!selIds.count(l.node)) up.insert(l.node);
                    todo.push_back(l.node);
                }
        }
        seen.clear();
        todo.assign(selIds.begin(), selIds.end());
        while (!todo.empty()) {
            const NodeId id = todo.back();
            todo.pop_back();
            for (NodeId m : consumers[id]) {
                if (!seen.insert(m).second) continue;
                if (!selIds.count(m)) down.insert(m);
                todo.push_back(m);
            }
        }
        for (const auto& n : g.nodes())
            if (up.count(n->id) && down.count(n->id))
                throw CommandError("'" + n->name + "' sits between the selected nodes (it reads from the selection and the selection reads from it), so the subnet would feed itself: "
                                   "add '" + n->name + "' to the selection, or leave out the nodes downstream of it");
    }

    // What crosses the boundary, in graph order.
    struct InPort {
        Link source; // outside node + output
        std::string name;
        DataType type;
    };
    struct OutPort {
        Link source; // selected node + output
        std::string name;
        DataType type;
    };
    std::vector<InPort> ins;
    std::vector<OutPort> outs;
    std::unordered_map<NodeId, std::vector<std::vector<Link>>> original; // inputs of every node of g before the change
    std::unordered_set<NodeId> consumed;
    std::vector<NodeId> order; // selected ids in graph order
    for (const auto& n : g.nodes()) {
        original[n->id] = n->inputs;
        for (const auto& port : n->inputs)
            for (const Link& l : port) consumed.insert(l.node);
        if (selIds.count(n->id)) order.push_back(n->id);
    }
    auto addOut = [&](const Link& l, bool front) {
        for (const OutPort& o : outs)
            if (sameLink(o.source, l)) return;
        const Node& src = *g.find(l.node);
        OutPort o{l, src.def->outputs[(size_t)l.output].name, src.def->outputs[(size_t)l.output].type};
        if (front) outs.insert(outs.begin(), std::move(o));
        else outs.push_back(std::move(o));
    };
    const NodeId display = selIds.count(g.displayNode) ? g.displayNode : 0;
    if (display && !g.find(display)->def->outputs.empty()) addOut(Link{display, 0}, true); // what the viewport shows stays output 0
    for (const auto& n : g.nodes()) {
        const bool inside = selIds.count(n->id) != 0;
        for (size_t p = 0; p < n->inputs.size(); ++p)
            for (const Link& l : n->inputs[p]) {
                const bool srcInside = selIds.count(l.node) != 0;
                if (inside && !srcInside) {
                    bool have = false;
                    for (const InPort& i : ins) have = have || sameLink(i.source, l);
                    const Node* src = g.find(l.node);
                    if (!have && src && l.output >= 0 && l.output < (int)src->def->outputs.size())
                        ins.push_back({l, n->def->inputs[p].name, src->def->outputs[(size_t)l.output].type});
                } else if (!inside && srcInside) {
                    addOut(l, false);
                }
            }
    }
    for (NodeId id : order) {
        const Node& n = *g.find(id);
        if (!consumed.count(id) && !n.def->outputs.empty()) addOut(Link{id, 0}, false); // loose ends stay reachable
    }

    // Build the container and move the nodes (they keep their ids).
    float cx = 0, cy = 0, minX = 1e30f, maxX = -1e30f, minY = 1e30f;
    for (NodeId id : order) {
        const Node& n = *g.find(id);
        cx += n.x / (float)order.size();
        cy += n.y / (float)order.size();
        minX = std::min(minX, n.x);
        maxX = std::max(maxX, n.x);
        minY = std::min(minY, n.y);
    }
    std::vector<std::string> moved;
    for (NodeId id : order) moved.push_back(g.find(id)->name);
    const json entries = g.nodesToJson(order, true);
    Node& c = g.addNode(type, argStr(a, "name", ""));
    const NodeId cid = c.id;
    c.x = cx;
    c.y = cy;
    for (NodeId id : order) g.removeNode(id);
    Graph& in = *g.find(cid)->sub;
    in.importNodes(entries, true);
    // The nodes are one level deeper now: what they read from the containers around them is one "../" further.
    forEachInner(in, 0, [](Node& n, int depth) { shiftRefs(n, depth, 1); });

    std::vector<NodeId> inIds, outIds;
    json inNames = json::array(), outNames = json::array();
    for (size_t k = 0; k < ins.size(); ++k) {
        Node& n = in.addNode(std::string("flow.input_") + interfaceSuffix(ins[k].type), ins[k].name);
        in.setParam(n.id, "index", (int)k);
        n.x = minX - 220.0f;
        n.y = minY + 100.0f * (float)k;
        inIds.push_back(n.id);
        inNames.push_back(n.name);
    }
    for (size_t k = 0; k < outs.size(); ++k) {
        const std::string base = in.findByName(outs[k].name) ? outs[k].name + "_out" : outs[k].name;
        Node& n = in.addNode(std::string("flow.output_") + interfaceSuffix(outs[k].type), base);
        in.setParam(n.id, "index", (int)k);
        n.x = maxX + 220.0f;
        n.y = minY + 100.0f * (float)k;
        in.connect(outs[k].source.node, outs[k].source.output, n.id, 0);
        outIds.push_back(n.id);
        outNames.push_back(n.name);
    }
    auto inIndex = [&](const Link& l) {
        for (size_t k = 0; k < ins.size(); ++k)
            if (sameLink(ins[k].source, l)) return (int)k;
        return -1;
    };
    auto outIndex = [&](const Link& l) {
        for (size_t k = 0; k < outs.size(); ++k)
            if (sameLink(outs[k].source, l)) return (int)k;
        return -1;
    };
    // Inside: ports that read from outside get their links back in the original order.
    for (NodeId id : order) {
        const auto& ports = original[id];
        for (size_t p = 0; p < ports.size(); ++p) {
            bool crosses = false;
            for (const Link& l : ports[p]) crosses = crosses || !selIds.count(l.node);
            if (!crosses) continue;
            in.disconnect(id, (int)p);
            for (const Link& l : ports[p]) {
                if (selIds.count(l.node)) in.connect(l.node, l.output, id, (int)p);
                else if (const int k = inIndex(l); k >= 0) in.connect(inIds[(size_t)k], 0, id, (int)p);
            }
        }
    }
    // Outside: the container's inputs, and the consumers of the moved nodes.
    for (size_t k = 0; k < ins.size(); ++k) g.connect(ins[k].source.node, ins[k].source.output, cid, (int)k);
    for (const auto& n : g.nodes()) {
        if (n->id == cid) continue;
        const auto& ports = original[n->id];
        for (size_t p = 0; p < ports.size(); ++p) {
            bool crosses = false;
            for (const Link& l : ports[p]) crosses = crosses || selIds.count(l.node);
            if (!crosses) continue;
            g.disconnect(n->id, (int)p);
            for (const Link& l : ports[p]) {
                if (!selIds.count(l.node)) g.connect(l.node, l.output, n->id, (int)p);
                else if (const int k = outIndex(l); k >= 0) g.connect(cid, k, n->id, (int)p);
            }
        }
    }
    if (display) {
        in.displayNode = display;
        g.displayNode = cid;
    }
    g.touch();
    json r;
    r["node"] = Graph::pathOf(*g.find(cid));
    r["inputs"] = std::move(inNames);
    r["outputs"] = std::move(outNames);
    r["moved"] = moved;
    return r;
}

// ---------------------------------------------------------------- expand

json opExpand(Graph& root, const json& a) {
    Node& c = resolveIn(root, argStr(a, "node"));
    if (!c.sub) throw CommandError(describeNode(c) + " is not a subnet: there is nothing to expand");
    if (c.baseDef->container != ContainerKind::Subnet)
        throw CommandError(describeNode(c) + " is a loop (" + c.baseDef->name + "): its inner nodes run once per iteration, so they cannot simply move outside. "
                                             "Only subnets (flow.subnet and assets made from one) can be expanded");
    Graph& g = *c.graph;
    g.requireEditable();
    if (c.bypass) throw CommandError(describeNode(c) + " is bypassed (it passes its first input through, which its inner nodes would not do): turn bypass off with update_node before expanding");
    Graph& in = *c.sub;
    const NodeId cid = c.id;

    // The inside is about to move out, so a locked instance gives up its lock first.
    if (c.locked) g.setAsset(cid, c.asset, false);

    // References to the parameters of this subnet are replaced by its values; references that reach
    // further out lose one "../". A failure throws, and the caller's undo snapshot restores everything.
    auto containerParam = [&](const std::string& where, const std::string& name) -> int {
        const int idx = c.def->paramIndex(name);
        if (idx < 0) throw CommandError(where + " reads '../" + name + "', which '" + c.name + "' does not have: set a value there before expanding");
        return idx;
    };
    forEachInner(in, 0, [&](Node& n, int depth) {
        bool changed = false;
        for (size_t k = 0; k < n.params.size(); ++k) {
            const ParamDef& d = n.def->params[k];
            ParamValue& v = n.params[k];
            const std::string where = "parameter '" + d.name + "' of '" + Graph::pathOf(n) + "'";
            // A value of the subnet that is itself computed (expression, link) only moves to its direct children.
            auto plainOnly = [&](const ParamValue& cv, const std::string& name) {
                if (depth == 0) return;
                if (!cv.link.empty() || cv.hasExpr())
                    throw CommandError(where + " reads '" + name + "' of '" + c.name + "' from " + std::to_string(depth + 1) + " levels up, and that value is an expression or a link, which "
                                       "expanding cannot rewrite: set a plain value on '" + c.name + "', or promote the parameter on the subnet in between, then expand");
            };
            if (!v.link.empty()) {
                std::string name;
                const int levels = linkLevels(v.link, &name);
                // A linked snippet: its text is copied below only when it comes from the subnet itself
                // (then the Code branch at the end checks and rewrites it like the node's own code).
                const bool copied = levels == depth + 1 && d.type == ParamType::Code && [&] {
                    const int idx = c.def->paramIndex(name);
                    return idx >= 0 && c.params[(size_t)idx].link.empty();
                }();
                if (!copied)
                    if (const std::string ref = linkedSnippetReach(n, k, depth); !ref.empty())
                        throw CommandError(where + " is linked to \"" + v.link + "\", a snippet that reads \"" + ref + "\" from where '" + n.name +
                                           "' is; one level up it would read something else. Give '" + n.name + "' its own code (set the parameter to the text) before expanding");
                if (levels > depth + 1) {
                    v.link = linkText(levels - 1, name);
                    changed = true;
                } else if (levels == depth + 1) {
                    const int idx = containerParam(where, name);
                    const ParamDef& cd = c.def->params[(size_t)idx];
                    const ParamValue& cv = c.params[(size_t)idx];
                    plainOnly(cv, name);
                    json value;
                    if (!cv.link.empty()) {
                        value = json{{"link", cv.link}}; // the subnet itself follows something further out: so does the node now
                    } else if (isNumeric(d.type) || d.type == ParamType::Bool) {
                        if (!isNumeric(cd.type) && cd.type != ParamType::Bool) throw CommandError(where + " is linked to '../" + name + "' of another type: set a value there before expanding");
                        const int comps = std::max(1, d.components()), have = std::max(1, cd.components());
                        json arr = json::array();
                        for (int q = 0; q < comps; ++q) {
                            const int from = have == 1 ? 0 : std::min(q, have - 1);
                            if (!cv.expr[from].empty()) arr.push_back(json{{"expr", cv.expr[from]}});
                            else if (d.type == ParamType::Bool) arr.push_back(cv.v[from] != 0);
                            else arr.push_back(cv.v[from]);
                        }
                        value = comps == 1 ? arr[0] : arr;
                    } else {
                        value = paramToJson(cd, cv);
                    }
                    // Checked against the node's own definition (menu items, ranges) like any other value.
                    ParamValue fresh = paramDefault(d);
                    try {
                        paramFromJson(d, value, fresh);
                    } catch (const std::exception& ex) {
                        throw CommandError(where + " is linked to '../" + name + "', whose value does not fit it (" + ex.what() + "): set a value there before expanding");
                    }
                    v = std::move(fresh);
                    changed = true;
                    if (!copied) continue;
                    // falls through: the copied snippet's own references are checked and rewritten below
                } else {
                    continue;
                }
            }
            auto component = [&](const ParamDef& cd, const std::string& name, const std::string& inner, const std::string& post) -> int {
                const int comps = std::max(1, cd.components());
                if (!inner.empty() && !post.empty()) throw CommandError(where + ": cannot rewrite " + chRefText(depth + 1, name, inner, post));
                const std::string pick = !inner.empty() ? inner : post;
                if (comps == 1) return 0;
                if (pick.empty()) return -1; // the whole vector
                const int q = componentIndex(pick[0]);
                if (q >= comps) throw CommandError(where + ": '" + name + "' has no component '" + pick + "'");
                return q;
            };
            auto numericParam = [&](const std::string& name) -> int {
                const int idx = containerParam(where, name);
                const ParamValue& cv = c.params[(size_t)idx];
                if (!cv.link.empty() || !isNumeric(c.def->params[(size_t)idx].type))
                    throw CommandError(where + " reads ch(\"../" + name + "\"), which is not a plain numeric value on '" + c.name + "': set a value there before expanding");
                plainOnly(cv, name);
                return idx;
            };
            auto ownRefs = [&](const std::string& expr, const std::string& name) {
                // An expression that reads the subnet's own parameters would read the inner node's after the move.
                if (std::regex_search(expr, ownRefRe()))
                    throw CommandError(where + " reads ch(\"../" + name + "\"), whose expression reads other parameters of '" + c.name + "': set a value there before expanding");
            };
            for (std::string& expr : v.expr) {
                if (!mayReadOuter(expr)) continue;
                const std::string before = expr;
                std::smatch whole;
                if (std::regex_match(expr, whole, chRefRe()) && (int)whole[2].length() / 3 == depth + 1) {
                    // The whole value is one reference: it becomes the subnet's value itself.
                    const std::string name = whole[3].str();
                    const int idx = numericParam(name);
                    const int q = component(c.def->params[(size_t)idx], name, whole[4].str(), whole[5].str());
                    if (q >= 0) {
                        const ParamValue& cv = c.params[(size_t)idx];
                        if (cv.expr[q].empty()) {
                            // The same rounding and hard limits the expression result went through.
                            double value = cv.v[q];
                            if (d.type == ParamType::Int) value = std::round(value);
                            if (d.type == ParamType::Bool) value = value != 0 ? 1 : 0;
                            if (d.hardMin && value < d.min) value = d.min;
                            if (d.hardMax && value > d.max) value = d.max;
                            v.v[&expr - v.expr] = value;
                            expr.clear();
                        } else {
                            ownRefs(cv.expr[q], name);
                            expr = cv.expr[q];
                        }
                        changed = true;
                        continue;
                    }
                }
                expr = rewriteChRefs(expr, [&](int levels, const std::string& name, const std::string& inner, const std::string& post) -> std::string {
                    if (levels > depth + 1) return chRefText(levels - 1, name, inner, post);
                    if (levels <= depth) return chRefText(levels, name, inner, post);
                    const int idx = numericParam(name);
                    const ParamDef& cd = c.def->params[(size_t)idx];
                    const ParamValue& cv = c.params[(size_t)idx];
                    auto comp = [&](int q) -> std::string {
                        if (cv.expr[q].empty()) return numberText(cv.v[q]);
                        ownRefs(cv.expr[q], name);
                        return "(" + cv.expr[q] + ")";
                    };
                    const int q = component(cd, name, inner, post);
                    if (q >= 0) return comp(q);
                    std::string text = "set(";
                    for (int i = 0; i < cd.components(); ++i) text += (i ? ", " : "") + comp(i);
                    return text + ")";
                });
                changed = changed || expr != before;
            }
            if (d.type == ParamType::Code && mayReadOuter(v.s)) {
                for (auto it = std::sregex_iterator(v.s.begin(), v.s.end(), anyRefRe()); it != std::sregex_iterator(); ++it)
                    if ((int)(*it)[2].length() / 3 == depth + 1)
                        throw CommandError(where + " (a snippet) reads a parameter of the subnet: route it through a spare parameter (set a to =ch(\"../name\") and read ch(\"a\")) "
                                                   "or write the value into the code before expanding");
                const std::string before = v.s;
                v.s = rewriteChRefs(v.s, [&](int levels, const std::string& name, const std::string& inner, const std::string& post) {
                    return chRefText(levels > depth + 1 ? levels - 1 : levels, name, inner, post);
                });
                changed = changed || v.s != before;
            }
        }
        if (changed) n.graph->touch();
    });
    std::vector<NodeId> movedIds;
    for (const auto& n : in.nodes())
        if (n->def->interfaceRole == InterfaceRole::None) movedIds.push_back(n->id);
    json entries = in.nodesToJson(movedIds, true);

    // Where a link that points at something inside comes from once the boundary is gone.
    auto resolveSource = [&](Link l, Link& out) -> bool {
        for (int guard = 0; guard < 100000; ++guard) {
            const Node* n = in.find(l.node);
            if (!n) return false;
            if (n->def->interfaceRole == InterfaceRole::Input) {
                const auto it = std::find(c.inputPorts.begin(), c.inputPorts.end(), n->id);
                if (it == c.inputPorts.end()) return false;
                const auto& links = c.inputs[(size_t)(it - c.inputPorts.begin())];
                if (links.empty()) return false;
                out = links[0];
                return true;
            }
            if (n->def->interfaceRole == InterfaceRole::Output) {
                if (n->inputs.empty() || n->inputs[0].empty()) return false;
                l = n->inputs[0][0];
                continue;
            }
            out = l;
            return true;
        }
        return false;
    };
    std::unordered_map<NodeId, std::vector<std::vector<Link>>> innerLinks; // moved node -> final links per port
    for (NodeId id : movedIds) {
        const Node& n = *in.find(id);
        auto& ports = innerLinks[id];
        ports.resize(n.inputs.size());
        for (size_t p = 0; p < n.inputs.size(); ++p)
            for (const Link& l : n.inputs[p]) {
                Link src;
                if (resolveSource(l, src)) ports[p].push_back(src);
            }
    }
    struct Consumer {
        NodeId node;
        size_t port;
        std::vector<Link> links;
    };
    std::vector<Consumer> consumers;
    for (const auto& n : g.nodes())
        for (size_t p = 0; p < n->inputs.size(); ++p) {
            bool uses = false;
            for (const Link& l : n->inputs[p]) uses = uses || l.node == cid;
            if (!uses) continue;
            Consumer cons{n->id, p, {}};
            for (const Link& l : n->inputs[p]) {
                if (l.node != cid) {
                    cons.links.push_back(l);
                    continue;
                }
                Link src;
                if (l.output >= 0 && l.output < (int)c.outputPorts.size() && resolveSource(Link{c.outputPorts[(size_t)l.output], 0}, src)) cons.links.push_back(src);
            }
            consumers.push_back(std::move(cons));
        }
    NodeId display = 0;
    if (g.displayNode == cid) {
        const Node* d = in.find(in.displayNode);
        Link src;
        if (d && d->def->interfaceRole == InterfaceRole::None) display = d->id;
        else if (!c.outputPorts.empty() && resolveSource(Link{c.outputPorts[0], 0}, src)) display = src.node;
    }
    // Positions: keep the layout, centred where the subnet was.
    float cx = 0, cy = 0;
    for (NodeId id : movedIds) {
        const Node& n = *in.find(id);
        cx += n.x / (float)movedIds.size();
        cy += n.y / (float)movedIds.size();
    }
    for (json& e : entries)
        if (e.contains("pos") && e["pos"].is_array() && e["pos"].size() == 2) {
            e["pos"][0] = e["pos"][0].get<float>() - cx + c.x;
            e["pos"][1] = e["pos"][1].get<float>() - cy + c.y;
        }
    std::vector<std::string> oldNames;
    for (NodeId id : movedIds) oldNames.push_back(in.find(id)->name);

    g.removeNode(cid);
    const std::vector<Node*> made = g.importNodes(entries, true);
    json names = json::array(), renamed = json::object();
    for (size_t k = 0; k < made.size(); ++k) {
        names.push_back(made[k]->name);
        if (made[k]->name != oldNames[k]) renamed[oldNames[k]] = made[k]->name;
    }
    for (NodeId id : movedIds) {
        const auto& ports = innerLinks[id];
        for (size_t p = 0; p < ports.size(); ++p) {
            g.disconnect(id, (int)p);
            for (const Link& l : ports[p]) g.connect(l.node, l.output, id, (int)p);
        }
    }
    for (const Consumer& cons : consumers) {
        g.disconnect(cons.node, (int)cons.port);
        for (const Link& l : cons.links) g.connect(l.node, l.output, cons.node, (int)cons.port);
    }
    if (display && g.find(display)) g.displayNode = display;
    g.touch();
    json r;
    r["nodes"] = std::move(names);
    r["renamed"] = std::move(renamed);
    return r;
}

// ---------------------------------------------------------------- promote

json opPromote(Graph& root, const json& a) {
    Node& n = resolveIn(contextGraph(root, a), argStr(a, "node"));
    const std::string paramName = argStr(a, "param");
    Graph& in = *n.graph;
    Node* c = in.owner();
    if (!c)
        throw CommandError("'" + n.name + "' is at the top level: only parameters of nodes inside a subnet, loop or asset can be promoted. Wrap the node with collapse_nodes first");
    const int k = n.def->paramIndex(paramName);
    if (k < 0) {
        std::string names;
        for (const ParamDef& p : n.def->params) names += (names.empty() ? "" : ", ") + p.name;
        throw CommandError(describeNode(n) + " has no parameter '" + paramName + "'. Parameters: " + (names.empty() ? "(none)" : names));
    }
    in.requireEditable();
    Graph& g = *c->graph;
    const ParamDef& pd = n.def->params[(size_t)k];
    const ParamValue pv = n.params[(size_t)k];
    const std::string name = argStr(a, "name", pd.name);
    if (!validIdentifier(name)) throw CommandError("invalid parameter name '" + name + "' (use letters, digits and '_', not starting with a digit)");
    if (c->baseDef->findParam(name))
        throw CommandError("'" + name + "' is a built-in parameter of " + c->baseDef->name + ": pass 'name' to give the promoted parameter another name");
    const int existing = c->def->paramIndex(name);
    if (existing >= 0 && c->def->params[(size_t)existing].type != pd.type)
        throw CommandError("'" + c->name + "' already has a promoted parameter '" + name + "' of type " + paramTypeName(c->def->params[(size_t)existing].type) + " (this one is " + paramTypeName(pd.type) +
                           "): pass another 'name'");
    if (existing < 0) {
        if (!pv.link.empty())
            throw CommandError("parameter '" + pd.name + "' of '" + Graph::pathOf(n) + "' is already linked to \"" + pv.link + "\": set a plain value first, or promote under another parameter");
        for (const std::string& e : pv.expr) {
            if (mayReadOuter(e))
                throw CommandError("parameter '" + pd.name + "' of '" + Graph::pathOf(n) + "' already reads the container (" + e + "): only a value that stands on its own can move to the container");
            for (const char* var : {"$ITER", "$NUMITER", "$VALUE"})
                if (e.find(var) != std::string::npos)
                    throw CommandError("parameter '" + pd.name + "' of '" + Graph::pathOf(n) + "' uses " + var + ", which only exists inside the loop: it cannot move to the container. Promote a parameter with a plain value");
            if (std::regex_search(e, ownRefRe()))
                throw CommandError("parameter '" + pd.name + "' of '" + Graph::pathOf(n) + "' reads other parameters of the node (" + e + "): it cannot move to the container. Promote those parameters instead");
        }
        std::vector<ParamDef> defs(c->def->params.begin() + (std::ptrdiff_t)c->baseParamCount, c->def->params.end());
        ParamDef nd = pd;
        nd.name = name;
        if (arg(a, "label")) nd.label = argStr(a, "label");
        nd.visibleWhen.clear(); // it referred to sibling parameters of the inner node
        defs.push_back(std::move(nd));
        g.setInterfaceParams(c->id, std::move(defs));
        g.setParam(c->id, name, paramToJson(pd, pv)); // the current value moves to the container
    }
    // The inner parameter now reads the container.
    json ref;
    if (isNumeric(pd.type)) {
        const int comps = std::max(1, pd.components());
        static const char* const suffix[] = {".x", ".y", ".z", ".w"};
        json arr = json::array();
        for (int q = 0; q < comps; ++q) arr.push_back(json{{"expr", "ch(\"../" + name + (comps == 1 ? "" : suffix[q]) + "\")"}});
        ref = comps == 1 ? arr[0] : arr;
    } else {
        ref = json{{"link", "../" + name}};
    }
    in.setParam(n.id, pd.name, ref);
    json r;
    r["container"] = Graph::pathOf(*c);
    r["param"] = paramDefToJson(*c->def->findParam(name), true);
    r["value"] = paramToJson(*c->def->findParam(name), c->param(name));
    r["inner"] = {{"node", Graph::pathOf(n)}, {"param", pd.name}, {"value", ref}};
    if (existing >= 0) r["note"] = "'" + c->name + "' already had a parameter '" + name + "': the inner parameter now follows it (its previous value is no longer used)";
    return r;
}

// ---------------------------------------------------------------- interface

json opInterface(Graph& root, const json& a) {
    Node& c = resolveIn(contextGraph(root, a), argStr(a, "node"));
    if (!c.sub) throw CommandError(describeNode(c) + " is not a subnet, loop or asset: only containers have an interface");
    Graph& g = *c.graph;
    Graph& in = *c.sub;
    g.requireEditable();
    if (c.locked) throw CommandError("'" + Graph::pathOf(c) + "' is a locked instance of asset." + c.asset + ": call unlock_asset first to change its interface");
    const NodeId cid = c.id;
    json warnings = json::array();

    // --- promoted parameters
    std::vector<ParamDef> defs(c.def->params.begin() + (std::ptrdiff_t)c.baseParamCount, c.def->params.end());
    auto find = [&](const std::string& name) {
        return std::find_if(defs.begin(), defs.end(), [&](const ParamDef& d) { return d.name == name; });
    };
    auto names = [&] {
        std::string s;
        for (const ParamDef& d : defs) s += (s.empty() ? "" : ", ") + d.name;
        return s.empty() ? std::string("none") : s;
    };
    std::vector<std::pair<std::string, std::string>> renames;
    std::unordered_map<std::string, std::pair<ParamType, ParamValue>> carried; // new name -> type and value of the renamed parameter
    if (const json* rn = arg(a, "rename")) {
        if (!rn->is_object()) throw CommandError("rename must be an object {old_name: new_name}");
        for (auto it = rn->begin(); it != rn->end(); ++it) {
            if (!it.value().is_string()) throw CommandError("rename must be an object {old_name: new_name}");
            const std::string from = it.key(), to = it.value().get<std::string>();
            auto d = find(from);
            if (d == defs.end()) throw CommandError("'" + c.name + "' has no promoted parameter '" + from + "' to rename (promoted parameters: " + names() + ")");
            if (from == to) continue;
            if (!validIdentifier(to)) throw CommandError("invalid parameter name '" + to + "' (use letters, digits and '_', not starting with a digit)");
            if (find(to) != defs.end() || c.baseDef->findParam(to)) throw CommandError("'" + c.name + "' already has a parameter '" + to + "'");
            carried[to] = {d->type, c.param(from)};
            d->name = to;
            renames.emplace_back(from, to);
        }
    }
    if (arg(a, "remove"))
        for (const std::string& name : argStrList(a, "remove")) {
            auto d = find(name);
            if (d == defs.end()) throw CommandError("'" + c.name + "' has no promoted parameter '" + name + "' to remove (promoted parameters: " + names() + ")");
            defs.erase(d);
        }
    if (const json* ps = arg(a, "params")) {
        if (!ps->is_array()) throw CommandError("params must be an array of parameter definitions {name, type, default?, min?, max?, items?, label?, help?}");
        std::unordered_set<std::string> listed;
        for (const json& e : *ps) {
            ParamDef d;
            try {
                d = paramDefFromJson(e);
            } catch (const std::exception& ex) {
                throw CommandError(std::string("params: ") + ex.what());
            }
            if (!listed.insert(d.name).second) throw CommandError("params: '" + d.name + "' is listed twice");
            auto have = find(d.name);
            if (have != defs.end()) *have = std::move(d);
            else defs.push_back(std::move(d));
        }
    }
    if (arg(a, "order")) {
        std::vector<ParamDef> sorted;
        for (const std::string& name : argStrList(a, "order")) {
            auto d = find(name);
            if (d == defs.end()) throw CommandError("order: '" + c.name + "' has no promoted parameter '" + name + "' (promoted parameters: " + names() + ")");
            sorted.push_back(std::move(*d));
            defs.erase(d);
        }
        for (ParamDef& d : defs) sorted.push_back(std::move(d));
        defs = std::move(sorted);
    }
    if (arg(a, "rename") || arg(a, "remove") || arg(a, "params") || arg(a, "order")) {
        g.setInterfaceParams(cid, std::move(defs));
        Node& now = *g.find(cid);
        for (auto& [name, value] : carried) {
            const int k = now.def->paramIndex(name);
            if (k >= 0 && now.def->params[(size_t)k].type == value.first) now.params[(size_t)k] = value.second;
        }
        // Inner references follow a rename.
        for (const auto& [from, to] : renames)
            forEachInner(in, 0, [&](Node& n, int depth) {
                for (size_t k = 0; k < n.params.size(); ++k) {
                    ParamValue& v = n.params[k];
                    std::string target;
                    if (!v.link.empty() && linkLevels(v.link, &target) == depth + 1 && target == from) v.link = linkText(depth + 1, to);
                    auto rewrite = [&](std::string& text) {
                        if (!mayReadOuter(text)) return;
                        text = rewriteChRefs(text, [&](int levels, const std::string& name, const std::string& inner, const std::string& post) {
                            return chRefText(levels, levels == depth + 1 && name == from ? to : name, inner, post);
                        });
                    };
                    for (std::string& e : v.expr) rewrite(e);
                    if (n.def->params[k].type == ParamType::Code) rewrite(v.s);
                }
                n.graph->touch();
            });
        // What still points at a parameter that is gone.
        forEachInner(in, 0, [&](Node& n, int depth) {
            forEachRef(n, [&](const ParamDef& d, int levels, const std::string& name, bool) {
                if (levels == depth + 1 && now.def->paramIndex(name) < 0)
                    warnings.push_back("'" + Graph::pathOf(n) + "' parameter '" + d.name + "' still reads '" + name + "', which '" + now.name + "' does not have");
            });
        });
        g.touch();
    }

    // --- ports
    auto ports = [&](const char* key, InterfaceRole role) {
        const json* list = arg(a, key);
        if (!list) return;
        if (!list->is_array()) throw CommandError(std::string(key) + " must be an array of port names or {name, type?, optional?, description?, loop?}");
        const bool input = role == InterfaceRole::Input;
        std::vector<NodeId> listed;
        for (const json& e : *list) {
            json spec = e.is_string() ? json{{"name", e}} : e;
            if (!spec.is_object() || !spec.contains("name") || !spec["name"].is_string()) throw CommandError(std::string(key) + ": each port is a name or {name, type?, optional?, description?, loop?}");
            for (auto it = spec.begin(); it != spec.end(); ++it) {
                const std::string& f = it.key();
                if (f != "name" && f != "type" && f != "description" && !(input && (f == "optional" || f == "loop")))
                    throw CommandError(std::string(key) + ": unknown field '" + f + "' (fields: name, type, description" + (input ? ", optional, loop" : "") + ")");
            }
            const std::string name = spec["name"].get<std::string>();
            Node* n = in.findByName(name);
            if (n && n->def->interfaceRole != role)
                throw CommandError(std::string(key) + ": '" + name + "' inside '" + g.find(cid)->name + "' is not " + (input ? "an input" : "an output") + " node (" + n->def->name + ")");
            if (!n) {
                if (!spec.contains("type"))
                    throw CommandError(std::string(key) + ": '" + g.find(cid)->name + "' has no " + (input ? "input" : "output") + " '" + name + "'; give 'type' (geometry, image, volume or scene) to create it");
                DataType t;
                if (!spec["type"].is_string() || !parseDataType(spec["type"].get<std::string>(), t)) throw CommandError(std::string(key) + ": type must be geometry, image, volume or scene");
                n = &in.addNode(std::string(input ? "flow.input_" : "flow.output_") + interfaceSuffix(t), name);
                float edge = 0;
                bool any = false;
                for (const auto& m : in.nodes()) {
                    if (m.get() == n) continue;
                    edge = !any ? m->x : input ? std::min(edge, m->x) : std::max(edge, m->x);
                    any = true;
                }
                n->x = any ? edge + (input ? -220.0f : 220.0f) : 0.0f;
                n->y = 100.0f * (float)listed.size();
            } else if (spec.contains("type")) {
                DataType t;
                const DataType have = input ? n->def->outputs[0].type : n->def->inputs[0].type;
                if (!spec["type"].is_string() || !parseDataType(spec["type"].get<std::string>(), t)) throw CommandError(std::string(key) + ": type must be geometry, image, volume or scene");
                if (t != have)
                    throw CommandError(std::string(key) + ": port '" + name + "' is a " + dataTypeName(have) + " port; a port cannot change its data type (delete the node '" + name + "' inside and create a new port)");
            }
            if (std::find(listed.begin(), listed.end(), n->id) != listed.end()) throw CommandError(std::string(key) + ": '" + name + "' is listed twice");
            const NodeId id = n->id;
            if (spec.contains("description")) in.setParam(id, "description", spec["description"]);
            if (spec.contains("optional")) in.setParam(id, "optional", spec["optional"]);
            if (spec.contains("loop")) in.setParam(id, "loop", spec["loop"]);
            listed.push_back(id);
        }
        // Listed ports first, in the order given; the others keep their order behind them.
        const Node& now = *g.find(cid);
        std::vector<NodeId> all = listed;
        for (NodeId id : input ? now.inputPorts : now.outputPorts)
            if (std::find(all.begin(), all.end(), id) == all.end()) all.push_back(id);
        for (size_t k = 0; k < all.size(); ++k) in.setParam(all[k], "index", (int)k);
    };
    try {
        ports("inputs", InterfaceRole::Input);
        ports("outputs", InterfaceRole::Output);
    } catch (const GraphError& e) {
        throw CommandError(e.what());
    }

    const Node& now = *g.find(cid);
    json r;
    r["node"] = Graph::pathOf(now);
    json iface;
    json params = json::array();
    for (size_t k = now.baseParamCount; k < now.def->params.size(); ++k) params.push_back(paramDefToJson(now.def->params[k], true));
    iface["params"] = std::move(params);
    auto portJson = [](const std::vector<PortDef>& ps) {
        json list = json::array();
        for (const PortDef& p : ps) {
            json e = {{"name", p.name}, {"type", dataTypeName(p.type)}};
            if (p.optional) e["optional"] = true;
            if (!p.help.empty()) e["description"] = p.help;
            list.push_back(std::move(e));
        }
        return list;
    };
    iface["inputs"] = portJson(now.def->inputs);
    iface["outputs"] = portJson(now.def->outputs);
    r["interface"] = std::move(iface);
    if (!warnings.empty()) r["warnings"] = std::move(warnings);
    return r;
}

// ---------------------------------------------------------------- commands

namespace {

void cmdCollapseNodes(Session& s, const json& a, CommandResult& out) {
    json r;
    s.mutate("Collapse into subnet", [&](Graph& g) { r = opCollapse(g, a); });
    out.data = std::move(r);
    out.data["container"] = s.nodeToJson(s.graph().resolve(out.data["node"].get<std::string>()), false);
}

void cmdExpandSubnet(Session& s, const json& a, CommandResult& out) {
    json r;
    s.mutate("Expand subnet", [&](Graph& g) { r = opExpand(g, a); });
    out.data = std::move(r);
}

void cmdPromoteParam(Session& s, const json& a, CommandResult& out) {
    json r;
    s.mutate("Promote parameter", [&](Graph& g) { r = opPromote(g, a); });
    out.data = std::move(r);
}

void cmdEditInterface(Session& s, const json& a, CommandResult& out) {
    json r;
    s.mutate("Edit interface", [&](Graph& g) { r = opInterface(g, a); });
    out.data = s.nodeToJson(s.graph().resolve(r["node"].get<std::string>()), false);
    out.data["interface"] = std::move(r["interface"]);
    if (r.contains("warnings")) out.data["warnings"] = std::move(r["warnings"]);
}

} // namespace

void registerSubnetCommands(std::vector<CommandDef>& table) {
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
        table.push_back(std::move(d));
    };
    const json nodeRef = sStr("Node name, path (\"subnet1/noise1\") or numeric id.");
    const json parentRef = sStr("Container whose inner graph plain node names refer to (default: the top level).");
    add("collapse_nodes", "Collapse nodes into a subnet",
        "Moves nodes of one graph into a new container (flow.subnet by default; flow.repeat or flow.foreach to turn them into a loop body) and "
        "rewires everything so the result is unchanged: each outside source becomes an input port, each output used outside becomes an output port. "
        "Node ids, the order of multi inputs and the display flag are kept. Refused when an unselected node sits between the selected ones. "
        "Returns the container and its port names. Next: promote_param to expose parameters, save_asset to reuse it.",
        schema({{"nodes", sArr(nodeRef, "Nodes to move into the new container (all in one graph).")},
                {"name", sStr("Name of the new container.")},
                {"type", sEnum({"flow.subnet", "flow.repeat", "flow.foreach"}, "Container type (default flow.subnet).")},
                {"parent", parentRef}},
               {"nodes"}),
        false, false, false, cmdCollapseNodes);
    add("expand_subnet", "Expand a subnet",
        "The reverse of collapse_nodes: moves the inner nodes of a subnet (flow.subnet or an asset made from one) into the graph around it, "
        "reconnects them and deletes the subnet. Values read from the subnet's promoted parameters are written into the nodes. Names that "
        "are taken outside are changed and reported in 'renamed'. Loops cannot be expanded.",
        schema({{"node", nodeRef}}, {"node"}), false, false, false, cmdExpandSubnet);
    add("promote_param", "Promote a parameter to the container",
        "Exposes a parameter of a node inside a subnet, loop or asset on the container itself: the container gets a parameter with the same "
        "definition (type, range, menu items, help) and the current value, and the inner parameter reads it (numbers through the expression "
        "ch(\"../name\"), other types through a link). The result of the graph does not change. If the container already has a parameter "
        "of that name and type, the inner parameter is just connected to it.",
        schema({{"node", sStr("The inner node: a path such as \"subnet1/noise1\".")},
                {"param", sStr("Parameter of that node.")},
                {"name", sStr("Name of the parameter on the container (default: the same name).")},
                {"label", sStr("Label shown in the user interface.")},
                {"parent", parentRef}},
               {"node", "param"}),
        false, false, false, cmdPromoteParam);
    add("edit_interface", "Edit a container's interface",
        "Edits what a subnet, loop or unlocked asset instance shows to the outside. Promoted parameters: 'params' adds or replaces definitions "
        "({name, type: float|int|bool|vec2|vec3|vec4|color|string|menu|ramp|color_ramp|code|file, default?, min?, max?, hard_min?, hard_max?, "
        "items? (menu), label?, help?}); 'rename' {old: new} also rewrites the inner ch(\"../old\") references and links; 'remove' and 'order' "
        "take names. Ports: 'inputs' / 'outputs' list port names in the wanted order; an entry {name, type: geometry|image|volume|scene, "
        "optional?, description?, loop?} creates the port when it does not exist. Outside connections stay on their ports. Inner nodes read a "
        "promoted parameter with the expression ch(\"../name\") or the value {\"link\": \"../name\"}.",
        schema({{"node", nodeRef},
                {"params", sArr(sObjFree("Parameter definition."), "Promoted parameters to add or replace (matched by name).")},
                {"rename", sObjFree("{old_name: new_name} for promoted parameters.")},
                {"remove", sArr(sStr("Parameter name."), "Promoted parameters to delete.")},
                {"order", sArr(sStr("Parameter name."), "Promoted parameters in the wanted order (unlisted ones follow).")},
                {"inputs", sArr(sAny("Port name or {name, type, optional, description, loop}."), "Input ports in the wanted order; creates missing ones that give a type.")},
                {"outputs", sArr(sAny("Port name or {name, type, description}."), "Output ports in the wanted order; creates missing ones that give a type.")},
                {"parent", parentRef}},
               {"node"}),
        false, false, false, cmdEditInterface);
}

} // namespace vfx::cmd

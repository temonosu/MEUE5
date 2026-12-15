#include "core/graph.h"

#include "core/hash.h"

#include <atomic>
#include <cmath>
#include <mutex>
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
    if (container != ContainerKind::None) j["container"] = container == ContainerKind::Loop ? "loop" : "subnet";
    if (interfaceRole != InterfaceRole::None) j["interface"] = interfaceRole == InterfaceRole::Input ? "input" : "output";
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

Node::Node() = default;
Node::~Node() = default;

ParamValue& Node::param(std::string_view n) {
    int k = def->paramIndex(n);
    if (k < 0) throw GraphError("node '" + name + "' (" + def->name + ") has no parameter '" + std::string(n) + "'");
    return params[(size_t)k];
}
const ParamValue& Node::param(std::string_view n) const { return const_cast<Node*>(this)->param(n); }

// ---------------------------------------------------------------- Graph

namespace {

bool validName(std::string_view n) { return validIdentifier(n); }

std::string sanitizeName(std::string_view n) {
    std::string out;
    for (char c : n) out += (std::isalnum((unsigned char)c) || c == '_') ? c : '_';
    if (out.empty() || std::isdigit((unsigned char)out[0])) out = "n" + out;
    return out;
}

std::atomic<uint64_t> gNextGraphUid{1};

std::string nodeNames(const std::vector<std::unique_ptr<Node>>& nodes) {
    std::string names;
    for (const auto& n : nodes) {
        if (names.size() > 200) { names += ", ..."; break; }
        names += (names.empty() ? "" : ", ") + n->name;
    }
    return names;
}

bool isAssetType(std::string_view type) { return type.rfind("asset.", 0) == 0; }

// Promoted parameter definitions from {"params":[...]}; checked against the base parameters and each other.
std::vector<ParamDef> parseInterfaceParams(const json* iface, const NodeTypeDef& base, const std::string& what) {
    std::vector<ParamDef> out;
    if (!iface || iface->is_null()) return out;
    if (!iface->is_object()) throw GraphError(what + ": \"interface\" must be an object {\"params\": [...]}");
    if (!iface->contains("params")) return out;
    const json& arr = (*iface)["params"];
    if (!arr.is_array()) throw GraphError(what + ": \"interface.params\" must be an array of parameter definitions");
    if (arr.size() > 512) throw GraphError(what + ": at most 512 promoted parameters");
    for (const auto& e : arr) {
        ParamDef d;
        try {
            d = paramDefFromJson(e);
        } catch (const std::exception& ex) {
            throw GraphError(what + ": " + ex.what());
        }
        if (base.findParam(d.name)) throw GraphError(what + ": promoted parameter '" + d.name + "' has the name of a built-in parameter of " + base.name);
        for (const auto& have : out)
            if (have.name == d.name) throw GraphError(what + ": duplicate promoted parameter '" + d.name + "'");
        out.push_back(std::move(d));
    }
    return out;
}

} // namespace

// State shared by one load: a project file, an asset instance, imported nodes.
struct Graph::LoadCtx {
    bool runtime = false; // nodes go into a live project: ids come from the project's counter
    bool keepIds = true;  // use the ids in the entries when they are free
    std::unordered_set<NodeId> used;
    NodeId maxId = 0;
    std::vector<Node*> needId; // (file loads) nodes that get an id above every id of the file
    struct Pending {
        Graph* graph;
        const json* nodes;
        std::unordered_map<std::string, Node*> byName; // entry name -> created node
        const json* display;
        bool lenient; // links to names outside the entries are dropped instead of failing
    };
    std::vector<Pending> pending; // inner graphs before the graphs around them
    std::vector<Node*> lock;
    std::vector<std::string> chain; // assets being instantiated (recursion guard)
    // > 0 while the body of an asset definition is being instantiated. A definition can be older than
    // the definitions of the assets it uses (the project embeds one definition per name): what no longer
    // fits there - a connection to a port that is gone, a value of a parameter that changed its type -
    // is dropped instead of failing the whole project. validateAssetDefinition() checks strictly.
    int inDefinition = 0;
    // Nodes this load may still create (kMaxProjectNodes minus what the project has); -1 = not counted yet.
    long long budget = -1;
};

namespace {
thread_local bool tStrictDefinitions = false;

size_t countNodesDeep(const Graph& g) {
    size_t n = 0;
    for (const auto& node : g.nodes()) {
        ++n;
        if (node->sub) n += countNodesDeep(*node->sub);
    }
    return n;
}
} // namespace

Graph::Graph() : uid_(gNextGraphUid++) {}
Graph::~Graph() = default;

void Graph::touch() {
    for (Graph* g = this; g; g = g->parent_) ++g->revision_;
}

Graph& Graph::root() {
    Graph* g = this;
    while (g->parent_) g = g->parent_;
    return *g;
}
const Graph& Graph::root() const { return const_cast<Graph*>(this)->root(); }

int Graph::depth() const {
    int d = 0;
    for (const Graph* g = this; g->parent_; g = g->parent_) ++d;
    return d;
}

Node* Graph::findDeep(NodeId id) {
    for (auto& n : nodes_) {
        if (n->id == id) return n.get();
        if (n->sub)
            if (Node* r = n->sub->findDeep(id)) return r;
    }
    return nullptr;
}
const Node* Graph::findDeep(NodeId id) const { return const_cast<Graph*>(this)->findDeep(id); }

std::string Graph::pathOf(const Node& n) {
    std::string path = n.name;
    for (const Graph* g = n.graph; g && g->owner_; g = g->parent_) path = g->owner_->name + "/" + path;
    return path;
}

void Graph::requireEditable() const {
    for (const Graph* g = this; g && g->owner_; g = g->parent_)
        if (g->owner_->locked)
            throw GraphError("'" + pathOf(*g->owner_) + "' is a locked instance of asset." + g->owner_->asset +
                             ": call unlock_asset first to edit its contents (or change the instance's own parameters instead)");
}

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

// Name, label and description of a container's per-instance type.
void Graph::refreshOwnDef(Node& n) {
    if (!n.ownDef) return;
    NodeTypeDef& d = *n.ownDef;
    d.name = n.baseDef->name;
    d.label = n.baseDef->label;
    d.category = n.baseDef->category;
    d.description = n.baseDef->description;
    if (n.asset.empty() || !n.graph) return;
    d.name = "asset." + n.asset;
    const auto& defs = n.graph->root().assets;
    auto it = defs.find(n.asset);
    if (it == defs.end() || !it->second.is_object()) return;
    auto text = [&](const char* key, std::string& out) {
        if (it->second.contains(key) && it->second[key].is_string() && !it->second[key].get<std::string>().empty()) out = it->second[key].get<std::string>();
    };
    d.label = n.asset;
    text("label", d.label);
    text("category", d.category);
    text("description", d.description);
}

const json& Graph::assetDefinition(const std::string& name, const std::string& forNode) {
    Graph& r = root();
    auto it = r.assets.find(name);
    if (it == r.assets.end()) {
        const auto lib = AssetLibrary::instance().find(name);
        if (!lib)
            throw GraphError((forNode.empty() ? "unknown node type 'asset." + name + "'" : "node '" + forNode + "' uses asset." + name) +
                             ", which the project does not embed and no asset library provides (list_assets shows the available assets; install_asset adds a .vfxasset file)");
        // Embed the definition and what it needs, so the project keeps working without the files.
        json def = lib->def;
        json deps = json::object();
        if (def.is_object() && def.contains("assets")) {
            if (def["assets"].is_object()) deps = def["assets"];
            def.erase("assets");
        }
        it = r.assets.emplace(name, std::move(def)).first;
        for (auto d = deps.begin(); d != deps.end(); ++d)
            if (d.value().is_object() && validAssetName(d.key())) r.assets.emplace(d.key(), d.value()); // an existing definition wins
    }
    const json& def = it->second;
    if (!def.is_object() || !def.contains("kind") || !def["kind"].is_string())
        throw GraphError("asset '" + name + "': the definition has no \"kind\" (flow.subnet, flow.repeat or flow.foreach)");
    if (def.contains("subgraph") && (!def["subgraph"].is_object() || (def["subgraph"].contains("nodes") && !def["subgraph"]["nodes"].is_array())))
        throw GraphError("asset '" + name + "': \"subgraph\" must be an object {\"nodes\": [...]}");
    return def;
}

Node& Graph::createNode(std::string_view type, std::string_view nameHint, const json* entry, LoadCtx& ctx, bool fresh) {
    const NodeTypeDef* base = nullptr;
    const json* assetDef = nullptr;
    std::string assetName;
    if (isAssetType(type)) {
        assetName = std::string(type.substr(6));
        if (!validAssetName(assetName)) throw GraphError("invalid asset type '" + std::string(type) + "' (asset names use lower-case letters, digits and '_')");
        const bool ownBody = entry && entry->contains("subgraph");
        std::string kind;
        if (ownBody && entry->contains("kind") && (*entry)["kind"].is_string()) kind = (*entry)["kind"].get<std::string>();
        if (!ownBody || kind.empty()) {
            assetDef = &assetDefinition(assetName, std::string(nameHint));
            kind = (*assetDef)["kind"].get<std::string>();
        }
        base = NodeRegistry::instance().find(kind);
        if (!base || base->container == ContainerKind::None)
            throw GraphError("asset '" + assetName + "': kind '" + kind + "' is not a container node type (flow.subnet, flow.repeat, flow.foreach)");
        if (ownBody) assetDef = nullptr; // the node carries its own inner graph
    } else {
        base = NodeRegistry::instance().find(type);
        if (!base) throw GraphError("unknown node type '" + std::string(type) + "' (use list_node_types to see available types)");
    }
    if (base->exportFn && parent_)
        throw GraphError("export nodes only work at the top level: create " + base->name + " outside " +
                         (owner_ ? "'" + pathOf(*owner_) + "'" : std::string("the subnet")) + " and connect it to one of its outputs");
    if (base->container != ContainerKind::None && depth() + 1 > kMaxSubnetDepth)
        throw GraphError("subnets can be nested at most " + std::to_string(kMaxSubnetDepth) + " levels deep");
    if (ctx.budget < 0) ctx.budget = (long long)kMaxProjectNodes - (long long)countNodesDeep(root());
    if (--ctx.budget < 0) {
        // The outermost asset being instantiated is the one the caller asked for.
        const std::string& top = !ctx.chain.empty() ? ctx.chain.front() : assetName;
        const std::string why = top.empty() ? std::string() : "asset '" + top + "'";
        throw GraphError("the project would have more than " + std::to_string(kMaxProjectNodes) + " nodes" +
                         (why.empty() ? std::string() : " (" + why + " expands to too many nodes: every instance of an asset holds its own copy of the definition, nested assets multiply)"));
    }

    auto n = std::make_unique<Node>();
    n->id = root().nextId_++;
    n->graph = this;
    n->def = n->baseDef = base;
    std::string hint(nameHint);
    if (hint.empty()) {
        const std::string& tn = assetName.empty() ? base->name : assetName;
        size_t dot = tn.rfind('.');
        hint = dot == std::string::npos ? tn : tn.substr(dot + 1);
    }
    // Uniqueness is decided on the cleaned-up name: "a b" and "a_b" are the same node name.
    const std::string clean = sanitizeName(hint);
    n->name = nameHint.empty() || findByName(clean) ? uniqueName(clean) : clean;

    if (base->container != ContainerKind::None) {
        const std::string what = "node '" + n->name + "'";
        n->ownDef = std::make_unique<NodeTypeDef>(*base);
        n->ownDef->inputs.clear();
        n->ownDef->outputs.clear();
        n->def = n->ownDef.get();
        n->baseParamCount = base->params.size();
        n->asset = assetName;
        const json* iface = assetDef ? (assetDef->contains("interface") ? &(*assetDef)["interface"] : nullptr)
                                     : entry && entry->contains("interface") ? &(*entry)["interface"] : nullptr;
        for (auto& d : parseInterfaceParams(iface, *base, what)) n->ownDef->params.push_back(std::move(d));
        refreshOwnDef(*n);
        n->sub = std::make_unique<Graph>();
        n->sub->parent_ = this;
        n->sub->owner_ = n.get();
        const json* body = assetDef ? (assetDef->contains("subgraph") ? &(*assetDef)["subgraph"] : nullptr)
                                    : entry && entry->contains("subgraph") ? &(*entry)["subgraph"] : nullptr;
        if (body) {
            if (!body->is_object()) throw GraphError(what + ": \"subgraph\" must be an object {\"nodes\": [...]}");
            const bool pushed = assetDef != nullptr;
            if (pushed) {
                for (size_t k = 0; k < ctx.chain.size(); ++k)
                    if (ctx.chain[k] == assetName) {
                        std::string path;
                        for (size_t q = k; q < ctx.chain.size(); ++q) path += ctx.chain[q] + " -> ";
                        throw GraphError("asset '" + assetName + "' contains itself (" + path + assetName + ")");
                    }
                ctx.chain.push_back(assetName);
                ++ctx.inDefinition;
            }
            static const json kNoNodes = json::array();
            const json& inner = body->contains("nodes") ? (*body)["nodes"] : kNoNodes;
            if (!inner.is_array()) throw GraphError(what + ": \"subgraph.nodes\" must be an array");
            const json* display = body->contains("display_node") && (*body)["display_node"].is_string() ? &(*body)["display_node"] : nullptr;
            n->sub->loadNodes(inner, ctx, fresh || assetDef != nullptr, false, display, nullptr);
            if (pushed) {
                ctx.chain.pop_back();
                --ctx.inDefinition;
            }
        }
    }
    for (const auto& p : n->def->params) n->params.push_back(paramDefault(p));
    if (assetDef && assetDef->contains("params") && (*assetDef)["params"].is_object())
        for (auto it = (*assetDef)["params"].begin(); it != (*assetDef)["params"].end(); ++it) {
            int k = n->def->paramIndex(it.key());
            if (k < 0) continue;
            try {
                paramFromJson(n->def->params[(size_t)k], it.value(), n->params[(size_t)k]);
            } catch (const std::exception& ex) {
                throw GraphError("asset '" + assetName + "': " + ex.what());
            }
        }
    n->inputs.resize(n->def->inputs.size());
    if (!assetName.empty() && !(entry && entry->value("unlocked", false))) ctx.lock.push_back(n.get());
    nodes_.push_back(std::move(n));
    return *nodes_.back();
}

void Graph::loadNodes(const json& nodes, LoadCtx& ctx, bool fresh, bool renameTaken, const json* display, std::vector<Node*>* created) {
    if (!nodes.is_array()) throw GraphError("\"nodes\" must be an array");
    const bool tolerant = ctx.inDefinition > 0 && !tStrictDefinitions;
    LoadCtx::Pending pend{this, &nodes, {}, display, renameTaken || tolerant};
    for (const auto& e : nodes) {
        if (!e.is_object()) throw GraphError("a node entry must be an object");
        std::string type = e.at("type").get<std::string>();
        std::string name = e.at("name").get<std::string>();
        if (!validName(name)) throw GraphError("invalid node name '" + name + "'");
        if (pend.byName.count(name)) throw GraphError("duplicate node name '" + name + "'");
        std::string actual = name;
        if (findByName(name)) {
            if (!renameTaken) throw GraphError("duplicate node name '" + name + "'");
            actual = uniqueName(name);
        }
        Node& n = createNode(type, actual, &e, ctx, fresh);
        n.name = actual;
        pend.byName.emplace(name, &n);
        if (created) created->push_back(&n);
        const NodeId fileId = !fresh && ctx.keepIds && e.contains("id") && e["id"].is_number_integer() ? e["id"].get<NodeId>() : 0;
        if (ctx.runtime) {
            if (fileId > 0 && fileId != n.id && !ctx.used.count(fileId) && !root().findDeep(fileId)) {
                n.id = fileId;
                root().nextId_ = std::max(root().nextId_, fileId + 1);
            }
            ctx.used.insert(n.id);
        } else if (fileId > 0 && ctx.used.insert(fileId).second) {
            n.id = fileId;
            ctx.maxId = std::max(ctx.maxId, fileId);
        } else {
            n.id = 0;
            ctx.needId.push_back(&n);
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
                    if (tolerant) {
                        n.params[(size_t)k] = paramDefault(n.def->params[(size_t)k]);
                        continue;
                    }
                    throw GraphError("node '" + name + "': " + ex.what());
                }
            }
    }
    ctx.pending.push_back(std::move(pend));
}

// Second phase of a load, once every node has its final id: connections (inner graphs first, so that
// containers have their ports), display nodes, locks.
void Graph::finishLoad(LoadCtx& ctx) {
    for (auto& p : ctx.pending) {
        Graph& g = *p.graph;
        for (const auto& e : *p.nodes) {
            if (!e.contains("inputs") || !e["inputs"].is_object()) continue;
            Node& dst = *p.byName.at(e.at("name").get<std::string>());
            for (auto it = e["inputs"].begin(); it != e["inputs"].end(); ++it) {
                int port = dst.def->inputIndex(it.key());
                if (port < 0) {
                    if (p.lenient) continue;
                    throw GraphError("node '" + dst.name + "' has no input '" + it.key() + "'");
                }
                if (!it.value().is_array()) throw GraphError("node '" + dst.name + "': input '" + it.key() + "' must be an array of links");
                for (const auto& l : it.value()) {
                    const std::string srcName = l.at("node").get<std::string>();
                    auto found = p.byName.find(srcName);
                    if (found == p.byName.end()) {
                        if (p.lenient) continue;
                        throw GraphError("no node named '" + srcName + "' (input '" + it.key() + "' of '" + dst.name + "')");
                    }
                    Node& src = *found->second;
                    int out = 0;
                    if (l.contains("output")) {
                        if (l["output"].is_string()) out = src.def->outputIndex(l["output"].get<std::string>());
                        else out = l["output"].get<int>();
                    }
                    if (out < 0) {
                        if (p.lenient) continue;
                        throw GraphError("node '" + src.name + "' has no output '" + l["output"].dump() + "'");
                    }
                    try {
                        g.connect(src.id, out, dst.id, port);
                    } catch (const GraphError&) {
                        if (!p.lenient) throw;
                    }
                }
            }
        }
        if (p.display) {
            auto found = p.byName.find(p.display->get<std::string>());
            if (found != p.byName.end()) g.displayNode = found->second->id;
        }
        g.syncInterface();
    }
    for (Node* n : ctx.lock) n->locked = true;
    ctx.pending.clear();
    ctx.lock.clear();
}

Node& Graph::addNode(std::string_view type, std::string_view nameHint) {
    requireEditable();
    LoadCtx ctx;
    ctx.runtime = true;
    Node& n = createNode(type, nameHint, nullptr, ctx, true);
    try {
        finishLoad(ctx);
    } catch (...) {
        nodes_.pop_back();
        throw;
    }
    if (owner_ && n.def->interfaceRole != InterfaceRole::None) syncInterface();
    touch();
    return n;
}

void Graph::removeNode(NodeId id) {
    auto it = std::find_if(nodes_.begin(), nodes_.end(), [&](const auto& n) { return n->id == id; });
    if (it == nodes_.end()) throw GraphError("no node with id " + std::to_string(id));
    requireEditable();
    const bool iface = (*it)->def->interfaceRole != InterfaceRole::None;
    for (auto& n : nodes_)
        for (auto& port : n->inputs)
            port.erase(std::remove_if(port.begin(), port.end(), [&](const Link& l) { return l.node == id; }), port.end());
    nodes_.erase(it);
    if (displayNode == id) displayNode = 0;
    if (iface) syncInterface();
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
    auto asId = [](std::string_view s, int& id) {
        auto res = std::from_chars(s.data(), s.data() + s.size(), id);
        return res.ec == std::errc() && res.ptr == s.data() + s.size();
    };
    int id = 0;
    if (asId(nameOrId, id)) {
        if (Node* n = find(id)) return *n;
        if (Node* n = root().findDeep(id)) return *n;
    }
    if (nameOrId.find('/') != std::string_view::npos) {
        Graph* g = this;
        std::string_view rest = nameOrId;
        if (rest[0] == '/') {
            g = &root();
            rest.remove_prefix(1);
        }
        std::string walked;
        while (true) {
            const size_t sep = rest.find('/');
            const std::string_view seg = rest.substr(0, sep);
            Node* n = g->findByName(seg);
            int segId = 0;
            if (!n && asId(seg, segId)) n = g->find(segId);
            if (!n) {
                const std::string names = nodeNames(g->nodes_);
                throw GraphError("no node '" + std::string(seg) + "' " + (walked.empty() ? "at the start of path" : "inside '" + walked + "' in path") + " '" +
                                 std::string(nameOrId) + "'" + (names.empty() ? " (there are no nodes there)" : " (nodes there: " + names + ")"));
            }
            walked += (walked.empty() ? "" : "/") + n->name;
            if (sep == std::string_view::npos) return *n;
            if (!n->sub)
                throw GraphError("'" + walked + "' (" + n->def->name + ") is not a subnet, loop or asset, so it has no inner nodes (path '" + std::string(nameOrId) + "')");
            g = n->sub.get();
            rest.remove_prefix(sep + 1);
        }
    }
    const std::string names = nodeNames(nodes_);
    std::string hint;
    if (const size_t sep = nameOrId.find(':'); sep != std::string_view::npos && sep > 0)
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
    requireEditable();
    n->name = std::string(newName);
    if (n->def->interfaceRole != InterfaceRole::None) syncInterface();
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
    requireEditable();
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
    requireEditable();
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
    requireEditable();
    ParamValue v = n->params[(size_t)k];
    try {
        paramFromJson(n->def->params[(size_t)k], value, v);
    } catch (const std::exception& e) {
        throw GraphError("node '" + n->name + "': " + e.what());
    }
    if (!v.link.empty() && !owner_)
        throw GraphError("node '" + n->name + "': parameter '" + std::string(name) + "' cannot be linked to \"" + v.link + "\": the node is at the top level, links read a parameter of the enclosing subnet");
    n->params[(size_t)k] = std::move(v);
    if (n->def->interfaceRole != InterfaceRole::None) syncInterface();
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
    assets.clear();
    if (!parent_) nextId_ = 1;
    displayNode = 0;
    settings = ProjectSettings();
    touch();
}

// ---------------------------------------------------------------- interface

void Graph::syncInterface() {
    Node* c = owner_;
    if (!c || !c->ownDef) return;
    struct Port {
        double index;
        const Node* n;
    };
    std::vector<Port> ins, outs;
    for (const auto& n : nodes_) {
        const InterfaceRole role = n->def->interfaceRole;
        if (role == InterfaceRole::None) continue;
        if (role == InterfaceRole::Input ? n->def->outputs.empty() : n->def->inputs.empty()) continue;
        const int k = n->def->paramIndex("index");
        (role == InterfaceRole::Input ? ins : outs).push_back({k >= 0 ? n->params[(size_t)k].v[0] : 0.0, n.get()});
    }
    auto order = [](const Port& a, const Port& b) { return a.index != b.index ? a.index < b.index : a.n->id < b.n->id; };
    std::sort(ins.begin(), ins.end(), order);
    std::sort(outs.begin(), outs.end(), order);
    auto text = [](const Node& n, const char* param) {
        const int k = n.def->paramIndex(param);
        return k >= 0 ? n.params[(size_t)k].s : std::string();
    };
    std::vector<PortDef> inDefs, outDefs;
    std::vector<NodeId> inIds, outIds;
    for (const Port& p : ins) {
        const int k = p.n->def->paramIndex("optional");
        inDefs.push_back({p.n->name, p.n->def->outputs[0].type, k >= 0 && p.n->params[(size_t)k].v[0] != 0, false, text(*p.n, "description")});
        inIds.push_back(p.n->id);
    }
    for (const Port& p : outs) {
        outDefs.push_back({p.n->name, p.n->def->inputs[0].type, false, false, text(*p.n, "description")});
        outIds.push_back(p.n->id);
    }
    // Outer connections follow the interface node they were made to.
    std::vector<std::vector<Link>> newInputs(inIds.size());
    for (size_t p = 0; p < inIds.size(); ++p)
        for (size_t q = 0; q < c->inputPorts.size() && q < c->inputs.size(); ++q)
            if (c->inputPorts[q] == inIds[p]) newInputs[p] = std::move(c->inputs[q]);
    if (outIds != c->outputPorts && c->graph) {
        std::vector<int> remap(c->outputPorts.size(), -1);
        for (size_t q = 0; q < c->outputPorts.size(); ++q)
            for (size_t p = 0; p < outIds.size(); ++p)
                if (c->outputPorts[q] == outIds[p]) remap[q] = (int)p;
        for (auto& m : c->graph->nodes_)
            for (auto& port : m->inputs) {
                for (Link& l : port)
                    if (l.node == c->id) l.output = l.output >= 0 && l.output < (int)remap.size() ? remap[(size_t)l.output] : -1;
                port.erase(std::remove_if(port.begin(), port.end(), [&](const Link& l) { return l.node == c->id && l.output < 0; }), port.end());
            }
    }
    c->inputs = std::move(newInputs);
    c->inputPorts = std::move(inIds);
    c->outputPorts = std::move(outIds);
    c->ownDef->inputs = std::move(inDefs);
    c->ownDef->outputs = std::move(outDefs);
    if (c->graph) c->graph->touch();
}

void Graph::setInterfaceParams(NodeId container, std::vector<ParamDef> defs) {
    Node* c = find(container);
    if (!c) throw GraphError("no node with id " + std::to_string(container));
    if (!c->sub) throw GraphError("'" + c->name + "' (" + c->def->name + ") is not a subnet, loop or asset: only containers have promoted parameters");
    requireEditable();
    if (c->locked)
        throw GraphError("'" + pathOf(*c) + "' is a locked instance of asset." + c->asset + ": call unlock_asset first to change its interface");
    if (defs.size() > 512) throw GraphError("at most 512 promoted parameters");
    for (size_t a = 0; a < defs.size(); ++a) {
        if (!validIdentifier(defs[a].name)) throw GraphError("invalid parameter name '" + defs[a].name + "'");
        if (c->baseDef->findParam(defs[a].name))
            throw GraphError("'" + defs[a].name + "' is a built-in parameter of " + c->baseDef->name + ": choose another name for the promoted parameter");
        for (size_t b = a + 1; b < defs.size(); ++b)
            if (defs[a].name == defs[b].name) throw GraphError("duplicate promoted parameter '" + defs[a].name + "'");
        if (defs[a].type == ParamType::Menu && defs[a].menu.empty()) throw GraphError("menu parameter '" + defs[a].name + "' needs items");
    }
    std::vector<ParamValue> values;
    for (const ParamDef& d : defs) {
        ParamValue v = paramDefault(d);
        const int k = c->def->paramIndex(d.name);
        if (k >= (int)c->baseParamCount && c->def->params[(size_t)k].type == d.type) {
            v = c->params[(size_t)k];
            if (d.type == ParamType::Menu && v.link.empty() && std::find(d.menu.begin(), d.menu.end(), v.s) == d.menu.end()) v = paramDefault(d);
            for (int comp = 0; comp < d.components(); ++comp) {
                if (!v.expr[comp].empty()) continue;
                if (d.hardMin && v.v[comp] < d.min) v.v[comp] = d.min;
                if (d.hardMax && v.v[comp] > d.max) v.v[comp] = d.max;
            }
        }
        values.push_back(std::move(v));
    }
    c->ownDef->params.resize(c->baseParamCount);
    c->params.resize(c->baseParamCount);
    for (size_t k = 0; k < defs.size(); ++k) {
        c->ownDef->params.push_back(std::move(defs[k]));
        c->params.push_back(std::move(values[k]));
    }
    touch();
}

void Graph::setAsset(NodeId container, std::string_view assetName, bool locked) {
    Node* c = find(container);
    if (!c || !c->sub) throw GraphError("setAsset: not a container node");
    requireEditable();
    if (!assetName.empty() && !root().assets.count(std::string(assetName)))
        throw GraphError("the project has no definition of asset '" + std::string(assetName) + "'");
    c->asset = std::string(assetName);
    c->locked = locked && !c->asset.empty();
    refreshOwnDef(*c);
    touch();
}

void Graph::collectAssets(std::vector<std::string>& out) const {
    for (const auto& n : nodes_) {
        if (!n->asset.empty() && std::find(out.begin(), out.end(), n->asset) == out.end()) out.push_back(n->asset);
        if (n->sub) n->sub->collectAssets(out);
    }
}

std::vector<std::string> Graph::usedAssets() const {
    std::vector<std::string> out;
    collectAssets(out);
    std::sort(out.begin(), out.end());
    return out;
}

// ---------------------------------------------------------------- serialisation

json Graph::nodeJson(const Node& n, bool expandLocked) const {
    json e;
    e["id"] = n.id;
    e["name"] = n.name;
    e["type"] = n.def->name;
    e["pos"] = {n.x, n.y};
    if (n.bypass) e["bypass"] = true;
    if (!n.comment.empty()) e["comment"] = n.comment;
    json ps = json::object();
    for (size_t k = 0; k < n.params.size(); ++k) ps[n.def->params[k].name] = paramToJson(n.def->params[k], n.params[k]);
    e["params"] = std::move(ps);
    json ins = json::object();
    for (size_t p = 0; p < n.inputs.size(); ++p) {
        if (n.inputs[p].empty()) continue;
        json links = json::array();
        for (const Link& l : n.inputs[p]) {
            const Node* src = find(l.node);
            if (!src || l.output < 0 || l.output >= (int)src->def->outputs.size()) continue;
            links.push_back({{"node", src->name}, {"output", src->def->outputs[(size_t)l.output].name}});
        }
        ins[n.def->inputs[p].name] = std::move(links);
    }
    e["inputs"] = std::move(ins);
    if (n.sub) {
        if (!n.asset.empty() && !n.locked) e["unlocked"] = true;
        if (n.asset.empty() || !n.locked || expandLocked) {
            if (!n.asset.empty()) e["kind"] = n.baseDef->name;
            json params = json::array();
            for (size_t k = n.baseParamCount; k < n.def->params.size(); ++k) params.push_back(paramDefToJson(n.def->params[k], true));
            e["interface"] = {{"params", std::move(params)}};
            e["subgraph"] = n.sub->subgraphJson(expandLocked);
        }
    }
    return e;
}

json Graph::subgraphJson(bool expandLocked) const {
    json j = json::object();
    if (const Node* d = find(displayNode)) j["display_node"] = d->name;
    json arr = json::array();
    for (const auto& n : nodes_) arr.push_back(nodeJson(*n, expandLocked));
    j["nodes"] = std::move(arr);
    return j;
}

json Graph::nodesToJson(const std::vector<NodeId>& ids, bool expandLocked) const {
    json arr = json::array();
    for (NodeId id : ids)
        if (const Node* n = find(id)) arr.push_back(nodeJson(*n, expandLocked));
    return arr;
}

json Graph::containerDefinition(const Node& c) const {
    if (!c.sub) throw GraphError("'" + c.name + "' (" + c.def->name + ") is not a subnet, loop or asset");
    json d;
    d["kind"] = c.baseDef->name;
    json ps = json::object();
    for (size_t k = 0; k < c.params.size(); ++k) ps[c.def->params[k].name] = paramToJson(c.def->params[k], c.params[k]);
    d["params"] = std::move(ps);
    json params = json::array();
    for (size_t k = c.baseParamCount; k < c.def->params.size(); ++k) params.push_back(paramDefToJson(c.def->params[k], true));
    d["interface"] = {{"params", std::move(params)}};
    d["subgraph"] = c.sub->subgraphJson(false);
    return d;
}

std::vector<Node*> Graph::importNodes(const json& nodes, bool keepIds) {
    requireEditable();
    LoadCtx ctx;
    ctx.runtime = true;
    ctx.keepIds = keepIds;
    std::vector<Node*> created;
    const size_t before = nodes_.size();
    try {
        loadNodes(nodes, ctx, !keepIds, true, nullptr, &created);
        finishLoad(ctx);
    } catch (const GraphError&) {
        nodes_.resize(before);
        syncInterface();
        throw;
    } catch (const std::exception& e) {
        nodes_.resize(before);
        syncInterface();
        throw GraphError(std::string("malformed node data: ") + e.what());
    }
    touch();
    return created;
}

std::vector<std::string> Graph::rebuildContainer(NodeId container, const json& def) {
    Node* c = find(container);
    if (!c || !c->sub) throw GraphError("rebuildContainer: not a container node");
    requireEditable();
    std::vector<std::string> dropped;
    if (!def.is_object() || !def.contains("kind") || !def["kind"].is_string()) throw GraphError("the definition has no \"kind\"");
    const NodeTypeDef* base = NodeRegistry::instance().find(def["kind"].get<std::string>());
    if (!base || base->container == ContainerKind::None) throw GraphError("kind '" + def["kind"].get<std::string>() + "' is not a container node type");
    const std::string what = "node '" + c->name + "'";
    std::vector<ParamDef> promoted = parseInterfaceParams(def.contains("interface") ? &def["interface"] : nullptr, *base, what);

    // Build the new inside first: a broken definition must leave the node as it is.
    auto fresh = std::make_unique<Graph>();
    fresh->parent_ = this;
    fresh->owner_ = nullptr; // not attached yet: nothing of `c` changes while it loads
    LoadCtx ctx;
    ctx.runtime = true;
    ctx.inDefinition = 1; // see LoadCtx::inDefinition
    if (!c->asset.empty()) ctx.chain.push_back(c->asset);
    try {
        static const json kNoNodes = json::array();
        const json& body = def.contains("subgraph") ? def["subgraph"] : json::object();
        if (!body.is_object()) throw GraphError(what + ": \"subgraph\" must be an object {\"nodes\": [...]}");
        const json& inner = body.contains("nodes") ? body["nodes"] : kNoNodes;
        const json* display = body.contains("display_node") && body["display_node"].is_string() ? &body["display_node"] : nullptr;
        fresh->loadNodes(inner, ctx, true, false, display, nullptr);
        fresh->finishLoad(ctx);
    } catch (const GraphError&) {
        throw;
    } catch (const std::exception& e) {
        throw GraphError(what + ": malformed definition: " + e.what());
    }

    // Remember what is attached to the old ports, by name and data type.
    struct OldIn {
        std::string name;
        DataType type;
        std::vector<Link> links;
    };
    std::vector<OldIn> oldIns;
    for (size_t p = 0; p < c->inputs.size(); ++p) oldIns.push_back({c->def->inputs[p].name, c->def->inputs[p].type, c->inputs[p]});
    struct OldOut {
        NodeId consumer;
        int port;
        size_t position;
        std::string name;
        DataType type;
    };
    std::vector<OldOut> oldOuts;
    for (auto& m : nodes_)
        for (size_t p = 0; p < m->inputs.size(); ++p) {
            auto& port = m->inputs[p];
            for (size_t q = 0; q < port.size(); ++q)
                if (port[q].node == c->id && port[q].output >= 0 && port[q].output < (int)c->def->outputs.size())
                    oldOuts.push_back({m->id, (int)p, q, c->def->outputs[(size_t)port[q].output].name, c->def->outputs[(size_t)port[q].output].type});
        }
    struct OldParam {
        ParamDef def;
        ParamValue value;
    };
    std::vector<OldParam> oldParams;
    for (size_t k = 0; k < c->params.size(); ++k) oldParams.push_back({c->def->params[k], c->params[k]});

    // Swap the inside.
    const bool wasLocked = c->locked;
    c->locked = false;
    const NodeTypeDef* oldBase = c->baseDef;
    c->baseDef = base;
    auto own = std::make_unique<NodeTypeDef>(*base);
    own->inputs.clear();
    own->outputs.clear();
    for (auto& d : promoted) own->params.push_back(std::move(d));
    c->ownDef = std::move(own);
    c->def = c->ownDef.get();
    c->baseParamCount = base->params.size();
    refreshOwnDef(*c);
    c->params.clear();
    for (const auto& p : c->def->params) c->params.push_back(paramDefault(p));
    if (def.contains("params") && def["params"].is_object())
        for (auto it = def["params"].begin(); it != def["params"].end(); ++it) {
            const int k = c->def->paramIndex(it.key());
            if (k < 0) continue;
            try {
                paramFromJson(c->def->params[(size_t)k], it.value(), c->params[(size_t)k]);
            } catch (const std::exception&) {
                // an unusable stored value falls back to the default
            }
        }
    for (const OldParam& op : oldParams) {
        const int k = c->def->paramIndex(op.def.name);
        const bool builtin = oldBase->findParam(op.def.name) != nullptr;
        if (k < 0 || c->def->params[(size_t)k].type != op.def.type) {
            if (!builtin || oldBase == base) dropped.push_back("parameter '" + op.def.name + "' (" + (k < 0 ? "no longer exists" : "changed type") + ")");
            continue;
        }
        const ParamDef& nd = c->def->params[(size_t)k];
        if (nd.type == ParamType::Menu && op.value.link.empty() && std::find(nd.menu.begin(), nd.menu.end(), op.value.s) == nd.menu.end()) {
            dropped.push_back("parameter '" + op.def.name + "' (item '" + op.value.s + "' no longer exists)");
            continue;
        }
        c->params[(size_t)k] = op.value;
    }
    for (auto& m : nodes_)
        for (auto& port : m->inputs) port.erase(std::remove_if(port.begin(), port.end(), [&](const Link& l) { return l.node == c->id; }), port.end());
    c->inputs.clear();
    c->inputPorts.clear();
    c->outputPorts.clear();
    for (auto& n : fresh->nodes_) n->graph = fresh.get();
    fresh->owner_ = c;
    c->sub = std::move(fresh);
    c->sub->syncInterface();

    // Reattach the outer connections.
    for (const OldIn& in : oldIns) {
        if (in.links.empty()) continue;
        const int p = c->def->inputIndex(in.name);
        if (p < 0 || c->def->inputs[(size_t)p].type != in.type) {
            dropped.push_back("connection to input '" + in.name + "' (" + (p < 0 ? "the input no longer exists" : "the input changed its data type") + ")");
            continue;
        }
        c->inputs[(size_t)p] = in.links;
    }
    // Consumers get their links back in the original order.
    std::sort(oldOuts.begin(), oldOuts.end(), [](const OldOut& a, const OldOut& b) {
        return a.consumer != b.consumer ? a.consumer < b.consumer : a.port != b.port ? a.port < b.port : a.position < b.position;
    });
    for (const OldOut& o : oldOuts) {
        Node* m = find(o.consumer);
        const int p = c->def->outputIndex(o.name);
        if (!m) continue;
        if (p < 0 || c->def->outputs[(size_t)p].type != o.type) {
            dropped.push_back("connection from output '" + o.name + "' to '" + m->name + "' (" + (p < 0 ? "the output no longer exists" : "the output changed its data type") + ")");
            continue;
        }
        auto& port = m->inputs[(size_t)o.port];
        port.insert(port.begin() + (std::ptrdiff_t)std::min(o.position, port.size()), Link{c->id, p});
    }
    c->locked = wasLocked;
    touch();
    return dropped;
}

json Graph::toJson(bool expandLocked) const {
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
    for (const auto& n : nodes_) arr.push_back(nodeJson(*n, expandLocked));
    j["nodes"] = std::move(arr);
    // Embedded asset definitions: everything for snapshots, only what is used for files.
    json defs = json::object();
    if (expandLocked) {
        for (const auto& [name, def] : assets) defs[name] = def;
    } else {
        for (const std::string& name : usedAssets()) {
            auto it = assets.find(name);
            if (it != assets.end()) defs[name] = it->second;
        }
    }
    if (!defs.empty()) j["assets"] = std::move(defs);
    return j;
}

void Graph::adopt(Graph& tmp) {
    nodes_ = std::move(tmp.nodes_);
    for (auto& n : nodes_) {
        n->graph = this;
        if (n->sub) n->sub->parent_ = this;
    }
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
        if (j.contains("assets")) {
            if (!j["assets"].is_object()) throw GraphError("\"assets\" must be an object of asset definitions by name");
            for (auto it = j["assets"].begin(); it != j["assets"].end(); ++it) {
                if (!validAssetName(it.key()) || !it.value().is_object()) throw GraphError("invalid embedded asset definition '" + it.key() + "'");
                tmp.assets[it.key()] = it.value();
            }
        }
        const json empty = json::array();
        const json& nodes = j.contains("nodes") ? j["nodes"] : empty;
        LoadCtx ctx;
        const json* display = j.contains("display_node") && j["display_node"].is_string() ? &j["display_node"] : nullptr;
        tmp.loadNodes(nodes, ctx, false, false, display, nullptr);
        for (Node* n : ctx.needId) n->id = ++ctx.maxId; // fresh ids, above every id the file uses
        tmp.nextId_ = ctx.maxId + 1;
        tmp.finishLoad(ctx);
    } catch (const GraphError&) {
        throw;
    } catch (const std::exception& e) {
        throw GraphError(std::string("malformed project file: ") + e.what());
    }
    adopt(tmp);
    assets = std::move(tmp.assets);
    // Ids are not handed out twice by one Graph object (undo, redo, rollback): anything keyed by node id
    // outside the graph - cook status, simulation state, a GUI drag - can then never meet a different node.
    nextId_ = std::max(nextId_, tmp.nextId_);
    settings = std::move(tmp.settings);
    displayNode = tmp.displayNode;
    touch();
}

// ---------------------------------------------------------------- asset library

namespace {
std::mutex gAssetMutex;
}

AssetLibrary& AssetLibrary::instance() {
    static AssetLibrary lib;
    return lib;
}

void AssetLibrary::replace(std::vector<AssetDefinition> defs) {
    std::vector<std::shared_ptr<const AssetDefinition>> out;
    for (auto& d : defs) {
        bool have = false;
        for (const auto& e : out) have = have || e->name == d.name;
        if (have) continue;
        d.hash = assetContentHash(d.def);
        out.push_back(std::make_shared<const AssetDefinition>(std::move(d)));
    }
    std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return a->name < b->name; });
    std::lock_guard<std::mutex> lock(gAssetMutex);
    defs_ = std::move(out);
}

std::shared_ptr<const AssetDefinition> AssetLibrary::find(std::string_view name) const {
    std::lock_guard<std::mutex> lock(gAssetMutex);
    for (const auto& d : defs_)
        if (d->name == name) return d;
    return nullptr;
}

std::vector<std::shared_ptr<const AssetDefinition>> AssetLibrary::all() const {
    std::lock_guard<std::mutex> lock(gAssetMutex);
    return defs_;
}

bool validAssetName(std::string_view name) {
    if (name.empty() || name.size() > 64 || !(name[0] >= 'a' && name[0] <= 'z')) return false;
    for (char c : name)
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')) return false;
    return true;
}

uint64_t assetContentHash(const json& def) {
    Hasher h;
    if (!def.is_object()) return h.value();
    for (const char* key : {"kind", "label", "category", "description", "asset_version", "params", "interface", "subgraph"})
        h.str(def.contains(key) ? def[key].dump() : std::string());
    return h.value();
}

std::string checkAssetHeader(const json& def) {
    if (!def.is_object() || def.value("vfxtool", json()) != json("asset")) throw GraphError("not a VFXTool asset (missing \"vfxtool\":\"asset\")");
    if (!def.contains("version") || !def["version"].is_number_integer()) throw GraphError("the asset has no format \"version\"");
    if (def["version"].get<long long>() > 1)
        throw GraphError("the asset was saved by a newer version (format " + std::to_string(def["version"].get<long long>()) + ")");
    if (!def.contains("name") || !def["name"].is_string() || !validAssetName(def["name"].get<std::string>()))
        throw GraphError("the asset needs a \"name\" of lower-case letters, digits and '_' starting with a letter (at most 64 characters)");
    return def["name"].get<std::string>();
}

void validateAssetDefinition(const json& def) {
    const std::string name = checkAssetHeader(def);
    for (const char* key : {"label", "category", "description", "asset_version"})
        if (def.contains(key) && !def[key].is_string()) throw GraphError("asset '" + name + "': \"" + key + "\" must be a string");
    if (!def.contains("kind") || !def["kind"].is_string()) throw GraphError("asset '" + name + "': missing \"kind\" (flow.subnet, flow.repeat or flow.foreach)");
    const NodeTypeDef* base = NodeRegistry::instance().find(def["kind"].get<std::string>());
    if (!base || base->container == ContainerKind::None)
        throw GraphError("asset '" + name + "': kind '" + def["kind"].get<std::string>() + "' is not a container node type (flow.subnet, flow.repeat, flow.foreach)");
    if (def.contains("assets") && !def["assets"].is_object()) throw GraphError("asset '" + name + "': \"assets\" must be an object of definitions by name");
    // Build it once in a scratch project: unknown node types, bad connections and recursion show up here.
    Graph scratch;
    struct Strict {
        bool saved = tStrictDefinitions;
        Strict() { tStrictDefinitions = true; }
        ~Strict() { tStrictDefinitions = saved; }
    } strict;
    try {
        if (def.contains("assets"))
            for (auto it = def["assets"].begin(); it != def["assets"].end(); ++it) {
                if (!validAssetName(it.key()) || !it.value().is_object()) throw GraphError("invalid bundled definition '" + it.key() + "'");
                scratch.assets[it.key()] = it.value();
            }
        json own = def;
        own.erase("assets");
        scratch.assets[name] = std::move(own);
        scratch.addNode("asset." + name);
    } catch (const GraphError& e) {
        const std::string msg = e.what();
        throw GraphError(msg.rfind("asset '" + name + "'", 0) == 0 ? msg : "asset '" + name + "': " + msg);
    } catch (const std::exception& e) {
        throw GraphError("asset '" + name + "': malformed definition: " + e.what());
    }
}

} // namespace vfx

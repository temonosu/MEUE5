// Digital assets: the asset library (project / environment / user / built-in directories), asset node
// types for the discovery commands, and the commands save_asset, list_assets, install_asset,
// update_asset and unlock_asset. Spec: docs/spec/16-subnets-assets-loops.md §4.
#include "core/image_io.h"
#include "session/command_util.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <set>
#include <sstream>

namespace vfx {

namespace fs = std::filesystem;

struct EmbeddedAsset {
    const char* name;
    const unsigned char* data;
    size_t size;
};
// Defined in the generated assets_embedded.cpp (cmake/NodesFlow.cmake). Terminated by a null name.
extern const EmbeddedAsset kEmbeddedAssets[];

namespace {

using namespace cmd;

constexpr uintmax_t kMaxAssetBytes = 64ull << 20;

// Text of an asset file -> definition with a checked header. Throws std::runtime_error with the reason.
json parseAssetText(const std::string& text) {
    if (jsonNestingExceeds(text, kMaxJsonNesting)) throw std::runtime_error("not usable: JSON nested more than " + std::to_string(kMaxJsonNesting) + " levels deep");
    json def;
    try {
        def = json::parse(text);
    } catch (const std::exception& e) {
        throw std::runtime_error(std::string("not valid JSON: ") + e.what());
    }
    checkAssetHeader(def);
    return def;
}

json readAssetFile(const fs::path& path) {
    std::error_code ec;
    const fs::file_status st = fs::status(path, ec);
    if (ec || !fs::exists(st)) throw std::runtime_error("the file does not exist");
    if (!fs::is_regular_file(st)) throw std::runtime_error("not a regular file");
    const uintmax_t bytes = fs::file_size(path, ec);
    if (ec || bytes > kMaxAssetBytes) throw std::runtime_error("too large to be an asset file (limit 64 MB)");
    std::ifstream in(path, std::ios::binary);
    if (!in) throw std::runtime_error("cannot be read");
    std::stringstream ss;
    ss << in.rdbuf();
    return parseAssetText(ss.str());
}

fs::path userAssetDir() {
    const std::string user = Session::userDirectory();
    return user.empty() ? fs::path() : fs::path(user) / "assets";
}

fs::path projectAssetDir(const Session& s) { return s.projectPath().empty() ? fs::path() : fs::path(s.projectPath()).parent_path() / "assets"; }

std::string textOf(const json& def, const char* key, const std::string& fallback = {}) {
    return def.is_object() && def.contains(key) && def[key].is_string() ? def[key].get<std::string>() : fallback;
}

// A definition as the project embeds it: without the definitions it bundles.
json withoutBundle(json def) {
    if (def.is_object()) def.erase("assets");
    return def;
}

// ---------------------------------------------------------------- asset node types

// The asset instantiated in a scratch project: its per-instance node type (ports, parameters).
struct Instance {
    Graph scratch;
    const Node* node = nullptr;
    std::string error;
};

void instantiate(Instance& out, const std::string& name, const json& def, const std::map<std::string, json>* projectAssets) {
    try {
        if (projectAssets) out.scratch.assets = *projectAssets;
        out.scratch.assets[name] = withoutBundle(def);
        if (def.is_object() && def.contains("assets") && def["assets"].is_object())
            for (auto it = def["assets"].begin(); it != def["assets"].end(); ++it)
                if (validAssetName(it.key()) && it.value().is_object()) out.scratch.assets.emplace(it.key(), it.value());
        out.node = &out.scratch.addNode("asset." + name);
    } catch (const std::exception& e) {
        out.error = e.what();
    }
}

std::string portList(const std::vector<PortDef>& ports) {
    std::string s;
    for (const PortDef& p : ports) s += (s.empty() ? "" : ", ") + p.name + ":" + dataTypeName(p.type) + (p.multi ? "*" : "") + (p.optional ? "?" : "");
    return s;
}

// The definition a new asset.<name> node of this project would be built from, and where it comes from.
struct Chosen {
    const json* def = nullptr;
    std::shared_ptr<const AssetDefinition> lib;
    bool embedded = false;
};

Chosen choose(const Graph& root, const std::string& name) {
    Chosen c;
    c.lib = AssetLibrary::instance().find(name);
    const auto it = root.assets.find(name);
    if (it != root.assets.end()) {
        c.def = &it->second;
        c.embedded = true;
    } else if (c.lib) {
        c.def = &c.lib->def;
    }
    return c;
}

std::vector<std::string> knownAssets(const Graph& root) {
    std::set<std::string> names;
    for (const auto& d : AssetLibrary::instance().all()) names.insert(d->name);
    for (const auto& [name, def] : root.assets) names.insert(name);
    return {names.begin(), names.end()};
}

json assetSummary(const std::string& name, const Chosen& c) {
    json a;
    a["name"] = name;
    a["label"] = textOf(*c.def, "label", name);
    a["version"] = textOf(*c.def, "asset_version", "1.0");
    a["kind"] = textOf(*c.def, "kind");
    a["source"] = c.lib ? c.lib->source : std::string("embedded");
    if (c.lib && !c.lib->path.empty()) a["path"] = c.lib->path;
    return a;
}

// ---------------------------------------------------------------- instances in a project

// Calls fn for every asset instance the user can reach without entering a locked instance.
void forEachInstance(Graph& g, const std::function<void(Graph&, Node&)>& fn) {
    std::vector<NodeId> ids;
    for (const auto& n : g.nodes()) ids.push_back(n->id);
    for (NodeId id : ids) {
        Node* n = g.find(id);
        if (!n || !n->sub) continue;
        if (!n->asset.empty()) fn(g, *n);
        n = g.find(id); // fn may have rebuilt the node's inside
        if (n && n->sub && !n->locked) forEachInstance(*n->sub, fn);
    }
}

bool usesAsset(const Node& container, const std::string& name) {
    if (!container.sub) return false;
    const std::vector<std::string> used = container.sub->usedAssets();
    return std::find(used.begin(), used.end(), name) != used.end();
}

// After the embedded definition of `name` changed: locked instances of it are rebuilt from it, and so
// are locked instances of other assets that contain it. `skip` (the node the definition was saved
// from) is left alone. Returns the number of rebuilt instances of `name`.
int refreshInstances(Graph& root, const std::string& name, NodeId skip, json& dropped, json* unlocked) {
    int count = 0;
    forEachInstance(root, [&](Graph& g, Node& n) {
        if (n.id == skip) return;
        const std::string path = Graph::pathOf(n);
        if (n.asset == name) {
            if (!n.locked) {
                if (unlocked) unlocked->push_back(path);
                return;
            }
            const std::vector<std::string> lost = g.rebuildContainer(n.id, root.assets.at(name));
            g.setAsset(n.id, name, true);
            for (const std::string& what : lost) dropped.push_back({{"node", path}, {"what", what}});
            ++count;
        } else if (n.locked && usesAsset(n, name)) {
            const auto def = root.assets.find(n.asset);
            if (def == root.assets.end()) return;
            const std::string asset = n.asset;
            const std::vector<std::string> lost = g.rebuildContainer(n.id, def->second);
            g.setAsset(n.id, asset, true);
            for (const std::string& what : lost) dropped.push_back({{"node", path}, {"what", what}});
        }
    });
    return count;
}

// The definition instances of `name` are rebuilt from: the embedded one, else the library's (which
// is then embedded). An unlocked instance from a hand-written file may have neither.
const json& definitionFor(Graph& root, const std::string& name) {
    auto it = root.assets.find(name);
    if (it == root.assets.end()) {
        const auto lib = AssetLibrary::instance().find(name);
        if (!lib) throw CommandError("the project embeds no definition of asset." + name + " and no asset library provides one (list_assets shows what is available)");
        it = root.assets.emplace(name, withoutBundle(lib->def)).first;
    }
    return it->second;
}

int countInstances(Graph& root, const std::string& name) {
    int count = 0;
    forEachInstance(root, [&](Graph&, Node& n) { count += n.asset == name ? 1 : 0; });
    return count;
}

// ---------------------------------------------------------------- commands

std::string defaultAssetName(const Node& c) {
    if (!c.asset.empty()) return c.asset;
    std::string name = lower(c.name);
    while (!name.empty() && !(name[0] >= 'a' && name[0] <= 'z')) name.erase(name.begin());
    return name;
}

std::string prettyLabel(const std::string& name) {
    std::string out;
    bool up = true;
    for (char ch : name) {
        if (ch == '_') {
            out += ' ';
            up = true;
        } else {
            out += up ? (char)std::toupper((unsigned char)ch) : ch;
            up = false;
        }
    }
    return out;
}

void cmdSaveAsset(Session& s, const json& a, CommandResult& out) {
    Graph& root = s.graph();
    Node& c = resolveIn(root, argStr(a, "node"));
    if (!c.sub)
        throw CommandError("'" + Graph::pathOf(c) + "' (" + c.def->name + ") is not a subnet, loop or asset instance: only containers can be saved as assets (wrap nodes with collapse_nodes first)");
    c.graph->requireEditable(); // the node itself becomes an instance: it must not sit inside a locked one
    const std::string name = argStr(a, "name", defaultAssetName(c));
    if (!validAssetName(name))
        throw CommandError("invalid asset name '" + name + "': use lower-case letters, digits and '_', starting with a letter (at most 64 characters), e.g. \"wispy_noise\"");
    const Chosen existing = choose(root, name);
    const bool overwrite = argBool(a, "overwrite", false);
    if (existing.def && c.asset != name && !overwrite)
        throw CommandError("an asset named '" + name + "' already exists (" + (existing.lib ? existing.lib->source + (existing.lib->path.empty() ? "" : ": " + existing.lib->path) : std::string("embedded in this project")) +
                           "): pass overwrite: true to replace it, or choose another name");
    if (usesAsset(c, name)) throw CommandError("'" + Graph::pathOf(c) + "' contains an instance of asset." + name + ": an asset cannot contain itself");

    // The definition.
    json def;
    def["vfxtool"] = "asset";
    def["version"] = 1;
    def["name"] = name;
    const json none = json::object();
    const json& old = existing.def ? *existing.def : none;
    def["label"] = argStr(a, "label", textOf(old, "label", prettyLabel(name)));
    def["category"] = argStr(a, "category", textOf(old, "category", "Asset"));
    def["description"] = argStr(a, "description", textOf(old, "description"));
    if (const json* v = arg(a, "version")) def["asset_version"] = v->is_string() ? v->get<std::string>() : v->dump();
    else def["asset_version"] = textOf(old, "asset_version", "1.0");
    const json body = c.graph->containerDefinition(c);
    def["kind"] = body["kind"];
    // The values the container has now are what a new instance starts with: plain values of promoted
    // parameters become their defaults. Values that read the surroundings of this one node (a link
    // or ch("../..")) do not travel.
    json values = json::object();
    std::vector<ParamDef> promoted;
    json promotedJson = json::array();
    for (size_t k = 0; k < c.params.size(); ++k) {
        const ParamValue& v = c.params[k];
        ParamDef d = c.def->params[k];
        bool outer = !v.link.empty();
        for (const std::string& e : v.expr) outer = outer || mayReadOuter(e);
        if (k >= c.baseParamCount) {
            if (!outer && !v.hasExpr()) {
                for (int q = 0; q < 4; ++q) d.def[q] = v.v[q];
                d.defString = v.s;
                d.defRamp = v.ramp;
                d.defExpr.clear();
            }
            promotedJson.push_back(paramDefToJson(d, true));
            promoted.push_back(d);
        }
        if (!outer) values[d.name] = paramToJson(d, v);
    }
    def["params"] = std::move(values);
    def["interface"] = {{"params", std::move(promotedJson)}};
    def["subgraph"] = body["subgraph"];
    json bundle = json::object();
    for (const std::string& used : c.sub->usedAssets()) {
        const auto it = root.assets.find(used);
        if (it != root.assets.end()) bundle[used] = it->second;
    }
    def["assets"] = std::move(bundle);
    try {
        validateAssetDefinition(def);
    } catch (const std::exception& e) {
        throw CommandError(std::string("cannot save the asset: ") + e.what());
    }

    // Where it goes.
    std::string scope = argStr(a, "scope", "user");
    fs::path file;
    if (arg(a, "path")) {
        file = fs::path(argStr(a, "path"));
        if (file.extension() != ".vfxasset") file += ".vfxasset";
        scope = "path";
    } else if (scope == "project") {
        if (s.projectPath().empty()) throw CommandError("scope 'project' needs a saved project (its assets/ directory is next to the project file): call save_project first, or use scope 'user'");
        file = projectAssetDir(s) / (name + ".vfxasset");
    } else if (scope == "user") {
        if (userAssetDir().empty()) throw CommandError("no user directory is available (set VFXTOOL_USER_DIR), pass 'path' instead");
        file = userAssetDir() / (name + ".vfxasset");
    } else {
        throw CommandError("scope must be 'user' or 'project'");
    }
    std::error_code ec;
    file = fs::absolute(file, ec).lexically_normal();
    if (file.has_parent_path()) fs::create_directories(file.parent_path(), ec);
    const std::string text = def.dump(2) + "\n";
    std::string err;
    if (!writeFileBytes(file.string(), text.data(), text.size(), &err)) throw CommandError("cannot write '" + file.string() + "': " + err);

    // The node becomes a locked instance; the project embeds the definition; other locked instances follow.
    const NodeId id = c.id;
    int updated = 0;
    json dropped = json::array();
    s.mutate("Save asset " + name, [&](Graph& g) {
        Node* n = g.findDeep(id);
        if (!n) throw CommandError("the node disappeared");
        g.assets[name] = withoutBundle(def);
        if (n->locked) n->graph->setAsset(id, name, false); // re-saved under another name: the interface below is edited
        n->graph->setInterfaceParams(id, promoted);         // the new defaults; values are kept
        n->graph->setAsset(id, name, true);
        updated = refreshInstances(g, name, id, dropped, nullptr);
    });
    s.rescanAssets();
    out.data["asset"] = name;
    out.data["type"] = "asset." + name;
    out.data["path"] = file.string();
    out.data["scope"] = scope;
    out.data["node"] = Graph::pathOf(*s.graph().findDeep(id));
    out.data["instances_updated"] = updated;
    if (!dropped.empty()) out.data["dropped"] = std::move(dropped);
    if (!AssetLibrary::instance().find(name) || AssetLibrary::instance().find(name)->path != file.string())
        out.data["note"] = "the file is not what the asset library provides under this name (it is outside the asset directories, or an asset of higher priority has the same name); "
                           "this project embeds the saved definition. list_assets shows the directories; install_asset copies a file into one.";
}

void cmdListAssets(Session& s, const json& a, CommandResult& out) {
    if (argBool(a, "rescan", false)) s.rescanAssets();
    Graph& root = s.graph();
    json list = json::array();
    for (const std::string& name : knownAssets(root)) {
        const Chosen c = choose(root, name);
        json e = assetSummary(name, c);
        e["type"] = "asset." + name;
        e["category"] = textOf(*c.def, "category", "Asset");
        e["description"] = textOf(*c.def, "description");
        Instance inst;
        instantiate(inst, name, *c.def, c.embedded ? &root.assets : nullptr);
        if (inst.node) {
            e["inputs"] = portList(inst.node->def->inputs);
            e["outputs"] = portList(inst.node->def->outputs);
            json params = json::array();
            for (size_t k = inst.node->baseParamCount; k < inst.node->def->params.size(); ++k) params.push_back(inst.node->def->params[k].name);
            e["params"] = std::move(params);
        } else {
            e["error"] = inst.error;
        }
        e["embedded"] = c.embedded;
        e["instances"] = countInstances(root, name);
        if (!c.embedded) e["status"] = "not_used";
        else if (!c.lib) {
            e["status"] = "not_in_library";
            e["warning"] = "no asset library provides asset." + name + ": the project works with its embedded copy, but the asset cannot be updated here. "
                           "Use save_asset on one of its instances to write it to a library, or install_asset with its .vfxasset file.";
        } else e["status"] = assetContentHash(*c.def) == c.lib->hash ? "in_sync" : "differs_from_library";
        list.push_back(std::move(e));
    }
    out.data["count"] = list.size();
    out.data["assets"] = std::move(list);
    out.data["directories"] = s.assetDirectories();
    out.data["problems"] = s.assetProblems();
    out.data["note"] = "create an instance with create_node {type: \"asset.<name>\"}; update_asset brings instances up to date when status is differs_from_library.";
}

void cmdInstallAsset(Session& s, const json& a, CommandResult& out) {
    const std::string source = argStr(a, "path");
    json def;
    try {
        def = readAssetFile(source);
        validateAssetDefinition(def);
    } catch (const std::exception& e) {
        throw CommandError("cannot install '" + source + "': " + e.what());
    }
    const std::string name = def["name"].get<std::string>();
    const std::string scope = argStr(a, "scope", "user");
    fs::path dir;
    if (scope == "project") {
        if (s.projectPath().empty()) throw CommandError("scope 'project' needs a saved project (its assets/ directory is next to the project file): call save_project first, or use scope 'user'");
        dir = projectAssetDir(s);
    } else if (scope == "user") {
        dir = userAssetDir();
        if (dir.empty()) throw CommandError("no user directory is available (set VFXTOOL_USER_DIR)");
    } else {
        throw CommandError("scope must be 'user' or 'project'");
    }
    std::error_code ec;
    const fs::path target = (dir / (name + ".vfxasset")).lexically_normal();
    const auto have = AssetLibrary::instance().find(name);
    const bool sameFile = fs::exists(target, ec) && fs::equivalent(target, source, ec);
    if (!argBool(a, "overwrite", false) && !sameFile && (fs::exists(target, ec) || (have && have->source == scope)))
        throw CommandError("asset '" + name + "' is already installed (" + (have && !have->path.empty() ? have->path : target.string()) + "): pass overwrite: true to replace it");
    if (!sameFile) {
        fs::create_directories(dir, ec);
        const std::string text = def.dump(2) + "\n";
        std::string err;
        if (!writeFileBytes(target.string(), text.data(), text.size(), &err)) throw CommandError("cannot write '" + target.string() + "': " + err);
    }
    s.rescanAssets();
    const auto now = AssetLibrary::instance().find(name);
    out.data["asset"] = name;
    out.data["type"] = "asset." + name;
    out.data["path"] = target.string();
    out.data["scope"] = scope;
    if (now && now->path != target.string())
        out.data["note"] = "an asset with the same name and higher priority (" + now->source + (now->path.empty() ? "" : ": " + now->path) + ") is used instead of the installed file";
    const auto emb = s.graph().assets.find(name);
    if (emb != s.graph().assets.end() && now && assetContentHash(emb->second) != now->hash)
        out.data["project"] = "this project embeds another definition of asset." + name + ": call update_asset {name: \"" + name + "\"} to switch its instances to the installed one";
}

void cmdUpdateAsset(Session& s, const json& a, CommandResult& out) {
    Graph& root = s.graph();
    json updated = json::array(), unchanged = json::array(), missing = json::array(), unlocked = json::array(), dropped = json::array();
    if (arg(a, "node")) {
        Node& n = resolveIn(root, argStr(a, "node"));
        if (n.asset.empty()) throw CommandError("'" + Graph::pathOf(n) + "' (" + n.def->name + ") is not an asset instance");
        if (!arg(a, "name") && !argBool(a, "revert", false))
            throw CommandError("update_asset {node} needs revert: true (discard the edits of an unlocked instance and return to the definition); to update an asset everywhere pass 'name' instead");
        const std::string name = n.asset;
        if (arg(a, "name") && argStr(a, "name") != name) throw CommandError("'" + Graph::pathOf(n) + "' is an instance of asset." + name + ", not of asset." + argStr(a, "name"));
        const NodeId id = n.id;
        if (n.locked) {
            unchanged.push_back(name);
        } else {
            s.mutate("Revert asset instance", [&](Graph& g) {
                Node* m = g.findDeep(id);
                const std::vector<std::string> lost = m->graph->rebuildContainer(id, definitionFor(g, name));
                m = g.findDeep(id);
                m->graph->setAsset(id, name, true);
                for (const std::string& what : lost) dropped.push_back({{"node", Graph::pathOf(*m)}, {"what", what}});
            });
            updated.push_back({{"asset", name}, {"instances", 1}, {"reverted", Graph::pathOf(*s.graph().findDeep(id))}});
        }
    } else {
        std::vector<std::string> names;
        if (arg(a, "name")) {
            const std::string name = argStr(a, "name");
            if (!root.assets.count(name)) {
                std::string have;
                for (const auto& [n, d] : root.assets) have += (have.empty() ? "" : ", ") + n;
                throw CommandError("the project does not use asset '" + name + "' (assets in this project: " + (have.empty() ? "none" : have) + ")");
            }
            names.push_back(name);
        } else {
            for (const auto& [n, d] : root.assets) names.push_back(n);
        }
        std::vector<std::string> todo;
        for (const std::string& name : names) {
            const auto lib = AssetLibrary::instance().find(name);
            if (!lib) missing.push_back(name);
            else if (lib->hash == assetContentHash(root.assets.at(name))) unchanged.push_back(name);
            else todo.push_back(name);
        }
        if (!todo.empty())
            s.mutate("Update assets", [&](Graph& g) {
                for (const std::string& name : todo) {
                    const auto lib = AssetLibrary::instance().find(name);
                    const std::string from = textOf(g.assets.at(name), "asset_version", "1.0");
                    g.assets[name] = withoutBundle(lib->def);
                    // Definitions the new version needs and the project does not have yet.
                    if (lib->def.contains("assets") && lib->def["assets"].is_object())
                        for (auto it = lib->def["assets"].begin(); it != lib->def["assets"].end(); ++it)
                            if (validAssetName(it.key()) && it.value().is_object()) g.assets.emplace(it.key(), it.value());
                    const int count = refreshInstances(g, name, 0, dropped, &unlocked);
                    updated.push_back({{"asset", name}, {"from_version", from}, {"to_version", textOf(lib->def, "asset_version", "1.0")}, {"instances", count}});
                }
            });
    }
    out.data["updated"] = std::move(updated);
    out.data["unchanged"] = std::move(unchanged);
    out.data["not_in_library"] = std::move(missing);
    out.data["unlocked"] = std::move(unlocked);
    out.data["dropped"] = std::move(dropped);
    if (!out.data["not_in_library"].empty())
        out.data["note"] = "assets under not_in_library exist only as the copy embedded in this project; nothing was changed for them";
}

void cmdUnlockAsset(Session& s, const json& a, CommandResult& out) {
    Node& n = resolveIn(s.graph(), argStr(a, "node"));
    if (n.asset.empty())
        throw CommandError("'" + Graph::pathOf(n) + "' (" + n.def->name + ") is not an asset instance" + (n.sub ? ": its inner graph can be edited as it is" : ""));
    const NodeId id = n.id;
    const std::string name = n.asset;
    if (n.locked)
        s.mutate("Unlock asset", [&](Graph& g) {
            Node* m = g.findDeep(id);
            m->graph->setAsset(id, name, false);
        });
    const Node& now = *s.graph().findDeep(id);
    out.data = s.nodeToJson(now, false);
    out.data["note"] = "the inner graph of this instance is now its own: edit it (get_graph {parent}), then save_asset to write the changes back to asset." + name +
                       " (all locked instances follow), or update_asset {node, revert: true} to discard them";
}

} // namespace

// ---------------------------------------------------------------- library

std::string Session::userDirectory() {
    if (const char* dir = std::getenv("VFXTOOL_USER_DIR"); dir && *dir) return dir;
#if defined(_WIN32)
    if (const char* appdata = std::getenv("APPDATA"); appdata && *appdata) return (fs::path(appdata) / "VFXTool").string();
    return {};
#elif defined(__APPLE__)
    if (const char* home = std::getenv("HOME"); home && *home) return (fs::path(home) / "Library" / "Application Support" / "VFXTool").string();
    return {};
#else
    if (const char* xdg = std::getenv("XDG_DATA_HOME"); xdg && *xdg) return (fs::path(xdg) / "vfxtool").string();
    if (const char* home = std::getenv("HOME"); home && *home) return (fs::path(home) / ".local" / "share" / "vfxtool").string();
    return {};
#endif
}

void Session::rescanAssets() {
    std::vector<AssetDefinition> found;
    json problems = json::array(), dirs = json::array();
    std::error_code ec;
    auto scanDir = [&](const fs::path& dir, const char* source) {
        if (dir.empty()) return;
        const bool exists = fs::is_directory(dir, ec);
        dirs.push_back({{"source", source}, {"path", dir.string()}, {"exists", exists}});
        if (!exists) return;
        std::vector<fs::path> files;
        for (const auto& entry : fs::directory_iterator(dir, ec))
            if (entry.path().extension() == ".vfxasset") files.push_back(entry.path());
        std::sort(files.begin(), files.end());
        for (const fs::path& f : files) {
            try {
                json def = readAssetFile(f);
                AssetDefinition d;
                d.name = def["name"].get<std::string>();
                d.source = source;
                d.path = f.lexically_normal().string();
                d.def = std::move(def);
                found.push_back(std::move(d));
            } catch (const std::exception& e) {
                problems.push_back({{"path", f.string()}, {"error", e.what()}});
            }
        }
    };
    if (!projectPath_.empty()) scanDir(fs::path(projectPath_).parent_path() / "assets", "project");
    if (const char* env = std::getenv("VFXTOOL_ASSET_PATH"); env && *env) {
#if defined(_WIN32)
        const char sep = ';';
#else
        const char sep = ':';
#endif
        std::stringstream ss(env);
        std::string part;
        while (std::getline(ss, part, sep))
            if (!part.empty()) scanDir(fs::path(part), "env");
    }
    scanDir(userAssetDir(), "user");
    for (const EmbeddedAsset* e = kEmbeddedAssets; e->name; ++e) {
        try {
            json def = parseAssetText(std::string((const char*)e->data, e->size));
            AssetDefinition d;
            d.name = def["name"].get<std::string>();
            d.source = "builtin";
            d.def = std::move(def);
            found.push_back(std::move(d));
        } catch (const std::exception& ex) {
            problems.push_back({{"path", std::string("builtin:") + e->name}, {"error", ex.what()}});
        }
    }
    // Definitions can use each other, so the complete check runs against the assembled library. One that
    // fails is taken out (a definition of lower priority with the same name then gets its turn).
    for (int round = 0; round < 64; ++round) {
        AssetLibrary::instance().replace(found);
        std::vector<size_t> bad;
        std::set<std::string> seen;
        for (size_t k = 0; k < found.size(); ++k) {
            if (!seen.insert(found[k].name).second) continue; // shadowed
            try {
                validateAssetDefinition(found[k].def);
            } catch (const std::exception& e) {
                problems.push_back({{"path", found[k].path.empty() ? "builtin:" + found[k].name : found[k].path}, {"error", e.what()}});
                bad.push_back(k);
            }
        }
        if (bad.empty()) break;
        for (auto it = bad.rbegin(); it != bad.rend(); ++it) found.erase(found.begin() + (std::ptrdiff_t)*it);
    }
    assetProblems_ = std::move(problems);
    assetDirectories_ = std::move(dirs);
}

// ---------------------------------------------------------------- discovery

namespace cmd {

void requireAssetType(const Graph& root, const std::string& type) {
    const std::string name = type.substr(std::min<size_t>(6, type.size()));
    if (choose(root, name).def) return;
    std::string near;
    int count = 0;
    for (const std::string& n : knownAssets(root)) {
        if (!name.empty() && n.find(name) == std::string::npos && name.find(n) == std::string::npos && n.compare(0, 3, name, 0, 3) != 0) continue;
        near += (near.empty() ? "" : ", ") + ("asset." + n);
        if (++count >= 8) break;
    }
    throw CommandError("unknown asset '" + type + "'" + (near.empty() ? "" : " (did you mean: " + near + "?)") +
                       ". Use list_assets to see the available assets; install_asset adds a .vfxasset file.");
}

json assetTypeJson(const Graph& root, const std::string& type) {
    requireAssetType(root, type);
    const std::string name = type.substr(6);
    const Chosen c = choose(root, name);
    Instance inst;
    instantiate(inst, name, *c.def, c.embedded ? &root.assets : nullptr);
    if (!inst.node) throw CommandError("asset." + name + " cannot be used: " + inst.error);
    json j = inst.node->def->toJson();
    j["asset"] = assetSummary(name, c);
    json promoted = json::array();
    for (size_t k = inst.node->baseParamCount; k < inst.node->def->params.size(); ++k) promoted.push_back(inst.node->def->params[k].name);
    j["asset"]["promoted_params"] = std::move(promoted);
    return j;
}

json assetTypeList(const Graph& root, bool) {
    json list = json::array();
    for (const std::string& name : knownAssets(root)) {
        const Chosen c = choose(root, name);
        Instance inst;
        instantiate(inst, name, *c.def, c.embedded ? &root.assets : nullptr);
        if (!inst.node) continue; // list_assets reports why
        json e;
        e["type"] = "asset." + name;
        e["label"] = inst.node->def->label;
        e["category"] = inst.node->def->category;
        e["description"] = inst.node->def->description;
        if (!inst.node->def->inputs.empty()) e["inputs"] = portList(inst.node->def->inputs);
        e["outputs"] = portList(inst.node->def->outputs);
        e["asset"] = true;
        list.push_back(std::move(e));
    }
    return list;
}

void registerAssetCommands(std::vector<CommandDef>& table) {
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
    add("save_asset", "Save a subnet as a reusable asset",
        "Writes a container (flow.subnet, flow.repeat, flow.foreach or an asset instance) to a .vfxasset file: its inner graph, ports and promoted "
        "parameters plus label, description, category and version. The asset then exists as node type asset.<name> in every project (create_node, "
        "edit_graph). The node becomes a locked instance of it, the project embeds the definition (so it opens without the file), and other locked "
        "instances of the same asset are updated. Saving under an existing name needs overwrite: true unless the node is an instance of that asset.",
        schema({{"node", nodeRef},
                {"name", sStr("Asset name: lower-case letters, digits, '_' (default: the instance's asset, else the node name).")},
                {"label", sStr("Human-readable name.")},
                {"description", sStr("What the asset does (shown by list_node_types).")},
                {"category", sStr("Menu path, e.g. \"Image/Generate\" (default Asset).")},
                {"version", sAny("Version string of the asset, e.g. \"1.1\" (default: unchanged, 1.0 for a new asset).")},
                {"scope", sEnum({"user", "project"}, "Where to save: the user's asset directory (default) or assets/ next to the project file.")},
                {"path", sStr("Write to this file instead (extension .vfxasset is added).")},
                {"overwrite", sBool("Replace an existing asset of that name.")}},
               {"node"}),
        false, false, false, cmdSaveAsset);
    add("list_assets", "List assets",
        "Lists the assets that can be created as nodes (asset.<name>): the asset library (project assets/, VFXTOOL_ASSET_PATH, the user directory, "
        "built-in) and the definitions embedded in this project, with ports, promoted parameters, instance count and status (in_sync, "
        "differs_from_library, not_in_library, not_used). Also returns the directories that are searched and files that could not be used.",
        schema({{"rescan", sBool("Read the asset directories again first (after adding files by hand).")}}), true, false, true, cmdListAssets);
    add("install_asset", "Install an asset file",
        "Checks a .vfxasset file (format, node types, no asset containing itself) and copies it into an asset directory, so asset.<name> can be "
        "created right away. Nothing is installed when the file is malformed; the error says why.",
        schema({{"path", sStr("The .vfxasset file to install.")},
                {"scope", sEnum({"user", "project"}, "Install for the user (default) or into assets/ next to the project file.")},
                {"overwrite", sBool("Replace an installed asset of the same name.")}},
               {"path"}),
        false, false, true, cmdInstallAsset);
    add("update_asset", "Update asset instances",
        "Projects keep working with the asset definitions they embed; nothing changes until this is called. It replaces the embedded definition "
        "of one asset ('name') or of all with the library's version and rebuilds the locked instances: promoted parameter values and connections "
        "that still match by name and type are kept, the rest is listed in 'dropped'. Unlocked instances are left alone and reported. With "
        "{node, revert: true} an unlocked instance returns to the embedded definition, discarding its edits.",
        schema({{"name", sStr("Asset to update (default: every asset whose library definition differs).")},
                {"node", sStr("With revert: the unlocked instance to return to its definition.")},
                {"revert", sBool("Discard the edits of the unlocked instance 'node'.")}}),
        false, false, true, cmdUpdateAsset);
    add("unlock_asset", "Make an asset instance editable",
        "Asset instances are locked: their inner graph follows the asset definition and can only be inspected. Unlocking gives this one instance "
        "its own editable copy (other instances are unaffected). Afterwards save_asset writes the changes back to the asset, or "
        "update_asset {node, revert: true} discards them.",
        schema({{"node", nodeRef}}, {"node"}), false, false, true, cmdUnlockAsset);
}

} // namespace cmd
} // namespace vfx

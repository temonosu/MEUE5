// Digital assets: saving, the asset library, embedding in projects, locking, updating, hostile files,
// built-in assets and the recipes that use them. Requirement IDs refer to
// docs/spec/16-subnets-assets-loops.md §4.
#include "session_test_util.h"

#include "core/image.h"

#include <chrono>
#include <cmath>
#include <functional>
#include <set>

using namespace vfx;
using namespace sessiontest;

namespace {

json link(const std::string& node, const std::string& output) { return json::array({{{"node", node}, {"output", output}}}); }

// image -> blur1 (radius = amount * factor) -> result, with one promoted parameter `amount`.
json simpleDef(const std::string& name, const std::string& description, double amount = 3.0, double factor = 1.0) {
    const std::string radius = factor == 1.0 ? "ch(\"../amount\")" : "ch(\"../amount\") * " + std::to_string(factor);
    return {{"vfxtool", "asset"},
            {"version", 1},
            {"name", name},
            {"label", "Label of " + name},
            {"category", "Test/Filter"},
            {"description", description},
            {"asset_version", "1.0"},
            {"kind", "flow.subnet"},
            {"params", {{"amount", amount}}},
            {"interface", {{"params", json::array({{{"name", "amount"}, {"type", "float"}, {"default", amount}, {"min", 0}, {"max", 64}, {"help", "Blur radius in pixels."}}})}}},
            {"subgraph",
             {{"display_node", "result"},
              {"nodes", json::array({
                            {{"id", 1}, {"name", "image"}, {"type", "flow.input_image"}, {"pos", json::array({0, 0})}, {"params", json::object()}, {"inputs", json::object()}},
                            {{"id", 2}, {"name", "blur1"}, {"type", "img.blur"}, {"pos", json::array({200, 0})}, {"params", {{"radius", {{"expr", radius}}}}}, {"inputs", {{"image", link("image", "image")}}}},
                            {{"id", 3}, {"name", "result"}, {"type", "flow.output_image"}, {"pos", json::array({400, 0})}, {"params", json::object()}, {"inputs", {{"image", link("blur1", "image")}}}},
                        })}}},
            {"assets", json::object()}};
}

// A definition whose inside is one instance of another asset.
json wrapperDef(const std::string& name, const std::string& uses) {
    json d = simpleDef(name, "Wraps asset." + uses + " for the tests.");
    d["params"] = json::object();
    d["interface"] = {{"params", json::array()}};
    d["subgraph"]["nodes"][1] = {{"id", 2}, {"name", "blur1"}, {"type", "asset." + uses}, {"pos", json::array({200, 0})}, {"params", json::object()}, {"inputs", {{"image", link("image", "image")}}}};
    d["subgraph"]["nodes"][2]["inputs"]["image"] = link("blur1", "result");
    return d;
}

void addNoise(Session& s) { run(s, "create_node", {{"type", "img.noise"}, {"name", "noise1"}, {"params", {{"width", 48}, {"height", 48}, {"scale", 4}}}}); }

json assetEntry(Session& s, const std::string& name, bool rescan = false) {
    const json list = run(s, "list_assets", {{"rescan", rescan}});
    for (const json& e : list["assets"])
        if (e["name"] == name) return e;
    return nullptr;
}

std::set<std::string> libraryNames() {
    std::set<std::string> names;
    for (const auto& d : AssetLibrary::instance().all()) names.insert(d->name + "@" + d->source);
    return names;
}

// Largest difference across the tile border relative to the typical difference between neighbours
// (about 1 for a seamless image).
float seamRatio(const Image& img) {
    double edge = 0, inner = 0;
    size_t ne = 0, ni = 0;
    for (int y = 0; y < img.height; ++y) {
        edge += std::abs(img.at(0, y).x - img.at(img.width - 1, y).x);
        ++ne;
        for (int x = 1; x < img.width; ++x) {
            inner += std::abs(img.at(x, y).x - img.at(x - 1, y).x);
            ++ni;
        }
    }
    for (int x = 0; x < img.width; ++x) {
        edge += std::abs(img.at(x, 0).x - img.at(x, img.height - 1).x);
        ++ne;
        for (int y = 1; y < img.height; ++y) {
            inner += std::abs(img.at(x, y).x - img.at(x, y - 1).x);
            ++ni;
        }
    }
    const double e = ne ? edge / (double)ne : 0, i = ni ? inner / (double)ni : 0;
    return i > 1e-9 ? (float)(e / i) : (e > 1e-9 ? 1e9f : 1.0f);
}

// Every node of the project, containers included (locked ones too: their inside cooks all the same).
void forEachNodeDeep(Graph& g, const std::function<void(Node&)>& fn) {
    for (const auto& n : g.nodes()) {
        fn(*n);
        if (n->sub) forEachNodeDeep(*n->sub, fn);
    }
}

} // namespace

TEST_CASE("REQ-ASSET-001: save_asset writes a container to a .vfxasset file that reads back the same") {
    AssetEnv env("save");
    CwdGuard cwd;
    Session s;
    addNoise(s);
    run(s, "edit_graph", {{"operations", json::array({
                                              {{"op", "create"}, {"type", "img.blur"}, {"name", "blur1"}, {"inputs", {{"image", "noise1"}}}, {"params", {{"radius", 3}}}},
                                              {{"op", "create"}, {"type", "img.levels"}, {"name", "lev"}, {"inputs", {{"image", "blur1"}}}, {"params", {{"gamma", 1.4}}}},
                                              {{"op", "create"}, {"type", "img.invert"}, {"name", "after"}, {"inputs", {{"image", "lev"}}}, {"display", true}},
                                              {{"op", "collapse"}, {"nodes", json::array({"blur1", "lev"})}, {"name", "soft"}},
                                              {{"op", "promote"}, {"node", "soft/blur1"}, {"param", "radius"}, {"name", "amount"}},
                                              {{"op", "promote"}, {"node", "soft/lev"}, {"param", "gamma"}},
                                          })}});
    const json result = outputOf(s, "after");

    // What cannot be saved.
    CHECK(has(errorOf(s, "save_asset", {{"node", "noise1"}, {"name", "x"}}), "not a subnet"));
    std::string e = errorOf(s, "save_asset", {{"node", "soft"}, {"name", "Bad Name"}});
    CHECK(has(e, "invalid asset name"));
    CHECK(has(e, "lower-case"));
    e = errorOf(s, "save_asset", {{"node", "soft"}, {"name", "soft_t"}, {"scope", "project"}});
    CHECK(has(e, "save_project"));
    CHECK(has(errorOf(s, "save_asset", {{"node", "soft"}, {"name", "soft_t"}, {"scope", "everywhere"}}), "scope"));
    CHECK(!fs::exists(env.assets() / "soft_t.vfxasset"));

    json r = run(s, "save_asset", {{"node", "soft"}, {"name", "soft_t"}, {"label", "Soft T"}, {"description", "Blurs and regrades an image."}, {"category", "Test/Filter"}, {"version", "2.1"}});
    CHECK(r["asset"] == "soft_t");
    CHECK(r["type"] == "asset.soft_t");
    CHECK(r["scope"] == "user");
    CHECK(r["instances_updated"] == 0);
    const fs::path file = env.assets() / "soft_t.vfxasset";
    CHECK(fs::equivalent(r["path"].get<std::string>(), file));
    const json def = json::parse(readText(file));
    CHECK(def["vfxtool"] == "asset");
    CHECK(def["version"] == 1);
    CHECK(def["name"] == "soft_t");
    CHECK(def["label"] == "Soft T");
    CHECK(def["description"] == "Blurs and regrades an image.");
    CHECK(def["category"] == "Test/Filter");
    CHECK(def["asset_version"] == "2.1");
    CHECK(def["kind"] == "flow.subnet");
    REQUIRE(def["interface"]["params"].size() == 2);
    CHECK(def["interface"]["params"][0]["name"] == "amount");
    CHECK(def["interface"]["params"][0]["default"] == 3.0); // the value at the time of saving is the default
    CHECK(def["interface"]["params"][1]["default"] == 1.4);
    CHECK(def["subgraph"]["nodes"].size() == 4);
    // The node is now a locked instance and the project embeds the definition; nothing changed in the result.
    const json node = run(s, "get_graph", {{"nodes", json::array({"soft"})}})["nodes"][0];
    CHECK(node["type"] == "asset.soft_t");
    CHECK(node["subnet"]["asset"] == "soft_t");
    CHECK(node["subnet"]["locked"] == true);
    CHECK(s.graph().assets.count("soft_t") == 1);
    CHECK(outputOf(s, "after") == result);
    CHECK(assetEntry(s, "soft_t")["status"] == "in_sync");

    // Reading it back in another session: same interface, same result.
    {
        Session s2;
        const json t = run(s2, "describe_node_type", {{"type", "asset.soft_t"}})["types"][0];
        CHECK(t["label"] == "Soft T");
        CHECK(t["category"] == "Test/Filter");
        CHECK(t["description"] == "Blurs and regrades an image.");
        REQUIRE(t["inputs"].size() == 1);
        CHECK(t["inputs"][0]["data"] == "image");
        CHECK(t["outputs"].size() == 1);
        REQUIRE(t["params"].size() == 2);
        CHECK(t["params"][0]["name"] == "amount");
        CHECK(t["params"][0]["default"] == 3.0);
        CHECK(t["params"][0]["hard_min"] == true);
        CHECK(t["asset"]["version"] == "2.1");
        CHECK(t["asset"]["source"] == "user");
        addNoise(s2);
        run(s2, "create_node", {{"type", "asset.soft_t"}, {"name", "soft"}, {"inputs", {{"0", "noise1"}}}});
        run(s2, "create_node", {{"type", "img.invert"}, {"name", "after"}, {"inputs", {{"image", "soft"}}}});
        CHECK(outputOf(s2, "after") == result);
        CHECK(run(s2, "get_graph", {{"nodes", json::array({"soft"})}})["nodes"][0].value("params", json::object()).empty()); // all at their defaults
    }

    // A loop saves as an asset too.
    run(s, "edit_graph", {{"operations", json::array({
                                              {{"op", "create"}, {"type", "img.blur"}, {"name", "pass"}, {"inputs", {{"image", "noise1"}}}, {"params", {{"radius", 1}}}},
                                              {{"op", "collapse"}, {"nodes", json::array({"pass"})}, {"name", "again"}, {"type", "flow.repeat"}},
                                              {{"op", "set_params"}, {"node", "again"}, {"params", {{"iterations", 3}}}},
                                          })}});
    const json looped = outputOf(s, "again");
    r = run(s, "save_asset", {{"node", "again"}, {"name", "loop_t"}});
    CHECK(json::parse(readText(env.assets() / "loop_t.vfxasset"))["kind"] == "flow.repeat");
    CHECK(outputOf(s, "again") == looped);
    {
        Session s2;
        addNoise(s2);
        const json inst = run(s2, "create_node", {{"type", "asset.loop_t"}, {"name", "again"}, {"inputs", {{"0", "noise1"}}}});
        CHECK(inst["subnet"]["kind"] == "flow.repeat");
        CHECK(s2.graph().resolve("again").param("iterations").v[0] == 3.0);
        CHECK(outputOf(s2, "again") == looped);
    }

    // An existing asset is only replaced on request (or from one of its own instances).
    run(s, "edit_graph", {{"operations", json::array({
                                              {{"op", "create"}, {"type", "img.invert"}, {"name", "inv"}, {"inputs", {{"image", "noise1"}}}},
                                              {{"op", "collapse"}, {"nodes", json::array({"inv"})}, {"name", "other"}},
                                          })}});
    e = errorOf(s, "save_asset", {{"node", "other"}, {"name", "soft_t"}});
    CHECK(has(e, "already exists"));
    CHECK(has(e, "overwrite"));
    CHECK(json::parse(readText(file))["description"] == "Blurs and regrades an image.");
    CHECK_NOTHROW(run(s, "save_asset", {{"node", "soft"}})); // from its own instance: no overwrite needed, the name is implied
    CHECK(json::parse(readText(file))["asset_version"] == "2.1");
    CHECK(json::parse(readText(file))["label"] == "Soft T");

    // Other destinations: next to the project, or any path.
    const fs::path dir = tempDir("save_proj");
    run(s, "save_project", {{"path", (dir / "p.vfxproj").string()}});
    r = run(s, "save_asset", {{"node", "other"}, {"name", "proj_t"}, {"scope", "project"}});
    CHECK(fs::exists(dir / "assets" / "proj_t.vfxasset"));
    CHECK(assetEntry(s, "proj_t")["source"] == "project");
    run(s, "edit_graph", {{"operations", json::array({
                                              {{"op", "create"}, {"type", "img.invert"}, {"name", "inv3"}, {"inputs", {{"image", "noise1"}}}},
                                              {{"op", "collapse"}, {"nodes", json::array({"inv3"})}, {"name", "third"}},
                                          })}});
    r = run(s, "save_asset", {{"node", "third"}, {"name", "path_t"}, {"path", (dir / "elsewhere" / "mine").string()}});
    CHECK(fs::exists(dir / "elsewhere" / "mine.vfxasset"));
    CHECK(r["scope"] == "path");
    CHECK(r.contains("note")); // not in an asset directory: the project's embedded copy is what counts
    CHECK(assetEntry(s, "path_t")["status"] == "not_in_library");
    CHECK(outputOf(s, "third")["type"] == "image");
}

TEST_CASE("REQ-ASSET-002: the asset library reads four places and offers the assets as node types") {
    AssetEnv env("lib");
    CwdGuard cwd;
    const fs::path proj = tempDir("lib_proj"), envDir = tempDir("lib_env"), envDir2 = tempDir("lib_env2");
    writeText(env.assets() / "prio.vfxasset", simpleDef("prio", "prio from the user directory").dump());
    writeText(env.assets() / "only_user.vfxasset", simpleDef("only_user", "only in the user directory", 2).dump());
    writeText(envDir / "prio.vfxasset", simpleDef("prio", "prio from the environment path").dump());
    writeText(envDir2 / "only_env.vfxasset", simpleDef("only_env", "only in the second environment directory").dump());
#if defined(_WIN32)
    setEnv("VFXTOOL_ASSET_PATH", envDir.string() + ";" + envDir2.string());
#else
    setEnv("VFXTOOL_ASSET_PATH", envDir.string() + ":" + envDir2.string());
#endif
    Session s;
    CHECK(assetEntry(s, "only_user")["source"] == "user");
    CHECK(assetEntry(s, "only_env")["source"] == "env");
    CHECK(assetEntry(s, "prio")["source"] == "env"); // the environment path wins over the user directory
    CHECK(assetEntry(s, "prio")["description"] == "prio from the environment path");
    CHECK(assetEntry(s, "wispy_noise")["source"] == "builtin");
    CHECK(!assetEntry(s, "wispy_noise").contains("path"));
    // A user file shadows the built-in asset of the same name.
    writeText(env.assets() / "wispy_noise.vfxasset", simpleDef("wispy_noise", "a user asset with the name of a built-in one").dump());
    CHECK(assetEntry(s, "wispy_noise", true)["source"] == "user");
    fs::remove(env.assets() / "wispy_noise.vfxasset");
    CHECK(assetEntry(s, "wispy_noise", true)["source"] == "builtin");
    // The project's assets/ directory wins over everything.
    run(s, "save_project", {{"path", (proj / "p.vfxproj").string()}});
    writeText(proj / "assets" / "prio.vfxasset", simpleDef("prio", "prio from the project").dump());
    const json prio = assetEntry(s, "prio", true);
    CHECK(prio["source"] == "project");
    CHECK(prio["description"] == "prio from the project");
    CHECK(prio["type"] == "asset.prio");
    CHECK(prio["inputs"] == "image:image");
    CHECK(prio["outputs"] == "result:image");
    CHECK(prio["params"] == json::array({"amount"}));
    CHECK(prio["status"] == "not_used");
    const json list = run(s, "list_assets");
    std::vector<std::string> sources;
    for (const json& d : list["directories"]) sources.push_back(d["source"].get<std::string>());
    CHECK(sources == std::vector<std::string>({"project", "env", "env", "user"}));
    CHECK(list["problems"].empty());
    CHECK(list["count"] == list["assets"].size());

    // Assets are node types for the discovery commands ...
    json types = run(s, "list_node_types", {{"category", "asset"}})["types"];
    CHECK(types.size() == list["assets"].size());
    for (const json& t : types) CHECK(t["type"].get<std::string>().rfind("asset.", 0) == 0);
    types = run(s, "list_node_types", {{"search", "prio from the project"}})["types"];
    REQUIRE(types.size() == 1);
    CHECK(types[0]["type"] == "asset.prio");
    CHECK(types[0]["category"] == "Test/Filter");
    CHECK(types[0]["inputs"] == "image:image");
    CHECK(run(s, "list_node_types", {{"category", "Test/Filter"}})["types"].size() == 3);
    const json all = run(s, "list_node_types")["types"];
    CHECK(all.size() == NodeRegistry::instance().all().size() + list["assets"].size());
    const json t = run(s, "describe_node_type", {{"types", json::array({"asset.prio", "img.blur"})}})["types"];
    REQUIRE(t.size() == 2);
    CHECK(t[0]["type"] == "asset.prio");
    CHECK(t[0]["inputs"][0]["name"] == "image");
    CHECK(t[0]["outputs"][0]["name"] == "result");
    CHECK(t[0]["params"][0]["name"] == "amount");
    CHECK(t[0]["params"][0]["help"] == "Blur radius in pixels.");
    CHECK(t[0]["asset"]["source"] == "project");
    CHECK(t[0]["asset"]["promoted_params"] == json::array({"amount"}));
    CHECK(t[1]["type"] == "img.blur");
    CHECK(NodeRegistry::instance().find("asset.prio") == nullptr); // assets are not registered C++ node types

    // ... and are created like any node.
    addNoise(s);
    const json p1 = run(s, "create_node", {{"type", "asset.prio"}, {"name", "p1"}, {"inputs", {{"image", "noise1"}}}, {"params", {{"amount", 5}}}});
    CHECK(p1["type"] == "asset.prio");
    CHECK(p1["subnet"]["asset"] == "prio");
    CHECK(p1["subnet"]["locked"] == true);
    CHECK(p1["params"]["amount"] == 5.0);
    run(s, "edit_graph", {{"operations", json::array({{{"op", "create"}, {"type", "asset.only_env"}, {"name", "p2"}, {"inputs", {{"image", "p1"}}}}})}});
    const Node& p2 = s.graph().resolve("p2");
    CHECK(p2.def->name == "asset.only_env");
    CHECK(p2.def->inputs.size() == 1);
    CHECK(p2.param("amount").v[0] == 3.0);
    CHECK(outputOf(s, "p2")["type"] == "image");
    CHECK(assetEntry(s, "prio")["status"] == "in_sync");
    CHECK(assetEntry(s, "prio")["instances"] == 1);

    // Unknown assets: close names and where to look.
    std::string e = errorOf(s, "create_node", {{"type", "asset.wispy"}});
    CHECK(has(e, "asset.wispy_noise"));
    CHECK(has(e, "list_assets"));
    e = errorOf(s, "describe_node_type", {{"type", "asset.nope_nope"}});
    CHECK(has(e, "unknown asset"));
    CHECK(has(e, "list_assets"));
    CHECK(has(errorOf(s, "edit_graph", {{"operations", json::array({{{"op", "create"}, {"type", "asset.priority"}}})}}), "asset.prio"));
}

TEST_CASE("REQ-ASSET-003: projects embed the asset definitions they use") {
    AssetEnv env("embed");
    CwdGuard cwd;
    const fs::path dir = tempDir("embed_proj");
    writeText(env.assets() / "inner_t.vfxasset", simpleDef("inner_t", "The inner asset of the embedding test.").dump());
    writeText(env.assets() / "outer_t.vfxasset", wrapperDef("outer_t", "inner_t").dump());
    json result, direct;
    {
        Session s;
        addNoise(s);
        run(s, "create_node", {{"type", "asset.outer_t"}, {"name", "wrap"}, {"inputs", {{"image", "noise1"}}}});
        // Using the outer asset embeds the asset inside it as well.
        CHECK(s.graph().assets.count("outer_t") == 1);
        CHECK(s.graph().assets.count("inner_t") == 1);
        run(s, "create_node", {{"type", "asset.inner_t"}, {"name", "plain"}, {"inputs", {{"image", "noise1"}}}, {"params", {{"amount", 7}}}});
        result = outputOf(s, "wrap");
        direct = outputOf(s, "plain");
        CHECK(result != direct);
        run(s, "save_project", {{"path", (dir / "p.vfxproj").string()}});
    }
    const json file = json::parse(readText(dir / "p.vfxproj"));
    CHECK(file["version"] == kProjectFormatVersion);
    REQUIRE(file.contains("assets"));
    CHECK(file["assets"].contains("inner_t"));
    CHECK(file["assets"].contains("outer_t"));
    CHECK(!file["assets"]["outer_t"].contains("assets")); // one definition per name, kept at the top
    for (const json& n : file["nodes"])
        if (n["type"].get<std::string>().rfind("asset.", 0) == 0) {
            CHECK(!n.contains("subgraph")); // locked instances are stored as a reference
            CHECK(!n.contains("unlocked"));
        }

    // Without the asset files the project opens and cooks to the same result.
    fs::remove(env.assets() / "inner_t.vfxasset");
    fs::remove(env.assets() / "outer_t.vfxasset");
    {
        Session s;
        CHECK(AssetLibrary::instance().find("inner_t") == nullptr);
        run(s, "open_project", {{"path", (dir / "p.vfxproj").string()}});
        CHECK(outputOf(s, "wrap") == result);
        CHECK(outputOf(s, "plain") == direct);
        CHECK(outputOf(s, "wrap/blur1/blur1")["type"] == "image"); // the inside of the inside is there
        CHECK(assetEntry(s, "inner_t")["status"] == "not_in_library");
        CHECK(assetEntry(s, "inner_t")["instances"] == 1); // `plain`; the one inside the locked wrapper belongs to that asset
        // New instances come from the embedded definition.
        CHECK_NOTHROW(run(s, "create_node", {{"type", "asset.inner_t"}, {"name", "more"}, {"inputs", {{"image", "noise1"}}}}));
        // An unlocked instance is stored with its own inside.
        run(s, "unlock_asset", {{"node", "more"}});
        run(s, "save_project");
        const json again = json::parse(readText(dir / "p.vfxproj"));
        for (const json& n : again["nodes"])
            if (n["name"] == "more") {
                CHECK(n["unlocked"] == true);
                CHECK(n["subgraph"]["nodes"].size() == 3);
            }
        // Definitions nobody uses any more are not written.
        run(s, "delete_nodes", {{"nodes", json::array({"plain", "more", "wrap"})}});
        run(s, "save_project");
        const json empty = json::parse(readText(dir / "p.vfxproj"));
        CHECK((!empty.contains("assets") || empty["assets"].empty()));
        run(s, "undo"); // ... but the session still has them: undo brings the instances back
        CHECK(outputOf(s, "wrap") == result);
    }
}

TEST_CASE("REQ-ASSET-004: asset instances are locked until they are unlocked") {
    AssetEnv env("lock");
    writeText(env.assets() / "lock_t.vfxasset", simpleDef("lock_t", "The asset of the locking test.").dump());
    Session s;
    addNoise(s);
    run(s, "create_node", {{"type", "asset.lock_t"}, {"name", "i1"}, {"inputs", {{"image", "noise1"}}}});
    run(s, "create_node", {{"type", "asset.lock_t"}, {"name", "i2"}, {"inputs", {{"image", "noise1"}}}});
    const json original = outputOf(s, "i2");
    CHECK(outputOf(s, "i1") == original);

    // The inside can be looked at ...
    CHECK(run(s, "get_graph", {{"parent", "i1"}})["nodes"].size() == 3);
    CHECK(run(s, "get_graph", {{"parent", "i1"}}).contains("read_only"));
    CHECK(outputOf(s, "i1/blur1") == original);
    // ... but not changed, by any command ...
    const json before = s.graph().toJson(true);
    for (const auto& [command, args] : std::vector<std::pair<std::string, json>>{
             {"set_params", {{"node", "i1/blur1"}, {"params", {{"radius", 1}}}}},
             {"create_node", {{"parent", "i1"}, {"type", "img.invert"}}},
             {"delete_nodes", {{"nodes", json::array({"i1/blur1"})}}},
             {"disconnect", {{"to", "i1/result"}}},
             {"connect", {{"from", "i1/image"}, {"to", "i1/result"}}},
             {"update_node", {{"node", "i1/blur1"}, {"bypass", true}}},
             {"layout_graph", {{"parent", "i1"}}},
             {"promote_param", {{"node", "i1/blur1"}, {"param", "wrap"}}},
             {"edit_interface", {{"node", "i1"}, {"remove", json::array({"amount"})}}},
             {"collapse_nodes", {{"nodes", json::array({"i1/blur1"})}}},
         }) {
        CAPTURE(command);
        const std::string e = errorOf(s, command, args);
        CHECK(has(e, "locked instance of asset.lock_t"));
        CHECK(has(e, "unlock_asset"));
    }
    CHECK(s.graph().toJson(true) == before);
    // ... nor through the graph itself (what the GUI would call).
    Node& i1 = s.graph().resolve("i1");
    Graph& in = *i1.sub;
    const NodeId blur = in.findByName("blur1")->id, out = in.findByName("result")->id;
    CHECK(Session::isReadOnly(in));
    CHECK(!Session::isReadOnly(s.graph()));
    CHECK_THROWS_AS(in.setParam(blur, "radius", json(1)), GraphError);
    CHECK_THROWS_AS(in.addNode("img.invert"), GraphError);
    CHECK_THROWS_AS(in.removeNode(blur), GraphError);
    CHECK_THROWS_AS(in.rename(blur, "other"), GraphError);
    CHECK_THROWS_AS(in.disconnect(out, 0), GraphError);
    CHECK_THROWS_AS(in.connect(in.findByName("image")->id, 0, out, 0), GraphError);
    CHECK_THROWS_AS(s.graph().setInterfaceParams(i1.id, {}), GraphError);
    CHECK(s.graph().toJson(true) == before);
    // The instance's own parameters and connections are free.
    run(s, "set_params", {{"node", "i1"}, {"params", {{"amount", 6}}}});
    CHECK(outputOf(s, "i1") != original);
    run(s, "set_params", {{"node", "i1"}, {"params", {{"amount", 3}}}});

    // Unlocked: this instance has its own inside.
    json r = run(s, "unlock_asset", {{"node", "i1"}});
    CHECK(r["subnet"]["locked"] == false);
    CHECK(r["subnet"]["asset"] == "lock_t");
    const size_t history = s.undoCount();
    CHECK_NOTHROW(run(s, "unlock_asset", {{"node", "i1"}})); // again: nothing to do
    CHECK(s.undoCount() == history);
    CHECK(has(errorOf(s, "unlock_asset", {{"node", "noise1"}}), "not an asset instance"));
    run(s, "edit_graph", {{"operations", json::array({
                                              {{"op", "create"}, {"parent", "i1"}, {"type", "img.invert"}, {"name", "flip"}, {"inputs", {{"image", "blur1"}}}},
                                              {{"op", "connect"}, {"from", "i1/flip"}, {"to", "i1/result"}},
                                          })}});
    const json edited = outputOf(s, "i1");
    CHECK(edited != original);
    CHECK(outputOf(s, "i2") == original); // the other instance is untouched
    CHECK(run(s, "get_graph", {{"parent", "i2"}})["nodes"].size() == 3);

    // Saving writes the edit back: this node is locked again and every other locked instance follows.
    r = run(s, "save_asset", {{"node", "i1"}});
    CHECK(r["asset"] == "lock_t");
    CHECK(r["instances_updated"] == 1);
    CHECK(run(s, "get_graph", {{"nodes", json::array({"i1"})}})["nodes"][0]["subnet"]["locked"] == true);
    CHECK(outputOf(s, "i1") == edited);
    CHECK(outputOf(s, "i2") == edited);
    CHECK(run(s, "get_graph", {{"parent", "i2"}})["nodes"].size() == 4);
    CHECK(json::parse(readText(env.assets() / "lock_t.vfxasset"))["subgraph"]["nodes"].size() == 4);
    run(s, "undo"); // the project goes back; the file on disk is not part of the undo history
    CHECK(outputOf(s, "i2") == original);
    CHECK(assetEntry(s, "lock_t")["status"] == "differs_from_library");
}

TEST_CASE("REQ-ASSET-005: update_asset adopts a newer library definition on request") {
    AssetEnv env("update");
    const fs::path file = env.assets() / "upd_t.vfxasset";
    writeText(file, simpleDef("upd_t", "Version one of the update test asset.").dump());
    Session s;
    addNoise(s);
    run(s, "create_node", {{"type", "asset.upd_t"}, {"name", "i1"}, {"inputs", {{"image", "noise1"}}}, {"params", {{"amount", 6}}}});
    run(s, "create_node", {{"type", "asset.upd_t"}, {"name", "i2"}, {"inputs", {{"image", "noise1"}}}});
    run(s, "create_node", {{"type", "img.invert"}, {"name", "after"}, {"inputs", {{"image", "i1"}}}});
    const json v1 = outputOf(s, "after"), v1b = outputOf(s, "i2");
    json u = run(s, "update_asset");
    CHECK(u["updated"].empty());
    CHECK(u["unchanged"] == json::array({"upd_t"}));

    // The library gets a new version: nothing changes until update_asset is called.
    json def2 = simpleDef("upd_t", "Version two of the update test asset.", 3.0, 2.0);
    def2["asset_version"] = "2.0";
    def2["interface"]["params"].push_back({{"name", "extra"}, {"type", "float"}, {"default", 1.0}});
    writeText(file, def2.dump());
    CHECK(assetEntry(s, "upd_t", true)["status"] == "differs_from_library");
    CHECK(assetEntry(s, "upd_t")["version"] == "1.0"); // what the project uses
    CHECK(outputOf(s, "after") == v1);
    const json before = s.graph().toJson(true);
    u = run(s, "update_asset", {{"name", "upd_t"}});
    REQUIRE(u["updated"].size() == 1);
    CHECK(u["updated"][0]["asset"] == "upd_t");
    CHECK(u["updated"][0]["from_version"] == "1.0");
    CHECK(u["updated"][0]["to_version"] == "2.0");
    CHECK(u["updated"][0]["instances"] == 2);
    CHECK(u["dropped"].empty());
    CHECK(u["unlocked"].empty());
    CHECK(outputOf(s, "after") != v1);
    CHECK(outputOf(s, "i2") != v1b);
    const Node& i1 = s.graph().resolve("i1");
    CHECK(i1.param("amount").v[0] == 6.0);                              // values that still match are kept
    CHECK(i1.def->paramIndex("extra") >= 0);                            // the new parameter is there
    CHECK(i1.inputs[0][0].node == s.graph().resolve("noise1").id);      // connections too
    CHECK(s.graph().resolve("after").inputs[0][0].node == i1.id);
    CHECK(i1.locked);
    CHECK(assetEntry(s, "upd_t")["status"] == "in_sync");
    run(s, "undo");
    CHECK(s.graph().toJson(true) == before);
    CHECK(outputOf(s, "after") == v1);
    run(s, "redo");

    // What no longer matches is reported: a renamed parameter and renamed ports.
    json def3 = def2;
    def3["asset_version"] = "3.0";
    def3["interface"]["params"][0]["name"] = "strength";
    def3["params"] = {{"strength", 3.0}};
    def3["subgraph"]["nodes"][0]["name"] = "source";
    def3["subgraph"]["nodes"][1]["params"]["radius"]["expr"] = "ch(\"../strength\")";
    def3["subgraph"]["nodes"][1]["inputs"]["image"] = link("source", "image");
    def3["subgraph"]["nodes"][2]["name"] = "out";
    def3["subgraph"]["display_node"] = "out";
    writeText(file, def3.dump());
    run(s, "list_assets", {{"rescan", true}});
    u = run(s, "update_asset");
    CHECK(u["updated"][0]["to_version"] == "3.0");
    std::string dropped = u["dropped"].dump();
    CHECK(has(dropped, "parameter 'amount'"));
    CHECK(has(dropped, "input 'image'"));
    CHECK(has(dropped, "output 'result'"));
    CHECK(has(dropped, "\"node\":\"i1\""));
    CHECK(s.graph().resolve("i1").param("strength").v[0] == 3.0);
    CHECK(s.graph().resolve("i1").inputs[0].empty());
    CHECK(s.graph().resolve("after").inputs[0].empty());
    run(s, "connect", {{"from", "noise1"}, {"to", "i1"}});
    run(s, "connect", {{"from", "noise1"}, {"to", "i2"}});
    run(s, "connect", {{"from", "i1"}, {"to", "after"}});

    // Unlocked instances are left alone and reported; revert returns one to the definition.
    run(s, "unlock_asset", {{"node", "i2"}});
    run(s, "set_params", {{"node", "i2/blur1"}, {"params", {{"radius", 9}}}});
    const json mine = outputOf(s, "i2");
    json def4 = def3;
    def4["asset_version"] = "4.0";
    def4["subgraph"]["nodes"][1]["params"]["radius"]["expr"] = "ch(\"../strength\") + 1";
    writeText(file, def4.dump());
    run(s, "list_assets", {{"rescan", true}});
    u = run(s, "update_asset", {{"name", "upd_t"}});
    CHECK(u["updated"][0]["instances"] == 1);
    CHECK(u["unlocked"] == json::array({"i2"}));
    CHECK(outputOf(s, "i2") == mine);
    CHECK(has(errorOf(s, "update_asset", {{"node", "i2"}}), "revert"));
    u = run(s, "update_asset", {{"node", "i2"}, {"revert", true}});
    CHECK(u["updated"][0]["reverted"] == "i2");
    CHECK(s.graph().resolve("i2").locked);
    CHECK(outputOf(s, "i2") != mine);
    run(s, "set_params", {{"node", "i1"}, {"params", {{"strength", 3}}}});
    CHECK(outputOf(s, "i2") == outputOf(s, "i1")); // both are plain instances of version 4 now
    CHECK(has(errorOf(s, "update_asset", {{"name", "nope"}}), "does not use asset 'nope'"));
    CHECK(has(errorOf(s, "update_asset", {{"node", "noise1"}, {"revert", true}}), "not an asset instance"));
}

TEST_CASE("REQ-ASSET-006: a project whose asset is missing from the library keeps working") {
    AssetEnv env("missing");
    CwdGuard cwd;
    const fs::path dir = tempDir("missing_proj");
    writeText(env.assets() / "gone_t.vfxasset", simpleDef("gone_t", "An asset that disappears from the library.").dump());
    json result;
    {
        Session s;
        addNoise(s);
        run(s, "create_node", {{"type", "asset.gone_t"}, {"name", "g1"}, {"inputs", {{"image", "noise1"}}}, {"params", {{"amount", 5}}}});
        result = outputOf(s, "g1");
        run(s, "save_project", {{"path", (dir / "p.vfxproj").string()}});
    }
    fs::remove(env.assets() / "gone_t.vfxasset");
    Session s;
    run(s, "open_project", {{"path", (dir / "p.vfxproj").string()}});
    CHECK(outputOf(s, "g1") == result);
    const json entry = assetEntry(s, "gone_t");
    CHECK(entry["status"] == "not_in_library");
    CHECK(entry["source"] == "embedded");
    CHECK(entry["embedded"] == true);
    CHECK(has(entry["warning"].get<std::string>(), "embedded copy"));
    CHECK(has(entry["warning"].get<std::string>(), "save_asset"));
    // update_asset reports it and changes nothing.
    const json before = s.graph().toJson(true);
    const size_t history = s.undoCount();
    for (const json& args : {json::object(), json{{"name", "gone_t"}}}) {
        const json u = run(s, "update_asset", args);
        CHECK(u["not_in_library"] == json::array({"gone_t"}));
        CHECK(u["updated"].empty());
        CHECK(u.contains("note"));
    }
    CHECK(s.graph().toJson(true) == before);
    CHECK(s.undoCount() == history);
    CHECK_NOTHROW(run(s, "create_node", {{"type", "asset.gone_t"}, {"name", "g2"}, {"inputs", {{"image", "noise1"}}}}));
    run(s, "undo");
    // Saving it again puts it back into a library.
    run(s, "save_asset", {{"node", "g1"}});
    CHECK(assetEntry(s, "gone_t")["status"] == "in_sync");
    fs::remove(env.assets() / "gone_t.vfxasset");
    run(s, "undo");
    run(s, "list_assets", {{"rescan", true}});

    // A file that uses an asset nobody has: the load fails by name and the open project stays.
    const json ghost = {{"vfxtool", "project"},
                        {"version", kProjectFormatVersion},
                        {"settings", {{"name", "Ghost"}}},
                        {"nodes", json::array({{{"id", 1}, {"name", "x"}, {"type", "asset.ghost"}, {"pos", json::array({0, 0})}, {"params", json::object()}, {"inputs", json::object()}}})}};
    writeText(dir / "ghost.vfxproj", ghost.dump());
    const json open = s.graph().toJson(true);
    const std::string path = s.projectPath();
    const std::string e = errorOf(s, "open_project", {{"path", (dir / "ghost.vfxproj").string()}});
    CHECK(has(e, "asset.ghost"));
    CHECK(has(e, "'x'"));
    CHECK(s.graph().toJson(true) == open);
    CHECK(s.projectPath() == path);
    CHECK(outputOf(s, "g1") == result);
}

TEST_CASE("REQ-ASSET-007: hostile asset files give errors, never a crash, a hang or a half-installed asset") {
    AssetEnv env("hostile");
    const fs::path dir = tempDir("hostile_files");
    Session s;
    addNoise(s);
    const json project = s.graph().toJson(true);
    const std::set<std::string> library = libraryNames();

    json wrongKind = simpleDef("wrong_kind", "x");
    wrongKind["kind"] = "geo.box";
    json wrongFormat = simpleDef("wrong_format", "x");
    wrongFormat["vfxtool"] = "project";
    json tooNew = simpleDef("too_new", "x");
    tooNew["version"] = 99;
    json badName = simpleDef("ok", "x");
    badName["name"] = "Bad-Name";
    json noName = simpleDef("ok", "x");
    noName.erase("name");
    json unknownNode = simpleDef("unknown_node", "x");
    unknownNode["subgraph"]["nodes"][1]["type"] = "img.doesnotexist";
    json danglingLink = simpleDef("dangling", "x");
    danglingLink["subgraph"]["nodes"][2]["inputs"]["image"] = link("nowhere", "image");
    json cycle = simpleDef("cycle", "x");
    cycle["subgraph"]["nodes"][1]["inputs"]["image"] = link("blur1", "image");
    json badParamDef = simpleDef("bad_param", "x");
    badParamDef["interface"]["params"][0]["type"] = "quaternion";
    json notObject = json::array({1, 2, 3});
    json nodesNotArray = simpleDef("nodes_not_array", "x");
    nodesNotArray["subgraph"]["nodes"] = "none";
    json direct = wrapperDef("selfy", "selfy");
    json indirect = wrapperDef("ring_a", "ring_b");
    indirect["assets"] = {{"ring_b", wrapperDef("ring_b", "ring_a")}};
    indirect["assets"]["ring_b"].erase("assets");
    std::string deep;
    for (int k = 0; k < 129; ++k) deep += "[";
    for (int k = 0; k < 129; ++k) deep += "]";

    const std::vector<std::pair<std::string, std::string>> cases = {
        {"{ this is not json", "JSON"},
        {"", "JSON"},
        {notObject.dump(), "asset"},
        {wrongFormat.dump(), "asset"},
        {tooNew.dump(), "version"},
        {badName.dump(), "name"},
        {noName.dump(), "name"},
        {wrongKind.dump(), "geo.box"},
        {unknownNode.dump(), "img.doesnotexist"},
        {danglingLink.dump(), "nowhere"},
        {cycle.dump(), "blur1"},
        {badParamDef.dump(), "quaternion"},
        {nodesNotArray.dump(), "nodes"},
        {deep, "nested"},
        {direct.dump(), "contains itself"},
        {indirect.dump(), "contains itself"},
    };
    int index = 0;
    for (const auto& [text, expected] : cases) {
        CAPTURE(index);
        CAPTURE(expected);
        const fs::path file = dir / ("case" + std::to_string(index++) + ".vfxasset");
        writeText(file, text);
        const std::string e = errorOf(s, "install_asset", {{"path", file.string()}});
        CHECK(has(e, "cannot install"));
        CHECK(has(e, file.string()));
        CHECK(has(e, expected));
    }
    CHECK(has(errorOf(s, "install_asset", {{"path", dir.string()}}), "not a regular file"));
    CHECK(has(errorOf(s, "install_asset", {{"path", (dir / "missing.vfxasset").string()}}), "does not exist"));
    CHECK(has(errorOf(s, "install_asset"), "path"));
    {
        const fs::path huge = dir / "huge.vfxasset";
        writeText(huge, "{");
        std::error_code ec;
        fs::resize_file(huge, (64ull << 20) + 1, ec); // sparse: no 64 MB are written
        REQUIRE(!ec);
        CHECK(has(errorOf(s, "install_asset", {{"path", huge.string()}}), "too large"));
        fs::remove(huge, ec);
    }
    // Nothing was installed and nothing changed.
    CHECK(!fs::exists(env.assets()));
    CHECK(libraryNames() == library);
    CHECK(s.graph().toJson(true) == project);
    CHECK(run(s, "list_assets", {{"rescan", true}})["problems"].empty());

    // Broken files in a library directory are reported and do not get in the way of the good ones.
    writeText(env.assets() / "broken.vfxasset", "{ nope");
    writeText(env.assets() / "unknown_node.vfxasset", unknownNode.dump());
    writeText(env.assets() / "loop_a.vfxasset", wrapperDef("loop_a", "loop_b").dump());
    writeText(env.assets() / "loop_b.vfxasset", wrapperDef("loop_b", "loop_a").dump());
    writeText(env.assets() / "selfy.vfxasset", direct.dump());
    writeText(env.assets() / "needs_missing.vfxasset", wrapperDef("needs_missing", "not_there").dump());
    writeText(env.assets() / "good_t.vfxasset", simpleDef("good_t", "The one usable asset among broken files.").dump());
    writeText(env.assets() / "notes.txt", "not an asset");
    Session s2;
    const json list = run(s2, "list_assets");
    std::set<std::string> problems;
    for (const json& p : list["problems"]) {
        CHECK(!p["error"].get<std::string>().empty());
        problems.insert(fs::path(p["path"].get<std::string>()).filename().string());
    }
    CHECK(problems == std::set<std::string>({"broken.vfxasset", "unknown_node.vfxasset", "loop_a.vfxasset", "loop_b.vfxasset", "selfy.vfxasset", "needs_missing.vfxasset"}));
    CHECK(assetEntry(s2, "good_t")["source"] == "user");
    CHECK(assetEntry(s2, "wispy_noise")["source"] == "builtin");
    for (const char* name : {"loop_a", "loop_b", "selfy", "unknown_node", "needs_missing"}) {
        CAPTURE(name);
        CHECK(assetEntry(s2, name).is_null());
        CHECK(has(errorOf(s2, "create_node", {{"type", std::string("asset.") + name}}), "unknown asset"));
    }
    addNoise(s2);
    CHECK_NOTHROW(run(s2, "create_node", {{"type", "asset.good_t"}, {"name", "ok"}, {"inputs", {{"image", "noise1"}}}}));
    CHECK(outputOf(s2, "ok")["type"] == "image");

    // A project cannot smuggle a recursive definition in either.
    json recursive = {{"vfxtool", "project"},
                      {"version", kProjectFormatVersion},
                      {"settings", {{"name", "Recursive"}}},
                      {"assets", {{"ring_a", wrapperDef("ring_a", "ring_b")}, {"ring_b", wrapperDef("ring_b", "ring_a")}}},
                      {"nodes", json::array({{{"id", 1}, {"name", "x"}, {"type", "asset.ring_a"}, {"pos", json::array({0, 0})}, {"params", json::object()}, {"inputs", json::object()}}})}};
    writeText(dir / "recursive.vfxproj", recursive.dump());
    const json open = s2.graph().toJson(true);
    CHECK(has(errorOf(s2, "open_project", {{"path", (dir / "recursive.vfxproj").string()}}), "contains itself"));
    CHECK(s2.graph().toJson(true) == open);
    // Saving an asset that would contain itself is refused.
    run(s2, "unlock_asset", {{"node", "ok"}});
    run(s2, "create_node", {{"type", "flow.subnet"}, {"name", "holder"}});
    CHECK(has(errorOf(s2, "create_node", {{"parent", "holder"}, {"type", "asset.nope"}}), "unknown asset"));
    run(s2, "create_node", {{"parent", "holder"}, {"type", "asset.good_t"}, {"name", "inner"}});
    CHECK(has(errorOf(s2, "save_asset", {{"node", "holder"}, {"name", "good_t"}, {"overwrite", true}}), "cannot contain itself"));
}

TEST_CASE("REQ-ASSET-007: a small asset file whose nested instances multiply is refused quickly") {
    AssetEnv env("explode");
    const fs::path dir = tempDir("explode_files");
    // a0 holds 6 instances of a1, ... a7 a box: 4 KB of JSON, 1.7 million instances (it took 1.1 GB to install).
    const int depth = 8;
    auto def = [&](int k) {
        json nodes = json::array();
        if (k == depth - 1) {
            nodes.push_back({{"name", "b"}, {"type", "geo.box"}});
            nodes.push_back({{"name", "o"}, {"type", "flow.output_geo"}, {"inputs", {{"geometry", json::array({{{"node", "b"}, {"output", 0}}})}}}});
        } else {
            for (int i = 0; i < 6; ++i) nodes.push_back({{"name", "n" + std::to_string(i)}, {"type", "asset.a" + std::to_string(k + 1)}});
        }
        return json{{"vfxtool", "asset"}, {"version", 1}, {"name", "a" + std::to_string(k)}, {"kind", "flow.subnet"}, {"subgraph", {{"nodes", nodes}}}};
    };
    json top = def(0);
    top["assets"] = json::object();
    for (int k = 1; k < depth; ++k) top["assets"]["a" + std::to_string(k)] = def(k);
    writeText(dir / "explode.vfxasset", top.dump());
    Session s;
    const auto t0 = std::chrono::steady_clock::now();
    const std::string e = errorOf(s, "install_asset", {{"path", (dir / "explode.vfxasset").string()}});
    CHECK(has(e, "more than " + std::to_string(kMaxProjectNodes) + " nodes"));
    CHECK(has(e, "asset 'a0'"));
    CHECK(!fs::exists(env.assets() / "a0.vfxasset"));
    // Placed in the library directly, it is reported as a problem and the other assets still load.
    writeText(env.assets() / "a0.vfxasset", top.dump());
    Session s2;
    const json list = run(s2, "list_assets");
    CHECK(has(list.dump(), "more than " + std::to_string(kMaxProjectNodes) + " nodes"));
    CHECK(has(list.dump(), "wispy_noise"));
    fs::remove(env.assets() / "a0.vfxasset");
    CHECK(std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() < 20.0);
}

TEST_CASE("REQ-ASSET-008: install_asset checks a file and adds it to the library") {
    AssetEnv env("install");
    CwdGuard cwd;
    const fs::path src = tempDir("install_src");
    writeText(src / "downloaded.vfxasset", simpleDef("inst_t", "An asset somebody sent.").dump());
    Session s;
    CHECK(assetEntry(s, "inst_t").is_null());
    json r = run(s, "install_asset", {{"path", (src / "downloaded.vfxasset").string()}});
    CHECK(r["asset"] == "inst_t");
    CHECK(r["type"] == "asset.inst_t");
    CHECK(r["scope"] == "user");
    CHECK(fs::exists(env.assets() / "inst_t.vfxasset")); // stored under the asset's name
    CHECK(fs::equivalent(r["path"].get<std::string>(), env.assets() / "inst_t.vfxasset"));
    // Usable at once.
    addNoise(s);
    run(s, "create_node", {{"type", "asset.inst_t"}, {"name", "i1"}, {"inputs", {{"image", "noise1"}}}});
    const json v1 = outputOf(s, "i1");
    CHECK(v1["type"] == "image");
    CHECK(assetEntry(s, "inst_t")["source"] == "user");

    // The same name again needs overwrite.
    writeText(src / "newer.vfxasset", simpleDef("inst_t", "A newer file with the same asset name.", 3.0, 3.0).dump());
    const std::string e = errorOf(s, "install_asset", {{"path", (src / "newer.vfxasset").string()}});
    CHECK(has(e, "already installed"));
    CHECK(has(e, "overwrite"));
    CHECK(assetEntry(s, "inst_t")["description"] == "An asset somebody sent.");
    r = run(s, "install_asset", {{"path", (src / "newer.vfxasset").string()}, {"overwrite", true}});
    CHECK(has(r["project"].get<std::string>(), "update_asset")); // the open project still embeds the old one
    CHECK(json::parse(readText(env.assets() / "inst_t.vfxasset"))["description"] == "A newer file with the same asset name.");
    CHECK(outputOf(s, "i1") == v1);
    run(s, "update_asset", {{"name", "inst_t"}});
    CHECK(outputOf(s, "i1") != v1);
    // Installing the installed file itself is a no-op.
    CHECK_NOTHROW(run(s, "install_asset", {{"path", (env.assets() / "inst_t.vfxasset").string()}}));

    // Next to the project.
    CHECK(has(errorOf(s, "install_asset", {{"path", (src / "newer.vfxasset").string()}, {"scope", "project"}}), "save_project"));
    const fs::path proj = tempDir("install_proj");
    run(s, "save_project", {{"path", (proj / "p.vfxproj").string()}});
    r = run(s, "install_asset", {{"path", (src / "downloaded.vfxasset").string()}, {"scope", "project"}});
    CHECK(fs::exists(proj / "assets" / "inst_t.vfxasset"));
    CHECK(assetEntry(s, "inst_t")["source"] == "project");
    CHECK(has(errorOf(s, "install_asset", {{"path", (src / "downloaded.vfxasset").string()}, {"scope", "nowhere"}}), "scope"));
}

TEST_CASE("REQ-ASSET-009: the built-in assets are documented, cook cleanly and react to their parameters") {
    AssetEnv env("builtin");
    Session s;
    std::vector<std::string> builtin;
    for (const auto& d : AssetLibrary::instance().all())
        if (d->source == "builtin") builtin.push_back(d->name);
    REQUIRE(builtin.size() >= 3);
    for (const char* expected : {"wispy_noise", "radial_ring_mask", "scatter_copy", "erode_trail"})
        CHECK(std::find(builtin.begin(), builtin.end(), expected) != builtin.end());
    CHECK(run(s, "list_assets")["problems"].empty());

    run(s, "edit_graph", {{"operations", json::array({
                                              {{"op", "create"}, {"type", "img.shape"}, {"name", "dot"}, {"params", {{"width", 64}, {"height", 64}, {"size", json::array({0.1, 0.1})}}}},
                                              {{"op", "create"}, {"type", "geo.sphere"}, {"name", "ground"}, {"params", {{"rows", 6}, {"columns", 8}}}},
                                              {{"op", "create"}, {"type", "geo.box"}, {"name", "rock"}, {"params", {{"size", json::array({0.1, 0.3, 0.2})}}}},
                                          })}});
    const int rockPoints = outputOf(s, "rock")["points"].get<int>();
    for (const std::string& name : builtin) {
        CAPTURE(name);
        const std::string type = "asset." + name;
        const json t = run(s, "describe_node_type", {{"type", type}})["types"][0];
        CHECK(t["description"].get<std::string>().size() >= 20);
        CHECK(!t["category"].get<std::string>().empty());
        CHECK(t["category"] != "Asset"); // filed under a real category
        CHECK(!t["label"].get<std::string>().empty());
        CHECK(t["outputs"].size() >= 1);
        // An instance with its inputs wired to something of the right kind.
        json inputs = json::object();
        for (const json& in : t.value("inputs", json::array())) {
            const std::string port = in["name"].get<std::string>();
            inputs[port] = in["data"] == "image" ? "dot" : port == "surface" ? "ground" : "rock";
        }
        run(s, "create_node", {{"type", type}, {"name", name}, {"inputs", inputs}});
        const double frame = 5;
        const json base = outputOf(s, name, frame);
        // Clean cook: no error and no warning on the instance or on anything inside it.
        const Node& inst = s.graph().resolve(name);
        CHECK(s.nodeStatus(inst).value("error", std::string()).empty());
        CHECK(!s.nodeStatus(inst).contains("warnings"));
        for (const auto& inner : inst.sub->nodes()) {
            CAPTURE(inner->name);
            const json st = s.nodeStatus(*inner);
            CHECK(!st.contains("error"));
            CHECK(!st.contains("warnings"));
        }
        // Every promoted parameter has help and changes the result.
        const json promoted = t["asset"]["promoted_params"];
        CHECK(promoted.size() >= 3);
        for (const json& p : t["params"]) {
            const std::string pname = p["name"].get<std::string>();
            if (std::find(promoted.begin(), promoted.end(), pname) == promoted.end()) continue;
            CAPTURE(pname);
            CHECK(p["help"].get<std::string>().size() >= 10);
            CHECK(!p["label"].get<std::string>().empty());
            json other;
            if (p["type"] == "bool") other = !p["default"].get<bool>();
            else if (p["type"] == "int") other = p["default"].get<int>() == (int)p["max"].get<double>() ? p["default"].get<int>() - 1 : p["default"].get<int>() + 1;
            else if (p["type"] == "float") {
                const double def = p["default"].get<double>(), lo = p["min"].get<double>(), hi = p["max"].get<double>();
                other = def + (hi - def > def - lo ? (hi - def) * 0.5 : (lo - def) * 0.5);
            } else continue;
            if (pname == "size") other = 128;
            run(s, "set_params", {{"node", name}, {"params", {{pname, other}}}});
            CHECK(outputOf(s, name, frame) != base);
            run(s, "undo");
        }
        CHECK(outputOf(s, name, frame) == base);
    }

    // The image generators tile.
    for (const char* name : {"wispy_noise", "radial_ring_mask"}) {
        CAPTURE(name);
        const DataPtr data = s.cook(s.graph().resolve(name), 0, 0);
        REQUIRE(data->type() == DataType::Image);
        const Image& img = static_cast<const Image&>(*data);
        CHECK(img.width == 512);
        CHECK(seamRatio(img) < 2.5f);
        const json o = outputOf(s, name);
        CHECK(o["max"][0].get<double>() > 0.8); // not a blank image
        CHECK(o["mean"][0].get<double>() > 0.02);
        CHECK(o["mean"][0].get<double>() < 0.6);
    }
    run(s, "set_params", {{"node", "wispy_noise"}, {"params", {{"scale", 5}, {"warp", 0.3}, {"seed", 9}}}});
    CHECK(seamRatio(static_cast<const Image&>(*s.cook(s.graph().resolve("wispy_noise"), 0, 0))) < 2.5f);
    // wispy_noise animates with speed, and stands still without.
    CHECK(outputOf(s, "wispy_noise", 0) != outputOf(s, "wispy_noise", 10));
    run(s, "set_params", {{"node", "wispy_noise"}, {"params", {{"speed", 0}}}});
    CHECK(outputOf(s, "wispy_noise", 0) == outputOf(s, "wispy_noise", 10));
    // Spec §4.5: the same image at every frame, but still time dependent (time dependence is lexical: $T * 0).
    CHECK(run(s, "inspect_node", {{"node", "wispy_noise"}, {"frame", 10}})["status"]["time_dependent"] == true);
    // scatter_copy: count copies of the instance.
    for (int count : {0, 1, 37}) {
        run(s, "set_params", {{"node", "scatter_copy"}, {"params", {{"count", count}}}});
        CHECK(outputOf(s, "scatter_copy")["points"] == count * rockPoints);
    }
    // erode_trail: the trail grows with the iterations and only upwards (angle 90).
    run(s, "set_params", {{"node", "erode_trail"}, {"params", {{"iterations", 0}}}});
    CHECK(outputOf(s, "erode_trail") == outputOf(s, "dot"));
    run(s, "set_params", {{"node", "erode_trail"}, {"params", {{"iterations", 10}, {"distance", 0.02}, {"blur", 0}}}});
    const json up = run(s, "sample_image", {{"node", "erode_trail"}, {"uvs", json::array({json::array({0.5, 0.36}), json::array({0.5, 0.64})})}})["values"];
    CHECK(up[0][0].get<double>() > 0.1);  // above the dot: the trail
    CHECK(up[1][0].get<double>() < 0.01); // below: nothing
}

TEST_CASE("REQ-ASSET-010: the loop recipe and the asset recipe apply, cook cleanly and merge") {
    AssetEnv env("recipes");
    CwdGuard cwd;
    for (const char* name : {"foreach_shatter_pieces", "asset_magic_ring"}) {
        CAPTURE(name);
        Session s;
        json r;
        REQUIRE_NOTHROW(r = run(s, "apply_recipe", {{"name", name}}));
        CHECK(r["mode"] == "replace");
        CHECK(r["created"].size() >= 3);
        REQUIRE(r.contains("display_node"));
        REQUIRE(r["export_nodes"].size() >= 1);
        const std::string display = r["display_node"].get<std::string>();
        const double frame = s.graph().settings.frameStart + 2;
        CommandResult preview;
        REQUIRE_NOTHROW(preview = s.execute("render_preview", {{"size", 64}, {"frame", frame}}));
        CHECK(isPng(preview.images[0].bytes));
        for (const auto& n : s.graph().nodes()) CHECK_NOTHROW(run(s, "inspect_node", {{"node", n->name}, {"frame", frame}}));
        const fs::path dir = tempDir(std::string("recipe2_") + name);
        const json ex = run(s, "export_assets", {{"directory", dir.string()}, {"frame", frame}});
        CHECK(ex["files"].size() >= r["export_nodes"].size());
        for (const json& f : ex["files"]) CHECK(fs::exists(f["path"].get<std::string>()));
        // No error and no warning anywhere, inner nodes included.
        int containers = 0, inner = 0;
        forEachNodeDeep(s.graph(), [&](Node& n) {
            CAPTURE(Graph::pathOf(n));
            const json st = s.nodeStatus(n);
            CHECK(!st.contains("error"));
            CHECK(!st.contains("warnings"));
            containers += n.sub ? 1 : 0;
            inner += n.graph->owner() ? 1 : 0;
        });
        CHECK(containers >= 1);
        CHECK(inner >= 3);
        const json result = outputOf(s, display, frame);
        const json project = s.graph().toJson(true);
        // The file round trip keeps the insides.
        run(s, "save_project", {{"path", (dir / "p.vfxproj").string()}});
        {
            Session s2;
            run(s2, "open_project", {{"path", (dir / "p.vfxproj").string()}});
            CHECK(outputOf(s2, display, frame) == result);
            CHECK(s2.graph().toJson(true) == project);
        }

        // Merge into a project that has nodes: containers and asset definitions are copied completely.
        Session m;
        run(m, "create_node", {{"type", "geo.grid"}, {"name", "keep"}});
        const json mr = run(m, "apply_recipe", {{"name", name}, {"prefix", "a_"}});
        CHECK(mr["mode"] == "merge");
        CHECK(mr["created"].size() == r["created"].size());
        for (const json& n : mr["created"]) CHECK(n.get<std::string>().rfind("a_", 0) == 0);
        CHECK(outputOf(m, "a_" + display, frame) == result);
        int mergedInner = 0;
        forEachNodeDeep(m.graph(), [&](Node& n) { mergedInner += n.graph->owner() ? 1 : 0; });
        CHECK(mergedInner == inner);
        CHECK(m.graph().assets.size() == s.graph().assets.size());
        // A second copy next to the first: its own nodes, the same definitions.
        const json mr2 = run(m, "apply_recipe", {{"name", name}, {"prefix", "b_"}});
        CHECK(mr2["created"].size() == r["created"].size());
        CHECK(m.graph().assets.size() == s.graph().assets.size());
        CHECK(outputOf(m, "b_" + display, frame) == result);
        run(m, "undo");
        CHECK(m.graph().findByName("b_" + display) == nullptr);
        CHECK(outputOf(m, "a_" + display, frame) == result);
        CHECK(m.graph().findByName("keep") != nullptr);
    }

    // What the recipes are there to show.
    Session s;
    run(s, "apply_recipe", {{"name", "foreach_shatter_pieces"}});
    CHECK(s.graph().resolve("pieces").def->name == "flow.foreach");
    const int pieces = s.graph().resolve("fracture").param("count").v[0] > 0 ? (int)s.graph().resolve("fracture").param("count").v[0] : 0;
    const json kit = outputOf(s, "pieces");
    CHECK(kit["points"] == outputOf(s, "fracture")["points"]);
    CHECK(kit["bounds"]["min"][1].get<double>() == doctest::Approx(0.0).epsilon(1e-4)); // every piece sits on the ground
    const json last = run(s, "inspect_node", {{"node", "pieces/to_cell"}, {"iteration", pieces - 1}})["output"];
    CHECK(last["points"].get<int>() < kit["points"].get<int>());
    CHECK(has(errorOf(s, "inspect_node", {{"node", "pieces/to_cell"}, {"iteration", pieces}}), "does not exist"));
    run(s, "set_params", {{"node", "pieces"}, {"params", {{"spacing", 3}}}});
    CHECK(outputOf(s, "pieces")["bounds"]["size"][0].get<double>() > kit["bounds"]["size"][0].get<double>() * 1.5);

    Session a;
    const json ar = run(a, "apply_recipe", {{"name", "asset_magic_ring"}});
    CHECK(a.graph().resolve("ring").def->name == "asset.radial_ring_mask");
    CHECK(a.graph().resolve("thin_ring").asset == "radial_ring_mask");
    CHECK(a.graph().resolve("wisps").asset == "wispy_noise");
    CHECK(a.graph().assets.size() == 2);
    CHECK(assetEntry(a, "radial_ring_mask")["instances"] == 2);
    CHECK(assetEntry(a, "radial_ring_mask")["status"] == "in_sync");
    const json glow = outputOf(a, "glow", 0);
    CHECK(glow != outputOf(a, "glow", 8)); // animated by the wisps
    run(a, "set_params", {{"node", "ring"}, {"params", {{"radius", 0.2}}}});
    CHECK(outputOf(a, "glow", 0) != glow);
}

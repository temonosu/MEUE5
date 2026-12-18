// Session / command API tests. Requirement IDs refer to docs/spec/11-mcp.md §Commands.
#include <doctest.h>

#include "session/session.h"

#include "core/image_io.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <regex>
#include <set>

#include "core/image_io.h"

using namespace vfx;
namespace fs = std::filesystem;

namespace {

json run(Session& s, const std::string& cmd, json args = json::object()) { return s.execute(cmd, args, "test").data; }

std::string errorOf(Session& s, const std::string& cmd, json args = json::object()) {
    try {
        s.execute(cmd, args, "test");
    } catch (const CommandError& e) {
        return e.what();
    }
    return {};
}

fs::path tempDir(const std::string& name) {
    fs::path p = fs::temp_directory_path() / ("vfxtool_test_" + name);
    std::error_code ec;
    fs::remove_all(p, ec);
    fs::create_directories(p, ec);
    return p;
}

bool isPng(const std::vector<uint8_t>& b) { return b.size() > 8 && b[0] == 0x89 && b[1] == 'P' && b[2] == 'N' && b[3] == 'G'; }

// Restores the working directory (opening / saving projects changes it).
struct CwdGuard {
    fs::path cwd = fs::current_path();
    ~CwdGuard() {
        std::error_code ec;
        fs::current_path(cwd, ec);
    }
};

} // namespace

TEST_CASE("REQ-SESSION-001: nodes are created, wired, edited and inspected through commands") {
    Session s;
    json grid = run(s, "create_node", {{"type", "geo.grid"}, {"params", {{"rows", 2}, {"columns", 3}}}});
    CHECK(grid["name"] == "grid1");
    CHECK(grid["params"]["rows"] == 2);
    CHECK(!grid["params"].contains("size")); // only non-default parameters are listed
    json xf = run(s, "create_node", {{"type", "geo.transform"}, {"name", "move"}, {"inputs", {{"geometry", "grid1"}}}, {"params", {{"translate", json::array({0, "=$F", 0})}}}, {"display", true}});
    CHECK(xf["inputs"]["geometry"] == "grid1");
    CHECK(xf["display"] == true);
    CHECK(xf["params"]["translate"][1] == json({{"expr", "$F"}}));

    json insp = run(s, "inspect_node", {{"node", "move"}, {"frame", 4}});
    CHECK(insp["output"]["type"] == "geometry");
    CHECK(insp["output"]["points"] == 12);
    CHECK(insp["output"]["primitives"] == 6);
    CHECK(insp["output"]["bounds"]["min"][1] == 4.0);
    CHECK(insp["status"]["time_dependent"] == true);
    bool hasUv = false;
    for (const json& a : insp["output"]["attributes"]["point"]) hasUv = hasUv || (a["name"] == "uv" && a["type"] == "vector2");
    CHECK(hasUv);
    // The display node is the default target; set_frame provides the default frame.
    run(s, "set_frame", {{"frame", 2}});
    CHECK(run(s, "inspect_node")["output"]["bounds"]["min"][1] == 2.0);

    run(s, "set_params", {{"node", "grid1"}, {"params", {{"rows", 5}}}});
    CHECK(run(s, "inspect_node", {{"node", "grid1"}})["output"]["primitives"] == 15);
    run(s, "create_node", {{"type", "geo.merge"}, {"name", "m"}, {"inputs", {{"0", json::array({"grid1", "move"})}}}});
    CHECK(run(s, "inspect_node", {{"node", "m"}})["output"]["primitives"] == 30);
    run(s, "disconnect", {{"to", "m"}});
    CHECK(run(s, "inspect_node", {{"node", "m"}})["output"]["points"] == 0);
    run(s, "connect", {{"from", "move"}, {"to", "m"}});
    CHECK(run(s, "inspect_node", {{"node", "m"}})["output"]["primitives"] == 15);
    // Multi inputs: append by default, replace on request, and single sources can be removed.
    run(s, "connect", {{"from", "grid1"}, {"to", "m"}});
    CHECK(s.graph().resolve("m").inputs[0].size() == 2);
    run(s, "disconnect", {{"to", "m"}, {"from", "move"}});
    REQUIRE(s.graph().resolve("m").inputs[0].size() == 1);
    CHECK(s.graph().resolve("m").inputs[0][0].node == s.graph().resolve("grid1").id);
    CHECK(errorOf(s, "disconnect", {{"to", "m"}, {"from", "move"}}).find("not connected") != std::string::npos);
    run(s, "connect", {{"from", "move"}, {"to", "m"}, {"replace", true}});
    REQUIRE(s.graph().resolve("m").inputs[0].size() == 1);
    CHECK(s.graph().resolve("m").inputs[0][0].node == s.graph().resolve("move").id);
    run(s, "update_node", {{"node", "m"}, {"name", "combined"}, {"comment", "all parts"}, {"bypass", false}});
    json g = run(s, "get_graph");
    CHECK(g["nodes"].size() == 3);
    CHECK(g["display_node"] == "move");
    CHECK(g["nodes"][2]["name"] == "combined");
    CHECK(g["nodes"][2]["comment"] == "all parts");
    CHECK(run(s, "get_graph", {{"nodes", json::array({"grid1"})}, {"all_params", true}})["nodes"][0]["params"].contains("size"));
    run(s, "delete_nodes", {{"nodes", json::array({"grid1"})}});
    CHECK(!errorOf(s, "inspect_node", {{"node", "combined"}}).empty()); // required input of 'move' is gone
    CHECK(run(s, "get_project")["node_count"] == 2);
}

TEST_CASE("REQ-SESSION-002: edit_graph is atomic and reports the failing operation") {
    Session s;
    json r = run(s, "edit_graph",
                 {{"operations", json::array({{{"op", "create"}, {"type", "img.constant"}, {"name", "a"}, {"params", {{"width", 8}, {"height", 8}, {"color", json::array({1, 0, 0, 1})}}}},
                                             {{"op", "create"}, {"type", "img.wrangle"}, {"name", "b"}, {"inputs", {{"0", "a"}}}},
                                             {{"op", "set_params"}, {"node", "b"}, {"params", {{"code", "@C.r *= 0.5;"}}}},
                                             {{"op", "update"}, {"node", "b"}, {"display", true}}})},
                  {"inspect", "b"}});
    CHECK(r["applied"] == 4);
    CHECK(r["inspect"]["output"]["mean"][0] == 0.5);
    const uint64_t before = s.changeCount();
    const std::string err = errorOf(s, "edit_graph",
                                    {{"operations", json::array({{{"op", "create"}, {"type", "img.constant"}, {"name", "c"}},
                                                                {{"op", "connect"}, {"from", "c"}, {"to", "does_not_exist"}},
                                                                {{"op", "delete"}, {"nodes", json::array({"a"})}}})}});
    CHECK(err.find("operation 1") != std::string::npos);
    CHECK(err.find("does_not_exist") != std::string::npos);
    CHECK(run(s, "get_graph")["nodes"].size() == 2); // nothing of the failed batch was applied
    CHECK(s.graph().findByName("c") == nullptr);
    CHECK(s.changeCount() > before);
    CHECK(!errorOf(s, "edit_graph", {{"operations", json::array()}}).empty());
    CHECK(errorOf(s, "edit_graph", {{"operations", json::array({{{"op", "explode"}}})}}).find("unknown op") != std::string::npos);
    // A cook error in 'inspect' is reported without failing the edit.
    r = run(s, "edit_graph", {{"operations", json::array({{{"op", "set_params"}, {"node", "b"}, {"params", {{"code", "@C = nonsense;"}}}}})}, {"inspect", "b"}});
    CHECK(r["inspect"]["error"].get<std::string>().find("nonsense") != std::string::npos);
    CHECK(run(s, "get_graph", {{"nodes", json::array({"b"})}})["nodes"][0]["status"]["error"].get<std::string>().find("nonsense") != std::string::npos);
}

TEST_CASE("REQ-SESSION-003: undo and redo cover every graph change") {
    Session s;
    CHECK(errorOf(s, "undo") == "nothing to undo");
    run(s, "create_node", {{"type", "geo.grid"}});
    run(s, "set_params", {{"node", "grid1"}, {"params", {{"rows", 7}}}});
    run(s, "create_node", {{"type", "geo.transform"}, {"inputs", {{"0", "grid1"}}}});
    CHECK(s.graph().nodes().size() == 2);
    CHECK(run(s, "undo")["undone"].get<std::string>().find("geo.transform") != std::string::npos);
    CHECK(s.graph().nodes().size() == 1);
    run(s, "undo");
    CHECK(s.graph().getParam(s.graph().resolve("grid1").id, "rows") == 10);
    run(s, "redo");
    CHECK(s.graph().getParam(s.graph().resolve("grid1").id, "rows") == 7);
    run(s, "redo");
    CHECK(s.graph().nodes().size() == 2);
    CHECK(errorOf(s, "redo") == "nothing to redo");
    // A new edit clears the redo stack.
    run(s, "undo");
    run(s, "create_node", {{"type", "geo.merge"}});
    CHECK(!s.canRedo());
    // Mutations with the same merge key (a slider drag) collapse into one undo step.
    const NodeId id = s.graph().resolve("grid1").id;
    for (int k = 1; k <= 5; ++k) s.mutate("Drag rows", [&](Graph& g) { g.setParam(id, "rows", 20 + k); }, "grid1.rows");
    CHECK(s.graph().getParam(id, "rows") == 25);
    s.undo();
    CHECK(s.graph().getParam(id, "rows") == 7);
    // A failing mutation leaves the graph and the undo stack untouched.
    const size_t nodes = s.graph().nodes().size();
    CHECK_THROWS(s.mutate("Bad", [&](Graph& g) {
        g.addNode("geo.grid");
        throw std::runtime_error("boom");
    }));
    CHECK(s.graph().nodes().size() == nodes);
}

TEST_CASE("REQ-SESSION-004: projects round-trip through files") {
    CwdGuard guard;
    const fs::path dir = tempDir("project");
    Session s;
    run(s, "new_project", {{"name", "RoundTrip"}, {"fps", 24}, {"frame_start", 10}, {"frame_end", 20}});
    CHECK(s.frame() == 10);
    run(s, "set_project_settings", {{"globals", {{"SPEED", 2.5}}}, {"ue_content_path", "/Game/FX/Test"}});
    run(s, "create_node", {{"type", "img.noise"}, {"name", "n"}, {"params", {{"width", 16}, {"height", 16}, {"offset", json::array({0, 0, "=$F * $SPEED"})}}}, {"display", true}});
    CHECK(s.dirty());
    CHECK(errorOf(s, "save_project").find("path") != std::string::npos);
    const json saved = run(s, "save_project", {{"path", (dir / "fx").string()}});
    CHECK(saved["path"].get<std::string>().find("fx.vfxproj") != std::string::npos);
    CHECK(!s.dirty());
    const json before = run(s, "inspect_node", {{"node", "n"}, {"frame", 3}})["output"];

    Session t;
    const json proj = run(t, "open_project", {{"path", saved["path"]}});
    CHECK(proj["name"] == "RoundTrip");
    CHECK(proj["fps"] == 24.0);
    CHECK(proj["frame"] == 10.0);
    CHECK(proj["globals"]["SPEED"] == 2.5);
    CHECK(proj["ue_content_path"] == "/Game/FX/Test");
    CHECK(proj["display_node"] == "n");
    CHECK(run(t, "inspect_node", {{"node", "n"}, {"frame", 3}})["output"] == before);
    CHECK(fs::equivalent(fs::path(t.projectDirectory()), dir));
    // Failed loads keep the current project.
    CHECK(!errorOf(t, "open_project", {{"path", (dir / "missing.vfxproj").string()}}).empty());
    std::ofstream(dir / "bad.vfxproj") << "{ not json";
    CHECK(errorOf(t, "open_project", {{"path", (dir / "bad.vfxproj").string()}}).find("JSON") != std::string::npos);
    CHECK(t.graph().nodes().size() == 1);
    CHECK(errorOf(t, "set_project_settings", {{"frame_start", 50}, {"frame_end", 5}}).find("frame_end") != std::string::npos);
    CHECK(t.graph().settings.frameStart == 10);
    run(t, "set_project_settings", {{"globals", {{"SPEED", nullptr}}}});
    CHECK(run(t, "get_project")["globals"].empty());
}

TEST_CASE("REQ-SESSION-005: errors tell the caller how to recover") {
    Session s;
    std::string e = errorOf(s, "create_node", {{"type", "geo.gird"}});
    CHECK(e.find("unknown node type") != std::string::npos);
    CHECK(e.find("list_node_types") != std::string::npos);
    e = errorOf(s, "create_node", {{"type", "grid"}});
    CHECK(e.find("geo.grid") != std::string::npos); // suggestion
    run(s, "create_node", {{"type", "geo.grid"}});
    e = errorOf(s, "set_params", {{"node", "grid1"}, {"params", {{"row", 3}}}});
    CHECK(e.find("rows") != std::string::npos);
    CHECK(e.find("columns") != std::string::npos);
    e = errorOf(s, "set_params", {{"node", "grid1"}, {"params", {{"orientation", "sideways"}}}});
    CHECK(e.find("orientation") != std::string::npos);
    e = errorOf(s, "set_params", {{"node", "nope"}, {"params", json::object()}});
    CHECK(e.find("grid1") != std::string::npos); // lists existing nodes
    e = errorOf(s, "connect", {{"from", "grid1"}, {"to", "grid1"}});
    CHECK(e.find("no inputs") != std::string::npos);
    run(s, "create_node", {{"type", "img.wrangle"}, {"name", "w"}});
    e = errorOf(s, "connect", {{"from", "grid1"}, {"to", "w"}});
    CHECK(!e.empty()); // type mismatch
    e = errorOf(s, "connect", {{"from", "grid1"}, {"to", "w"}, {"to_input", "nope"}});
    CHECK(e.find("inputs:") != std::string::npos);
    CHECK(errorOf(s, "create_node").find("'type'") != std::string::npos);
    CHECK(errorOf(s, "no_such_command").find("unknown command") != std::string::npos);
    // A misspelt argument is an error that names the valid ones, never a silent no-op.
    e = errorOf(s, "create_node", {{"type", "geo.grid"}, {"parms", json::object()}});
    CHECK(e.find("unknown argument 'parms'") != std::string::npos);
    CHECK(e.find("params") != std::string::npos);
    CHECK(run(s, "get_project")["node_count"] == 2);
    // A failing new_project leaves the open project alone.
    e = errorOf(s, "new_project", {{"fps", -1}});
    CHECK(e.find("fps") != std::string::npos);
    CHECK(run(s, "get_project")["node_count"] == 2);
    // Every command only reads arguments its schema declares.
    for (const CommandDef& def : Session::commands()) {
        INFO(def.name);
        REQUIRE(def.inputSchema.contains("properties"));
        CHECK(def.inputSchema["additionalProperties"] == false);
    }
    CHECK(errorOf(s, "render_preview", {{"node", "grid1"}, {"shading", "shiny"}}).find("lit") != std::string::npos);
    CHECK(errorOf(s, "get_guide", {{"topic", "cooking"}}).find("overview") != std::string::npos);
    // Failed commands are logged as errors.
    CHECK(s.activity().back().error);
    CHECK(s.activity().back().command == "get_guide");
}

TEST_CASE("REQ-SESSION-006: previews are returned as PNG images") {
    Session s;
    run(s, "create_node", {{"type", "img.noise"}, {"name", "n"}, {"params", {{"width", 64}, {"height", 32}, {"offset", json::array({0, 0, "=$F*0.2"})}}}});
    CommandResult r = s.execute("render_preview", {{"node", "n"}, {"size", 64}});
    REQUIRE(r.images.size() == 1);
    CHECK(isPng(r.images[0].bytes));
    CHECK(r.images[0].mimeType == "image/png");
    CHECK(r.data["type"] == "image");
    CHECK(r.data["width"] == 64);
    CHECK(r.data["image_width"] == 64);
    CHECK(r.data["image_height"] == 32);
    r = s.execute("render_preview", {{"node", "n"}, {"size", 64}, {"tile", 2}, {"channels", "r"}});
    CHECK(r.data["image_width"] == 64); // still limited to the requested size
    // Contact sheet of an animation.
    r = s.execute("render_preview", {{"node", "n"}, {"frames", {{"start", 0}, {"end", 7}, {"step", 1}}}, {"size", 48}, {"columns", 4}});
    CHECK(r.data["frames"].size() == 8);
    CHECK(r.data["columns"] == 4);
    CHECK(r.data["image_width"] == 4 * 48);
    CHECK(isPng(r.images[0].bytes));
    CHECK(errorOf(s, "render_preview", {{"node", "n"}, {"frames", {{"start", 0}, {"end", 500}}}}).find("64") != std::string::npos);
    // Geometry with a texture and a custom camera.
    run(s, "create_node", {{"type", "geo.grid"}, {"name", "g"}, {"display", true}});
    r = s.execute("render_preview", {{"size", 96}, {"texture", "n"}, {"shading", "unlit"}, {"camera", {{"yaw", 0}, {"pitch", 89}, {"distance", 4}, {"target", json::array({0, 0, 0})}}}});
    CHECK(r.data["type"] == "geometry");
    CHECK(r.data["node"] == "g");
    CHECK(r.data["image_width"] == 96);
    CHECK(isPng(r.images[0].bytes));
    CHECK(errorOf(s, "render_preview", {{"node", "g"}, {"texture", "g"}}).find("image") != std::string::npos);
    // save_path writes the same PNG to disk.
    const fs::path out = tempDir("preview") / "sub" / "p.png";
    r = s.execute("render_preview", {{"node", "n"}, {"size", 32}, {"save_path", out.string()}});
    CHECK(fs::file_size(out) == r.images[0].bytes.size());
    // An explicit background replaces the transparency checkerboard of an image preview.
    run(s, "create_node", {{"type", "img.constant"}, {"name", "clear"}, {"params", {{"width", 16}, {"height", 16}, {"color", json::array({1, 1, 1, 0})}}}});
    const fs::path bgPath = tempDir("preview_bg") / "bg.png";
    s.execute("render_preview", {{"node", "clear"}, {"size", 16}, {"background", json::array({1, 0, 0})}, {"save_path", bgPath.string()}});
    auto bg = loadImageFile(bgPath.string(), true);
    REQUIRE(bg);
    CHECK(bg->at(3, 3).x == doctest::Approx(1.0).epsilon(0.02));
    CHECK(bg->at(3, 3).y < 0.02f);
    CHECK(bg->at(4, 3).y < 0.02f); // no checker pattern
    Session empty;
    CHECK(errorOf(empty, "render_preview").find("display node") != std::string::npos);
}

TEST_CASE("REQ-SESSION-007: export_assets writes files, a manifest and the Unreal import script") {
    CwdGuard guard;
    const fs::path dir = tempDir("export");
    Session s;
    CHECK(errorOf(s, "export_assets", {{"directory", dir.string()}}).find("out.texture") != std::string::npos);
    run(s, "edit_graph", {{"operations", json::array({{{"op", "create"}, {"type", "img.noise"}, {"name", "n"}, {"params", {{"width", 32}, {"height", 32}}}},
                                                     {{"op", "create"}, {"type", "out.texture"}, {"name", "tex"}, {"inputs", {{"0", "n"}}}, {"params", {{"name", "Noise"}, {"srgb", false}}}},
                                                     {{"op", "create"}, {"type", "geo.grid"}, {"name", "g"}},
                                                     {{"op", "create"}, {"type", "out.mesh"}, {"name", "mesh"}, {"inputs", {{"0", "g"}}}, {"params", {{"name", "Plane"}}}}})}});
    const json r = run(s, "export_assets", {{"directory", dir.string()}});
    CHECK(r["files"].size() == 2);
    std::set<std::string> kinds;
    for (const json& f : r["files"]) {
        kinds.insert(f["kind"].get<std::string>());
        CHECK(fs::exists(f["path"].get<std::string>()));
        CHECK(f["bytes"].get<uint64_t>() > 0);
    }
    CHECK(kinds == std::set<std::string>{"mesh", "texture"});
    CHECK(fs::exists(dir / "export_manifest.json"));
    CHECK(fs::exists(dir / "import_to_unreal.py"));
    CHECK(fs::exists(dir / "T_Noise.png"));
    CHECK(fs::exists(dir / "SM_Plane.glb"));
    CHECK(r["next_step"].get<std::string>().find("import_to_unreal.py") != std::string::npos);
    std::ifstream in(dir / "export_manifest.json");
    const json manifest = json::parse(in);
    CHECK(manifest["vfxtool"] == "export_manifest");
    CHECK(manifest["files"].size() == 2);
    // A subset of nodes, and non-export nodes are rejected.
    CHECK(run(s, "export_assets", {{"directory", dir.string()}, {"nodes", json::array({"tex"})}})["files"].size() == 1);
    CHECK(errorOf(s, "export_assets", {{"nodes", json::array({"n"})}}).find("not an export node") != std::string::npos);
    // Relative export directories resolve against the project file.
    run(s, "save_project", {{"path", (dir / "proj" / "p.vfxproj").string()}});
    run(s, "set_project_settings", {{"export_dir", "out"}});
    CHECK(fs::equivalent(fs::path(run(s, "export_assets")["directory"].get<std::string>()), dir / "proj" / "out"));
}

TEST_CASE("REQ-SESSION-008: every recipe builds, cooks, previews and exports") {
    CwdGuard guard;
    const auto& recipes = Session::recipes();
    REQUIRE(recipes.size() >= 16);
    Session lister;
    CHECK(run(lister, "list_recipes")["recipes"].size() == recipes.size());
    for (const RecipeInfo& info : recipes) {
        CAPTURE(info.name);
        CHECK(!info.title.empty());
        CHECK(info.description.size() >= 30);
        CHECK(!info.category.empty());
        Session s;
        json r;
        REQUIRE_NOTHROW(r = run(s, "apply_recipe", {{"name", info.name}}));
        CHECK(r["mode"] == "replace");
        CHECK(r["created"].size() >= 3);
        REQUIRE(r.contains("display_node"));
        CHECK(r["export_nodes"].size() >= 1);
        // Shrink the work so the whole catalogue runs in seconds: a short frame range.
        s.graph().settings.frameEnd = std::min(s.graph().settings.frameEnd, s.graph().settings.frameStart + 3);
        s.graph().touch();
        CommandResult preview;
        REQUIRE_NOTHROW(preview = s.execute("render_preview", {{"size", 64}, {"frame", s.graph().settings.frameStart + 2}}));
        CHECK(isPng(preview.images[0].bytes));
        for (const auto& n : s.graph().nodes()) {
            CAPTURE(n->name);
            CHECK_NOTHROW(run(s, "inspect_node", {{"node", n->name}, {"frame", s.graph().settings.frameStart + 1}}));
            const NodeStatus* st = s.evaluator().status(n->id);
            if (st) CHECK(st->error.empty());
        }
        // ... and every export node of the recipe writes its files (same short range).
        const fs::path dir = tempDir("recipe_" + info.name);
        json ex;
        REQUIRE_NOTHROW(ex = run(s, "export_assets", {{"directory", dir.string()}}));
        CHECK(ex["files"].size() >= r["export_nodes"].size());
        for (const json& f : ex["files"]) {
            CAPTURE(f["path"].get<std::string>());
            CHECK(fs::exists(f["path"].get<std::string>()));
            CHECK(f["bytes"].get<uint64_t>() > 0);
        }
        CHECK(fs::exists(dir / "export_manifest.json"));
        CHECK(fs::exists(dir / "import_to_unreal.py"));
    }
    // Merging keeps existing nodes and prefixes the new ones.
    Session s;
    run(s, "create_node", {{"type", "geo.grid"}, {"name", "keep"}});
    const json r = run(s, "apply_recipe", {{"name", recipes.front().name}, {"prefix", "fx_"}});
    CHECK(r["mode"] == "merge");
    CHECK(s.graph().findByName("keep") != nullptr);
    for (const json& n : r["created"]) CHECK(n.get<std::string>().rfind("fx_", 0) == 0);
    run(s, "undo");
    CHECK(s.graph().nodes().size() == 1);
    CHECK(errorOf(s, "apply_recipe", {{"name", "no_such_recipe"}}).find(recipes.front().name) != std::string::npos);
    // A merged recipe brings the project globals its expressions use; globals the project already
    // defines keep the project's value and are reported. Every recipe still cooks after a merge.
    for (const RecipeInfo& info : recipes) {
        CAPTURE(info.name);
        Session m;
        run(m, "create_node", {{"type", "geo.grid"}, {"name", "keep"}});
        run(m, "set_project_settings", {{"globals", {{"SEED", 4242}}}});
        json mr;
        REQUIRE_NOTHROW(mr = run(m, "apply_recipe", {{"name", info.name}, {"prefix", "m_"}}));
        Graph original;
        original.fromJson(json::parse(info.json));
        for (const auto& [gname, value] : original.settings.globals) {
            CAPTURE(gname);
            REQUIRE(m.graph().settings.globals.count(gname) == 1);
            if (gname == "SEED") {
                CHECK(m.graph().settings.globals.at(gname) == 4242);
                if (value != 4242) CHECK(mr["globals_kept"]["SEED"]["recipe"] == value);
            } else {
                CHECK(m.graph().settings.globals.at(gname) == value);
                CHECK(mr["globals_added"][gname] == value);
            }
        }
        const std::string display = mr["display_node"].get<std::string>();
        CHECK_NOTHROW(run(m, "inspect_node", {{"node", display}, {"frame", m.graph().settings.frameStart}}));
    }
}

TEST_CASE("REQ-SESSION-009: the built-in guides only mention things that exist") {
    std::string all;
    for (const auto& [topic, title] : Session::guideTopics()) {
        CHECK(!title.empty());
        const std::string text = Session::guide(topic);
        CHECK(text.size() > 400);
        all += text + "\n";
    }
    all += Session::serverInstructions();
    for (const CommandDef& c : Session::commands()) all += c.description + "\n";
    // Node types written as `prefix.name`.
    const std::regex typeRe("\\b(geo|img|vol|sim|out|flow|fx)\\.([a-z0-9_]+)\\b");
    std::set<std::string> mentioned;
    for (auto it = std::sregex_iterator(all.begin(), all.end(), typeRe); it != std::sregex_iterator(); ++it) mentioned.insert(it->str());
    CHECK(mentioned.size() >= 40);
    for (const std::string& type : mentioned) {
        if (type == "out.texture" || NodeRegistry::instance().find(type)) continue;
        // "out.*" style wildcards and file names such as "geo.xyz" do not occur; everything must resolve.
        FAIL_CHECK("guide mentions unknown node type '" << type << "'");
    }
    // Assets written as `asset.name` are built-in assets (or the guide's own example "asset.soften").
    {
        Session s;
        const std::regex assetRe("\\basset\\.([a-z0-9_]+)\\b");
        std::set<std::string> assets;
        for (auto it = std::sregex_iterator(all.begin(), all.end(), assetRe); it != std::sregex_iterator(); ++it) assets.insert(it->str());
        CHECK(assets.size() >= 4);
        for (const std::string& type : assets) {
            if (type == "asset.soften") continue;
            CHECK_MESSAGE(AssetLibrary::instance().find(type.substr(6)) != nullptr, type);
        }
    }
    // Commands referenced in the guides exist.
    const std::regex cmdRe("`([a-z_]+)`");
    for (const char* name : {"list_recipes", "apply_recipe", "list_node_types", "describe_node_type", "edit_graph", "inspect_node", "render_preview", "set_params", "undo",
                             "export_assets", "get_project", "set_project_settings", "get_guide", "get_graph", "create_node", "collapse_nodes", "expand_subnet",
                             "promote_param", "edit_interface", "save_asset", "list_assets", "install_asset", "update_asset", "unlock_asset", "connect", "delete_nodes",
                             "get_geometry_data", "sample_image"})
        CHECK_MESSAGE(Session::findCommand(name) != nullptr, name);
    CHECK(Session::guide("expressions").find("curlnoise") != std::string::npos); // function list is generated from the compiler
    // Second-phase workflows have their sections (liquids, complete-effect preview, quality, GPU renderer).
    const std::string wf = Session::guide("workflows");
    for (const char* key : {"## External and AI-generated images", "img.load", "## Liquids", "sim.liquid", "geo.particlesurface", "sim.ripple", "vol.frommesh", "geo.isosurface", "## Previewing the complete effect",
                            "fx.scene", "fx.timeshift", "img.renderscene", "out.effect", "M_FX_", "## Quality", "vol.upres", "img.bloom", "img.tonemap", "img.grade",
                            "## GPU renderer", "set_renderer", "renderer_note", "follow_frame"})
        CHECK_MESSAGE(wf.find(key) != std::string::npos, key);
    CHECK(Session::findCommand("set_renderer") != nullptr);
    CHECK(Session::serverInstructions().find("img.load") != std::string::npos);
    CHECK(Session::serverInstructions().size() < 1200);
}

TEST_CASE("REQ-IMG-013: img.load inside a subnet reloads via a promoted file parameter when overwritten") {
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / "vfxtool_test_subnet_img_reload";
    std::filesystem::create_directories(dir);
    const std::string path = (dir / "motif.png").string();
    ImageWriteOptions o;
    o.format = ImageFileFormat::PNG16;
    REQUIRE(writeImageFile(path, Image(4, 4, Vec4(0.25f, 0.5f, 0.75f, 1.0f)), o));

    Session s;
    run(s, "edit_graph", {{"operations", json::array({
        {{"op", "create"}, {"type", "img.load"}, {"name", "ld"}, {"params", {{"file", path}, {"srgb_to_linear", false}}}},
        {{"op", "create"}, {"type", "img.invert"}, {"name", "inv"}, {"inputs", {{"image", "ld"}}}},
        {{"op", "collapse"}, {"nodes", json::array({"ld", "inv"})}, {"name", "sub"}},
        {{"op", "promote"}, {"node", "sub/ld"}, {"param", "file"}, {"name", "motif_file"}},
    })}});
    json first = run(s, "sample_image", {{"node", "sub"}, {"uvs", json::array({json::array({0.5, 0.5})})}});
    CHECK(first["values"][0][0].get<double>() == doctest::Approx(0.75).epsilon(1e-3));

    const auto prevTime = std::filesystem::last_write_time(path);
    REQUIRE(writeImageFile(path, Image(8, 8, Vec4(0.9f, 0.1f, 0.2f, 1.0f)), o));
    std::filesystem::last_write_time(path, prevTime + std::chrono::seconds(2));

    json second = run(s, "sample_image", {{"node", "sub"}, {"uvs", json::array({json::array({0.5, 0.5})})}});
    CHECK(second["width"] == 8);
    CHECK(second["values"][0][0].get<double>() == doctest::Approx(0.1).epsilon(1e-3));
    std::filesystem::remove_all(dir);
}

TEST_CASE("REQ-SESSION-010: data access commands") {
    Session s;
    run(s, "create_node", {{"type", "geo.grid"}, {"name", "g"}, {"params", {{"rows", 2}, {"columns", 2}}}});
    json d = run(s, "get_geometry_data", {{"node", "g"}, {"attributes", json::array({"P", "uv"})}, {"limit", 4}});
    CHECK(d["count"] == 9);
    CHECK(d["columns"] == json::array({"index", "P", "uv"}));
    REQUIRE(d["rows"].size() == 4);
    CHECK(d["rows"][0][0] == 0);
    CHECK(d["rows"][0][1] == json::array({-1.0, 0.0, -1.0}));
    CHECK(d["rows"][0][2] == json::array({0.0, 0.0}));
    d = run(s, "get_geometry_data", {{"node", "g"}, {"offset", 8}});
    CHECK(d["rows"].size() == 1);
    d = run(s, "get_geometry_data", {{"node", "g"}, {"class", "primitive"}});
    CHECK(d["count"] == 4);
    CHECK(d["rows"][0][1] == 4); // vertex count
    CHECK(d["rows"][0][2] == true);
    CHECK(errorOf(s, "get_geometry_data", {{"node", "g"}, {"attributes", json::array({"nope"})}}).find("nope") != std::string::npos);

    run(s, "create_node", {{"type", "img.wrangle"}, {"name", "w"}, {"params", {{"width", 8}, {"height", 8}, {"code", "@C = set(@uv.x, @uv.y, 0.25, 1);"}}}});
    d = run(s, "sample_image", {{"node", "w"}, {"uvs", json::array({json::array({0.5, 0.5}), json::array({0.25, 0.75})})}});
    CHECK(d["values"][0][0].get<double>() == doctest::Approx(0.5));
    CHECK(d["values"][1][1].get<double>() == doctest::Approx(0.75));
    CHECK(d["values"][1][2].get<double>() == doctest::Approx(0.25));
    CHECK(!errorOf(s, "sample_image", {{"node", "g"}, {"uvs", json::array({json::array({0, 0})})}}).empty());

    run(s, "set_project_settings", {{"globals", {{"K", 3}}}});
    CHECK(run(s, "evaluate_expression", {{"expression", "$F * 2 + $K"}, {"frame", 5}})["value"] == 13.0);
    CHECK(!errorOf(s, "evaluate_expression", {{"expression", "1 +"}}).empty());
    CHECK(run(s, "set_frame", {{"frame", 15}})["time"] == 0.5);

    json types = run(s, "list_node_types", {{"search", "noise"}});
    CHECK(types["count"].get<int>() >= 1);
    types = run(s, "list_node_types");
    // Every registered type plus the assets of the library (asset.<name>, docs/spec/16 §4.2).
    CHECK(types["count"].get<size_t>() == NodeRegistry::instance().all().size() + AssetLibrary::instance().all().size());
    CHECK(run(s, "list_node_types", {{"category", "asset"}})["count"].get<size_t>() == AssetLibrary::instance().all().size());
    CHECK(types["count"].get<int>() >= 140);
    const json desc = run(s, "describe_node_type", {{"types", json::array({"geo.grid", "img.noise"})}});
    CHECK(desc["types"].size() == 2);
    CHECK(desc["types"][0]["params"][0].contains("help"));
}

TEST_CASE("REQ-SESSION-011: new nodes are placed without overlapping") {
    Session s;
    run(s, "create_node", {{"type", "geo.grid"}, {"name", "a"}});
    run(s, "create_node", {{"type", "geo.grid"}, {"name", "b"}});
    run(s, "create_node", {{"type", "geo.transform"}, {"name", "c"}, {"inputs", {{"0", "a"}}}});
    run(s, "create_node", {{"type", "geo.transform"}, {"name", "d"}, {"inputs", {{"0", "a"}}}});
    const auto& nodes = s.graph().nodes();
    for (size_t i = 0; i < nodes.size(); ++i)
        for (size_t j = i + 1; j < nodes.size(); ++j) {
            INFO(nodes[i]->name << " vs " << nodes[j]->name);
            CHECK((std::abs(nodes[i]->x - nodes[j]->x) >= 150 || std::abs(nodes[i]->y - nodes[j]->y) >= 70));
        }
    CHECK(s.graph().resolve("c").x > s.graph().resolve("a").x); // the graph flows left to right
    run(s, "create_node", {{"type", "geo.merge"}, {"name", "m"}, {"inputs", {{"0", json::array({"c", "d"})}}}, {"position", json::array({5, 6})}});
    CHECK(s.graph().resolve("m").x == 5);
    run(s, "layout_graph");
    CHECK(s.graph().resolve("a").x == 0);
    CHECK(s.graph().resolve("c").x == 220);
    CHECK(s.graph().resolve("m").x == 440);
    CHECK(s.graph().resolve("c").y != s.graph().resolve("d").y);
}

TEST_CASE("REQ-SESSION-003: a failed command changes neither the graph nor the undo / redo history") {
    Session s;
    run(s, "create_node", {{"type", "geo.sphere"}, {"name", "s"}});
    run(s, "undo");
    REQUIRE(s.canRedo());
    CHECK(!errorOf(s, "set_params", {{"node", "zzz"}, {"params", {{"a", 1}}}}).empty());
    CHECK(s.canRedo()); // the failure did not clear redo
    run(s, "redo");
    CHECK(s.graph().findByName("s") != nullptr);
    // With a full history (100 steps) failures must not push out the oldest step.
    Session t;
    for (int k = 0; k < 100; ++k) run(t, "create_node", {{"type", "geo.grid"}});
    for (int k = 0; k < 3; ++k) CHECK(!errorOf(t, "set_params", {{"node", "grid1"}, {"params", {{"nope", 1}}}}).empty());
    int undone = 0;
    while (t.canUndo()) {
        t.undo();
        ++undone;
    }
    CHECK(undone == 100);
    CHECK(t.graph().nodes().empty());
}

TEST_CASE("REQ-SESSION-002: edit_graph reports a bad 'inspect' inside the result of the applied edit") {
    Session s;
    const json r = run(s, "edit_graph", {{"operations", json::array({{{"op", "create"}, {"type", "geo.sphere"}, {"name", "s"}}})}, {"inspect", "nope"}});
    CHECK(r["applied"] == 1);
    CHECK(r["inspect"]["error"].get<std::string>().find("no node named 'nope'") != std::string::npos);
    CHECK(s.graph().nodes().size() == 1); // applied exactly once; the caller has no reason to retry
}

TEST_CASE("REQ-SESSION-005: values that would corrupt the project are refused") {
    Session s;
    // Node positions: finite and within the canvas limit (an overflowing float would be saved as null).
    CHECK(errorOf(s, "create_node", {{"type", "geo.sphere"}, {"position", {1e39, 0}}}).find("position") != std::string::npos);
    CHECK(errorOf(s, "create_node", {{"type", "geo.sphere"}, {"position", {"a", 0}}}).find("position") != std::string::npos);
    CHECK(s.graph().nodes().empty());
    run(s, "create_node", {{"type", "geo.sphere"}, {"name", "s"}, {"position", {120, -40}}});
    CHECK(errorOf(s, "update_node", {{"node", "s"}, {"position", {0, -1e300}}}).find("position") != std::string::npos);
    CHECK(s.graph().resolve("s").x == 120);
    // Names that clean up to an existing name get a number; the project still saves, reloads and undoes.
    CHECK(run(s, "create_node", {{"type", "geo.sphere"}, {"name", "a_b"}})["name"] == "a_b");
    CHECK(run(s, "create_node", {{"type", "geo.sphere"}, {"name", "a b"}})["name"] == "a_b1");
    CHECK(!errorOf(s, "set_params", {{"node", "a_b"}, {"params", {{"nope", 1}}}}).empty()); // rollback works
    run(s, "undo");
    // Frames and frame ranges stay within +-1,000,000.
    CHECK(errorOf(s, "set_frame", {{"frame", 2e9}}).find("frame must be within") != std::string::npos);
    CHECK(errorOf(s, "inspect_node", {{"node", "s"}, {"frame", -2e9}}).find("frame must be within") != std::string::npos);
    CHECK(errorOf(s, "set_project_settings", {{"frame_end", 2147483647}}).find("frame_end must be within") != std::string::npos);
    CHECK(s.graph().settings.frameEnd == 63);
    // A simulation far from its start frame fails quickly instead of stepping for hours.
    run(s, "create_node", {{"type", "sim.particles"}, {"name", "p"}, {"params", {{"rate", 0}}}});
    CHECK(errorOf(s, "inspect_node", {{"node", "p"}, {"frame", 900000}}).find("steps") != std::string::npos);
    // Non-finite expression results are errors, not null.
    CHECK(errorOf(s, "evaluate_expression", {{"expression", "pow(-1, 0.5)"}}).find("NaN") != std::string::npos);
    CHECK(errorOf(s, "evaluate_expression", {{"expression", "1e30 * 1e30"}}).find("infinity") != std::string::npos);
    run(s, "create_node", {{"type", "img.noise"}, {"name", "n"}, {"params", {{"width", "=pow(-1, 0.5)"}, {"height", 8}}}});
    CHECK(errorOf(s, "inspect_node", {{"node", "n"}}).find("NaN") != std::string::npos);
    // Cook status belongs to a node, not to a recycled id: undoing a failed node leaves nothing behind.
    Session t;
    run(t, "create_node", {{"type", "geo.transform"}, {"name", "t"}});
    CHECK(!errorOf(t, "inspect_node", {{"node", "t"}}).empty());
    run(t, "undo");
    const json fresh = run(t, "create_node", {{"type", "geo.sphere"}, {"name", "fresh"}});
    CHECK(!fresh.contains("status"));
}

TEST_CASE("REQ-SESSION-004: open_project only reads regular project files") {
    CwdGuard cwd;
    Session s;
    run(s, "create_node", {{"type", "geo.sphere"}, {"name", "keep"}});
    const fs::path dir = tempDir("open_guard");
    CHECK(errorOf(s, "open_project", {{"path", dir.string()}}).find("not a regular file") != std::string::npos);
    CHECK(errorOf(s, "open_project", {{"path", (dir / "missing.vfxproj").string()}}).find("cannot open") != std::string::npos);
    {
        std::ofstream deep(dir / "deep.vfxproj");
        deep << std::string(5000, '[') << std::string(5000, ']');
    }
    CHECK(errorOf(s, "open_project", {{"path", (dir / "deep.vfxproj").string()}}).find("not valid JSON") != std::string::npos);
    {
        std::ofstream bad(dir / "bad.vfxproj");
        bad << R"({"vfxtool":"project","version":1,"settings":{"fps":0},"nodes":[]})";
    }
    CHECK(errorOf(s, "open_project", {{"path", (dir / "bad.vfxproj").string()}}).find("fps") != std::string::npos);
    CHECK(s.graph().findByName("keep") != nullptr); // every failure left the open project alone
}

TEST_CASE("REQ-SESSION-010: inspect_node reports non-finite pixel values") {
    Session s;
    run(s, "create_node", {{"type", "img.wrangle"}, {"name", "w"}, {"params", {{"width", 2}, {"height", 2}, {"code", "@C = {pow(-1, 0.5), 0.5, 1e30 * 1e30, 1};"}}}});
    const json out = run(s, "inspect_node", {{"node", "w"}})["output"];
    CHECK(out["non_finite_values"].get<int>() > 0);
    CHECK(out.contains("warning"));
    CHECK(out["max"][1] == doctest::Approx(0.5)); // statistics cover the finite values
    CHECK(out["min"][0] == 0); // a channel without finite values reports 0, not a sentinel
}

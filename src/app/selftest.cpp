// --selftest (REQ-GUI-011, docs/spec/12-gui.md §5). Runs the real application with a hidden window and
// an offscreen framebuffer, and checks:
//   1. the default layout draws for >= 3 frames (every panel exists and has a size)
//   2. every recipe applies, draws, and yields a viewport texture that is not a single flat colour
//   3. every registered node type can be created, selected and its Parameters panel drawn
//   4. the in-process MCP endpoint answers real HTTP requests from another thread (initialize,
//      tools/call create_node, tools/call render_preview) through the main-thread queue; the node
//      appears in the GUI graph and the Activity log records source=mcp
//   5. undo reverts the MCP change
//   2b. scenes (selftest_scene.cpp)
//   6. simulated user input (selftest_interaction.cpp); 6c. renderer / playback / playblast / file params;
//      6d. subnets, loops and assets (selftest_subnets.cpp)
//   7. screenshots: main.png, recipe_<name>.png (+ geometry / image / params / graph / activity views)
#include "app/selftest_util.h"

#include <GLFW/glfw3.h>
#include <httplib.h>
#include <imgui.h>
#include <imgui_internal.h>

#include <atomic>
#include <cstdio>
#include <filesystem>
#include <thread>

namespace vfx::app {


namespace {

namespace fs = std::filesystem;


std::string safeName(std::string s) {
    for (char& c : s)
        if (!std::isalnum((unsigned char)c) && c != '_' && c != '-') c = '_';
    return s;
}

// Renders frames until the viewport has rendered (or `maxFrames` passed).
void settle(App& app, GLFWwindow* w, Offscreen& off, int minFrames, int maxFrames) {
    const uint64_t before = app.viewportInfo().renders;
    for (int k = 0; k < maxFrames; ++k) {
        glfwPollEvents();
        renderAppFrame(app, w, &off);
        if (k + 1 >= minFrames && app.viewportInfo().renders != before) {
            // two more frames so that auto-sized widgets settle
            renderAppFrame(app, w, &off);
            renderAppFrame(app, w, &off);
            return;
        }
    }
}

bool panelOk(const char* name) {
    ImGuiWindow* w = ImGui::FindWindowByName(name);
    return w && w->Active && w->Size.x > 40 && w->Size.y > 20;
}

} // namespace

int runSelfTest(App& app, GLFWwindow* window, const std::string& dir) {
    Checker c;
    testEnable(true);
    ImGui::GetIO().AddFocusEvent(true);
    std::error_code ec;
    fs::create_directories(dir, ec);
    Offscreen off;
    Session& s = app.session();
    std::printf("VFXTool GUI self-test -> %s\n", fs::absolute(dir, ec).string().c_str());
    // Saving / opening a project changes the working directory: a relative DIR would point somewhere
    // else for the later screenshots (main() resolves it before the App exists).
    c.ok(fs::path(dir).is_absolute() && fs::is_directory(dir, ec), "DIR is an absolute, existing directory");

    // ------------------------------------------------------------ 1. default layout
    std::printf("1. default layout\n");
    bool threw = false;
    try {
        for (int k = 0; k < 4; ++k) renderAppFrame(app, window, &off);
    } catch (const std::exception& e) {
        threw = true;
        std::fprintf(stderr, "exception: %s\n", e.what());
    }
    c.ok(!threw, "4 frames drawn with the default layout");
    c.ok(off.width() > 0 && off.height() > 0, "offscreen framebuffer " + std::to_string(off.width()) + "x" + std::to_string(off.height()));
    for (const char* p : {"Viewport", "Node Graph", "Parameters", "Timeline", "Inspector", "Activity", "Assets"}) c.ok(panelOk(p), std::string("panel '") + p + "' is docked and visible");
    if (ImGuiWindow* t = ImGui::FindWindowByName("Timeline")) c.ok(t->Size.y < 120, "timeline is a strip (" + std::to_string((int)t->Size.y) + " pt high)");
    // Renderer (REQ-GUI-013): the GUI starts with auto unless --renderer / VFXTOOL_RENDERER say otherwise.
    // Steps 1-6b then check the pictures with the CPU reference renderer (deterministic); step 6c covers
    // the renderer menu, the GPU and a recipe sweep on the GPU.
    if (!app.options().rendererGiven) c.ok(renderBackend() == RenderBackend::Auto, std::string("renderer: the GUI starts with the auto renderer (") + renderBackendName(renderBackend()) + ")");
    else c.ok(renderBackend() == app.options().renderer, std::string("renderer: the GUI starts with the renderer given on the command line / VFXTOOL_RENDERER (") + renderBackendName(renderBackend()) + ")");
    if (renderBackend() != RenderBackend::Cpu) app.setRenderer(RenderBackend::Cpu);

    // ------------------------------------------------------------ demo graph + main screenshot
    std::printf("demo graph\n");
    s.newProject();
    c.ok(buildDemoGraph(app), "demo graph built through Session::execute(edit_graph)");
    app.frameGraph();
    if (const Node* n = s.graph().findByName("wobble")) app.select(n->id);
    settle(app, window, off, 3, 30);
    {
        const auto vi = app.viewportInfo();
        c.ok(vi.hasTexture && !vi.uniform && vi.type == DataType::Geometry && vi.error.empty(), "geometry viewport texture " + std::to_string(vi.width) + "x" + std::to_string(vi.height) + " is not flat" + (vi.error.empty() ? "" : " (" + vi.error + ")"));
    }
    std::string err;
    c.ok(off.writePng((fs::path(dir) / "main.png").string(), &err), "main.png" + err);
    c.ok(off.writePng((fs::path(dir) / "geometry.png").string(), &err), "geometry.png (wrangle with Code + Ramp + ColorRamp selected)");
    // image viewport + ramp editor (img.ramp selected)
    s.execute("update_node", {{"node", "fire_ramp"}, {"display", true}}, "gui");
    if (const Node* n = s.graph().findByName("fire_ramp")) app.select(n->id);
    settle(app, window, off, 3, 30);
    {
        const auto vi = app.viewportInfo();
        c.ok(vi.hasTexture && !vi.uniform && vi.type == DataType::Image, "image viewport texture " + std::to_string(vi.width) + "x" + std::to_string(vi.height) + " is not flat");
    }
    c.ok(off.writePng((fs::path(dir) / "image.png").string(), &err), "image.png (img.ramp displayed, colour ramp editor)");
    // animated noise: expression parameter (offset.z = $T*0.5)
    s.setFrame(12);
    if (const Node* n = s.graph().findByName("noise1")) app.select(n->id);
    settle(app, window, off, 3, 30);
    c.ok(off.writePng((fs::path(dir) / "params_expression.png").string(), &err), "params_expression.png (img.noise with an expression, frame 12)");
    s.setFrame(0);

    // ------------------------------------------------------------ 2. recipes
    const auto& recipes = Session::recipes();
    std::printf("2. recipes (%zu)\n", recipes.size());
    if (recipes.empty()) std::printf("  (no recipes in this build: step skipped)\n");
    for (const RecipeInfo& r : recipes) {
        s.newProject();
        app.clearSelection();
        bool applied = true;
        try {
            s.execute("apply_recipe", {{"name", r.name}, {"mode", "replace"}}, "gui");
        } catch (const std::exception& e) {
            applied = false;
            std::fprintf(stderr, "  recipe %s: %s\n", r.name.c_str(), e.what());
        }
        app.frameGraph();
        if (const Node* d = s.graph().find(s.graph().displayNode)) app.select(d->id);
        app.forceViewportRender();
        settle(app, window, off, 3, 40);
        auto vi = app.viewportInfo();
        std::string note;
        if (applied && vi.hasTexture && vi.uniform && vi.error.empty()) {
            // An effect may start from nothing (particles at their birth frame): what counts is that the
            // recipe shows something, so look at the middle of its frame range as well.
            const ProjectSettings& st = s.graph().settings;
            const double mid = std::floor(((double)st.frameStart + (double)st.frameEnd) * 0.5);
            s.setFrame(mid);
            settle(app, window, off, 3, 40);
            vi = app.viewportInfo();
            note = ", nothing but the grid at the first frame, checked at frame " + std::to_string((int)mid);
        }
        c.ok(applied && vi.hasTexture && !vi.uniform && vi.error.empty(), "recipe '" + r.name + "': " + std::to_string(s.graph().nodes().size()) + " nodes, viewport " +
                                                                              dataTypeName(vi.type) + " " + std::to_string(vi.width) + "x" + std::to_string(vi.height) + note +
                                                                              (vi.error.empty() ? "" : " error: " + vi.error) + (vi.uniform && vi.hasTexture ? " (flat!)" : ""));
        off.writePng((fs::path(dir) / ("recipe_" + safeName(r.name) + ".png")).string(), &err);
    }

    // ------------------------------------------------------------ 2b. scenes (REQ-GUI-012)
    std::printf("2b. scenes\n");
    runScenePass(app, window, off, dir, c);

    // ------------------------------------------------------------ 3. every node type in the Parameters panel
    std::printf("3. parameters panel for every node type\n");
    s.newProject();
    app.clearSelection();
    app.paramTypesDrawn.clear();
    std::set<ParamType> registered;
    int created = 0, drawnOk = 0;
    std::string firstFailure;
    for (const NodeTypeDef* d : NodeRegistry::instance().all()) {
        for (const ParamDef& p : d->params) registered.insert(p.type);
        try {
            CommandResult res = s.execute("create_node", {{"type", d->name}}, "gui");
            ++created;
            const Node* n = s.graph().findByName(res.data.value("name", ""));
            if (!n) throw std::runtime_error("created node not found");
            app.select(n->id);
            renderAppFrame(app, window, &off);
            renderAppFrame(app, window, &off);
            ++drawnOk;
        } catch (const std::exception& e) {
            if (firstFailure.empty()) firstFailure = d->name + ": " + e.what();
        }
        // keep the graph small
        if (s.graph().nodes().size() > 12) {
            s.newProject();
            app.clearSelection();
        }
    }
    const size_t types = NodeRegistry::instance().all().size();
    c.ok(created == (int)types && drawnOk == (int)types, std::to_string(drawnOk) + "/" + std::to_string(types) + " node types created, selected and drawn" + (firstFailure.empty() ? "" : " (first failure: " + firstFailure + ")"));
    std::string missing;
    for (ParamType t : registered)
        if (!app.paramTypesDrawn.count(t)) missing += std::string(missing.empty() ? "" : ", ") + paramTypeName(t);
    std::string drawn;
    for (ParamType t : app.paramTypesDrawn) drawn += std::string(drawn.empty() ? "" : " ") + paramTypeName(t);
    c.ok(missing.empty(), "every parameter type in use was drawn: " + drawn + (missing.empty() ? "" : " — missing: " + missing));
    for (ParamType t : {ParamType::Ramp, ParamType::ColorRamp, ParamType::Code, ParamType::Menu, ParamType::Color})
        c.ok(app.paramTypesDrawn.count(t) > 0, std::string("parameter type ") + paramTypeName(t) + " drawn");

    // ------------------------------------------------------------ 4. MCP through HTTP + main-thread queue
    std::printf("4. MCP endpoint\n");
    s.newProject();
    buildDemoGraph(app);
    app.clearSelection();
    app.frameGraph();
    settle(app, window, off, 2, 20);
    const bool up = app.mcp().running();
    c.ok(up, "MCP server running at " + (up ? app.mcp().url() : std::string("(not running)")));
    if (up) {
        const size_t nodesBefore = s.graph().nodes().size();
        const size_t activityBefore = s.activity().size();
        const int port = app.mcp().port();
        std::atomic<bool> done{false};
        std::string replies[3];
        int statuses[3] = {0, 0, 0};
        std::thread client([&] {
            httplib::Client cli("127.0.0.1", port);
            cli.set_read_timeout(60, 0);
            const httplib::Headers h = {{"Accept", "application/json, text/event-stream"}, {"MCP-Protocol-Version", "2025-06-18"}};
            const json reqs[3] = {
                {{"jsonrpc", "2.0"}, {"id", 1}, {"method", "initialize"}, {"params", {{"protocolVersion", "2025-06-18"}, {"capabilities", json::object()}, {"clientInfo", {{"name", "selftest"}, {"version", "1"}}}}}},
                {{"jsonrpc", "2.0"}, {"id", 2}, {"method", "tools/call"}, {"params", {{"name", "create_node"}, {"arguments", {{"type", "geo.torus"}, {"name", "mcp_torus"}, {"position", {0, 320}}, {"display", true}}}}}},
                {{"jsonrpc", "2.0"}, {"id", 3}, {"method", "tools/call"}, {"params", {{"name", "render_preview"}, {"arguments", {{"node", "mcp_torus"}, {"size", 128}}}}}},
            };
            for (int k = 0; k < 3; ++k) {
                auto res = cli.Post("/mcp", h, reqs[k].dump(), "application/json");
                if (res) {
                    statuses[k] = res->status;
                    replies[k] = res->body;
                }
                if (k == 0) cli.Post("/mcp", h, json{{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}}.dump(), "application/json");
            }
            done = true;
        });
        // The main loop keeps drawing; requests run at the start of each frame (McpHost::pump).
        const double t0 = nowSeconds();
        while (!done && nowSeconds() - t0 < 60) {
            glfwWaitEventsTimeout(0.05); // woken by glfwPostEmptyEvent from the HTTP thread
            renderAppFrame(app, window, &off);
        }
        if (!done) {
            app.mcp().stop(); // releases the waiting HTTP thread
        }
        client.join();
        auto parse = [](const std::string& b) {
            try {
                return json::parse(b);
            } catch (...) {
                return json();
            }
        };
        const json r0 = parse(replies[0]), r1 = parse(replies[1]), r2 = parse(replies[2]);
        c.ok(done && statuses[0] == 200 && r0.contains("result") && r0["result"].contains("protocolVersion"), "initialize answered (HTTP " + std::to_string(statuses[0]) + ", protocol " + (r0.contains("result") ? r0["result"].value("protocolVersion", "?") : std::string("?")) + ")");
        c.ok(statuses[1] == 200 && r1.contains("result") && !r1["result"].value("isError", true), "tools/call create_node answered without error");
        bool hasImage = false;
        if (r2.contains("result") && r2["result"].contains("content"))
            for (const json& blk : r2["result"]["content"])
                if (blk.value("type", "") == "image" && blk.value("data", "").size() > 100) hasImage = true;
        c.ok(statuses[2] == 200 && hasImage && !r2["result"].value("isError", true), "tools/call render_preview returned a PNG image block");
        const Node* torus = s.graph().findByName("mcp_torus");
        c.ok(torus && s.graph().nodes().size() == nodesBefore + 1, "GUI graph has the node created over MCP (" + std::to_string(s.graph().nodes().size()) + " nodes)");
        bool mcpLogged = false;
        for (size_t k = activityBefore; k < s.activity().size(); ++k)
            if (s.activity()[k].source == "mcp" && s.activity()[k].command == "create_node") mcpLogged = true;
        c.ok(mcpLogged, "Activity records create_node with source=mcp");
        if (torus) app.select(torus->id);
        app.frameGraph();
        settle(app, window, off, 3, 30);
        c.ok(off.writePng((fs::path(dir) / "activity_mcp.png").string(), &err), "activity_mcp.png (MCP-created torus displayed, Activity shows mcp entries)");

        // ------------------------------------------------------------ 5. undo
        std::printf("5. undo\n");
        app.run("undo", json::object());
        renderAppFrame(app, window, &off);
        c.ok(!s.graph().findByName("mcp_torus") && s.graph().nodes().size() == nodesBefore, "undo removed the MCP-created node");
    }

    // ------------------------------------------------------------ 6. interaction (simulated input)
    std::printf("6. interaction\n");
    runInteractionPass(app, window, off, dir, c);
    std::printf("6b. interaction: edits in progress, undo grouping, key routing, dialogs\n");
    runEditSafetyPass(app, window, off, dir, c);
    std::printf("6c. renderer, playback, playblast, file parameters\n");
    runViewerToolsPass(app, window, off, dir, c);
    std::printf("6d. subnets, loops and assets\n");
    runSubnetPass(app, window, off, dir, c);

    // ------------------------------------------------------------ graph close-up
    s.newProject();
    buildDemoGraph(app);
    if (const Node* n = s.graph().findByName("levels1")) app.select(n->id);
    app.frameGraph();
    settle(app, window, off, 3, 10);
    c.ok(off.writePng((fs::path(dir) / "graph.png").string(), &err), "graph.png");

    std::printf("%d checks, %d failure(s)\n", c.checks, c.failures);
    std::printf(c.failures ? "SELFTEST FAILED\n" : "SELFTEST PASSED\n");
    return c.failures ? 1 : 0;
}

} // namespace vfx::app

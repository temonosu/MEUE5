// Self-test steps added with the second development phase (docs/spec/12-gui.md §5):
//   2b. scenes in the viewport, inspector and node graph (REQ-GUI-012)
//   6c. renderer choice, playback modes and speed, exposure, playblast, file parameters (REQ-GUI-013..015)
// Until the fx module provides scene nodes, step 2b builds its scene with a node type that only exists
// while the self-test runs ("selftest.scene"); scene-producing fx.* node types are exercised as well as
// soon as they are registered.
#include "app/selftest_util.h"

#include "core/scene.h"
#include "render/render.h"

#include <imgui_internal.h>

#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <thread>

namespace vfx::app {

namespace fs = std::filesystem;

namespace {

// ------------------------------------------------------------ the self-test's scene node

// An additive glow mesh, alpha sprites that rise with the frame, one light, an environment background
// and a little bloom: enough to exercise every part of the scene preview.
void cookSelftestScene(CookContext& ctx) {
    auto sc = std::make_shared<Scene>();
    if (GeometryPtr mesh = ctx.geo(0)) {
        SceneItem it;
        it.name = "glow_mesh";
        it.kind = SceneItemKind::Mesh;
        it.geometry = mesh;
        it.material.blend = SceneBlend::Additive;
        it.material.tint = Vec4(1.0f, 0.45f, 0.12f, 1.0f);
        it.material.emissive = 1.5f;
        sc->items.push_back(std::move(it));
    }
    if (GeometryPtr pts = ctx.geo(1)) {
        SceneItem it;
        it.name = "sparks";
        it.kind = SceneItemKind::Sprites;
        it.geometry = pts;
        it.material.blend = SceneBlend::Alpha;
        it.material.tint = Vec4(0.45f, 0.75f, 1.0f, 0.9f);
        it.transform = Mat4::translate(Vec3(0.0f, 0.05f * (float)ctx.frame(), 0.0f));
        it.sizeScale = 2.0f;
        it.sortPriority = 1;
        sc->items.push_back(std::move(it));
    }
    SceneLight light;
    light.color = Vec3(1.0f, 0.92f, 0.85f);
    sc->lights.push_back(light);
    sc->environment.background = Vec4(0.05f, 0.07f, 0.16f, 1.0f);
    sc->hasEnvironment = true;
    sc->post.bloomIntensity = 0.3f;
    ctx.setOutput(sc);
}

void registerSelftestNodes() {
    if (NodeRegistry::instance().find("selftest.scene")) return;
    NodeTypeDef d;
    d.name = "selftest.scene";
    d.label = "Self-test Scene";
    d.category = "Test";
    d.description = "GUI self-test only: a small complete-effect scene (additive mesh, rising sprites, a light, background and bloom).";
    PortDef mesh = geoIn("mesh", true), sprites = geoIn("sprites", true);
    d.inputs = {mesh, sprites};
    d.outputs = {sceneOut()};
    d.time = TimeBehavior::Dependent;
    d.cook = cookSelftestScene;
    NodeRegistry::instance().add(std::move(d));
}

void settle(App& app, InputDriver& d, int minFrames, int maxFrames) {
    const uint64_t before = app.viewportInfo().renders;
    for (int k = 0; k < maxFrames; ++k) {
        d.frame();
        if (k + 1 >= minFrames && app.viewportInfo().renders != before) {
            d.frame(2);
            return;
        }
    }
}

bool near3(Vec4 a, Vec4 b, float tol) { return std::fabs(a.x - b.x) <= tol && std::fabs(a.y - b.y) <= tol && std::fabs(a.z - b.z) <= tol; }

std::string vec3s(Vec4 v) {
    char buf[96];
    std::snprintf(buf, sizeof(buf), "(%.3f, %.3f, %.3f)", v.x, v.y, v.z);
    return buf;
}

bool has(const std::vector<std::string>& v, const char* s) { return std::find(v.begin(), v.end(), s) != v.end(); }

int countFiles(const fs::path& dir, const std::string& suffix) {
    std::error_code ec;
    int n = 0;
    for (const auto& e : fs::directory_iterator(dir, ec))
        if (e.is_regular_file(ec) && e.path().filename().string().size() >= suffix.size() &&
            e.path().filename().string().compare(e.path().filename().string().size() - suffix.size(), suffix.size(), suffix) == 0)
            ++n;
    return n;
}

} // namespace

// ============================================================ 2b. scenes

void runScenePass(App& app, GLFWwindow* window, Offscreen& off, const std::string& dir, Checker& c) {
    registerSelftestNodes();
    InputDriver d(app, window, off);
    Session& s = app.session();
    Graph& g = s.graph();
    std::string err;
    auto R = [&](const std::string& key) { return testRect(key, 3); };
    auto clickKey = [&](const std::string& key) {
        const TestRect* r = R(key);
        if (!r) {
            std::printf("  (widget '%s' not found)\n", key.c_str());
            return false;
        }
        d.click(r->center());
        return true;
    };

    s.newProject();
    app.clearSelection();
    s.execute("edit_graph",
              {{"operations", json::array({{{"op", "create"}, {"type", "geo.grid"}, {"name", "glow_src"}, {"position", {0, 0}}},
                                           {{"op", "create"}, {"type", "geo.sphere"}, {"name", "spark_src"}, {"position", {0, 150}}, {"params", {{"rows", 6}, {"columns", 10}}}},
                                           {{"op", "create"}, {"type", "selftest.scene"}, {"name", "effect"}, {"position", {260, 60}}, {"inputs", {{"mesh", "glow_src"}, {"sprites", "spark_src"}}}, {"display", true}}})}},
              "gui");
    s.setFrame(0);
    if (const Node* n = g.findByName("effect")) app.select(n->id);
    app.frameGraph();
    app.setSceneGrid(false);
    app.setSceneBackground(false);
    app.setViewExposure(0);
    app.resetViewportCamera();
    d.focus();
    app.forceViewportRender();
    settle(app, d, 3, 40);

    // (a) drawn as a scene
    auto vi = app.viewportInfo();
    c.ok(vi.type == DataType::Scene && vi.hasTexture && !vi.uniform && vi.error.empty(),
         "scene: a scene node is shown with renderScene (" + std::to_string(vi.width) + "x" + std::to_string(vi.height) + ", not flat without grid / background" +
             (vi.error.empty() ? "" : ", error: " + vi.error) + ")");
    c.ok(off.writePng((fs::path(dir) / "scene.png").string(), &err), "scene.png (complete-effect scene in the viewport)");

    // (b) background: the environment's unless overridden
    const Vec4 envBg(0.05f, 0.07f, 0.16f, 1.0f), red(0.6f, 0.1f, 0.1f, 1.0f);
    c.ok(near3(vi.corner, envBg, 0.02f), "scene: the default background is the scene's environment " + vec3s(envBg) + " (corner pixel " + vec3s(vi.corner) + ")");
    app.setSceneBackground(true, red);
    settle(app, d, 2, 20);
    const Vec4 overridden = app.viewportInfo().corner;
    app.setSceneBackground(false);
    settle(app, d, 2, 20);
    c.ok(near3(overridden, red, 0.02f) && near3(app.viewportInfo().corner, envBg, 0.02f), "scene: the BG override replaces the background " + vec3s(overridden) + " and turning it off restores it");

    // (c) a time-dependent scene is drawn again when the frame changes
    {
        const uint64_t r0 = app.viewportInfo().renders;
        const DataPtr d0 = app.viewData();
        s.setFrame(12);
        settle(app, d, 2, 20);
        c.ok(app.viewportInfo().renders > r0 && app.viewData() != d0, "scene: changing the frame cooks and renders the scene again");
    }

    // (d) auto framing on sceneRenderBounds
    if (auto sc = std::dynamic_pointer_cast<const Scene>(app.viewData())) {
        const BBox b = sceneRenderBounds(*sc);
        app.frameViewport();
        const PreviewOptions& po = app.viewOptions();
        const Vec3 ctr = (b.min + b.max) * 0.5f;
        const float size = length(b.max - b.min);
        const bool centred = b.valid() && length(po.target - ctr) <= size * 0.02f + 1e-4f && po.distance > 0 && std::isfinite(po.distance);
        c.ok(centred, "scene: framing looks at the centre of sceneRenderBounds (distance " + std::to_string(po.distance) + ")");
        app.resetViewportCamera();
        settle(app, d, 2, 20);
    } else {
        c.ok(false, "scene: the viewport holds the cooked scene");
    }

    // (e) orbit + zoom like geometry
    if (const TestRect* vp = R("vp:canvas")) {
        const float yaw0 = app.viewOptions().yaw;
        d.drag(vp->at(0.5f, 0.5f), vp->at(0.62f, 0.55f), 0, 6);
        d.frame(2);
        const bool orbited = app.viewOptions().yaw != yaw0;
        app.frameViewport();
        const float dist = app.viewOptions().distance;
        d.wheel(vp->at(0.5f, 0.5f), 2);
        d.frame(2);
        c.ok(orbited && app.viewOptions().distance < dist, "scene: LMB drag orbits and the wheel zooms (distance " + std::to_string(dist) + " -> " + std::to_string(app.viewOptions().distance) + ")");
        app.resetViewportCamera();
        settle(app, d, 2, 20);
    } else {
        c.ok(false, "scene: viewport canvas found");
    }

    // (f) grid toggle from the toolbar
    {
        const uint64_t r0 = app.viewportInfo().renders;
        const bool clicked = clickKey("vp:scene_grid");
        settle(app, d, 2, 20);
        const bool on = app.sceneGridOn();
        c.ok(clicked && on && app.viewportInfo().renders > r0, "scene: the Grid checkbox turns the ground grid on and re-renders");
        clickKey("vp:scene_grid");
        settle(app, d, 2, 20);
    }

    // (g) Inspector: Scene tab with items and lights
    {
        ImGui::SetWindowFocus("Inspector");
        d.frame(3);
        const bool tab = clickKey("insp:scene_tab");
        d.frame(3);
        const std::string text = testText("insp:scene");
        c.ok(tab && text == "2 items, 1 light" && R("insp:scene_items"), "scene: the Inspector's Scene tab lists the items and lights (\"" + text + "\")");
        c.ok(off.writePng((fs::path(dir) / "scene_inspector.png").string(), &err), "scene_inspector.png (Inspector Scene tab)");
    }

    // (h) legend and colours
    {
        const std::string legend = testText("graph:legend");
        bool distinct = true;
        for (DataType t : {DataType::Geometry, DataType::Image, DataType::Volume, DataType::None})
            if (dataTypeColor(t) == dataTypeColor(DataType::Scene)) distinct = false;
        c.ok(legend == "geometry image volume scene" && distinct, "scene: the graph legend shows the four data types (\"" + legend + "\") and scene has its own colour");
    }

    // (i) playback plays the composed effect
    {
        const ProjectSettings& st = g.settings;
        s.setFrame(st.frameStart);
        app.setPlayMode(PlayMode::Loop);
        const uint64_t r0 = app.viewportInfo().renders;
        app.setPlaying(true);
        for (int k = 0; k < 8; ++k) {
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
            d.frame();
        }
        app.setPlaying(false);
        d.frame(2);
        c.ok(s.frame() > st.frameStart && app.viewportInfo().renders >= r0 + 3, "scene: playback advances the frame and renders the scene each frame (" + std::to_string(app.viewportInfo().renders - r0) + " renders)");
    }

    // fx.* node types that output a scene (the fx module): every one that can be made on its own is shown
    {
        std::vector<const NodeTypeDef*> fx;
        for (const NodeTypeDef* t : NodeRegistry::instance().all())
            if (t->name.rfind("fx.", 0) == 0 && !t->outputs.empty() && t->outputs[0].type == DataType::Scene) fx.push_back(t);
        if (fx.empty()) std::printf("  (no fx.* scene node types registered yet: the fx scene check is skipped)\n");
        int shown = 0;
        std::string failures;
        for (const NodeTypeDef* t : fx) {
            s.newProject();
            app.clearSelection();
            try {
                s.execute("create_node", {{"type", t->name}, {"name", "fx_probe"}, {"display", true}}, "gui");
            } catch (const std::exception& e) {
                failures += " " + t->name + " (create: " + e.what() + ")";
                continue;
            }
            app.forceViewportRender();
            settle(app, d, 2, 30);
            const auto v = app.viewportInfo();
            if (v.type == DataType::Scene && (v.hasTexture || !v.error.empty())) ++shown;
            else failures += " " + t->name;
        }
        if (!fx.empty())
            c.ok(failures.empty(), "scene: " + std::to_string(shown) + "/" + std::to_string(fx.size()) + " fx.* scene node types are shown as scenes (or report their cook error)" +
                                      (failures.empty() ? "" : " — failed:" + failures));
    }
    s.setFrame(0);
}

// ============================================================ 6c. renderer, playback, playblast, file parameters

void runViewerToolsPass(App& app, GLFWwindow* window, Offscreen& off, const std::string& dir, Checker& c) {
    InputDriver d(app, window, off);
    Session& s = app.session();
    Graph& g = s.graph();
    std::string err;
    auto R = [&](const std::string& key) { return testRect(key, 3); };
    auto clickKey = [&](const std::string& key) {
        const TestRect* r = R(key);
        if (!r) {
            std::printf("  (widget '%s' not found)\n", key.c_str());
            return false;
        }
        d.click(r->center());
        return true;
    };
    auto lastActivity = [&]() -> const Activity* { return s.activity().empty() ? nullptr : &s.activity().back(); };

    // ------------------------------------------------------------ renderer choice (REQ-GUI-013)
    {
        RenderBackend b = RenderBackend::Cpu;
        std::string e;
        const bool none = resolveRendererChoice("", nullptr, b, &e) && b == RenderBackend::Auto;
        const bool envOnly = resolveRendererChoice("", "gpu", b, &e) && b == RenderBackend::Gpu;
        const bool argWins = resolveRendererChoice("cpu", "gpu", b, &e) && b == RenderBackend::Cpu;
        const bool emptyEnv = resolveRendererChoice("", "", b, &e) && b == RenderBackend::Auto;
        e.clear();
        const bool bad = !resolveRendererChoice("fast", nullptr, b, &e) && e.find("cpu, gpu or auto") != std::string::npos;
        c.ok(none && envOnly && argWins && emptyEnv && bad, "renderer: --renderer beats VFXTOOL_RENDERER, neither gives auto, an unknown value is an error (\"" + e + "\")");
    }
    app.setRenderer(RenderBackend::Auto); // (so that picking CPU from the menu is a change)
    s.newProject();
    buildDemoGraph(app);
    app.clearSelection();
    app.frameGraph();
    app.setViewExposure(0);
    app.resetViewportCamera();
    d.focus();
    app.forceViewportRender();
    settle(app, d, 3, 30);
    auto pickRenderer = [&](const char* item) {
        clickKey("menu:View");
        const bool sub = clickKey("menu:Renderer");
        const bool picked = sub && clickKey(std::string("Renderer/") + item);
        d.frame(2);
        settle(app, d, 2, 30);
        return picked;
    };
    {
        const bool picked = pickRenderer("CPU");
        const Activity* a = lastActivity();
        bool logged = false;
        for (size_t k = s.activity().size(); k-- > 0 && k + 8 > s.activity().size();)
            if (s.activity()[k].command == "set_renderer" && s.activity()[k].source == "gui") logged = true;
        const auto vi = app.viewportInfo();
        c.ok(picked && renderBackend() == RenderBackend::Cpu && logged && testText("status:renderer") == "CPU" && vi.hasTexture && vi.backend == "CPU",
             "renderer: View > Renderer > CPU runs set_renderer from the GUI, the status bar reads \"" + testText("status:renderer") + "\" and the viewport draws on the CPU" +
                 (a ? " (last activity: " + a->command + ")" : ""));
        c.ok(vi.texVerified, "renderer: the viewport texture read back from OpenGL matches the CPU preview");
    }
    {
        // An agent switches the renderer (set_renderer over MCP, no menu click, the graph unchanged): the
        // status bar and the viewport follow it like a menu pick.
        const GpuInfo gi = gpuInfo();
        const uint64_t r0 = app.viewportInfo().renders;
        s.execute("set_renderer", {{"backend", "gpu"}}, "mcp");
        d.frame(2);
        settle(app, d, 2, 30);
        const auto vi = app.viewportInfo();
        const std::string label = testText("status:renderer"), note = testText("status:renderer_note");
        const bool labelOk = gi.available ? label.rfind("gpu: GPU", 0) == 0 && note.find("unavailable") == std::string::npos
                                          : label == "gpu: CPU" && note.find("unavailable") != std::string::npos;
        c.ok(renderBackend() == RenderBackend::Gpu && labelOk && vi.renders > r0 && vi.hasTexture && (!gi.available || !vi.fallback.empty() || vi.backend == "GPU"),
             "renderer: set_renderer gpu from an agent refreshes the status bar (\"" + label + "\" " + note + ") and draws the viewport again (" + vi.backend + ")");
        const uint64_t r1 = vi.renders;
        s.execute("set_renderer", {{"backend", "cpu"}}, "mcp");
        d.frame(2);
        settle(app, d, 2, 30);
        const auto v2 = app.viewportInfo();
        c.ok(renderBackend() == RenderBackend::Cpu && testText("status:renderer") == "CPU" && testText("status:renderer_note").empty() && v2.renders > r1 && v2.backend == "CPU",
             "renderer: set_renderer cpu from an agent: the status bar reads \"" + testText("status:renderer") + "\" and the viewport draws on the CPU again");
    }
    {
        const bool picked = pickRenderer("GPU");
        const GpuInfo gi = gpuInfo();
        const auto vi = app.viewportInfo();
        const std::string note = testText("status:renderer_note");
        if (!gi.available) {
            c.ok(picked && renderBackend() == RenderBackend::Gpu && vi.hasTexture && vi.backend == "CPU" && !note.empty() && note.find("CPU") != std::string::npos,
                 "renderer: GPU requested without a usable GPU: the viewport still draws (on the CPU) and the status bar says so (\"" + note + "\")");
        } else {
            const bool gpuDrew = vi.backend == "GPU";
            c.ok(picked && renderBackend() == RenderBackend::Gpu && vi.hasTexture && glfwGetCurrentContext() == window && vi.texVerified,
                 "renderer: GPU (" + gi.device + "): after a " + (gpuDrew ? "GPU" : "CPU fallback") + " render the window's GL context is current and the texture upload matches the picture" +
                     (vi.fallback.empty() ? "" : " (fallback: " + vi.fallback + ")"));
        }
        std::printf("  (GPU renderer: %s)\n", gi.available ? (gi.device + " / " + gi.api).c_str() : ("unavailable: " + gi.reason).c_str());
        // Every recipe once more on the GPU: the GUI must survive it with its context intact, and every
        // picture must have content like the CPU reference's in step 2 (docs/spec/18-gpu-renderer.md).
        if (gi.available) {
            int drawn = 0, flat = 0;
            bool contextOk = true;
            std::string flats;
            for (const RecipeInfo& rcp : Session::recipes()) {
                s.newProject();
                app.clearSelection();
                try {
                    s.execute("apply_recipe", {{"name", rcp.name}, {"mode", "replace"}}, "gui");
                } catch (const std::exception&) {
                    continue;
                }
                const ProjectSettings& st = g.settings;
                s.setFrame(std::floor(((double)st.frameStart + (double)st.frameEnd) * 0.5));
                app.forceViewportRender();
                settle(app, d, 2, 40);
                const auto v = app.viewportInfo();
                contextOk = contextOk && glfwGetCurrentContext() == window;
                if (v.hasTexture && v.error.empty()) ++drawn;
                if (v.uniform) {
                    ++flat;
                    flats += " " + rcp.name;
                }
            }
            c.ok(contextOk && drawn == (int)Session::recipes().size(), "renderer: every recipe draws in the viewport with the GPU renderer and the window's context stays current (" + std::to_string(drawn) + "/" +
                                                                           std::to_string(Session::recipes().size()) + ")");
            c.ok(flat == 0, "renderer: the GPU renderer draws every recipe with content, not one flat colour, at mid-range (" + std::to_string(flat) + " flat" +
                                (flat ? ":" + flats : std::string()) + ")");
            s.newProject();
            buildDemoGraph(app);
            app.clearSelection();
            s.setFrame(0);
            app.forceViewportRender();
            settle(app, d, 2, 30);
        }
    }
    {
        const bool picked = pickRenderer("Auto");
        c.ok(picked && renderBackend() == RenderBackend::Auto && app.viewportInfo().hasTexture, "renderer: View > Renderer > Auto selects auto (status \"" + testText("status:renderer") + "\")");
        const std::string timing = testText("vp:timing");
        c.ok(timing.find("render ") != std::string::npos && (timing.find("CPU") != std::string::npos || timing.find("GPU") != std::string::npos),
             "viewport: the toolbar shows the render time and the renderer (\"" + timing + "\")");
    }

    // ------------------------------------------------------------ playback modes and speed (REQ-GUI-014)
    s.execute("set_project_settings", {{"frame_start", 0}, {"frame_end", 6}}, "gui");
    d.frame(2);
    {
        const bool opened = clickKey("tl:mode");
        d.frame();
        const bool picked = opened && clickKey("tl:mode:Ping-pong");
        d.frame(2);
        const bool sOpened = clickKey("tl:speed");
        d.frame();
        const double interval1 = app.playInterval();
        const bool sPicked = sOpened && clickKey("tl:speed:2x");
        d.frame(2);
        c.ok(picked && app.playMode() == PlayMode::PingPong && sPicked && app.playSpeed() == 2.0f && std::fabs(app.playInterval() - interval1 * 0.5) < 1e-9,
             "timeline: the mode combo selects Ping-pong and the speed combo 2x halves the frame interval (" + std::to_string(app.playInterval() * 1000.0) + " ms)");
        // ping-pong: up to the end, then back
        s.setFrame(4);
        app.setPlaying(true);
        bool reachedEnd = false, cameBack = false;
        for (int k = 0; k < 40 && !cameBack; ++k) {
            std::this_thread::sleep_for(std::chrono::milliseconds((int)(app.playInterval() * 1000.0) + 5));
            d.frame();
            if (s.frame() == 6) reachedEnd = true;
            if (reachedEnd && s.frame() <= 3) cameBack = true;
        }
        const bool stillPlaying = app.playing();
        app.setPlaying(false);
        c.ok(reachedEnd && cameBack && stillPlaying, "timeline: Ping-pong plays to the last frame and back (now at " + std::to_string((int)s.frame()) + ")");
        // once: stops at the end
        app.setPlayMode(PlayMode::Once);
        s.setFrame(4);
        app.setPlaying(true);
        for (int k = 0; k < 40 && app.playing(); ++k) {
            std::this_thread::sleep_for(std::chrono::milliseconds((int)(app.playInterval() * 1000.0) + 5));
            d.frame();
        }
        c.ok(!app.playing() && s.frame() == 6, "timeline: Once stops on the last frame (" + std::to_string((int)s.frame()) + ")");
        app.setPlayMode(PlayMode::Loop);
        app.setPlaySpeed(1.0f);
        s.setFrame(0);
        d.frame(2);
    }

    // ------------------------------------------------------------ exposure on a 3D preview
    {
        app.setViewExposure(0);
        settle(app, d, 2, 20);
        const Vec4 c0 = app.viewportInfo().corner;
        app.setViewExposure(2);
        settle(app, d, 2, 20);
        const Vec4 c1 = app.viewportInfo().corner;
        app.setViewExposure(0);
        settle(app, d, 2, 20);
        const bool fourTimes = c0.x > 0.01f && std::fabs(c1.x / c0.x - 4.0f) < 0.08f && std::fabs(c1.z / c0.z - 4.0f) < 0.08f;
        c.ok(app.viewportInfo().type == DataType::Geometry && fourTimes, "viewport: exposure +2 makes the 3D picture 4x brighter (background " + vec3s(c0) + " -> " + vec3s(c1) + ")");
    }

    // ------------------------------------------------------------ playblast
    {
        const fs::path seqDir = fs::path(dir) / "playblast seq";
        std::error_code ec;
        fs::remove_all(seqDir, ec);
        const bool opened = clickKey("vp:playblast");
        d.frame(2);
        const bool dialog = R("pb:render") != nullptr;
        c.ok(opened && dialog, "playblast: the Viewport's Playblast... button opens the playblast dialog");
        if (dialog) c.ok(off.writePng((fs::path(dir) / "playblast_dialog.png").string(), &err), "playblast_dialog.png");
        App::PlayblastSettings& ps = app.playblastSettings;
        ps.contactSheet = false;
        ps.start = 0;
        ps.end = 3;
        ps.step = 1;
        ps.size = 96;
        d.frame();
        if (dialog) {
            clickKey("pb:dir");
            d.replaceText(seqDir.string().c_str());
            clickKey("pb:render");
            d.frame(4);
        }
        const int pngs = countFiles(seqDir, ".png");
        const bool named = fs::exists(seqDir / "twist1.0000.png", ec) && fs::exists(seqDir / "twist1.0003.png", ec);
        const Activity* a = lastActivity();
        c.ok(pngs == 4 && named && a && a->command == "playblast" && !a->error && !R("pb:render"),
             "playblast: frames 0-3 of twist1 are written as a PNG sequence into the typed directory (" + std::to_string(pngs) + " files)");
        App::PlayblastSettings sheet = ps;
        sheet.contactSheet = true;
        sheet.end = 6;
        sheet.directory = seqDir.string();
        const std::vector<std::string> files = app.playblast(sheet, &err);
        c.ok(files.size() == 1 && fs::exists(seqDir / "twist1_contact.png", ec) && countFiles(seqDir, ".png") == 5, "playblast: a contact sheet of frames 0-6 is one PNG (twist1_contact.png)");
    }

    // ------------------------------------------------------------ File parameters (REQ-GUI-015)
    {
        const NodeTypeDef* load = NodeRegistry::instance().find("img.load");
        const ParamDef* fp = load ? load->findParam("file") : nullptr;
        const std::vector<std::string> imgF = fp ? fileParamFilters(*load, *fp) : std::vector<std::string>();
        NodeTypeDef mesh;
        mesh.name = "geo.load";
        mesh.category = "Geometry/Import";
        mesh.description = "Loads a mesh file.";
        const ParamDef meshParam = P::File("file").tip("Mesh file: OBJ, glTF / GLB, FBX, PLY or STL.");
        const std::vector<std::string> meshF = fileParamFilters(mesh, meshParam);
        NodeTypeDef bare;
        bare.name = "geo.load_other";
        bare.category = "Geometry/Import";
        const std::vector<std::string> catF = fileParamFilters(bare, P::File("path"));
        c.ok(has(imgF, ".png") && has(imgF, ".exr") && has(meshF, ".obj") && has(meshF, ".glb") && has(meshF, ".fbx") && !has(meshF, ".png") && has(catF, ".stl"),
             "file params: filters come from the formats named in the help (img.load: " + std::to_string(imgF.size()) + " extensions, mesh: " + std::to_string(meshF.size()) +
                 ") or the node's category");
        int fileParams = 0, withFilters = 0;
        std::string missing;
        for (const NodeTypeDef* t : NodeRegistry::instance().all())
            for (const ParamDef& p : t->params)
                if (p.type == ParamType::File) {
                    ++fileParams;
                    if (!fileParamFilters(*t, p).empty()) ++withFilters;
                    else missing += " " + t->name + "." + p.name;
                }
        c.ok(fileParams > 0 && withFilters == fileParams, "file params: " + std::to_string(withFilters) + "/" + std::to_string(fileParams) + " registered File parameters get extension filters" + missing);
        s.newProject();
        app.clearSelection();
        s.execute("create_node", {{"type", "img.load"}, {"name", "tex_in"}}, "gui");
        if (const Node* n = g.findByName("tex_in")) app.select(n->id);
        d.frame(3);
        const bool clicked = clickKey("file:browse:file");
        d.frame(2);
        const bool open = app.fileDialog.isOpen() && app.fileDialog.mode() == FileDialog::Mode::Open && has(app.fileDialog.filters(), ".png") && R("fd:ok");
        c.ok(clicked && open, "file params: img.load's Browse... opens the file dialog filtered to image formats (" + std::to_string(app.fileDialog.filters().size()) + " extensions)");
        // While the dialog is open an agent replaces the project and a new node gets tex_in's id: the
        // file picked afterwards must not land on it.
        const Node* tex = g.findByName("tex_in");
        const NodeId texId = tex ? tex->id : 0;
        s.execute("new_project", json::object(), "mcp");
        NodeId lastId = 0;
        for (int k = 0; k < 64 && lastId + 1 < texId; ++k) {
            const std::string nm = s.execute("create_node", {{"type", "img.noise"}, {"name", "pad" + std::to_string(k)}}, "mcp").data.value("name", "");
            if (const Node* p = g.findByName(nm)) lastId = p->id;
        }
        s.execute("create_node", {{"type", "geo.load"}, {"name", "hero_mesh"}}, "mcp");
        d.frame(2);
        const Node* hero = g.findByName("hero_mesh");
        const fs::path chosen = fs::absolute(fs::path(dir) / "chosen plate.png");
        if (FILE* f = std::fopen(chosen.string().c_str(), "wb")) {
            std::fputs("x", f);
            std::fclose(f);
        }
        bool typed = false;
        if (const TestRect* r = R("fd:file")) {
            d.click(r->center());
            d.replaceText(chosen.string().c_str());
            d.key(ImGuiKey_Enter);
            d.frame(3);
            typed = true;
        }
        hero = g.findByName("hero_mesh");
        c.ok(hero && hero->id == texId && typed && !app.fileDialog.isOpen() && hero->param("file").s.empty() && app.statusIsError(),
             "file params: a file picked after the project was replaced is not written into the unrelated node that reuses the id (\"" + app.statusMessage() + "\")");
        app.fileDialog.close();
        d.frame(3);
    }
    s.setFrame(0);
}

} // namespace vfx::app

// vfxtool — desktop application entry point (docs/spec/12-gui.md §3).
#include "app/frontend.h"
#include "app/gl_headers.h"
#include "core/version.h"

#include <GLFW/glfw3.h>
#include <imgui.h>
#include <imgui_impl_glfw.h>
#include <imgui_impl_opengl3.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>

#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

namespace vfx::app {

void renderAppFrame(App& app, GLFWwindow* window, Offscreen* target) {
    ImGui_ImplOpenGL3_NewFrame();
    ImGui_ImplGlfw_NewFrame();
    ImGuiIO& io = ImGui::GetIO();
    if (target) {
        // Hidden windows still report their size; make sure ImGui sees a valid display.
        int w = 0, h = 0, fw = 0, fh = 0;
        glfwGetWindowSize(window, &w, &h);
        glfwGetFramebufferSize(window, &fw, &fh);
        if (w > 0 && h > 0) {
            io.DisplaySize = ImVec2((float)w, (float)h);
            io.DisplayFramebufferScale = ImVec2((float)fw / (float)w, (float)fh / (float)h);
        }
    }
    ImGui::NewFrame();
    app.frame();
    ImGui::Render();
    int fw = 0, fh = 0;
    glfwGetFramebufferSize(window, &fw, &fh);
    if (target) {
        target->ensure(fw, fh);
        target->bind();
    }
    glViewport(0, 0, fw, fh);
    glClearColor(0.08f, 0.085f, 0.095f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
    if (target) {
        glFinish();
        Offscreen::unbind();
    }
}

bool captureScreenshot(App& app, GLFWwindow* window, Offscreen& target, const std::string& path, int frames, std::string* error) {
    for (int k = 0; k < frames; ++k) {
        glfwPollEvents();
        renderAppFrame(app, window, &target);
    }
    return target.writePng(path, error);
}

bool buildDemoGraph(App& app) {
    Session& s = app.session();
    if (!s.graph().nodes().empty()) return false;
    const json fire = {{"interp", "smooth"},
                       {"keys", json::array({{{"pos", 0.0}, {"value", json::array({0.0, 0.0, 0.0, 1.0})}},
                                             {{"pos", 0.35}, {"value", json::array({0.55, 0.05, 0.02, 1.0})}},
                                             {{"pos", 0.7}, {"value", json::array({1.0, 0.55, 0.08, 1.0})}},
                                             {{"pos", 1.0}, {"value", json::array({1.0, 0.95, 0.75, 1.0})}}})}};
    const json falloff = {{"interp", "smooth"}, {"keys", json::array({{{"pos", 0.0}, {"value", 0.0}}, {{"pos", 0.5}, {"value", 1.0}}, {{"pos", 1.0}, {"value", 0.2}}})}};
    const json ops = json::array({
        {{"op", "create"}, {"type", "img.noise"}, {"name", "noise1"}, {"position", {0, 0}},
         {"params", {{"width", 256}, {"height", 256}, {"scale", 5.0}, {"offset", json::array({0, 0, "=$T*0.5"})}}}},
        {{"op", "create"}, {"type", "img.levels"}, {"name", "levels1"}, {"position", {230, 0}}, {"inputs", {{"image", "noise1"}}},
         {"params", {{"in_black", 0.25}, {"in_white", 0.8}}}},
        {{"op", "create"}, {"type", "img.ramp"}, {"name", "fire_ramp"}, {"position", {460, 0}}, {"inputs", {{"image", "levels1"}}}, {"params", {{"color_ramp", fire}}}},
        {{"op", "create"}, {"type", "geo.sphere"}, {"name", "sphere1"}, {"position", {0, 150}}, {"params", {{"rows", 32}, {"columns", 64}}}},
        {{"op", "create"}, {"type", "geo.wrangle"}, {"name", "wobble"}, {"position", {230, 150}}, {"inputs", {{"geometry", "sphere1"}}},
         {"params", {{"code", "// radial wobble shaped by the ramp\nfloat k = chramp(\"ramp\", @P.y * 0.5 + 0.5);\n@P *= 1 + sin(@P.x * 6 + $T * 3) * 0.12 * k;\n@Cd = chramp(\"color_ramp\", k).xyz;"},
                      {"ramp", falloff},
                      {"color_ramp", fire}}}},
        {{"op", "create"}, {"type", "geo.twist"}, {"name", "twist1"}, {"position", {460, 150}}, {"inputs", {{"geometry", "wobble"}}}, {"params", {{"angle", 60.0}}}, {"display", true}},
    });
    try {
        s.execute("edit_graph", {{"operations", ops}}, "gui");
    } catch (const std::exception& e) {
        std::fprintf(stderr, "vfxtool: demo graph failed: %s\n", e.what());
        return false;
    }
    return true;
}

} // namespace vfx::app

namespace {

const char* kUsage =
    "usage: vfxtool [project.vfxproj] [options]\n"
    "  --port N             MCP HTTP port (default 7801; +1..+9 are tried when busy)\n"
    "  --no-mcp             do not start the MCP server\n"
    "  --recipe NAME        apply a recipe at startup\n"
    "  --select NODE        select a node at startup\n"
    "  --frame F            start at frame F\n"
    "  --screenshot FILE    render the UI offscreen (hidden window), save a PNG and exit\n"
    "  --size WxH           window size (default 1600x1000)\n"
    "  --selftest [DIR]     run the GUI self-test (screenshots into DIR), exit code 0 / 1\n"
    "  --renderer R         cpu, gpu or auto (default auto; also read from VFXTOOL_RENDERER)\n";

std::string executableDir(const char* argv0) {
    namespace fs = std::filesystem;
    std::error_code ec;
#if defined(__APPLE__)
    char buf[4096];
    uint32_t size = sizeof(buf);
    if (_NSGetExecutablePath(buf, &size) == 0) return fs::weakly_canonical(buf, ec).parent_path().string();
#endif
    return fs::weakly_canonical(fs::absolute(argv0, ec), ec).parent_path().string();
}

void glfwError(int code, const char* msg) { std::fprintf(stderr, "vfxtool: GLFW error %d: %s\n", code, msg); }

} // namespace

int main(int argc, char** argv) {
    using namespace vfx::app;
    Options opt;
    std::string rendererArg;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&](const char* what) -> std::string {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "vfxtool: %s needs a value\n%s", what, kUsage);
                std::exit(2);
            }
            return argv[++i];
        };
        if (a == "--port") {
            const std::string v = next("--port");
            char* end = nullptr;
            const long port = std::strtol(v.c_str(), &end, 10);
            if (v.empty() || *end != '\0' || port < 1 || port > 65535) {
                std::fprintf(stderr, "vfxtool: --port expects a TCP port number from 1 to 65535 (got '%s')\n", v.c_str());
                return 2;
            }
            opt.port = (int)port;
        } else if (a == "--no-mcp") opt.noMcp = true;
        else if (a == "--recipe") opt.recipe = next("--recipe");
        else if (a == "--select") opt.select = next("--select");
        else if (a == "--frame") {
            const std::string v = next("--frame");
            char* end = nullptr;
            opt.frame = std::strtod(v.c_str(), &end);
            if (v.empty() || *end != '\0' || !std::isfinite(opt.frame)) {
                std::fprintf(stderr, "vfxtool: --frame expects a number (got '%s')\n", v.c_str());
                return 2;
            }
            opt.hasFrame = true;
        } else if (a == "--screenshot") opt.screenshot = next("--screenshot");
        else if (a == "--renderer") {
            rendererArg = next("--renderer");
            if (rendererArg.empty()) rendererArg = "?"; // an explicitly empty value is an error, not "unset"
        }
        else if (a == "--size") {
            const std::string v = next("--size");
            if (std::sscanf(v.c_str(), "%dx%d", &opt.width, &opt.height) != 2 || opt.width < 320 || opt.height < 240) {
                std::fprintf(stderr, "vfxtool: --size expects WxH (e.g. 1600x1000)\n");
                return 2;
            }
        } else if (a == "--selftest") {
            opt.selftest = true;
            if (i + 1 < argc && argv[i + 1][0] != '-') opt.selftestDir = argv[++i];
        } else if (a == "--help" || a == "-h") {
            std::fputs(kUsage, stdout);
            return 0;
        } else if (a == "--version") {
            std::printf("%s %s\n", VFX_PRODUCT_NAME, VFX_VERSION);
            return 0;
        } else if (a.rfind("-psn_", 0) == 0) {
            // Process serial number some macOS versions pass to apps started from Finder: ignore it.
        } else if (!a.empty() && a[0] == '-') {
            std::fprintf(stderr, "vfxtool: unknown option '%s'\n%s", a.c_str(), kUsage);
            return 2;
        } else opt.project = a;
    }
    if (opt.selftest && opt.selftestDir.empty()) opt.selftestDir = "vfxtool-selftest";
    {
        std::string err;
        if (!resolveRendererChoice(rendererArg, std::getenv("VFXTOOL_RENDERER"), opt.renderer, &err)) {
            std::fprintf(stderr, "vfxtool: %s\n", err.c_str());
            return 2;
        }
        const char* env = std::getenv("VFXTOOL_RENDERER");
        opt.rendererGiven = !rendererArg.empty() || (env && *env);
    }
    // Opening or saving a project changes the working directory (relative file parameters resolve
    // against the project): resolve the output paths now, while they still mean what the user typed.
    {
        std::error_code ec;
        const auto absolute = [&](std::string& path) {
            if (path.empty()) return;
            const std::filesystem::path p = std::filesystem::absolute(path, ec);
            if (!ec) path = p.lexically_normal().string();
        };
        absolute(opt.selftestDir);
        absolute(opt.screenshot);
    }

    glfwSetErrorCallback(glfwError);
#if defined(__APPLE__)
    // Headless runs must not show a Dock icon or menu bar, nor take focus from the user.
    if (opt.headless()) glfwInitHint(GLFW_COCOA_MENUBAR, GLFW_FALSE);
    // Inside VFXTool.app GLFW would otherwise change into Contents/Resources, and new files would be
    // written into the app bundle. An app started from Finder or the Dock runs in "/": use the home folder.
    glfwInitHint(GLFW_COCOA_CHDIR_RESOURCES, GLFW_FALSE);
    {
        std::error_code ec;
        const char* home = std::getenv("HOME");
        if (home && *home && std::filesystem::current_path(ec) == std::filesystem::path("/"))
            std::filesystem::current_path(home, ec);
    }
#endif
    if (!glfwInit()) {
        std::fprintf(stderr, "vfxtool: cannot initialise GLFW\n");
        return 1;
    }
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 2);
    glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
    glfwWindowHint(GLFW_OPENGL_FORWARD_COMPAT, GL_TRUE);
#if defined(__APPLE__)
    glfwWindowHint(GLFW_COCOA_RETINA_FRAMEBUFFER, GLFW_TRUE);
#endif
    if (opt.headless()) {
        glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
        glfwWindowHint(GLFW_FOCUS_ON_SHOW, GLFW_FALSE);
    }
    GLFWwindow* window = glfwCreateWindow(opt.width, opt.height, "VFXTool", nullptr, nullptr);
    if (!window) {
        std::fprintf(stderr, "vfxtool: cannot create an OpenGL 3.2 window\n");
        glfwTerminate();
        return 1;
    }
    glfwMakeContextCurrent(window);
    glfwSwapInterval(opt.headless() ? 0 : 1);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
    io.ConfigWindowsMoveFromTitleBarOnly = true;
    ImGui_ImplGlfw_InitForOpenGL(window, true);
    ImGui_ImplOpenGL3_Init("#version 150");
    float sx = 1, sy = 1;
    glfwGetWindowContentScale(window, &sx, &sy);
    {
        int w = 0, fw = 0, h = 0, fh = 0;
        glfwGetWindowSize(window, &w, &h);
        glfwGetFramebufferSize(window, &fw, &fh);
        if (w > 0) sx = std::max(sx, (float)fw / (float)w);
    }
    loadFonts(std::max(1.0f, sx));
    applyTheme();

    int rc = 0;
    {
        App app(window, opt);
        app.executableDir = executableDir(argv[0]);
        if (opt.selftest) {
            rc = runSelfTest(app, window, opt.selftestDir);
        } else if (!opt.screenshot.empty()) {
            if (opt.project.empty() && opt.recipe.empty()) buildDemoGraph(app);
            if (app.selection.empty()) {
                const vfx::Graph& g = app.session().graph();
                if (const vfx::Node* n = g.findByName(opt.select.empty() ? "wobble" : opt.select)) app.select(n->id);
            }
            app.frameGraph();
            Offscreen target;
            std::string err;
            if (!captureScreenshot(app, window, target, opt.screenshot, 8, &err)) {
                std::fprintf(stderr, "vfxtool: cannot write screenshot '%s': %s\n", opt.screenshot.c_str(), err.c_str());
                rc = 1;
            } else std::printf("vfxtool: screenshot written to %s (%dx%d)\n", opt.screenshot.c_str(), target.width(), target.height());
        } else {
            std::string title;
            while (true) {
                if (app.wantsRedraw() || app.mcp().hasPending()) glfwPollEvents();
                else glfwWaitEventsTimeout(0.5);
                if (glfwWindowShouldClose(window)) {
                    glfwSetWindowShouldClose(window, GLFW_FALSE);
                    app.requestQuit();
                }
                renderAppFrame(app, window, nullptr);
                glfwSwapBuffers(window);
                const std::string t = app.windowTitle();
                if (t != title) {
                    glfwSetWindowTitle(window, t.c_str());
                    title = t;
                }
                if (app.quitRequested()) break;
            }
        }
        app.mcp().stop(); // no HTTP thread may outlive the session
    }

    ImGui_ImplOpenGL3_Shutdown();
    ImGui_ImplGlfw_Shutdown();
    ImGui::DestroyContext();
    glfwDestroyWindow(window);
    glfwTerminate();
    return rc;
}

// Application shell: menu bar, dock layout, status bar, shortcuts, file actions and confirmations.
#include "app/app.h"

#include "core/version.h"

#include <GLFW/glfw3.h>
#include <imgui.h>
#include <imgui_internal.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>

namespace vfx::app {

namespace fs = std::filesystem;

double nowSeconds() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

std::string formatBytes(size_t b) {
    char buf[32];
    if (b < 1024) std::snprintf(buf, sizeof(buf), "%zu B", b);
    else if (b < (size_t)1 << 20) std::snprintf(buf, sizeof(buf), "%.1f KB", (double)b / 1024.0);
    else if (b < (size_t)1 << 30) std::snprintf(buf, sizeof(buf), "%.1f MB", (double)b / (1024.0 * 1024.0));
    else std::snprintf(buf, sizeof(buf), "%.2f GB", (double)b / (1024.0 * 1024.0 * 1024.0));
    return buf;
}

std::string formatMs(double ms) {
    char buf[32];
    if (ms < 1) std::snprintf(buf, sizeof(buf), "%.2f ms", ms);
    else if (ms < 100) std::snprintf(buf, sizeof(buf), "%.1f ms", ms);
    else if (ms < 10000) std::snprintf(buf, sizeof(buf), "%.0f ms", ms);
    else std::snprintf(buf, sizeof(buf), "%.1f s", ms / 1000.0);
    return buf;
}

// ---------------------------------------------------------------- construction

bool resolveRendererChoice(const std::string& arg, const char* env, RenderBackend& out, std::string* error) {
    std::string choice = arg;
    const char* from = "--renderer";
    if (choice.empty() && env && *env) {
        choice = env;
        from = "VFXTOOL_RENDERER";
    }
    if (choice.empty()) {
        out = RenderBackend::Auto;
        return true;
    }
    if (!parseRenderBackend(choice, out)) {
        if (error) *error = std::string(from) + " must be cpu, gpu or auto (got '" + choice + "')";
        return false;
    }
    return true;
}

App::App(GLFWwindow* window, const Options& opt) : window_(window), opt_(opt) {
    screenshotMode = opt.headless();
    // Renderer preference (REQ-GUI-013). Probing the GPU creates its off-screen context; the window's
    // context is made current again afterwards.
    setRenderBackend(opt.renderer);
    refreshRendererInfo();
    ImGuiIO& io = ImGui::GetIO();
    if (opt.headless()) {
        io.IniFilename = nullptr; // tests always use the default layout and never touch the user's settings
    } else {
        std::error_code ec;
        const fs::path dir = fs::path(homeDirectory()) / "Library" / "Application Support" / "VFXTool";
        fs::create_directories(dir, ec);
        iniPath_ = (dir / "imgui.ini").string();
        io.IniFilename = iniPath_.c_str();
    }

    mcp_ = std::make_unique<McpHost>(&session_);
    mcp_->wake = [] { glfwPostEmptyEvent(); };
    if (!opt.noMcp) {
        std::string err;
        if (mcp_->start(opt.port, 10, &err)) session_.log("gui", "mcp_server", "MCP server listening on " + mcp_->url());
        else {
            session_.log("gui", "mcp_server", "MCP server not started: " + err, true);
            status("MCP server not started: " + err, true);
        }
    }

    if (!opt.project.empty()) {
        try {
            session_.openProject(opt.project);
            session_.log("gui", "open_project", opt.project);
        } catch (const std::exception& e) {
            status(std::string("Open failed: ") + e.what(), true);
        }
    }
    if (!opt.recipe.empty()) applyRecipe(opt.recipe);
    if (!opt.select.empty())
        if (Node* n = session_.graph().findByName(opt.select)) select(n->id);
    if (opt.hasFrame) session_.setFrame(opt.frame);
    lastActivityCount_ = session_.activity().size();
}

App::~App() {
    if (mcp_) mcp_->stop(); // releases HTTP threads before the session goes away
}

std::string App::windowTitle() const {
    std::string t = session_.graph().settings.name;
    if (!session_.projectPath().empty()) t = fs::path(session_.projectPath()).filename().string();
    if (session_.dirty()) t += " *";
    t += " — VFXTool";
    if (mcp_ && mcp_->running()) t += "  [MCP " + mcp_->url() + "]";
    return t;
}

// ---------------------------------------------------------------- renderer (REQ-GUI-013)

void App::refreshRendererInfo() {
    shownBackend_ = renderBackend();
    if (renderBackend() == RenderBackend::Cpu) gpu_ = GpuInfo(); // (no probe: the GPU context is only made when asked for)
    else gpu_ = gpuInfo();
    if (window_ && glfwGetCurrentContext() != window_) glfwMakeContextCurrent(window_);
}

bool App::setRenderer(RenderBackend b) {
    CommandResult r;
    const bool ok = run("set_renderer", {{"backend", renderBackendName(b)}}, &r);
    if (window_ && glfwGetCurrentContext() != window_) glfwMakeContextCurrent(window_);
    if (!ok) return false;
    refreshRendererInfo();
    view_.dirty = true; // the cook cache was cleared: draw again with the new renderer
    view_.fallback.clear();
    if (r.data.contains("warning")) status(r.data["warning"].get<std::string>(), true);
    else status("Renderer: " + rendererLabel());
    return true;
}

std::string App::rendererLabel() const {
    const RenderBackend pref = renderBackend();
    if (pref == RenderBackend::Cpu) return "CPU";
    std::string active = gpu_.available ? "GPU" + (gpu_.device.empty() ? std::string() : " " + gpu_.device) : "CPU";
    return std::string(pref == RenderBackend::Auto ? "auto: " : "gpu: ") + active;
}

std::string App::rendererNote() const {
    const RenderBackend pref = renderBackend();
    if (pref == RenderBackend::Cpu) return {};
    if (!view_.fallback.empty()) return "GPU fallback -> CPU: " + view_.fallback;
    if (pref == RenderBackend::Gpu && !gpu_.available) return "GPU unavailable -> CPU: " + (gpu_.reason.empty() ? std::string("no usable GPU") : gpu_.reason);
    return {};
}

// ---------------------------------------------------------------- selection / status

void App::select(NodeId id, bool additive) {
    if (!additive) selection.clear();
    if (additive && selection.count(id)) {
        selection.erase(id);
        if (primary == id) primary = selection.empty() ? 0 : *selection.begin();
        return;
    }
    selection.insert(id);
    primary = id;
}

void App::clearSelection() {
    selection.clear();
    primary = 0;
}

Node* App::paramNode() {
    if (Node* n = viewGraph().find(primary)) return n;
    return viewGraph().find(viewGraph().displayNode);
}

void App::status(const std::string& msg, bool error) {
    statusMsg_ = msg;
    statusError_ = error;
    statusTime_ = nowSeconds();
}

bool App::run(const std::string& command, const json& args, CommandResult* out) {
    try {
        CommandResult r = session_.execute(command, args, "gui");
        if (out) *out = std::move(r);
        return true;
    } catch (const std::exception& e) {
        status(e.what(), true);
        return false;
    }
}

bool App::edit(const std::string& label, const std::function<void(Graph&)>& fn, const std::string& mergeKey, bool logIt) {
    try {
        session_.mutate(label, fn, mergeKey);
        if (logIt) session_.log("gui", label, "");
        return true;
    } catch (const std::exception& e) {
        status(label + ": " + e.what(), true);
        return false;
    }
}

ImVec2 App::graphViewCenter() const {
    const ImVec2 c((graph_.canvasMin.x + graph_.canvasMax.x) * 0.5f, (graph_.canvasMin.y + graph_.canvasMax.y) * 0.5f);
    return ImVec2((c.x - graph_.canvasMin.x) / graph_.zoom - graph_.pan.x, (c.y - graph_.canvasMin.y) / graph_.zoom - graph_.pan.y);
}

bool App::wantsRedraw() const {
    // (ImGui feeds queued input events to the UI one frame at a time: keep going while some are waiting)
    return playing_ || redrawFrames_ > 0 || view_.interacting || cookingNotice_ || graph_.mode != GraphView::Mode::None || GImGui->InputEventsQueue.Size > 0 ||
           ImGui::IsMouseDown(ImGuiMouseButton_Left) || ImGui::IsMouseDown(ImGuiMouseButton_Right) || ImGui::IsMouseDown(ImGuiMouseButton_Middle);
}

// ---------------------------------------------------------------- frame

void App::frame() {
    if (redrawFrames_ > 0) --redrawFrames_;
    if (mcp_ && mcp_->pump() > 0) redrawFrames_ = std::max(redrawFrames_, 3);
    // The renderer can change without the menu (an agent's set_renderer, which leaves the graph alone):
    // probe the GPU again and draw the picture again with the renderer now chosen (REQ-GUI-013).
    if (renderBackend() != shownBackend_) {
        refreshRendererInfo();
        view_.dirty = true;
        view_.fallback.clear();
        redrawFrames_ = std::max(redrawFrames_, 3);
    }
    // A popup opened by this frame's input (context menu, add-node popup, a dialog) is only visible from
    // the next frame on, and hover / focus changes settle a frame late too: draw a few more frames after
    // any input instead of sleeping until the next event.
    if (GImGui->InputEventsTrail.Size > 0) redrawFrames_ = std::max(redrawFrames_, 3);

    // Drop selections of nodes that no longer exist (undo, MCP delete, open).
    validateViewPath();
    for (auto it = selection.begin(); it != selection.end();)
        it = viewGraph().find(*it) ? std::next(it) : selection.erase(it);
    if (primary && !viewGraph().find(primary)) primary = selection.empty() ? 0 : *selection.begin();
    if (session_.changeCount() != lastChange_) {
        lastChange_ = session_.changeCount();
        redrawFrames_ = std::max(redrawFrames_, 2);
    }

    tickPlayback();
    handleShortcuts();
    if (!focusPanel_.empty()) {
        ImGui::SetWindowFocus(focusPanel_.c_str());
        focusPanel_.clear();
    }
    paramWidgets_ = 0;

    drawMenuBar();
    drawStatusBar();
    drawDockSpace();
    if (showViewport) drawViewport();
    if (showGraph) drawNodeGraph();
    if (showParams) drawParameters();
    else if (activeText_.kind != TextEdit::Kind::None) { // the panel was closed while a field was being edited
        flushTextEdit();
        activeText_ = lastActiveText_ = TextEdit();
    }
    if (showTimeline) drawTimeline();
    if (showInspector) drawInspector();
    if (showActivity) drawActivity();
    if (showAssets) drawAssets();
    if (showGuide) drawGuide();
    if (showDemo) ImGui::ShowDemoWindow(&showDemo);
    drawConfirmDialogs();
    drawPlayblastPopup();
    drawSaveAssetPopup();
    fileDialog.draw();
}

// ---------------------------------------------------------------- dock layout

void App::drawDockSpace() {
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const ImGuiID id = ImGui::GetID("VFXToolDockSpace");
    ImGuiDockNode* node = ImGui::DockBuilderGetNode(id);
    if (resetLayout_ || !layoutBuilt_) {
        if (resetLayout_ || !node || !node->IsSplitNode()) buildDefaultLayout(id);
        layoutBuilt_ = true;
        resetLayout_ = false;
    }
    ImGui::DockSpaceOverViewport(id, vp, ImGuiDockNodeFlags_None);
}

void App::buildDefaultLayout(unsigned int dockspace) {
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::DockBuilderRemoveNode(dockspace);
    ImGui::DockBuilderAddNode(dockspace, ImGuiDockNodeFlags_DockSpace);
    ImGui::DockBuilderSetNodeSize(dockspace, vp->WorkSize);
    ImGuiID right = 0, main = 0;
    ImGui::DockBuilderSplitNode(dockspace, ImGuiDir_Right, 0.25f, &right, &main);
    ImGuiID bottom = 0, top = 0;
    ImGui::DockBuilderSplitNode(main, ImGuiDir_Down, 0.50f, &bottom, &top);
    ImGuiID timeline = 0, upper = 0;
    ImGui::DockBuilderSplitNode(top, ImGuiDir_Down, 0.10f, &timeline, &upper);
    ImGuiID side = 0, viewport = 0;
    ImGui::DockBuilderSplitNode(upper, ImGuiDir_Right, 0.34f, &side, &viewport);
    const float timelineH = ImGui::GetFrameHeight() + 6.0f * 2 + 2; // one row + the Timeline window padding
    ImGui::DockBuilderSetNodeSize(timeline, ImVec2(vp->WorkSize.x * 0.75f, timelineH));
    ImGui::DockBuilderDockWindow("Viewport", viewport);
    ImGui::DockBuilderDockWindow("Inspector", side);
    ImGui::DockBuilderDockWindow("Activity", side);
    ImGui::DockBuilderDockWindow("Assets", side);
    ImGui::DockBuilderDockWindow("Timeline", timeline);
    ImGui::DockBuilderDockWindow("Node Graph", bottom);
    ImGui::DockBuilderDockWindow("Parameters", right);
    if (ImGuiDockNode* t = ImGui::DockBuilderGetNode(timeline)) t->LocalFlags |= ImGuiDockNodeFlags_NoTabBar | ImGuiDockNodeFlags_NoResizeY;
    ImGui::DockBuilderFinish(dockspace);
    showGraph = showParams = showViewport = showTimeline = showInspector = showActivity = showAssets = true;
}

// ---------------------------------------------------------------- menu bar

namespace {

std::string cliPath(const std::string& exeDir) {
    fs::path p = fs::path(exeDir) / "vfxtool-cli";
    return p.string();
}

std::string jsonEscape(const std::string& s) { return json(s).dump(); }

// Menu helpers that also record the item rectangles for the self-test ("File/New", "menu:File").
bool beginMenuRec(const char* label) {
    const bool open = ImGui::BeginMenu(label);
    testRecord(std::string("menu:") + label);
    return open;
}
bool menuItemRec(const char* menu, const char* label, const char* shortcut = nullptr, bool selected = false, bool enabled = true) {
    const bool r = ImGui::MenuItem(label, shortcut, selected, enabled);
    testRecord(std::string(menu) + "/" + label);
    return r;
}
bool menuItemRec(const char* menu, const char* label, const char* shortcut, bool* selected) {
    const bool r = ImGui::MenuItem(label, shortcut, selected);
    testRecord(std::string(menu) + "/" + label);
    return r;
}

} // namespace

void App::drawMenuBar() {
    if (!ImGui::BeginMainMenuBar()) return;
    const char* mod = "Cmd";
#if !defined(__APPLE__)
    mod = "Ctrl";
#endif
    const std::string kN = std::string(mod) + "+N", kO = std::string(mod) + "+O", kS = std::string(mod) + "+S", kSS = std::string(mod) + "+Shift+S",
                      kZ = std::string(mod) + "+Z", kSZ = std::string(mod) + "+Shift+Z", kE = std::string(mod) + "+E", kQ = std::string(mod) + "+Q";
    if (beginMenuRec("File")) {
        if (menuItemRec("File", "New", kN.c_str())) guardUnsaved(PendingAction::New);
        if (menuItemRec("File", "Open...", kO.c_str())) guardUnsaved(PendingAction::Open);
        if (menuItemRec("File", "Save", kS.c_str())) actionSave();
        if (menuItemRec("File", "Save As...", kSS.c_str())) actionSaveAs();
        ImGui::Separator();
        if (menuItemRec("File", "Export Assets...", kE.c_str())) actionExport();
        ImGui::Separator();
        if (menuItemRec("File", "Quit", kQ.c_str())) requestQuit();
        ImGui::EndMenu();
    }
    if (beginMenuRec("Edit")) {
        std::string undoLabel = "Undo", redoLabel = "Redo";
        if (menuItemRec("Edit", undoLabel.c_str(), kZ.c_str(), false, session_.canUndo())) run("undo", json::object());
        if (menuItemRec("Edit", redoLabel.c_str(), kSZ.c_str(), false, session_.canRedo())) run("redo", json::object());
        ImGui::Separator();
        if (menuItemRec("Edit", "Delete", "Del", false, !selection.empty())) deleteSelection();
        if (menuItemRec("Edit", "Auto Layout")) {
            run("layout_graph", viewPath_.empty() ? json::object() : json{{"parent", viewParentPath()}});
            frameGraph();
        }
        if (menuItemRec("Edit", "Frame All", "F")) frameGraph();
        ImGui::EndMenu();
    }
    if (beginMenuRec("Recipes")) {
        const auto& recipes = Session::recipes();
        if (recipes.empty()) ImGui::TextDisabled("No recipes are available in this build.");
        std::string lastCategory;
        for (const RecipeInfo& r : recipes) {
            if (r.category != lastCategory) {
                if (!lastCategory.empty() || !r.category.empty()) ImGui::SeparatorText(r.category.empty() ? "Other" : r.category.c_str());
                lastCategory = r.category;
            }
            if (menuItemRec("Recipes", r.title.empty() ? r.name.c_str() : r.title.c_str())) applyRecipe(r.name);
            if (ImGui::IsItemHovered() && !r.description.empty()) ImGui::SetTooltip("%s\n\n%s", r.name.c_str(), r.description.c_str());
        }
        ImGui::Separator();
        ImGui::TextDisabled(session_.graph().nodes().empty() ? "The graph is empty: a recipe replaces the project." : "The graph has nodes: a recipe is merged below them.");
        ImGui::EndMenu();
    }
    if (beginMenuRec("View")) {
        menuItemRec("View", "Viewport", nullptr, &showViewport);
        menuItemRec("View", "Node Graph", nullptr, &showGraph);
        menuItemRec("View", "Parameters", nullptr, &showParams);
        menuItemRec("View", "Timeline", nullptr, &showTimeline);
        menuItemRec("View", "Inspector", nullptr, &showInspector);
        menuItemRec("View", "Activity", nullptr, &showActivity);
        menuItemRec("View", "Assets", nullptr, &showAssets);
        menuItemRec("View", "Guide", nullptr, &showGuide);
        ImGui::Separator();
        drawRendererMenu();
        ImGui::Separator();
        if (menuItemRec("View", "Reset Layout")) requestLayoutReset();
        menuItemRec("View", "ImGui Demo (debug)", nullptr, &showDemo);
        ImGui::EndMenu();
    }
    if (beginMenuRec("MCP")) {
        const bool up = mcp_ && mcp_->running();
        const std::string url = up ? mcp_->url() : "http://127.0.0.1:" + std::to_string(opt_.port) + "/mcp";
        ImGui::TextColored(up ? ImVec4(0.4f, 0.9f, 0.5f, 1) : kColError, up ? "Server running" : "Server stopped");
        ImGui::TextDisabled("%s", url.c_str());
        if (!up && mcp_ && !mcp_->lastError().empty()) ImGui::TextColored(kColError, "%s", mcp_->lastError().c_str());
        ImGui::Separator();
        if (menuItemRec("MCP", "Copy URL")) {
            ImGui::SetClipboardText(url.c_str());
            status("Copied " + url);
        }
        if (up && menuItemRec("MCP", "Stop Server")) {
            mcp_->stop();
            session_.log("gui", "mcp_server", "MCP server stopped");
        }
        if (!up && menuItemRec("MCP", "Start Server")) {
            std::string err;
            if (mcp_->start(opt_.port, 10, &err)) session_.log("gui", "mcp_server", "MCP server listening on " + mcp_->url());
            else status("MCP server: " + err, true);
        }
        ImGui::SeparatorText("Copy client configuration");
        const std::string cli = cliPath(executableDir);
        struct Snippet {
            const char* name;
            std::string text;
        };
        const Snippet snippets[] = {
            {"Claude Code", "claude mcp add --transport http vfxtool " + url},
            {"Claude Desktop", "{\n  \"mcpServers\": {\n    \"vfxtool\": {\n      \"command\": " + jsonEscape(cli) + ",\n      \"args\": [\"mcp\", \"--connect\", " +
                                   jsonEscape(url) + "]\n    }\n  }\n}\n"},
            {"Cursor", "{\n  \"mcpServers\": {\n    \"vfxtool\": { \"url\": " + jsonEscape(url) + " }\n  }\n}\n"},
            {"VS Code", "{\n  \"servers\": {\n    \"vfxtool\": { \"type\": \"http\", \"url\": " + jsonEscape(url) + " }\n  }\n}\n"},
            {"Codex", "[mcp_servers.vfxtool]\ncommand = " + jsonEscape(cli) + "\nargs = [\"mcp\", \"--connect\", " + jsonEscape(url) + "]\n"},
            {"Gemini CLI", "{\n  \"mcpServers\": {\n    \"vfxtool\": { \"httpUrl\": " + jsonEscape(url) + " }\n  }\n}\n"},
        };
        for (const Snippet& s : snippets) {
            if (menuItemRec("MCP", s.name)) {
                ImGui::SetClipboardText(s.text.c_str());
                status(std::string("Copied the ") + s.name + " configuration to the clipboard");
            }
            if (ImGui::IsItemHovered()) {
                ImGui::BeginTooltip();
                ImGui::PushFont(monoFont());
                ImGui::TextUnformatted(s.text.c_str());
                ImGui::PopFont();
                ImGui::EndTooltip();
            }
        }
        ImGui::EndMenu();
    }
    if (beginMenuRec("Help")) {
        for (const auto& [topic, title] : Session::guideTopics())
            if (menuItemRec("Help", title.c_str())) {
                guideTopic_ = topic;
                guideText_.clear();
                showGuide = true;
            }
        ImGui::Separator();
        ImGui::TextDisabled("%s %s", VFX_PRODUCT_NAME, VFX_VERSION);
        ImGui::EndMenu();
    }
    ImGui::EndMainMenuBar();
}

void App::drawRendererMenu() {
    if (!beginMenuRec("Renderer")) return;
    const RenderBackend pref = renderBackend();
    if (menuItemRec("Renderer", "CPU", nullptr, pref == RenderBackend::Cpu) && pref != RenderBackend::Cpu) setRenderer(RenderBackend::Cpu);
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Software renderer: deterministic, the reference picture");
    if (menuItemRec("Renderer", "GPU", nullptr, pref == RenderBackend::Gpu) && pref != RenderBackend::Gpu) setRenderer(RenderBackend::Gpu);
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Hardware renderer; falls back to the CPU when no GPU is usable");
    if (menuItemRec("Renderer", "Auto", nullptr, pref == RenderBackend::Auto) && pref != RenderBackend::Auto) setRenderer(RenderBackend::Auto);
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("GPU when available, otherwise CPU");
    ImGui::Separator();
    if (pref == RenderBackend::Cpu) ImGui::TextDisabled("GPU not probed (CPU selected)");
    else if (gpu_.available) ImGui::TextDisabled("GPU: %s%s%s", gpu_.device.c_str(), gpu_.api.empty() ? "" : "  ·  ", gpu_.api.c_str());
    else ImGui::TextDisabled("GPU unavailable: %s", gpu_.reason.empty() ? "no usable GPU" : gpu_.reason.c_str());
    ImGui::EndMenu();
}

// ---------------------------------------------------------------- status bar

void App::drawStatusBar() {
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float h = ImGui::GetFrameHeight();
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_MenuBar;
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(8, 3));
    if (ImGui::BeginViewportSideBar("##statusbar", const_cast<ImGuiViewport*>(vp), ImGuiDir_Down, h, flags)) {
        if (ImGui::BeginMenuBar()) {
            std::string name = session_.projectPath().empty() ? session_.graph().settings.name : fs::path(session_.projectPath()).filename().string();
            if (session_.dirty()) name += " *";
            ImGui::TextUnformatted(name.c_str());
            ImGui::TextDisabled("|");
            if (viewPath_.empty()) ImGui::Text("%zu nodes", session_.graph().nodes().size());
            else ImGui::Text("%zu nodes in %s", viewGraph().nodes().size(), viewParentPath().c_str());
            ImGui::TextDisabled("|");
            ImGui::Text("cache %s", formatBytes(session_.evaluator().cacheBytes()).c_str());
            ImGui::TextDisabled("|");
            ImGui::Text("frame %g", session_.frame());
            ImGui::TextDisabled("|");
            {
                const std::string label = rendererLabel(), note = rendererNote();
                ImGui::Text("renderer %s", label.c_str());
                testRecordText("status:renderer", label);
                testRecordText("status:renderer_note", note);
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("View > Renderer: CPU / GPU / Auto");
                if (!note.empty()) {
                    const size_t colon = note.find(':');
                    ImGui::TextColored(kColWarning, "%s", note.substr(0, colon).c_str());
                    if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", note.c_str());
                } else if (renderBackend() == RenderBackend::Auto && !gpu_.available && ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("No GPU renderer is usable: %s", gpu_.reason.empty() ? "unknown reason" : gpu_.reason.c_str());
                }
                ImGui::TextDisabled("|");
            }
            if (cookingNotice_) ImGui::TextColored(kColWarning, "Cooking...");
            else if (!statusMsg_.empty()) {
                if (statusError_) ImGui::TextColored(kColError, "%s", statusMsg_.c_str());
                else ImGui::TextUnformatted(statusMsg_.c_str());
            } else ImGui::TextDisabled("Ready");
            // MCP indicator at the right edge
            const bool up = mcp_ && mcp_->running();
            const std::string m = up ? "MCP " + mcp_->url() : "MCP off";
            const float w = ImGui::CalcTextSize(m.c_str()).x + 22;
            ImGui::SameLine(ImGui::GetWindowWidth() - w);
            ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(ImGui::GetCursorScreenPos().x - 2, ImGui::GetCursorScreenPos().y + ImGui::GetTextLineHeight() * 0.5f + 1), 4,
                                                        up ? IM_COL32(90, 220, 120, 255) : IM_COL32(150, 150, 150, 255));
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + 6);
            ImGui::TextDisabled("%s", m.c_str());
            ImGui::EndMenuBar();
        }
    }
    ImGui::End();
    ImGui::PopStyleVar();
}

// ---------------------------------------------------------------- shortcuts

void App::handleShortcuts() {
    ImGuiIO& io = ImGui::GetIO();
    if (fileDialog.isOpen()) return;
    const bool text = io.WantTextInput;
    if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_N)) guardUnsaved(PendingAction::New);
    if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_O)) guardUnsaved(PendingAction::Open);
    if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_S)) actionSave();
    if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiMod_Shift | ImGuiKey_S)) actionSaveAs();
    if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_E)) actionExport();
    if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_Q)) requestQuit();
    if (!text) {
        if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_Z) && session_.canUndo()) run("undo", json::object());
        if ((ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiMod_Shift | ImGuiKey_Z) || ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_Y)) && session_.canRedo())
            run("redo", json::object());
        // Timeline keys work anywhere except while typing (the node graph uses neither).
        const bool plain = !io.KeyCtrl && !io.KeyAlt && !io.KeySuper;
        if (plain && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId)) {
            const int f0 = session_.graph().settings.frameStart, f1 = session_.graph().settings.frameEnd;
            // Space toggles playback on release, unless it was held to pan the node graph.
            if (ImGui::IsKeyPressed(ImGuiKey_Space, false)) spacePanned_ = false;
            if (ImGui::IsKeyReleased(ImGuiKey_Space) && !spacePanned_) setPlaying(!playing_);
            if (ImGui::IsKeyPressed(ImGuiKey_RightArrow)) session_.setFrame(std::min<double>(f1, std::floor(session_.frame()) + 1));
            if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow)) session_.setFrame(std::max<double>(f0, std::ceil(session_.frame()) - 1));
            if (ImGui::IsKeyPressed(ImGuiKey_Home)) session_.setFrame(f0);
            if (ImGui::IsKeyPressed(ImGuiKey_End)) session_.setFrame(f1);
        }
    }
}

// ---------------------------------------------------------------- file actions

void App::guardUnsaved(PendingAction a, std::string path) {
    flushTextEdit(); // text still being typed counts as an unsaved change
    pending_ = a;
    pendingPath_ = std::move(path);
    if (session_.dirty() && !(a == PendingAction::Quit && opt_.headless())) {
        openUnsavedPopup_ = true;
        redrawFrames_ = std::max(redrawFrames_, 3); // (the window close button is not an ImGui input event)
    } else performPending();
}

void App::performPending() {
    const PendingAction a = pending_;
    pending_ = PendingAction::None;
    switch (a) {
        case PendingAction::New:
            run("new_project", json::object());
            clearSelection();
            frameGraph();
            view_.manualCamera = false;
            status("New project");
            break;
        case PendingAction::Open: actionOpen(); break;
        case PendingAction::OpenPath:
            if (run("open_project", {{"path", pendingPath_}})) {
                clearSelection();
                frameGraph();
                view_.manualCamera = false;
                status("Opened " + pendingPath_);
            }
            break;
        case PendingAction::Quit: quit_ = true; break;
        default: break;
    }
}

void App::requestQuit() { guardUnsaved(PendingAction::Quit); }

void App::actionNew() { guardUnsaved(PendingAction::New); }

void App::actionOpen() {
    fileDialog.open(FileDialog::Mode::Open, "Open Project", {".vfxproj", ".json"}, session_.projectDirectory(), [this](const std::string& path) {
        pending_ = PendingAction::OpenPath;
        pendingPath_ = path;
        performPending();
    });
}

void App::actionSave() {
    flushTextEdit(); // save what is on screen, including the field being typed into
    if (session_.projectPath().empty()) {
        actionSaveAs();
        return;
    }
    if (run("save_project", json::object())) status("Saved " + session_.projectPath());
}

void App::actionSaveAs(std::function<void()> then) {
    flushTextEdit();
    std::string initial = session_.projectPath();
    if (initial.empty()) initial = (fs::path(session_.projectDirectory()) / (session_.graph().settings.name + ".vfxproj")).string();
    fileDialog.open(FileDialog::Mode::Save, "Save Project As", {".vfxproj"}, initial, [this, then](const std::string& path) {
        if (run("save_project", {{"path", path}})) {
            status("Saved " + session_.projectPath());
            if (then) then();
        }
    });
}

void App::actionExport() {
    flushTextEdit();
    // The dialog proposes the project's export directory even when it does not exist yet (it is created
    // on confirm); the project directory itself is never the silent fallback.
    fs::path dir(session_.graph().settings.exportDir);
    if (dir.is_relative()) dir = fs::path(session_.projectDirectory()) / dir;
    fileDialog.open(FileDialog::Mode::Directory, "Export Assets To (select or name a directory)", {}, dir.lexically_normal().string(), [this](const std::string& path) {
        CommandResult r;
        if (run("export_assets", {{"directory", path}}, &r)) {
            const size_t files = r.data.contains("files") ? r.data["files"].size() : 0;
            std::string note;
            if (r.data.contains("warnings") && !r.data["warnings"].empty()) { // the nodes show them too
                const json& w = r.data["warnings"];
                note = " - " + std::to_string(w.size()) + " warning(s), e.g. " + w[0].value("node", std::string()) + ": " + w[0].value("message", std::string());
            }
            status("Exported " + std::to_string(files) + " file(s) to " + path + note);
        }
    });
}

void App::applyRecipe(const std::string& name) {
    flushTextEdit();
    const bool empty = session_.graph().nodes().empty();
    if (run("apply_recipe", {{"name", name}, {"mode", empty ? "replace" : "merge"}})) {
        status("Applied recipe " + name);
        frameGraph();
        view_.manualCamera = false;
    }
}

void App::drawConfirmDialogs() {
    if (openUnsavedPopup_) {
        ImGui::OpenPopup("Unsaved changes");
        openUnsavedPopup_ = false;
    }
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    if (ImGui::BeginPopupModal("Unsaved changes", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::Text("The project '%s' has unsaved changes.", session_.graph().settings.name.c_str());
        ImGui::TextDisabled("Save them before continuing?");
        ImGui::Spacing();
        if (recButton("unsaved:Save", "Save", ImVec2(100, 0))) {
            ImGui::CloseCurrentPopup();
            if (session_.projectPath().empty()) actionSaveAs([this] { performPending(); });
            else if (run("save_project", json::object())) performPending();
        }
        ImGui::SameLine();
        if (recButton("unsaved:Discard", "Discard", ImVec2(100, 0))) {
            ImGui::CloseCurrentPopup();
            performPending();
        }
        ImGui::SameLine();
        if (recButton("unsaved:Cancel", "Cancel", ImVec2(100, 0)) || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            pending_ = PendingAction::None;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}

// ---------------------------------------------------------------- guide viewer

void App::drawGuide() {
    ImGui::SetNextWindowSize(ImVec2(720, 560), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("Guide", &showGuide)) {
        ImGui::End();
        return;
    }
    if (ImGui::BeginTabBar("##guide_topics")) {
        for (const auto& [topic, title] : Session::guideTopics()) {
            const bool want = topic == guideTopic_ && guideText_.empty();
            if (ImGui::BeginTabItem(title.c_str(), nullptr, want ? ImGuiTabItemFlags_SetSelected : 0)) {
                if (guideTopic_ != topic || guideText_.empty()) {
                    guideTopic_ = topic;
                    try {
                        guideText_ = Session::guide(topic);
                    } catch (const std::exception& e) {
                        guideText_ = e.what();
                    }
                }
                ImGui::EndTabItem();
            }
        }
        ImGui::EndTabBar();
    }
    if (ImGui::BeginChild("##guide_text")) {
        // Minimal markdown: headings bold-coloured, code fences monospace, the rest wrapped.
        bool code = false;
        size_t start = 0;
        while (start <= guideText_.size()) {
            size_t end = guideText_.find('\n', start);
            if (end == std::string::npos) end = guideText_.size();
            const std::string line = guideText_.substr(start, end - start);
            start = end + 1;
            if (line.rfind("```", 0) == 0) {
                code = !code;
                continue;
            }
            if (code) {
                ImGui::PushFont(monoFont());
                ImGui::TextColored(ImVec4(0.75f, 0.85f, 0.95f, 1), "  %s", line.c_str());
                ImGui::PopFont();
            } else if (line.rfind("#", 0) == 0) {
                size_t k = line.find_first_not_of('#');
                ImGui::Spacing();
                ImGui::TextColored(kColAccent, "%s", k == std::string::npos ? "" : line.substr(k + (line[k] == ' ' ? 1 : 0)).c_str());
                ImGui::Separator();
            } else {
                ImGui::TextWrapped("%s", line.c_str());
            }
            if (end == guideText_.size()) break;
        }
    }
    ImGui::EndChild();
    ImGui::End();
}

} // namespace vfx::app

// VFXTool desktop application (docs/spec/12-gui.md). The GUI is a thin client of vfx::Session: every
// graph edit goes through Session::mutate / Session::execute, the viewport shows Session::renderPreview.
#pragma once
#include "app/file_dialog.h"
#include "app/gl_util.h"
#include "app/mcp_host.h"
#include "app/test_hooks.h"
#include "session/session.h"

#include <imgui.h>

#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

struct GLFWwindow;

namespace vfx::app {

// ---------------------------------------------------------------- colours / theme (theme.cpp)
ImU32 dataTypeColor(DataType t, float alpha = 1.0f);
ImVec4 dataTypeColorV(DataType t);
void applyTheme();
// Loads the UI fonts (Hiragino when present, Menlo for code). `scale` = framebuffer scale.
void loadFonts(float scale);
ImFont* monoFont();
// UI font rasterised closest to (and not below) `points`, for text drawn at arbitrary zoom.
ImFont* fontForSize(float points);
const ImVec4 kColError{1.0f, 0.36f, 0.33f, 1.0f};
const ImVec4 kColWarning{1.0f, 0.80f, 0.25f, 1.0f};
const ImVec4 kColExpr{0.45f, 0.90f, 0.45f, 1.0f};
const ImVec4 kColMuted{0.60f, 0.62f, 0.68f, 1.0f};
const ImVec4 kColAccent{0.35f, 0.62f, 1.0f, 1.0f};

// ---------------------------------------------------------------- visibleWhen (visible_when.cpp)
// Evaluates a ParamDef::visibleWhen condition against the node's current values. Grammar:
//   cond   := clause (('&&' | ',') clause)*   |   alternatives joined by '||'
//   clause := name ('==' | '!=') value ('|' value)*   |   name | !name
// Menu params compare against the item name (or index); Bool params accept 1/0/true/false/on/off;
// numeric params compare numerically. Unknown parameter names make the clause true (fail-open).
bool paramVisible(const Node& node, const ParamDef& def);

// ---------------------------------------------------------------- ramp editor (ramp_editor.cpp)
struct RampEditState {
    int selected = 0;
    int dragging = -1;
};
// Draws the ramp editor. Returns true when `ramp` was changed this frame (caller commits it).
// `active` is set while the user is interacting (for undo merging); `started` on the frame a gesture
// begins (a key is pressed on the canvas, or one of the key fields is activated): one gesture is one
// undo step, and two gestures are two.
bool rampEditor(const char* id, Ramp& ramp, bool color, RampEditState& st, bool* active, bool* started);

// ---------------------------------------------------------------- command line
struct Options {
    std::string project;
    int port = kMcpDefaultPort;
    bool noMcp = false;
    std::string recipe;
    std::string select;
    double frame = 0;
    bool hasFrame = false;
    std::string screenshot;
    int width = 1600, height = 1000;
    bool selftest = false;
    std::string selftestDir;
    bool headless() const { return selftest || !screenshot.empty(); }
};

// ---------------------------------------------------------------- application state
enum class PendingAction { None, New, Open, Quit, OpenPath };

class App {
public:
    App(GLFWwindow* window, const Options& opt);
    ~App();

    // One UI frame: pumps MCP requests, draws every panel. Does not swap buffers.
    void frame();
    // True when something wants continuous redraw (playback, drags, pending cooks, MCP activity).
    bool wantsRedraw() const;
    bool quitRequested() const { return quit_; }
    void requestQuit(); // from the window close button (asks about unsaved changes)

    Session& session() { return session_; }
    McpHost& mcp() { return *mcp_; }
    const Options& options() const { return opt_; }
    std::string windowTitle() const;

    // --- selection / display
    std::set<NodeId> selection;
    NodeId primary = 0; // node shown in the Parameters panel (last clicked)
    void select(NodeId id, bool additive = false);
    void clearSelection();
    Node* paramNode(); // primary selection, else the display node

    // --- status
    void status(const std::string& msg, bool error = false);
    // Runs a session command from the GUI; errors go to the status bar. Returns false on failure.
    bool run(const std::string& command, const json& args, CommandResult* out = nullptr);
    // Wraps Session::mutate with error reporting (and an activity entry when `logIt`).
    bool edit(const std::string& label, const std::function<void(Graph&)>& fn, const std::string& mergeKey = {}, bool logIt = true);
    // NOTE: a failed run() / edit() restores the project snapshot, which rebuilds every Node. Never keep
    // a Node* / Node& (or a reference into its params) across them: look the node up again by id.

    // Applies the text that is being typed into a Parameters field (code, string, file, expression,
    // number, node name, comment) to the node it was typed for, without waiting for the field to lose
    // focus. Called before save / new / open / quit / export and when the panel switches to another node.
    void flushTextEdit();

    // --- layout
    void requestLayoutReset() { resetLayout_ = true; }
    ImVec2 graphViewCenter() const;
    void frameGraph() { graph_.fitRequested = 3; } // refit for a few frames while docking settles

    // --- self-test queries (screen-space geometry of the node graph, state of the panels)
    ImVec2 graphToScreen(float gx, float gy) const;
    ImVec2 screenToGraph(ImVec2 s) const;
    bool graphNodeRect(NodeId id, ImVec2& min, ImVec2& max) const;
    ImVec2 graphPin(NodeId id, int port, bool input) const;
    ImVec2 graphPan() const { return graph_.pan; }
    float graphZoom() const { return graph_.zoom; }
    const std::string& statusMessage() const { return statusMsg_; }
    bool statusIsError() const { return statusError_; }
    const PreviewOptions& viewOptions() const { return view_.po; }
    bool viewManualCamera() const { return view_.manualCamera; }
    float imageZoom() const { return view_.imgZoom; }
    ImVec2 imagePan() const { return view_.imgPan; }
    DataPtr viewData() const { return view_.data; }
    bool playing() const { return playing_; }
    void setLoop(bool l) { loop_ = l; }
    bool graphDragging() const { return graph_.mode != GraphView::Mode::None; }

    // --- self-test hooks (selftest.cpp)
    struct ViewportInfo {
        bool hasTexture = false;
        bool uniform = true; // every pixel the same colour
        int width = 0, height = 0;
        std::string error;
        DataType type = DataType::None;
        uint64_t renders = 0;
    };
    ViewportInfo viewportInfo() const;
    int paramWidgetsDrawn() const { return paramWidgets_; }
    std::set<ParamType> paramTypesDrawn;
    void forceViewportRender() { view_.dirty = true; }
    bool screenshotMode = false;

    // panels (public for the self-test / screenshot driver)
    bool showGraph = true, showParams = true, showViewport = true, showTimeline = true, showInspector = true, showActivity = true;
    bool showGuide = false, showDemo = false;

    // Opens the file dialog for a File parameter etc.
    FileDialog fileDialog;

    std::string executableDir; // for MCP client snippets (vfxtool-cli lives next to vfxtool)

private:
    // panels
    void drawMenuBar();
    void drawStatusBar();
    void drawDockSpace();
    void buildDefaultLayout(unsigned int dockspace);
    void drawNodeGraph();
    void drawParameters();
    void drawViewport();
    void drawTimeline();
    void drawInspector();
    void drawActivity();
    void drawGuide();
    void drawConfirmDialogs();
    void handleShortcuts();
    void tickPlayback();

    // file actions
    void actionNew();
    void actionOpen();
    void actionSave();
    void actionSaveAs(std::function<void()> then = {});
    void actionExport();
    void applyRecipe(const std::string& name);
    void guardUnsaved(PendingAction a, std::string path = {});
    void performPending();

    // node graph helpers (node_graph.cpp)
    struct GraphView {
        ImVec2 pan{40, 40};
        float zoom = 1.0f;
        int fitRequested = 3;
        // interaction
        enum class Mode { None, Pan, MoveNodes, LinkFromOutput, LinkFromInput, BoxSelect } mode = Mode::None;
        ImVec2 dragStart{0, 0};      // screen
        ImVec2 moveDelta{0, 0};      // graph units, applied to the selection while moving
        NodeId linkNode = 0;         // source (output drag) or destination (input drag)
        int linkPort = 0;
        std::string linkName;        // identity of linkNode when the drag started: node ids are reused
        const NodeTypeDef* linkDef = nullptr; // when the project is replaced (MCP new / open / recipe)
        std::map<NodeId, std::string> moveNames; // same, for the nodes being moved
        NodeId detachedSrc = 0;      // input drag: link that was picked up
        int detachedOut = 0;
        int detachedIndex = 0;
        bool rightDragged = false;
        ImVec2 addPopupGraphPos{0, 0};
        std::string search;
        int searchSel = 0;
        bool focusSearch = false;
        NodeId contextNode = 0;
        NodeId renaming = 0;
        std::string renameBuf;
        ImVec2 canvasMin{0, 0}, canvasMax{0, 0};
    } graph_;
    void graphAddNodePopup();
    void graphNodeContextMenu();
    void validateGraphDrag();
    void deleteSelection();
    void fitGraph(ImVec2 canvasSize);

    // parameters (param_panel.cpp)
    void drawParam(NodeId id, size_t index);
    void drawNumericParam(const Node& node, size_t index);
    int exprComponent(const Node& node, size_t index, int comp, float width, double* valueOut = nullptr, bool* okOut = nullptr);
    void commitParam(NodeId id, size_t index, const ParamValue& v, bool merge);
    std::string& textBuffer(const std::string& key, const std::string& model);
    std::string mergeKey(NodeId id, size_t index) const;
    void paramContextMenu(NodeId id, size_t index);
    std::string exprError(const Node& node, size_t index, int comp, double* value);
    // The text field of the Parameters panel that is being edited. ImGui only hands an edit back when
    // the widget is submitted again after losing focus, which never happens when the panel switches to
    // another node in the same frame, and not before a shortcut such as Cmd+S: flushTextEdit() applies it.
    struct TextEdit {
        enum class Kind { None, Name, Comment, Text, Expr, Number } kind = Kind::None;
        std::string key;                  // textBufs_ entry (Number: the text typed so far)
        NodeId node = 0;
        const NodeTypeDef* def = nullptr; // the node's type: ids are reused when the project is replaced
        size_t index = 0;                 // parameter
        int comp = 0;                     // component (Expr / Number)
    };
    void markTextActive(TextEdit::Kind kind, const std::string& key, const Node& node, size_t index = 0, int comp = 0);
    void commitTextEdit(const TextEdit& e);
    std::unordered_map<std::string, std::string> textBufs_;
    TextEdit activeText_, lastActiveText_;
    NodeId paramsShown_ = 0;
    std::map<std::pair<NodeId, size_t>, RampEditState> rampStates_;
    uint64_t editGeneration_ = 0;
    int paramWidgets_ = 0;
    std::string pendingFileParam_; // "nodeId:index" waiting for the file dialog
    NodeId editingParamsOf_ = 0;
    std::string nameBuf_, commentBuf_;

    // viewport (viewport.cpp)
    struct ViewState {
        Texture tex;
        bool dirty = true;
        // render key
        uint64_t signature = 0; // Evaluator::signature of the shown node (+ texture node): content only
        NodeId node = 0;
        int output = 0;
        std::string optionsKey;
        int size = 0;
        double frame = -1e9;
        // options
        PreviewOptions po;
        bool manualCamera = false;
        float aspect = 1.0f; // panel width / height
        // image view
        float imgZoom = 0; // 0 = fit
        ImVec2 imgPan{0, 0};
        // interaction
        bool interacting = false;
        int interactFrames = 0;
        // results
        std::string error;
        json info;
        json summary;
        DataPtr data; // cooked output (for pixel readout / inspector)
        DataType type = DataType::None;
        double renderMs = 0;
        double cookMs = 0;
        bool cookingNoticeShown = false;
        bool uniform = true;
        uint64_t renders = 0;
        bool texStale = false;  // data is current but the picture is not (refreshed while the panel was hidden)
        int updatedFrame = -1;  // ImGui frame of the last renderViewportIfNeeded
        int panelPixels = 512;
    } view_;
    // Cooks the display node and renders its preview when the content, camera or frame changed.
    // `dataOnly` skips the picture (the Inspector needs current data while the Viewport panel is hidden).
    void renderViewportIfNeeded(int pixelSize, bool halfRes, bool dataOnly = false);
    void frameViewportCamera();
    void viewportImage(ImVec2 avail);
    void viewportGeometry(ImVec2 avail);

    // inspector
    int sheetClass_ = 0;

    // timeline
    bool playing_ = false;
    bool loop_ = true;
    bool spacePanned_ = false;
    double nextFrameTime_ = 0;

    // activity
    size_t lastActivityCount_ = 0;

    // state
    Session session_;
    std::unique_ptr<McpHost> mcp_;
    GLFWwindow* window_;
    Options opt_;
    bool quit_ = false;
    bool resetLayout_ = false;
    bool layoutBuilt_ = false;
    std::string statusMsg_;
    bool statusError_ = false;
    double statusTime_ = 0;
    PendingAction pending_ = PendingAction::None;
    std::string pendingPath_;
    bool openUnsavedPopup_ = false;
    bool cookingNotice_ = false;
    int redrawFrames_ = 2;
    int mcpHandledFrames_ = 0;
    std::string guideTopic_ = "overview";
    std::string guideText_;
    std::string iniPath_;
    uint64_t lastChange_ = 0;
    friend struct SelfTestAccess;
};

double nowSeconds();
std::string formatBytes(size_t bytes);
std::string formatMs(double ms);

} // namespace vfx::app

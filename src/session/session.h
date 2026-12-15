// The Session owns one project (graph + evaluator) and exposes every operation as a named command
// with a JSON schema. The desktop GUI and the MCP server are both thin clients of this API, so an AI
// agent can do everything a user can. Contract: docs/spec/11-mcp.md §Commands.
//
// Threading: a Session is NOT thread-safe. All calls must come from one thread at a time (the GUI
// marshals MCP requests onto its main thread; the headless server serialises requests with a mutex).
#pragma once
#include "core/evaluator.h"
#include "core/graph.h"
#include "core/json.h"

#include <deque>
#include <functional>
#include <stdexcept>
#include <string>
#include <vector>

namespace vfx {

// A user-facing failure of a command (bad argument, unknown node, cook error...). The message is
// shown to the user / returned to the agent verbatim.
struct CommandError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct CommandImage {
    std::string mimeType = "image/png";
    std::vector<uint8_t> bytes;
};

struct CommandResult {
    json data = json::object();       // structured result
    std::string text;                 // optional human-readable body (markdown); replaces the JSON text for readers
    std::vector<CommandImage> images; // previews
};

class Session;

struct CommandDef {
    std::string name;        // snake_case; also the MCP tool name
    std::string title;
    std::string description; // written for AI agents: what it does, when to use it, what it returns
    json inputSchema;        // JSON Schema (root type "object")
    bool readOnly = false;   // does not modify the project
    bool destructive = false;
    bool idempotent = false;
    std::function<void(Session&, const json& args, CommandResult& out)> run;
};

struct Activity {
    double time = 0;     // seconds since the session started
    std::string source;  // "gui" | "mcp" | "cli"
    std::string command;
    std::string summary; // short human-readable result or error
    bool error = false;
};

struct RecipeInfo {
    std::string name, title, description, category;
    std::string json; // project JSON text
};

// Options for Session::renderPreview. Unset (negative / empty) values mean "auto".
struct PreviewOptions {
    int size = 512;              // longest edge in pixels
    double frame = 0;
    int output = 0;
    // geometry / volume
    float yaw = 35, pitch = 20;
    float distance = -1;         // < 0: frame the bounds automatically
    bool hasTarget = false;
    Vec3 target{0, 0, 0};
    float fov = 35;
    bool ortho = false;
    std::string shading = "lit"; // lit | unlit | uv | normals
    std::string blend = "opaque"; // opaque | alpha | additive
    bool wireframe = false;
    bool grid = true;
    std::string textureNode;     // image node used as the geometry texture
    bool textureAlphaFromLuminance = false; // use the texture's luminance as its opacity (greyscale masks)
    bool hasBackground = false;
    Vec4 background{0.10f, 0.10f, 0.12f, 1.0f};
    float densityScale = 8.0f;   // volumes
    // images
    std::string channels = "rgba"; // rgba | rgb | r | g | b | a
    int tile = 1;
    float exposure = 0;
    // Nodes inside loops: which iteration to show, one entry per enclosing loop, outermost first
    // (missing entries = iteration 0).
    std::vector<int> iterations;
};

class Session {
public:
    Session();

    // ------------------------------------------------------------ commands
    static const std::vector<CommandDef>& commands();
    static const CommandDef* findCommand(std::string_view name);
    // Runs a command. Mutating commands are atomic: on failure the project is restored. Throws
    // CommandError for user-facing failures. `source` is recorded in the activity log.
    CommandResult execute(const std::string& command, const json& args, const std::string& source = "gui");

    // ------------------------------------------------------------ direct access (GUI)
    Graph& graph() { return graph_; }
    const Graph& graph() const { return graph_; }
    Evaluator& evaluator() { return eval_; }

    // Wraps a graph mutation: records an undo snapshot, marks the project dirty and bumps
    // changeCount(). If `fn` throws, the graph is restored and the exception propagates.
    // Consecutive mutations with the same non-empty `mergeKey` share one undo step (slider drags).
    void mutate(const std::string& label, const std::function<void(Graph&)>& fn, const std::string& mergeKey = {});
    bool canUndo() const { return !undo_.empty(); }
    bool canRedo() const { return !redo_.empty(); }
    size_t undoCount() const { return undo_.size(); } // steps undo() can take back
    std::string undo(); // returns the label of the undone step; throws CommandError when empty
    std::string redo();

    void newProject();
    void openProject(const std::string& path);
    void saveProject(const std::string& path = {}); // empty = current path
    const std::string& projectPath() const { return projectPath_; }
    bool dirty() const { return dirty_; }
    // Directory that relative project paths (export_dir, img.load files) resolve against.
    std::string projectDirectory() const;

    double frame() const { return frame_; }
    void setFrame(double f);
    // Incremented whenever the graph, settings, frame or project changes (GUI refresh trigger).
    uint64_t changeCount() const { return changeCount_; }

    // ------------------------------------------------------------ nested graphs (docs/spec/16-subnets-assets-loops.md)
    // Containers (flow.subnet, flow.repeat, flow.foreach, asset instances) own an inner graph: node.sub.
    // Every node knows its graph (node.graph); node ids are unique in the whole project.
    //
    // Node by path ("subnet1/noise1"; a leading '/' is optional), by name at the top level, or by
    // numeric id at any level. Throws GraphError.
    Node& resolveNode(const std::string& path) { return graph_.resolve(path); }
    // The inner graph of the container at `containerPath`; "" or "/" is the top-level graph.
    // Throws GraphError / CommandError (not a container).
    Graph& graphAt(const std::string& containerPath);
    // "subnet1/noise1": the names from the top level down to the node.
    static std::string nodePath(const Node& node) { return Graph::pathOf(node); }
    // Cooks a node at any nesting level in the context of its containers (outer inputs, promoted
    // parameters). `iterations` picks the iteration of each enclosing loop, outermost first (missing
    // entries = 0). Throws CookError; the names of inner nodes in errors are paths.
    DataPtr cook(const Node& node, int output, double frame, const std::vector<int>& iterations = {});
    // The evaluator of the graph `node` lives in: status(node.id), isTimeDependent(node.id) and
    // cookCount() of inner nodes. Valid until the graph changes; null when the node is not in this project.
    Evaluator* evaluatorFor(const Node& node);
    // Whether `graph` (or a graph around it) is the inside of a locked asset instance: its nodes can be
    // inspected but not edited until unlock_asset.
    static bool isReadOnly(const Graph& graph);

    // ------------------------------------------------------------ assets
    // Directory for per-user data ($VFXTOOL_USER_DIR, else the platform's application-data folder);
    // user assets live in its "assets" subdirectory.
    static std::string userDirectory();
    // Re-reads the asset directories (project, $VFXTOOL_ASSET_PATH, user, built-in) into the
    // process-wide AssetLibrary. Called when a session starts and when the project file changes.
    void rescanAssets();
    // Files of the last scan that could not be used: [{"path", "error"}].
    const json& assetProblems() const { return assetProblems_; }
    // The directories the last scan looked at: [{"source", "path", "exists"}].
    const json& assetDirectories() const { return assetDirectories_; }

    // ------------------------------------------------------------ evaluation helpers
    // Summary of a cooked output: counts, bounds, attributes / resolution, value ranges.
    static json summarize(const DataPtr& data);
    // Status of a node (error, warnings, cook time, time dependence) as JSON. Works for inner nodes.
    json nodeStatus(const Node& node);
    // A node as get_graph reports it. Inner nodes carry "path"; containers carry "subnet".
    json nodeToJson(const Node& node, bool allParams);
    // Renders a display-ready preview (linear RGB, alpha 1) of a node's output (a node at any nesting
    // level; see PreviewOptions::iterations). Throws CommandError.
    std::shared_ptr<Image> renderPreview(const Node& node, const PreviewOptions& opt, json* info = nullptr);
    // Runs export nodes (all out.* nodes when `nodes` is empty) and writes the export package.
    json exportAssets(const std::vector<std::string>& nodes, const std::string& directory, double frame,
                      const std::function<void(float, const std::string&)>& progress = {});

    // ------------------------------------------------------------ recipes / guides
    static const std::vector<RecipeInfo>& recipes();
    // Adds the nodes of a recipe to the graph (mode "merge") or replaces the project ("replace").
    // Returns the names of the created nodes.
    // `info` (optional) receives what a merge did with the recipe's project globals: "globals_added"
    // {NAME: value} and "globals_kept" {NAME: {"project": v, "recipe": v}} for names the project
    // already defines with another value (the project's value wins).
    std::vector<std::string> applyRecipe(const std::string& name, const std::string& mode, const std::string& prefix, json* info = nullptr);
    static const std::vector<std::pair<std::string, std::string>>& guideTopics(); // (topic, title)
    static std::string guide(const std::string& topic);                          // markdown; throws CommandError
    static std::string serverInstructions();

    // ------------------------------------------------------------ activity log
    const std::deque<Activity>& activity() const { return activity_; }
    void log(const std::string& source, const std::string& command, const std::string& summary, bool error = false);

private:
    struct UndoStep {
        std::string label, mergeKey, snapshot; // snapshot = project JSON before the change
    };
    void pushUndo(const std::string& label, const std::string& mergeKey, std::string snapshot);
    void restore(const std::string& snapshot);
    void changed() { ++changeCount_; }

    Graph graph_;
    Evaluator eval_;
    std::string projectPath_;
    bool dirty_ = false;
    double frame_ = 0;
    uint64_t changeCount_ = 1;
    std::vector<UndoStep> undo_, redo_;
    std::deque<Activity> activity_;
    double startTime_ = 0;
    json assetProblems_ = json::array();
    json assetDirectories_ = json::array();
};

// Helpers shared by the command implementations.
std::string base64Encode(const uint8_t* data, size_t n);
// PNG (8-bit sRGB) of a display-ready image.
std::vector<uint8_t> encodePreviewPng(const Image& img);

} // namespace vfx

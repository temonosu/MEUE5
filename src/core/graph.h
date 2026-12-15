// The node graph (project document). See docs/spec/04-graph-eval.md.
#pragma once
#include "core/json.h"
#include "core/node.h"

#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace vfx {

using NodeId = int32_t;

struct GraphError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct Link {
    NodeId node = 0; // source node
    int output = 0;  // source output index
};

struct Node {
    NodeId id = 0;                           // unique in the whole project (all nesting levels)
    std::string name;                        // unique within the graph
    const NodeTypeDef* def = nullptr;
    std::vector<ParamValue> params;          // parallel to def->params
    std::vector<std::vector<Link>> inputs;   // one list per input port
    float x = 0, y = 0;                      // editor position
    bool bypass = false;
    std::string comment;

    // --- containers: subnets, loops and asset instances (docs/spec/16-subnets-assets-loops.md)
    Graph* graph = nullptr;                      // the graph this node lives in
    std::unique_ptr<Graph> sub;                  // inner graph; null for ordinary nodes
    std::unique_ptr<NodeTypeDef> ownDef;         // containers: per-instance type that `def` points at (ports
                                                 // from the inner interface nodes, base + promoted parameters)
    const NodeTypeDef* baseDef = nullptr;        // the registered type (== def for ordinary nodes)
    std::vector<NodeId> inputPorts, outputPorts; // containers: inner interface node behind each port
    size_t baseParamCount = 0;                   // containers: params[baseParamCount..] are the promoted ones
    std::string asset;                           // asset name when the node is an instance of asset.<name>
    bool locked = false;                         // asset instance that follows its definition (inner graph read-only)

    Node();
    ~Node();
    Node(const Node&) = delete;
    Node& operator=(const Node&) = delete;

    bool isContainer() const { return sub != nullptr; }
    ParamValue& param(std::string_view n);
    const ParamValue& param(std::string_view n) const;
};

// Deepest allowed nesting of containers (a container at the top level is depth 1).
inline constexpr int kMaxSubnetDepth = 16;

// Most nodes a project may hold, counted at every depth (each instance of an asset counts the nodes of
// its copy of the definition). A few kilobytes of nested asset definitions can otherwise expand to
// billions of nodes: loads that would pass this fail instead of exhausting memory.
inline constexpr size_t kMaxProjectNodes = 250000;

// Frame numbers (settings, set_frame, 'frame' arguments) stay within +-kMaxFrame so that frame
// arithmetic cannot overflow and a typo cannot ask for billions of simulation steps.
inline constexpr int kMaxFrame = 1000000;

struct ProjectSettings {
    std::string name = "Untitled";
    double fps = 30.0;
    int frameStart = 0;
    int frameEnd = 63;
    std::string exportDir = "export";                 // relative paths resolve against the project file
    std::string ueContentPath = "/Game/VFX/Generated"; // destination content path for the UE import script
    std::map<std::string, double> globals;            // user variables available to expressions as $NAME
};

class Graph {
public:
    Graph();
    ~Graph();
    Graph(const Graph&) = delete;
    Graph& operator=(const Graph&) = delete;

    ProjectSettings settings; // used on the top-level graph only; see projectSettings()
    NodeId displayNode = 0;   // node shown in the viewport (0 = none); every nesting level has its own
    // Asset definitions the project embeds, by asset name (top-level graph only). Instances of
    // asset.<name> are built from these, so a project opens without the asset files.
    std::map<std::string, json> assets;

    // --- nodes
    Node& addNode(std::string_view type, std::string_view nameHint = {});
    void removeNode(NodeId id);
    Node* find(NodeId id);
    const Node* find(NodeId id) const;
    Node* findByName(std::string_view name);
    const Node* findByName(std::string_view name) const;
    // Accepts a node name, a path of names through containers ("subnet1/noise1"; a leading '/' starts
    // at the top level) or a numeric id (of a node at any nesting level). Throws GraphError when not found.
    Node& resolve(std::string_view nameOrId);
    const Node& resolve(std::string_view nameOrId) const;
    void rename(NodeId id, std::string_view newName); // throws if the name is taken or invalid
    const std::vector<std::unique_ptr<Node>>& nodes() const { return nodes_; }

    // --- connections. Type-checked; rejects cycles. A non-multi input holds at most one link (replaced).
    void connect(NodeId from, int fromOutput, NodeId to, int toInput);
    // index < 0 removes every link on the port.
    void disconnect(NodeId to, int toInput, int index = -1);
    bool dependsOn(NodeId node, NodeId upstream) const;
    std::vector<NodeId> downstreamOf(NodeId id) const; // direct consumers

    // --- parameters (JSON form, see paramFromJson)
    void setParam(NodeId id, std::string_view name, const json& value);
    json getParam(NodeId id, std::string_view name) const;

    // Incremented on every mutation; consumers use it to invalidate memoised analysis. A change inside a
    // container also bumps every graph around it.
    uint64_t revision() const { return revision_; }
    void touch();

    // --- nesting
    Graph* parent() const { return parent_; } // graph around this one (null at the top level)
    Node* owner() const { return owner_; }    // container node this graph is the inside of
    Graph& root();
    const Graph& root() const;
    int depth() const; // 0 at the top level
    const ProjectSettings& projectSettings() const { return root().settings; }
    uint64_t uid() const { return uid_; } // unique per Graph object in this process
    Node* findDeep(NodeId id);            // any nesting level at or below this graph
    const Node* findDeep(NodeId id) const;
    static std::string pathOf(const Node& n); // "subnet1/noise1": names from the top level
    // Throws GraphError when this graph is inside a locked asset instance.
    void requireEditable() const;
    // Recomputes the owner's ports from this graph's interface nodes, keeping the outer connections on
    // the ports they belong to. Called by every Graph operation that can change them; call it after
    // editing interface nodes directly.
    void syncInterface();
    // Replaces the promoted parameters of a container in this graph. Values of parameters that keep
    // their name and type survive. Throws GraphError (duplicate / reserved names, locked instance).
    void setInterfaceParams(NodeId container, std::vector<ParamDef> defs);

    // --- node JSON (the entries of "nodes" in a project file)
    json nodesToJson(const std::vector<NodeId>& ids, bool expandLocked = true) const;
    // Creates nodes from such entries in this graph. Names that are taken get a new unique name; links
    // between the created nodes are restored, links to other names are dropped. `keepIds` keeps a
    // node's id when no node of the project uses it. Returns the created nodes in entry order.
    std::vector<Node*> importNodes(const json& nodes, bool keepIds = false);
    // {"kind", "params", "interface", "subgraph"} of a container: what an asset file stores.
    json containerDefinition(const Node& container) const;
    // Replaces the inside of a container (inner graph and promoted parameters) with a definition.
    // Promoted values survive by name and type, connections by port name and data type; what could not
    // be kept is described in the result. The definition is checked before anything changes.
    std::vector<std::string> rebuildContainer(NodeId container, const json& definition);
    // Makes a container an instance of asset.<name> (definition taken from `assets`), or a plain
    // container again when `assetName` is empty.
    void setAsset(NodeId container, std::string_view assetName, bool locked);
    // Names of the assets used anywhere at or below this graph.
    std::vector<std::string> usedAssets() const;

    // --- serialisation
    // `expandLocked` also writes the inner graphs of locked asset instances and every embedded
    // definition (undo snapshots: restores ids exactly). Saved files leave both out.
    json toJson(bool expandLocked = false) const;
    void fromJson(const json& j); // replaces the whole graph; throws GraphError
    void clear();

private:
    struct LoadCtx;
    std::string uniqueName(std::string_view base) const;
    Node& createNode(std::string_view type, std::string_view nameHint, const json* entry, LoadCtx& ctx, bool fresh);
    void loadNodes(const json& nodes, LoadCtx& ctx, bool fresh, bool renameTaken, const json* display, std::vector<Node*>* created);
    void finishLoad(LoadCtx& ctx);
    const json& assetDefinition(const std::string& name, const std::string& forNode);
    static void refreshOwnDef(Node& n);
    json nodeJson(const Node& n, bool expandLocked) const;
    json subgraphJson(bool expandLocked) const;
    void collectAssets(std::vector<std::string>& out) const;
    void adopt(Graph& tmp); // takes tmp's nodes and re-parents them

    std::vector<std::unique_ptr<Node>> nodes_;
    NodeId nextId_ = 1; // next node id; only the top-level graph's counter is used
    uint64_t revision_ = 1;
    Graph* parent_ = nullptr;
    Node* owner_ = nullptr;
    uint64_t uid_ = 0;
};

constexpr int kProjectFormatVersion = 2;

// ---------------------------------------------------------------- asset library
// Definitions of the assets that can be created as nodes of type "asset.<name>". The library is
// process-wide; the session layer fills it from the asset directories and the built-in assets.

struct AssetDefinition {
    std::string name;   // without the "asset." prefix
    std::string source; // "project" | "env" | "user" | "builtin"
    std::string path;   // file it was read from ("" for built-in assets)
    json def;           // content of the .vfxasset file
    uint64_t hash = 0;  // assetContentHash(def)
};

class AssetLibrary {
public:
    static AssetLibrary& instance();
    // Replaces the content. When a name occurs more than once the first entry wins.
    void replace(std::vector<AssetDefinition> defs);
    std::shared_ptr<const AssetDefinition> find(std::string_view name) const;
    std::vector<std::shared_ptr<const AssetDefinition>> all() const; // sorted by name

private:
    std::vector<std::shared_ptr<const AssetDefinition>> defs_;
};

// "[a-z][a-z0-9_]{0,63}"
bool validAssetName(std::string_view name);
// Hash of what an asset does and how it is described (not of the definitions it bundles).
uint64_t assetContentHash(const json& def);
// The first checks of a definition ("vfxtool", format version, name); returns the asset name. Throws GraphError.
std::string checkAssetHeader(const json& def);
// Complete check of a definition: fields, name, kind, that the inner graph can be built from it and that
// it does not contain itself. Throws GraphError naming the problem.
void validateAssetDefinition(const json& def);

} // namespace vfx

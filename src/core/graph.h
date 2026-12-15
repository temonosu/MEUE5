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
    NodeId id = 0;
    std::string name;                        // unique within the graph
    const NodeTypeDef* def = nullptr;
    std::vector<ParamValue> params;          // parallel to def->params
    std::vector<std::vector<Link>> inputs;   // one list per input port
    float x = 0, y = 0;                      // editor position
    bool bypass = false;
    std::string comment;

    ParamValue& param(std::string_view n);
    const ParamValue& param(std::string_view n) const;
};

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
    Graph() = default;
    Graph(const Graph&) = delete;
    Graph& operator=(const Graph&) = delete;

    ProjectSettings settings;
    NodeId displayNode = 0; // node shown in the viewport (0 = none)

    // --- nodes
    Node& addNode(std::string_view type, std::string_view nameHint = {});
    void removeNode(NodeId id);
    Node* find(NodeId id);
    const Node* find(NodeId id) const;
    Node* findByName(std::string_view name);
    const Node* findByName(std::string_view name) const;
    // Accepts a node name or a numeric id string. Throws GraphError when not found.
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

    // Incremented on every mutation; consumers use it to invalidate memoised analysis.
    uint64_t revision() const { return revision_; }
    void touch() { ++revision_; }

    // --- serialisation
    json toJson() const;
    void fromJson(const json& j); // replaces the whole graph; throws GraphError
    void clear();

private:
    std::string uniqueName(std::string_view base) const;
    std::vector<std::unique_ptr<Node>> nodes_;
    NodeId nextId_ = 1;
    uint64_t revision_ = 1;
};

constexpr int kProjectFormatVersion = 1;

} // namespace vfx

// Node type definitions, the registry, and the CookContext API that node implementations use.
// This is the only header a node implementation needs. See docs/spec/04-graph-eval.md.
#pragma once
#include "core/data.h"
#include "core/geometry.h"
#include "core/image.h"
#include "core/json.h"
#include "core/param.h"
#include "core/scene.h"
#include "core/volume.h"

#include <functional>
#include <stdexcept>
#include <string>
#include <vector>

namespace vfx {

class CookContext;
class Evaluator;
class Graph;
struct Node;
struct ProjectSettings;

struct PortDef {
    std::string name;
    DataType type = DataType::Geometry;
    bool optional = false;
    bool multi = false; // accepts any number of connections (e.g. Merge)
    std::string help;
};

inline PortDef geoIn(std::string name = "geometry", bool optional = false) { return {std::move(name), DataType::Geometry, optional, false, {}}; }
inline PortDef imageIn(std::string name = "image", bool optional = false) { return {std::move(name), DataType::Image, optional, false, {}}; }
inline PortDef volumeIn(std::string name = "volume", bool optional = false) { return {std::move(name), DataType::Volume, optional, false, {}}; }
inline PortDef geoOut(std::string name = "geometry") { return {std::move(name), DataType::Geometry, false, false, {}}; }
inline PortDef imageOut(std::string name = "image") { return {std::move(name), DataType::Image, false, false, {}}; }
inline PortDef volumeOut(std::string name = "volume") { return {std::move(name), DataType::Volume, false, false, {}}; }
inline PortDef sceneIn(std::string name = "scene", bool optional = false) { return {std::move(name), DataType::Scene, optional, false, {}}; }
inline PortDef sceneOut(std::string name = "scene") { return {std::move(name), DataType::Scene, false, false, {}}; }

// How a node's output depends on the current frame.
enum class TimeBehavior : uint8_t {
    Inherit = 0, // time-dependent only if a parameter expression or an input is (default)
    Dependent,   // always time-dependent (simulations, trails)
    Independent, // output never depends on the current frame even if inputs do (flipbook, time shift by constant)
};

// A file written by an export node, recorded in the export manifest (see docs/spec/10-export-ue5.md).
struct ExportedFile {
    std::string path; // absolute path
    std::string kind; // "texture" | "flipbook" | "mesh" | "vector_field" | "point_cache" | "vat" | "data"
    json meta;        // importer hints (srgb, compression, sub_uv, ...)
};

struct ExportSink {
    std::string directory; // absolute export directory (already created)
    std::vector<ExportedFile> files;
    std::function<void(float fraction, const std::string& message)> progress;
    void add(std::string path, std::string kind, json meta = json::object()) { files.push_back({std::move(path), std::move(kind), std::move(meta)}); }
};

// Container nodes own an inner graph (docs/spec/16-subnets-assets-loops.md).
enum class ContainerKind : uint8_t {
    None = 0,
    Subnet, // the inner graph is evaluated once per cook
    Loop,   // the inner graph is evaluated once per iteration ($ITER / $NUMITER / $VALUE are defined inside)
};
// Interface nodes live inside a container and become one of its ports.
enum class InterfaceRole : uint8_t { None = 0, Input, Output };
// What an inner input node of a loop yields.
enum class LoopInputMode : uint8_t {
    Plain = 0, // the outer connection, every iteration
    Piece,     // the current piece (for-each)
    Feedback,  // the outer connection on iteration 0, then the paired output of the previous iteration
};
// How a loop container wires its ports. Computed from the container's structure only (interface nodes
// and menu parameters), so the evaluator can analyse the inner graph before anything cooks.
struct LoopPlan {
    std::vector<LoopInputMode> modes; // one per container input port
    std::vector<int> feedbackOutput;  // per input port: the output port that feeds it back, or -1
    std::vector<int> feedbackInput;   // per output port: the input port it feeds, or -1
    int piecePort = -1;               // input port that receives the pieces, or -1
    std::string error;                // configuration problem; the loop reports it when it cooks
};

struct NodeTypeDef {
    std::string name;        // unique id, "<category>.<name>", e.g. "geo.sphere"
    std::string label;       // UI name
    std::string category;    // UI menu path, e.g. "Geometry/Primitive"
    std::string description; // one or two sentences, shown to users and agents
    std::vector<PortDef> inputs, outputs;
    std::vector<ParamDef> params;
    TimeBehavior time = TimeBehavior::Inherit;
    std::function<void(CookContext&)> cook;
    // Export nodes ("out.*") additionally implement this; it writes files and records them in the sink.
    std::function<void(CookContext&, ExportSink&)> exportFn;
    // Optional per-instance time dependence: when set and it returns true for a node, that node is time
    // dependent whatever `time` says (e.g. a file reader whose file is animated). It is called while the
    // graph is analysed (once per graph revision per node), so it must be cheap, must not cook anything
    // and must depend only on the node's stored parameters and on state it caches itself. Exceptions
    // count as false.
    std::function<bool(const Node&)> timeDependent;
    // Optional external-state fingerprint (e.g. on-disk file size and modification time for file readers).
    // Mixed into the node's signature and re-checked before reusing cached analysis so external edits
    // invalidate the node and everything downstream. `param(name)` returns the stored parameter with
    // links to outer containers already followed. Must be cheap and must not cook anything; exceptions
    // fall back to 0.
    std::function<uint64_t(const Node&, const std::function<const ParamValue&(std::string_view)>& param)> contentStamp;
    // Containers and interface nodes (docs/spec/16-subnets-assets-loops.md). A container node gets an
    // inner graph and a per-instance copy of this definition whose ports come from the interface nodes
    // inside and whose parameters are these plus the promoted ones.
    ContainerKind container = ContainerKind::None;
    InterfaceRole interfaceRole = InterfaceRole::None;
    // Loop containers: port wiring for a node. `param(name)` returns the node's stored parameter with
    // links to outer containers already followed.
    std::function<LoopPlan(const Node&, const std::function<const ParamValue&(std::string_view)>& param)> loopPlan;

    const ParamDef* findParam(std::string_view n) const;
    int paramIndex(std::string_view n) const;
    int inputIndex(std::string_view n) const;
    int outputIndex(std::string_view n) const;
    json toJson() const;
};

class NodeRegistry {
public:
    static NodeRegistry& instance();
    void add(NodeTypeDef def); // throws std::logic_error on duplicate names or malformed definitions
    const NodeTypeDef* find(std::string_view name) const;
    std::vector<const NodeTypeDef*> all() const; // sorted by name

private:
    std::vector<std::unique_ptr<NodeTypeDef>> defs_;
};

struct NodeRegistrar {
    explicit NodeRegistrar(NodeTypeDef (*make)()) { NodeRegistry::instance().add(make()); }
};
// Usage (file scope):  static NodeTypeDef makeSphere() {...}  VFX_REGISTER_NODE(makeSphere);
#define VFX_REGISTER_NODE(fn) static ::vfx::NodeRegistrar vfx_registrar_##fn(&fn)

// Thrown by cooking. `nodeName` is the node where the error originated.
struct CookError : std::runtime_error {
    CookError(std::string node, const std::string& msg) : std::runtime_error(msg), nodeName(std::move(node)) {}
    std::string nodeName;
};

// Passed to NodeTypeDef::cook. Inputs are cooked lazily when requested.
class CookContext {
public:
    // --- time
    double frame() const { return frame_; }
    double time() const;  // seconds = frame / fps
    double fps() const;
    int frameStart() const;
    int frameEnd() const;

    // --- parameters (expressions evaluated at frame())
    const EvalParams& params() const { return params_; }
    float f(std::string_view n) const { return params_.f(n); }
    int i(std::string_view n) const { return params_.i(n); }
    bool b(std::string_view n) const { return params_.b(n); }
    Vec2 v2(std::string_view n) const { return params_.v2(n); }
    Vec3 v3(std::string_view n) const { return params_.v3(n); }
    Vec4 v4(std::string_view n) const { return params_.v4(n); }
    const std::string& s(std::string_view n) const { return params_.s(n); }
    int menu(std::string_view n) const { return params_.menu(n); }
    bool menuIs(std::string_view n, std::string_view item) const { return params_.menuIs(n, item); }
    const Ramp& ramp(std::string_view n) const { return params_.ramp(n); }
    // Parameters evaluated at another frame (simulation steps sampling animated parameters).
    EvalParams paramsAt(double frame) const;
    // Value of an expression uniform for this cook: "F", "T", project globals, loop variables, "ch:<param>"
    // for this node's own parameters or "ch:../<param>" for a parameter of the enclosing container.
    // Throws ExprError for unknown names. Used by wrangle hosts.
    Vec4 exprUniform(const std::string& name) const;
    // Components of the channel `name` as ch() sees it: one of this node's numeric parameters, or
    // "../name" (optionally "../name.x") on an enclosing container. 0 when there is no such channel.
    int channelDim(std::string_view name) const;

    // --- inputs. `port` is the input index. Unconnected optional ports return nullptr; unconnected
    // required ports and type mismatches throw CookError.
    int inputCount(int port) const; // number of connections on the port (0 or 1, more for multi ports)
    bool hasInput(int port) const { return inputCount(port) > 0; }
    DataPtr input(int port, int index = 0) { return inputAt(port, frame_, index); }
    DataPtr inputAt(int port, double frame, int index = 0);
    GeometryPtr geo(int port, int index = 0) { return geoAt(port, frame_, index); }
    ImagePtr image(int port, int index = 0) { return imageAt(port, frame_, index); }
    VolumePtr volume(int port, int index = 0) { return volumeAt(port, frame_, index); }
    ScenePtr scene(int port, int index = 0) { return sceneAt(port, frame_, index); }
    GeometryPtr geoAt(int port, double frame, int index = 0);
    ImagePtr imageAt(int port, double frame, int index = 0);
    VolumePtr volumeAt(int port, double frame, int index = 0);
    ScenePtr sceneAt(int port, double frame, int index = 0);
    // True when the given input changes with time (lets nodes skip per-frame work for static inputs).
    bool inputTimeDependent(int port, int index = 0) const;

    // --- outputs
    void setOutput(int index, DataPtr data);
    void setOutput(DataPtr data) { setOutput(0, std::move(data)); }

    // --- diagnostics
    void warn(std::string message);
    [[noreturn]] void fail(const std::string& message) const;
    bool cancelled() const;

    // --- identity / persistent state
    const Node& node() const { return *node_; }
    const Graph& graph() const;
    const ProjectSettings& settings() const;
    // Hash of this node's type, parameters and entire upstream graph (frame-independent). Simulations
    // compare it to detect that cached state is stale.
    uint64_t signature() const { return signature_; }
    // Per-node persistent slot that survives between cooks (simulation caches). Fails for a node whose
    // value differs between the iterations of an enclosing loop (there is one slot per node).
    std::shared_ptr<void>& state();

    // --- containers (valid while cooking a node that owns an inner graph)
    // Cooks the inner output node behind output port `output` in this node's context.
    DataPtr cookInner(int output) { return cookInner(output, frame_); }
    DataPtr cookInner(int output, double frame);
    // Loop containers, once per iteration and in this order: setCarried() for every piece / feedback
    // input, then beginIteration(), then cookInner() for the outputs that are needed.
    // setCarried: the value an inner piece / feedback input node yields in the iteration about to start.
    void setCarried(int inputPort, DataPtr data);
    // beginIteration: starts iteration `index` of `count`. Sets $ITER / $NUMITER / $VALUE for the inner
    // graph and the cache keys of everything that depends on the iteration. Fails when cancelled.
    void beginIteration(int index, int count, double value);
    // Loop containers: the port wiring (fails with the plan's error when the loop is misconfigured).
    const LoopPlan& loopPlan() const;
    // --- interface input nodes: the data arriving at the container port this node stands for.
    DataPtr outerInput();

private:
    friend class Evaluator;
    CookContext() = default;
    Evaluator* eval_ = nullptr;
    const Node* node_ = nullptr;
    double frame_ = 0;
    uint64_t signature_ = 0;
    EvalParams params_;
    std::vector<DataPtr> outputs_;
    std::vector<std::string> warnings_;
};

} // namespace vfx

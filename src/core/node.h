// Node type definitions, the registry, and the CookContext API that node implementations use.
// This is the only header a node implementation needs. See docs/spec/04-graph-eval.md.
#pragma once
#include "core/data.h"
#include "core/geometry.h"
#include "core/image.h"
#include "core/json.h"
#include "core/param.h"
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
    // Value of an expression uniform for this cook: "F", "T", project globals, or "ch:<param>" for this
    // node's own parameters. Throws ExprError for unknown names. Used by wrangle hosts.
    Vec4 exprUniform(const std::string& name) const;

    // --- inputs. `port` is the input index. Unconnected optional ports return nullptr; unconnected
    // required ports and type mismatches throw CookError.
    int inputCount(int port) const; // number of connections on the port (0 or 1, more for multi ports)
    bool hasInput(int port) const { return inputCount(port) > 0; }
    DataPtr input(int port, int index = 0) { return inputAt(port, frame_, index); }
    DataPtr inputAt(int port, double frame, int index = 0);
    GeometryPtr geo(int port, int index = 0) { return geoAt(port, frame_, index); }
    ImagePtr image(int port, int index = 0) { return imageAt(port, frame_, index); }
    VolumePtr volume(int port, int index = 0) { return volumeAt(port, frame_, index); }
    GeometryPtr geoAt(int port, double frame, int index = 0);
    ImagePtr imageAt(int port, double frame, int index = 0);
    VolumePtr volumeAt(int port, double frame, int index = 0);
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
    // Per-node persistent slot that survives between cooks (simulation caches).
    std::shared_ptr<void>& state();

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

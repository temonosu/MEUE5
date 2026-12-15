// External mesh import: a format-neutral intermediate mesh, the readers that produce it and the
// conversion to Geometry. Spec: docs/spec/15-mesh-import.md
#pragma once
#include "core/geometry.h"

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace vfx::meshio {

// ---------------------------------------------------------------- limits (spec §4)
inline constexpr uint64_t kMaxFileBytes = 2ull << 30;          // 2 GiB
inline constexpr uint64_t kMaxPoints = 50'000'000;             // source vertices
inline constexpr uint64_t kMaxCorners = 200'000'000;
inline constexpr int kMaxPolygonCorners = 65'536;
inline constexpr size_t kMaxLineBytes = 16u << 20;             // 16 MiB

// Thrown by readers for malformed or unsupported files (turned into CookError by the node).
struct ImportError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// One object (OBJ "o", glTF mesh node, FBX mesh node, a whole PLY/STL file).
// Every source vertex becomes a point (after welding). Attribute arrays are either per source
// vertex (v*) or per corner (c*); empty when the file has no such attribute.
struct MeshObject {
    std::string name;
    std::vector<Vec3> P;
    std::vector<Vec3> vN;
    std::vector<Vec2> vUv, vUv2;
    std::vector<Vec4> vCd;

    std::vector<int32_t> primStart{0}; // CSR over corners
    std::vector<uint8_t> primClosed;   // 1 = polygon, 0 = polyline
    std::vector<int32_t> primMaterial; // index into materials, -1 = none (empty = none for all)
    std::vector<int32_t> corner;       // source vertex per corner
    std::vector<Vec3> cN;
    std::vector<Vec2> cUv, cUv2;
    std::vector<Vec4> cCd;
    bool hasAlpha = false;             // Cd has a meaningful alpha (w)
    std::vector<std::string> materials;

    size_t primCount() const { return primClosed.size(); }
    void addPrim(bool closed, int material = -1) {
        primStart.push_back((int32_t)corner.size());
        primClosed.push_back(closed ? 1 : 0);
        if (material >= 0 || !primMaterial.empty()) {
            primMaterial.resize(primClosed.size() - 1, -1);
            primMaterial.push_back(material);
        }
    }
    int material(size_t prim) const { return prim < primMaterial.size() ? primMaterial[prim] : -1; }
    size_t memoryUsage() const;
};

struct ImportedMesh {
    std::vector<MeshObject> objects;
    size_t memoryUsage() const;
};

struct MeshLayout;

struct ClipInfo {
    std::string name;
    double start = 0, end = 0; // seconds
};

// A parsed file. Animated formats override evaluate(); the topology must not change with time.
class ParsedFile {
public:
    virtual ~ParsedFile() = default;
    std::string format;           // obj gltf fbx ply stl
    ImportedMesh rest;            // static mesh (animated files: first clip at its start)
    std::vector<ClipInfo> clips;  // empty = not animated
    bool zUpDefault = false;      // `up_axis = auto` treats the data as Z-up (STL)
    bool axisFromFile = false;    // already converted from file metadata (FBX): up_axis is ignored
    size_t bytes = 0;             // memory estimate for the cache

    bool animated() const { return !clips.empty(); }
    // Mesh at `time` seconds (absolute file time) of clip `clip` (index into clips).
    virtual ImportedMesh evaluate(size_t clip, double time) const { (void)clip; (void)time; return rest; }
    // Welding / ownership layout of `rest`, computed on first use and kept with the parsed file.
    std::shared_ptr<const MeshLayout> layout(bool weld) const;

private:
    mutable std::mutex layoutMutex_;
    mutable std::shared_ptr<const MeshLayout> layouts_[2];
};
using ParsedFilePtr = std::shared_ptr<const ParsedFile>;

// ---------------------------------------------------------------- readers (throw ImportError)
std::shared_ptr<ParsedFile> readObj(const char* data, size_t size, const std::string& defaultName);
std::shared_ptr<ParsedFile> readPly(const char* data, size_t size, const std::string& defaultName);
std::shared_ptr<ParsedFile> readStl(const char* data, size_t size, const std::string& defaultName);
std::shared_ptr<ParsedFile> readGltf(const char* data, size_t size, const std::string& path);
std::shared_ptr<ParsedFile> readFbx(const char* data, size_t size, const std::string& path);

// Detect the format from the extension, falling back to the file's magic bytes. "" = unknown.
std::string detectFormat(const std::string& path, const char* data, size_t size);
// Parse a file in memory by format name (throws ImportError).
std::shared_ptr<ParsedFile> parseMemory(const std::string& format, const char* data, size_t size, const std::string& path);

// ---------------------------------------------------------------- cache (spec REQ-MESHIO-013)
// Parsed file for an absolute path, shared through a process-wide cache keyed by path, modification
// time and size. Throws ImportError.
ParsedFilePtr loadParsedFile(const std::string& absolutePath);
void clearMeshImportCache();
uint64_t meshImportParseCount(); // number of actual parses so far (tests)

// ---------------------------------------------------------------- conversion
struct BuildOptions {
    bool weld = true;
    bool triangulate = false;
    bool pointsOnly = false;
    bool singlePiece = false;
    bool zUp = false;   // convert (x, y, z) -> (x, z, -y)
    float scale = 1.0f;
    std::string objects; // name patterns (empty = all)
};

// Welding map and attribute ownership, decided once on the rest mesh (constant over time).
struct MeshLayout {
    std::vector<std::vector<int32_t>> srcToPoint; // per object
    std::vector<int32_t> pointCount;              // per object
    bool vertexN = false, vertexUv = false, vertexUv2 = false, vertexCd = false;
};
MeshLayout computeLayout(const ImportedMesh& rest, bool weld);

// Builds the geometry. `layout` must come from computeLayout on a mesh with the same topology.
// Writes the number of objects that matched the filter to *matched (if given). Throws ImportError.
std::shared_ptr<Geometry> buildGeometry(const ImportedMesh& mesh, const MeshLayout& layout, const BuildOptions& opt, int* matched = nullptr);

// True when `name` matches the space-separated pattern list ("*" "?" wildcards, "^" excludes).
bool matchObjectPattern(const std::string& patterns, const std::string& name);

// ---------------------------------------------------------------- text helpers shared by readers
// Fast decimal float parser (accepts what strtod accepts for ordinary numbers, plus inf/nan).
// Advances p; returns false when no number starts at p.
bool parseFloat(const char*& p, const char* end, float& out);
bool parseInt(const char*& p, const char* end, int64_t& out);

} // namespace vfx::meshio

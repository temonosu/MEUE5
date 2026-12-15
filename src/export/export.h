// File writers for Unreal Engine 5 exchange formats and the export package (manifest + UE import
// script). Contract: docs/spec/10-export-ue5.md; format details: docs/research/ue5-formats.md.
// Internal coordinates are right-handed, Y-up, metres. Writers convert to the target convention.
#pragma once
#include "core/geometry.h"
#include "core/graph.h"
#include "core/image.h"
#include "core/json.h"
#include "core/node.h"
#include "core/volume.h"

#include <string>
#include <vector>

namespace vfx {

// Internal (x, y, z) metres -> Unreal (x, z, y) centimetres. The same mapping UE applies to glTF.
inline Vec3 toUnrealPosition(Vec3 p) { return {p.x * 100.0f, p.z * 100.0f, p.y * 100.0f}; }
inline Vec3 toUnrealDirection(Vec3 d) { return {d.x, d.z, d.y}; }

// ---------------------------------------------------------------- meshes
struct MeshWriteOptions {
    std::string name = "Mesh";     // object / node name inside the file
    bool vertexColors = true;      // write Cd (+ Alpha) as COLOR_0 / the FBX colour layer
    bool computeNormals = true;    // compute point normals when N is missing
    std::string uv2Attribute = "uv2"; // written as the second UV set when present
};
// glTF 2.0 binary. Polygons are fan-triangulated; loose points and polylines are skipped.
// Attributes: POSITION, NORMAL, TEXCOORD_0 (uv), TEXCOORD_1 (uv2), COLOR_0 (Cd, Alpha; linear float).
// Internal space is written unchanged (glTF is also right-handed, Y-up, metres).
std::vector<uint8_t> encodeGlb(const Geometry& geo, const MeshWriteOptions& opt = {});
// ASCII FBX 7.4 in Unreal's FBX convention (Z-up, right-handed, centimetres, V flipped).
std::string encodeFbxAscii(const Geometry& geo, const MeshWriteOptions& opt = {});
// Wavefront OBJ (Y-up, metres, V flipped to OBJ's bottom-left origin). Polylines are written as "l".
std::string encodeObj(const Geometry& geo, const MeshWriteOptions& opt = {});

// ---------------------------------------------------------------- vector fields
// Unreal .fga text for a vector volume. Grids larger than 128 cells on an axis are resampled down.
// Throws std::runtime_error for scalar volumes.
std::string encodeFga(const Volume& vectorField);

// ---------------------------------------------------------------- Niagara point caches
enum class PointCacheFormat : uint8_t { HBJSON = 0, HJSON, HCSV };
bool parsePointCacheFormat(std::string_view s, PointCacheFormat& out); // "hbjson" "hjson" "hcsv"
struct PointCacheOptions {
    PointCacheFormat format = PointCacheFormat::HBJSON;
    double fps = 30.0;
    std::vector<std::string> attributes; // extra point attributes to write besides the built-in set
};
// One geometry (its points) per frame. Layout as documented in docs/research/ue5-formats.md §3.
std::vector<uint8_t> encodePointCache(const std::vector<GeometryPtr>& frames, const PointCacheOptions& opt);

// ---------------------------------------------------------------- export package
// Writes `export_manifest.json` and `import_to_unreal.py` into `directory` (which already contains the
// exported files) and returns the manifest. File paths in the manifest are relative to `directory`.
// Throws std::runtime_error on I/O errors.
json writeExportPackage(const std::string& directory, const ProjectSettings& settings, const std::vector<ExportedFile>& files);
// The pieces of writeExportPackage, exposed for tests.
json buildExportManifest(const std::string& directory, const ProjectSettings& settings, const std::vector<ExportedFile>& files);
std::string buildUnrealImportScript(const json& manifest);

} // namespace vfx

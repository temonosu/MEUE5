// OpenVDB (.vdb) writer and a reader for the same subset, written for out.vdb (docs/spec/22-vdb.md).
// Internal to src/export: no OpenVDB library is used. The writer emits file format 224 with
// Tree_float_5_4_3 / Tree_vec3s_5_4_3 grids (optionally "_HalfFloat"), active-mask compression and
// optional zip (zlib through stb), and no tiles: every active voxel lives in a leaf. Byte layout: §3 of the spec.
#pragma once
#include "core/json.h"

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace vfx::vdb {

enum class Precision : uint8_t { Float = 0, Half };
enum class Compression : uint8_t { None = 0, Zip };

// Compression flags of the format (io/Compression.h).
constexpr uint32_t kCompressZip = 0x1, kCompressActiveMask = 0x2, kCompressBlosc = 0x4;
constexpr uint32_t kFileVersion = 224;

// Index -> world: world = translation + index * voxel (ScaleTranslateMap; UniformScaleTranslateMap when the
// three voxel sizes are equal within 1e-6 relative).
struct Transform {
    double voxel[3] = {1, 1, 1};
    double translation[3] = {0, 0, 0};
};

struct GridData {
    std::string name;                     // "density", "temperature", "flame", "vel", ...
    std::string gridClass = "fog volume"; // grid metadata "class": "fog volume" or "unknown"
    int components = 1;                   // 1 = FloatGrid, 3 = Vec3SGrid
    // Value of the voxel at index (i, j, k): writes `components` floats to out. Called for active voxels only.
    std::function<void(int i, int j, int k, float* out)> value;
};
// A grid whose values come from a dense array, index ((k * nj + j) * ni + i) * components + c.
GridData denseGrid(std::string name, int components, const int dims[3], std::vector<float> data, std::string gridClass = "fog volume");

struct EncodeOptions {
    Precision precision = Precision::Half;
    Compression compression = Compression::Zip;
    std::string uuidSeed;            // the file UUID is derived from this: same seed -> same bytes
    std::string creator = "VFXTool"; // file metadata "creator"; empty = no file metadata
};

// Encodes one file. Index space is [0, dims) on each axis; `active` has dims[0]*dims[1]*dims[2] entries,
// index (k * dims[1] + j) * dims[0] + i, non-zero = active. All grids share that topology; inactive voxels
// are the background 0. Throws std::invalid_argument for bad input (sizes, components, missing value function).
std::vector<uint8_t> encode(const int dims[3], const std::vector<uint8_t>& active, const std::vector<GridData>& grids, const Transform& xf,
                            const EncodeOptions& opt);

// "XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX" (uppercase hex) from a hash of the seed.
std::string uuidFromSeed(const std::string& seed);

// ---------------------------------------------------------------- reader (tests and checks)
struct DecodedGrid {
    std::string name;      // unique name as stored (a "\x1e<n>" suffix marks duplicates)
    std::string type;      // e.g. "Tree_float_5_4_3_HalfFloat"
    bool half = false;     // "_HalfFloat" suffix
    int components = 1;
    uint32_t compression = 0;
    std::string gridClass; // metadata "class" ("" when absent)
    json metadata = json::object();
    std::string mapType;
    double voxel[3] = {1, 1, 1};
    double translation[3] = {0, 0, 0};
    float background[3] = {0, 0, 0};
    int64_t gridPos = 0, blockPos = 0, endPos = 0;
    size_t rootChildren = 0, int5Count = 0, int4Count = 0, leafCount = 0;
    std::map<std::array<int, 3>, std::array<float, 3>> active; // index -> value (unused components 0)
};
struct DecodedFile {
    uint32_t fileVersion = 0, libraryMajor = 0, libraryMinor = 0;
    bool hasGridOffsets = false;
    std::string uuid;
    json metadata = json::object();
    std::vector<DecodedGrid> grids;
};
// Reads files with file version 222..225, Tree_float_5_4_3 / Tree_vec3s_5_4_3 (half or not), compression none /
// zip with or without the active mask (all per-node mask-compression codes 0..6), Uniform/ScaleTranslateMap,
// ScaleMap, UniformScaleMap and TranslationMap transforms. Rejects blosc, other tree types, tiles and
// truncated or inconsistent data with a message (no exceptions escape).
bool decode(const uint8_t* data, size_t size, DecodedFile& out, std::string* error);

// ---------------------------------------------------------------- Unreal Engine channel assignment
// Replicates the default grid -> Sparse Volume Texture assignment of UE 5.8's OpenVDB importer
// (ComputeDefaultOpenVDBGridAssignment in SparseVolumeTextureFactory.cpp). Input: (grid name, components)
// in file order. Output: {"channels": {"density": "A.r", "vel.x": "B.g", ...},
// "formats": {"A": "unorm8"|"float16", "B": "float16"}} (only the attribute sets that receive a channel).
json svtChannelMapping(const std::vector<std::pair<std::string, int>>& gridNameAndComponents);

} // namespace vfx::vdb

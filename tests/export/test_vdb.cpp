// Tests for the OpenVDB writer (src/export/vdb.*) and the out.vdb node (src/export/out_vdb.cpp).
// Requirement IDs refer to docs/spec/22-vdb.md.
#include "test_util.h"

#include "core/hash.h"
#include "core/image_io.h"
#include "export/export.h"
#include "export/vdb.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <regex>
#include <set>

using namespace vfxtest;
namespace fs = std::filesystem;

namespace {

// ---------------------------------------------------------------- helpers (test_export.cpp keeps its own copies)

std::string freshDir(const std::string& name) {
    const fs::path p = fs::temp_directory_path() / "vfxtool_vdb_tests" / name;
    fs::remove_all(p);
    fs::create_directories(p);
    return p.string();
}
std::string at(const std::string& dir, const std::string& file) { return (fs::path(dir) / file).string(); }
std::vector<uint8_t> readBytes(const std::string& path) {
    std::vector<uint8_t> b;
    REQUIRE_MESSAGE(readFileBytes(path, b), "cannot read " << path);
    return b;
}
std::string readText(const std::string& path) {
    std::vector<uint8_t> b = readBytes(path);
    return std::string(b.begin(), b.end());
}
bool havePython() { return std::system("python3 --version > /dev/null 2>&1") == 0; }

uint32_t rdU32(const std::vector<uint8_t>& b, size_t p) { return (uint32_t)b[p] | ((uint32_t)b[p + 1] << 8) | ((uint32_t)b[p + 2] << 16) | ((uint32_t)b[p + 3] << 24); }
int64_t rdI64(const std::vector<uint8_t>& b, size_t p) {
    uint64_t v = 0;
    for (int k = 7; k >= 0; --k) v = (v << 8) | b[p + (size_t)k];
    return (int64_t)v;
}
uint64_t rdU64(const std::vector<uint8_t>& b, size_t p) { return (uint64_t)rdI64(b, p); }
float rdF32(const std::vector<uint8_t>& b, size_t p) { uint32_t u = rdU32(b, p); float f; std::memcpy(&f, &u, 4); return f; }
double rdF64(const std::vector<uint8_t>& b, size_t p) { uint64_t u = rdU64(b, p); double f; std::memcpy(&f, &u, 8); return f; }
void wrU32(std::vector<uint8_t>& b, size_t p, uint32_t v) { for (int k = 0; k < 4; ++k) b[p + (size_t)k] = (uint8_t)(v >> (8 * k)); }

size_t findBytes(const std::vector<uint8_t>& b, const std::string& s, size_t from = 0) {
    auto it = std::search(b.begin() + (long)from, b.end(), s.begin(), s.end());
    return it == b.end() ? std::string::npos : (size_t)(it - b.begin());
}
// Offset just past the transform of the first grid (its map type string + 18 doubles).
size_t transformEnd(const std::vector<uint8_t>& b) {
    size_t p = findBytes(b, "ScaleTranslateMap");
    REQUIRE(p != std::string::npos);
    return p + std::string("ScaleTranslateMap").size() + 18 * 8;
}

vdb::DecodedFile decodeOk(const std::vector<uint8_t>& bytes) {
    vdb::DecodedFile f;
    std::string err;
    const bool ok = vdb::decode(bytes.data(), bytes.size(), f, &err);
    REQUIRE_MESSAGE(ok, err);
    return f;
}
std::string decodeError(const std::vector<uint8_t>& bytes) {
    vdb::DecodedFile f;
    std::string err;
    if (vdb::decode(bytes.data(), bytes.size(), f, &err)) return {};
    return err.empty() ? std::string("(empty message)") : err;
}

// A sparse test field: `dims`, a deterministic active set and values per grid.
struct Field {
    int dims[3] = {0, 0, 0};
    std::vector<uint8_t> active;
    std::vector<float> scalar;  // 1 value per voxel (0 when inactive)
    std::vector<float> vec;     // 3 values per voxel
    size_t idx(int i, int j, int k) const { return ((size_t)k * dims[1] + j) * dims[0] + i; }
};
Field randomField(int ni, int nj, int nk, float fill, uint32_t seed, bool smooth = false) {
    Field f;
    f.dims[0] = ni; f.dims[1] = nj; f.dims[2] = nk;
    const size_t n = (size_t)ni * nj * nk;
    f.active.assign(n, 0);
    f.scalar.assign(n, 0.0f);
    f.vec.assign(n * 3, 0.0f);
    for (int k = 0; k < nk; ++k)
        for (int j = 0; j < nj; ++j)
            for (int i = 0; i < ni; ++i) {
                const size_t q = f.idx(i, j, k);
                // Clustered activity so that some 8^3 blocks are empty and others full.
                const bool on = smooth ? (i + j + k) % 3 != 0 : rand01((uint32_t)q, seed) < fill * (0.3f + 1.4f * ((i / 8 + k / 8) % 2));
                if (!on) continue;
                f.active[q] = 1;
                f.scalar[q] = smooth ? 0.5f + 0.25f * std::sin(0.2f * i) * std::cos(0.15f * k) : 0.01f + 3.0f * rand01((uint32_t)q, seed, 1);
                for (int c = 0; c < 3; ++c) f.vec[q * 3 + (size_t)c] = smooth ? 0.1f * (float)(c + 1) : rand01((uint32_t)q, seed, 2 + (uint32_t)c) * 4.0f - 2.0f;
            }
    return f;
}
std::vector<vdb::GridData> fieldGrids(const Field& f, bool withVector) {
    std::vector<vdb::GridData> g;
    g.push_back(vdb::denseGrid("density", 1, f.dims, f.scalar));
    if (withVector) g.push_back(vdb::denseGrid("vel", 3, f.dims, f.vec, "unknown"));
    return g;
}
vdb::EncodeOptions encodeOptions(vdb::Precision p, vdb::Compression c, std::string seed = "seed") {
    vdb::EncodeOptions o;
    o.precision = p;
    o.compression = c;
    o.uuidSeed = std::move(seed);
    return o;
}
float quantize(float v, bool half) { return half ? halfToFloat(floatToHalf(v)) : v; }
size_t expectedLeaves(const Field& f) {
    std::set<std::array<int, 3>> blocks;
    for (int k = 0; k < f.dims[2]; ++k)
        for (int j = 0; j < f.dims[1]; ++j)
            for (int i = 0; i < f.dims[0]; ++i)
                if (f.active[f.idx(i, j, k)]) blocks.insert({i >> 3, j >> 3, k >> 3});
    return blocks.size();
}
void checkRoundTrip(const Field& f, const vdb::DecodedFile& d, bool half, bool withVector) {
    REQUIRE(d.grids.size() == (withVector ? 2u : 1u));
    size_t activeCount = 0;
    for (size_t q = 0; q < f.active.size(); ++q) activeCount += f.active[q] ? 1 : 0;
    for (const vdb::DecodedGrid& g : d.grids) {
        CHECK(g.half == half);
        CHECK(g.metadata.value("is_saved_as_half_float", false) == half);
        CHECK(g.active.size() == activeCount);
        CHECK(g.leafCount == expectedLeaves(f));
        for (const auto& [ijk, v] : g.active) {
            const size_t q = f.idx(ijk[0], ijk[1], ijk[2]);
            REQUIRE(f.active[q]);
            if (g.components == 1) {
                CHECK(v[0] == quantize(f.scalar[q], half));
            } else {
                for (int c = 0; c < 3; ++c) CHECK(v[(size_t)c] == quantize(f.vec[q * 3 + (size_t)c], half));
            }
        }
    }
}

// ---------------------------------------------------------------- the reference case of the plan / Blender dump
// FloatGrid "density", fog volume, voxel 0.25, active voxels (0,0,0) = 0.5 and (9,1,2) = 2.0.
std::vector<uint8_t> referenceFile(vdb::Precision p, vdb::Compression c) {
    const int dims[3] = {16, 2, 3};
    std::vector<uint8_t> active(16 * 2 * 3, 0);
    std::vector<float> values(active.size(), 0.0f);
    auto idx = [&](int i, int j, int k) { return ((size_t)k * 2 + j) * 16 + i; };
    active[idx(0, 0, 0)] = 1;
    values[idx(0, 0, 0)] = 0.5f;
    active[idx(9, 1, 2)] = 1;
    values[idx(9, 1, 2)] = 2.0f;
    vdb::Transform xf;
    xf.voxel[0] = xf.voxel[1] = xf.voxel[2] = 0.25;
    return vdb::encode(dims, active, {vdb::denseGrid("density", 1, dims, values)}, xf, encodeOptions(p, c, "reference"));
}

} // namespace

// ================================================================ REQ-VDB-001..004: the writer and reader

TEST_CASE("REQ-VDB-001: vdb::encode writes the OpenVDB file structure (golden reference case)") {
    const std::vector<uint8_t> b = referenceFile(vdb::Precision::Float, vdb::Compression::None);
    // Header: magic, file version 224, library version, offsets flag, UUID.
    REQUIRE(b.size() > 100);
    const uint8_t magic[8] = {0x20, 0x42, 0x44, 0x56, 0, 0, 0, 0};
    CHECK(std::memcmp(b.data(), magic, 8) == 0);
    CHECK(rdU32(b, 8) == 224);
    CHECK(b[20] == 1);
    const std::string uuid(b.begin() + 21, b.begin() + 57);
    CHECK(std::regex_match(uuid, std::regex("[0-9A-F]{8}-[0-9A-F]{4}-[0-9A-F]{4}-[0-9A-F]{4}-[0-9A-F]{12}")));
    // Deterministic: same input -> same bytes; another seed -> another UUID only.
    CHECK(referenceFile(vdb::Precision::Float, vdb::Compression::None) == b);
    CHECK(vdb::uuidFromSeed("reference") == uuid);
    CHECK(vdb::uuidFromSeed("other") != uuid);
    // File metadata: one string entry "creator" = "VFXTool".
    CHECK(rdU32(b, 57) == 1);
    CHECK(findBytes(b, "creator") == 65);
    CHECK(findBytes(b, "VFXTool") == 86);
    CHECK(rdU32(b, 93) == 1); // grid count
    // Descriptor: name, type, empty instance parent, three offsets.
    CHECK(rdU32(b, 97) == 7);
    CHECK(std::string(b.begin() + 101, b.begin() + 108) == "density");
    CHECK(rdU32(b, 108) == 16);
    CHECK(std::string(b.begin() + 112, b.begin() + 128) == "Tree_float_5_4_3");
    CHECK(rdU32(b, 128) == 0);
    const int64_t gridPos = rdI64(b, 132), blockPos = rdI64(b, 140), endPos = rdI64(b, 148);
    CHECK(gridPos == 156);
    CHECK(rdU32(b, (size_t)gridPos) == 2); // COMPRESS_ACTIVE_MASK
    CHECK(endPos == (int64_t)b.size());
    // Grid metadata in name order: class = fog volume, name = density.
    CHECK(rdU32(b, 160) == 2);
    CHECK(findBytes(b, "class") == 168);
    CHECK(findBytes(b, "fog volume") == 187);
    // Transform: UniformScaleTranslateMap and its six vectors.
    const size_t mt = findBytes(b, "UniformScaleTranslateMap");
    CHECK(mt == 230);
    const size_t v0 = mt + 24;
    const double expect[6] = {0, 0.25, 0.25, 4, 16, 2};
    for (int s = 0; s < 6; ++s)
        for (int c = 0; c < 3; ++c) CHECK(rdF64(b, v0 + (size_t)(s * 3 + c) * 8) == expect[s]);
    // Topology, relative to the end of the transform.
    const size_t t = transformEnd(b);
    CHECK(t == 398);
    CHECK(rdU32(b, t) == 1);        // buffer count
    CHECK(rdF32(b, t + 4) == 0.0f); // background
    CHECK(rdU32(b, t + 8) == 0);    // tiles
    CHECK(rdU32(b, t + 12) == 1);   // children
    for (int c = 0; c < 3; ++c) CHECK(rdU32(b, t + 16 + (size_t)c * 4) == 0); // origin
    const size_t i5 = t + 28;
    CHECK(rdU64(b, i5) == 1);          // int5 child mask word 0 = child 0
    for (size_t w = 1; w < 512; ++w) CHECK(rdU64(b, i5 + w * 8) == 0);
    for (size_t w = 0; w < 512; ++w) CHECK(rdU64(b, i5 + 4096 + w * 8) == 0); // value mask
    CHECK(b[i5 + 8192] == 0);          // values block: metadata 0, no values
    const size_t i4 = i5 + 8193;
    CHECK(rdU64(b, i4) == 1);          // int4 child bits 0 and 256
    CHECK(rdU64(b, i4 + 4 * 8) == 1);
    CHECK(b[i4 + 1024] == 0);
    const size_t l0 = i4 + 1025, l1 = l0 + 64;
    CHECK(rdU64(b, l0) == 1);          // leaf (0,0,0): bit 0
    CHECK(b[l1 + 9] == 0x04);          // leaf (8,0,0): voxel (9,1,2) = bit 74
    CHECK((int64_t)(l1 + 64) == blockPos);
    // Buffers: mask repeated, metadata 0, active values only.
    const size_t bp = (size_t)blockPos;
    CHECK(rdU64(b, bp) == 1);
    CHECK(b[bp + 64] == 0);
    CHECK(rdF32(b, bp + 65) == 0.5f);
    CHECK(b[bp + 69 + 9] == 0x04);
    CHECK(b[bp + 69 + 64] == 0);
    CHECK(rdF32(b, bp + 69 + 65) == 2.0f);
    CHECK(bp + 69 + 69 == b.size());
    // Half: the type string carries the only record of half storage.
    const std::vector<uint8_t> h = referenceFile(vdb::Precision::Half, vdb::Compression::Zip);
    CHECK(findBytes(h, "Tree_float_5_4_3_HalfFloat") != std::string::npos);
    CHECK(rdU32(h, (size_t)rdI64(h, 142)) == 3); // ACTIVE_MASK | ZIP
    // Vector grids and non-uniform voxels.
    const int dims[3] = {2, 2, 2};
    std::vector<uint8_t> act(8, 1);
    vdb::Transform xf;
    xf.voxel[0] = 1; xf.voxel[1] = 2; xf.voxel[2] = 1;
    const std::vector<uint8_t> v = vdb::encode(dims, act, {vdb::denseGrid("vel", 3, dims, std::vector<float>(24, 1.0f), "unknown")}, xf, {});
    CHECK(findBytes(v, "Tree_vec3s_5_4_3_HalfFloat") != std::string::npos);
    CHECK(findBytes(v, "UniformScaleTranslateMap") == std::string::npos);
    CHECK(findBytes(v, "ScaleTranslateMap") != std::string::npos);
    CHECK(findBytes(v, "unknown") != std::string::npos);
}

TEST_CASE("REQ-VDB-002: sparse tree round trip (float / half, scalar / vector, empty, 256^3)") {
    const Field f = randomField(37, 19, 64, 0.25f, 7);
    for (bool half : {false, true})
        for (bool zip : {false, true}) {
            CAPTURE(half);
            CAPTURE(zip);
            const auto bytes = vdb::encode(f.dims, f.active, fieldGrids(f, true), vdb::Transform{},
                                           encodeOptions(half ? vdb::Precision::Half : vdb::Precision::Float, zip ? vdb::Compression::Zip : vdb::Compression::None));
            const vdb::DecodedFile d = decodeOk(bytes);
            CHECK(d.fileVersion == 224);
            CHECK(d.metadata["creator"] == "VFXTool");
            CHECK(d.grids[0].name == "density");
            CHECK(d.grids[0].gridClass == "fog volume");
            CHECK(d.grids[1].name == "vel");
            CHECK(d.grids[1].components == 3);
            CHECK(d.grids[1].gridClass == "unknown");
            checkRoundTrip(f, d, half, true);
            // Several grids share one topology.
            CHECK(d.grids[0].leafCount == d.grids[1].leafCount);
            CHECK(d.grids[0].int4Count == d.grids[1].int4Count);
        }
    // An internal 16^3 node covers 128 voxels per axis: 130 cells along x need two.
    const Field wide = randomField(130, 3, 3, 0.5f, 9);
    const vdb::DecodedFile dw = decodeOk(vdb::encode(wide.dims, wide.active, fieldGrids(wide, false), vdb::Transform{}, {}));
    CHECK(dw.grids[0].int4Count == 2);
    checkRoundTrip(wide, dw, true, false);

    // Empty volume: no leaves, still a valid file with every grid.
    Field e = randomField(10, 10, 10, 0.0f, 1);
    const vdb::DecodedFile de = decodeOk(vdb::encode(e.dims, e.active, fieldGrids(e, true), vdb::Transform{}, {}));
    REQUIRE(de.grids.size() == 2);
    CHECK(de.grids[0].leafCount == 0);
    CHECK(de.grids[0].rootChildren == 0);
    CHECK(de.grids[0].active.empty());

    // Zero-size dimensions are an empty volume too.
    const int zero[3] = {0, 4, 4};
    CHECK(decodeOk(vdb::encode(zero, {}, {vdb::denseGrid("density", 1, zero, {})}, vdb::Transform{}, {})).grids[0].leafCount == 0);

    // 256^3 with voxels at the corners: two 16^3 internal nodes per axis, one root child.
    Field big;
    big.dims[0] = big.dims[1] = big.dims[2] = 256;
    big.active.assign((size_t)256 * 256 * 256, 0);
    big.scalar.assign(big.active.size(), 0.0f);
    const int corners[4][3] = {{0, 0, 0}, {255, 255, 255}, {255, 0, 128}, {7, 200, 9}};
    for (const auto& c : corners) {
        big.active[big.idx(c[0], c[1], c[2])] = 1;
        big.scalar[big.idx(c[0], c[1], c[2])] = 1.0f + (float)c[0];
    }
    const vdb::DecodedFile db = decodeOk(vdb::encode(big.dims, big.active, {vdb::denseGrid("density", 1, big.dims, big.scalar)}, vdb::Transform{},
                                                     encodeOptions(vdb::Precision::Float, vdb::Compression::Zip)));
    CHECK(db.grids[0].rootChildren == 1);
    CHECK(db.grids[0].int5Count == 1);
    CHECK(db.grids[0].int4Count == 4);
    CHECK(db.grids[0].leafCount == 4);
    for (const auto& c : corners) CHECK(db.grids[0].active.at({c[0], c[1], c[2]})[0] == 1.0f + (float)c[0]);

    // Bad input is rejected.
    const int d3[3] = {2, 2, 2};
    CHECK_THROWS_AS(vdb::encode(d3, std::vector<uint8_t>(7, 1), {}, vdb::Transform{}, {}), std::invalid_argument);
    vdb::GridData two = vdb::denseGrid("x", 1, d3, std::vector<float>(8, 0.0f));
    two.components = 2;
    CHECK_THROWS_AS(vdb::encode(d3, std::vector<uint8_t>(8, 1), {two}, vdb::Transform{}, {}), std::invalid_argument);
}

TEST_CASE("REQ-VDB-003: zip and none compression; internal-node value blocks; incompressible leaves") {
    // none and zip decode identically; zip is smaller for a smooth field.
    const Field f = randomField(40, 24, 40, 0.0f, 3, true);
    for (bool half : {false, true}) {
        const auto p = half ? vdb::Precision::Half : vdb::Precision::Float;
        const auto none = vdb::encode(f.dims, f.active, fieldGrids(f, true), vdb::Transform{}, encodeOptions(p, vdb::Compression::None));
        const auto zip = vdb::encode(f.dims, f.active, fieldGrids(f, true), vdb::Transform{}, encodeOptions(p, vdb::Compression::Zip));
        CHECK(zip.size() < none.size() * 0.6);
        const vdb::DecodedFile a = decodeOk(none), b = decodeOk(zip);
        for (size_t g = 0; g < 2; ++g) CHECK(a.grids[g].active == b.grids[g].active);
    }
    // The value block of an internal node in all four precision x compression combinations: metadata
    // byte 0, then int64 0 only for zip + float (zipToStream of 0 bytes); half writes nothing at all.
    for (bool half : {false, true})
        for (bool zip : {false, true}) {
            CAPTURE(half);
            CAPTURE(zip);
            const auto b = referenceFile(half ? vdb::Precision::Half : vdb::Precision::Float, zip ? vdb::Compression::Zip : vdb::Compression::None);
            const size_t i5 = transformEnd(b) + 28;
            CHECK(b[i5 + 8192] == 0);
            const size_t extra = (zip && !half) ? 8 : 0;
            if (extra) CHECK(rdI64(b, i5 + 8193) == 0);
            const size_t i4 = i5 + 8193 + extra;
            CHECK(rdU64(b, i4) == 1); // the int4 child mask follows immediately
            CHECK(rdU64(b, i4 + 32) == 1);
            CHECK(b[i4 + 1024] == 0);
            if (extra) CHECK(rdI64(b, i4 + 1025) == 0);
            // Leaf zip blocks: one value is never smaller compressed -> negative raw size.
            const int64_t blockPos = rdI64(b, findBytes(b, half ? "Tree_float_5_4_3_HalfFloat" : "Tree_float_5_4_3") + (half ? 26 : 16) + 12);
            const size_t lv = (size_t)blockPos + 65;
            if (zip) CHECK(rdI64(b, lv) == -(half ? 2 : 4));
            CHECK(decodeOk(b).grids[0].active.size() == 2);
        }
    // A full leaf of a smooth field: positive size followed by a zlib header (0x78).
    {
        const int dims[3] = {8, 8, 8};
        std::vector<float> v(512, 0.25f);
        const auto b = vdb::encode(dims, std::vector<uint8_t>(512, 1), {vdb::denseGrid("density", 1, dims, v)}, vdb::Transform{},
                                   encodeOptions(vdb::Precision::Float, vdb::Compression::Zip));
        const int64_t blockPos = rdI64(b, findBytes(b, "Tree_float_5_4_3") + 16 + 12);
        const int64_t n = rdI64(b, (size_t)blockPos + 65);
        CHECK(n > 0);
        CHECK(n < 2048);
        CHECK(b[(size_t)blockPos + 73] == 0x78);
        CHECK((size_t)(blockPos + 73 + n) == b.size());
    }
    // Incompressible values fall back to a negative-size raw block that decodes exactly.
    {
        const int dims[3] = {8, 8, 8};
        std::vector<float> v(512);
        for (size_t q = 0; q < v.size(); ++q) {
            uint32_t u = hashU32((uint32_t)q * 2654435761u + 17u) & 0xBFFFFFFFu; // finite, random bytes
            std::memcpy(&v[q], &u, 4);
        }
        const auto b = vdb::encode(dims, std::vector<uint8_t>(512, 1), {vdb::denseGrid("density", 1, dims, v)}, vdb::Transform{},
                                   encodeOptions(vdb::Precision::Float, vdb::Compression::Zip));
        const int64_t blockPos = rdI64(b, findBytes(b, "Tree_float_5_4_3") + 16 + 12);
        CHECK(rdI64(b, (size_t)blockPos + 65) == -2048);
        const vdb::DecodedFile d = decodeOk(b);
        for (int q = 0; q < 512; ++q) {
            const int i = q & 7, j = (q >> 3) & 7, k = q >> 6;
            CHECK(std::memcmp(&d.grids[0].active.at({i, j, k})[0], &v[(size_t)q], 4) == 0);
        }
    }
}

TEST_CASE("REQ-VDB-004: vdb::decode rejects malformed files with a message") {
    const auto good = referenceFile(vdb::Precision::Float, vdb::Compression::Zip);
    decodeOk(good);
    auto patched = [&](size_t at, uint32_t v) {
        auto b = good;
        wrU32(b, at, v);
        return b;
    };
    CHECK(decodeError(patched(0, 0x12345678)).find("magic") != std::string::npos);
    CHECK(decodeError(patched(8, 220)).find("version 220") != std::string::npos);
    CHECK(decodeError(patched(8, 226)).find("version 226") != std::string::npos);
    const size_t gridPos = (size_t)rdI64(good, 132);
    CHECK(decodeError(patched(gridPos, 6)).find("blosc") != std::string::npos);
    {
        auto b = good;
        const size_t p = findBytes(b, "Tree_float_5_4_3");
        std::memcpy(&b[p], "Tree_int32_5_4_3", 16);
        CHECK(decodeError(b).find("unsupported grid type 'Tree_int32_5_4_3'") != std::string::npos);
    }
    const size_t t = transformEnd(good);
    CHECK(decodeError(patched(t + 8, 1)).find("root tiles") != std::string::npos);
    CHECK(decodeError(patched(t, 2)).find("buffer count") != std::string::npos);
    {
        auto b = good;
        b[t + 28 + 4096] = 1; // an active tile in the 32^3 node
        CHECK(decodeError(b).find("active tiles") != std::string::npos);
    }
    {
        auto b = good;
        b.push_back(0);
        CHECK(decodeError(b).find("unread") != std::string::npos);
    }
    // Truncation at every length: a message, never a crash.
    for (const auto& file : {good, referenceFile(vdb::Precision::Half, vdb::Compression::None)})
        for (size_t n = 0; n < file.size(); ++n) {
            std::vector<uint8_t> cut(file.begin(), file.begin() + (long)n);
            const std::string e = decodeError(cut);
            if (e.empty()) FAIL("truncated file of " << n << " bytes decoded");
        }
    // Mask-compression codes written by other writers: code 6 (all 512 values stored) and code 2 (one
    // inactive value stored before the active ones) decode like OpenVDB does.
    {
        auto b = referenceFile(vdb::Precision::Float, vdb::Compression::None);
        const size_t bp = (size_t)rdI64(b, 140);
        std::vector<uint8_t> out(b.begin(), b.begin() + (long)bp + 64);
        out.push_back(2);
        const float inactive = 7.0f, value = 0.5f;
        const uint8_t* pi = (const uint8_t*)&inactive;
        const uint8_t* pv = (const uint8_t*)&value;
        out.insert(out.end(), pi, pi + 4);
        out.insert(out.end(), pv, pv + 4);
        out.insert(out.end(), b.begin() + (long)bp + 69, b.end());
        const int64_t end = (int64_t)out.size();
        for (int k = 0; k < 8; ++k) out[148 + (size_t)k] = (uint8_t)((uint64_t)end >> (8 * k));
        const vdb::DecodedFile d = decodeOk(out);
        CHECK(d.grids[0].active.at({0, 0, 0})[0] == 0.5f);
        CHECK(d.grids[0].active.size() == 2);
    }
    {
        auto b = referenceFile(vdb::Precision::Float, vdb::Compression::None);
        const size_t bp = (size_t)rdI64(b, 140);
        // Replace the first leaf buffer: metadata 6 + 512 floats (value 0.5 at bit 0, 7 elsewhere).
        std::vector<uint8_t> leaf(b.begin() + (long)bp, b.begin() + (long)bp + 64);
        leaf.push_back(6);
        for (int q = 0; q < 512; ++q) {
            float v = q == 0 ? 0.5f : 7.0f;
            uint8_t raw[4];
            std::memcpy(raw, &v, 4);
            leaf.insert(leaf.end(), raw, raw + 4);
        }
        std::vector<uint8_t> out(b.begin(), b.begin() + (long)bp);
        out.insert(out.end(), leaf.begin(), leaf.end());
        out.insert(out.end(), b.begin() + (long)bp + 69, b.end());
        // Fix the end offset.
        const int64_t end = (int64_t)out.size();
        for (int k = 0; k < 8; ++k) out[148 + (size_t)k] = (uint8_t)((uint64_t)end >> (8 * k));
        const vdb::DecodedFile d = decodeOk(out);
        CHECK(d.grids[0].active.at({0, 0, 0})[0] == 0.5f);
        CHECK(d.grids[0].active.at({9, 1, 2})[0] == 2.0f);
    }
}

TEST_CASE("REQ-VDB-013: Unreal channel assignment of the OpenVDB importer") {
    auto map = [](std::vector<std::pair<std::string, int>> g) { return vdb::svtChannelMapping(g); };
    auto ch = [](const json& m) { return m["channels"]; };
    // density only
    json m = map({{"density", 1}});
    CHECK(ch(m) == json{{"density", "A.r"}});
    CHECK(m["formats"] == json{{"A", "unorm8"}});
    // density + temperature / flame
    m = map({{"density", 1}, {"temperature", 1}});
    CHECK(ch(m) == json{{"density", "A.r"}, {"temperature", "B.r"}});
    CHECK(m["formats"] == json{{"A", "unorm8"}, {"B", "float16"}});
    CHECK(ch(map({{"density", 1}, {"flame", 1}})) == json{{"density", "A.r"}, {"flame", "B.r"}});
    CHECK(ch(map({{"density", 1}, {"temperature", 1}, {"flame", 1}})) == json{{"density", "A.r"}, {"temperature", "B.r"}, {"flame", "B.g"}});
    // density + vel: 3 other components -> plain packing in A, all float16
    m = map({{"density", 1}, {"vel", 3}});
    CHECK(ch(m) == json{{"density", "A.r"}, {"vel.x", "A.g"}, {"vel.y", "A.b"}, {"vel.z", "A.a"}});
    CHECK(m["formats"] == json{{"A", "float16"}});
    // density + one scalar + vel: 4 others -> optimized
    m = map({{"density", 1}, {"temperature", 1}, {"vel", 3}});
    CHECK(ch(m) == json{{"density", "A.r"}, {"temperature", "B.r"}, {"vel.x", "B.g"}, {"vel.y", "B.b"}, {"vel.z", "B.a"}});
    CHECK(m["formats"] == json{{"A", "unorm8"}, {"B", "float16"}});
    CHECK(ch(map({{"density", 1}, {"flame", 1}, {"vel", 3}})) == json{{"density", "A.r"}, {"flame", "B.r"}, {"vel.x", "B.g"}, {"vel.y", "B.b"}, {"vel.z", "B.a"}});
    // everything: 5 others -> plain packing over A and B
    m = map({{"density", 1}, {"temperature", 1}, {"flame", 1}, {"vel", 3}});
    CHECK(ch(m) == json{{"density", "A.r"}, {"temperature", "A.g"}, {"flame", "A.b"}, {"vel.x", "A.a"}, {"vel.y", "B.r"}, {"vel.z", "B.g"}});
    CHECK(m["formats"] == json{{"A", "float16"}, {"B", "float16"}});
    // A density grid with another name is stored as float16 like any other grid.
    m = map({{"smoke", 1}, {"temperature", 1}});
    CHECK(ch(m) == json{{"smoke", "A.r"}, {"temperature", "A.g"}});
    CHECK(m["formats"] == json{{"A", "float16"}});
}

// ================================================================ REQ-VDB-040: external read-back (Blender's OpenVDB 13)

namespace {

// Runs inside Blender: python checker for the files written by REQ-VDB-040.
const char* const kBlenderChecker = R"PY(
import json, os, sys
import numpy as np
import openvdb as vdb
import bpy

d = sys.argv[sys.argv.index("--") + 1]
cases = json.load(open(os.path.join(d, "cases.json")))
report = {"library": list(vdb.LIBRARY_VERSION), "file_format": vdb.FILE_FORMAT_VERSION, "cases": [], "failures": []}

def fail(msg):
    report["failures"].append(msg)

for case in cases:
    path = os.path.join(d, case["file"])
    try:
        grids, meta = vdb.readAll(path)
    except Exception as e:
        fail("%s: readAll failed: %s" % (case["file"], e))
        continue
    entry = {"file": case["file"], "grids": [], "meta": {k: str(v) for k, v in meta.items()}}
    byname = {g.name: g for g in grids}
    # io::File (readAll) lists grids by name; UE reads with io::Stream, which keeps the file order.
    if sorted(g.name for g in grids) != sorted(g["name"] for g in case["grids"]):
        fail("%s: grid names %s" % (case["file"], [g.name for g in grids]))
    for exp in case["grids"]:
        g = byname.get(exp["name"])
        if g is None:
            continue
        ni, nj, nk = case["dims"]
        comps = exp["components"]
        info = {"name": g.name, "type": g.valueTypeName, "class": str(g.gridClass), "half": bool(g.saveFloatAsHalf),
                "voxel": list(g.transform.voxelSize()), "origin": list(g.transform.indexToWorld((0, 0, 0))),
                "leaves": g.leafCount(), "active": g.activeVoxelCount()}
        entry["grids"].append(info)
        want_type = "float" if comps == 1 else "vec3s"
        if g.valueTypeName != want_type: fail("%s/%s: type %s" % (case["file"], g.name, g.valueTypeName))
        if exp["class_name"] not in str(g.gridClass).lower().replace(" ", "_"): fail("%s/%s: class %s" % (case["file"], g.name, g.gridClass))
        if bool(g.saveFloatAsHalf) != case["half"]: fail("%s/%s: saveFloatAsHalf %s" % (case["file"], g.name, g.saveFloatAsHalf))
        if g.leafCount() != case["leaves"]: fail("%s/%s: leafCount %d != %d" % (case["file"], g.name, g.leafCount(), case["leaves"]))
        if g.activeVoxelCount() != case["active"]: fail("%s/%s: activeVoxelCount %d != %d" % (case["file"], g.name, g.activeVoxelCount(), case["active"]))
        for a, b in zip(g.transform.voxelSize(), case["voxel"]):
            if abs(a - b) > 1e-9 * max(1.0, abs(b)): fail("%s: voxelSize %s" % (case["file"], g.transform.voxelSize()))
        for a, b in zip(g.transform.indexToWorld((0, 0, 0)), case["translation"]):
            if abs(a - b) > 1e-9 * max(1.0, abs(b)): fail("%s: indexToWorld(0) %s" % (case["file"], g.transform.indexToWorld((0, 0, 0))))
        if ni * nj * nk == 0:
            continue
        shape = (ni, nj, nk) if comps == 1 else (ni, nj, nk, 3)
        arr = np.zeros(shape, dtype=np.float32)
        g.copyToArray(arr, ijk=(0, 0, 0))
        raw = np.fromfile(os.path.join(d, exp["dump"]), dtype="<f4")
        ref = raw.reshape((nk, nj, ni) if comps == 1 else (nk, nj, ni, 3))
        ref = np.transpose(ref, (2, 1, 0) if comps == 1 else (2, 1, 0, 3))
        if case["half"]:
            tol = np.abs(ref) * (2.0 ** -10) + 6.0e-8
        else:
            tol = np.zeros_like(ref)
        bad = np.abs(arr - ref) > tol
        if bad.any():
            idx = np.argwhere(bad)[0]
            fail("%s/%s: %d values differ, first at %s: %s vs %s" % (case["file"], g.name, int(bad.sum()), idx.tolist(), arr[tuple(idx)], ref[tuple(idx)]))
        info["max_abs"] = float(np.abs(arr).max())
    report["cases"].append(entry)

# Blender's own volume import of the frame sequence.
seq = sorted(f for f in os.listdir(d) if f.startswith("SEQ_") and f.endswith(".vdb"))
if seq:
    bpy.ops.object.volume_import(filepath=os.path.join(d, seq[0]), directory=d, files=[{"name": f} for f in seq],
                                 use_sequence_detection=True)
    obj = bpy.context.selected_objects[0] if bpy.context.selected_objects else None
    if obj is None or obj.type != "VOLUME":
        fail("volume_import created no volume object")
    else:
        vol = obj.data
        ok = vol.grids.load()
        names = [g.name for g in vol.grids]
        report["blender_volume"] = {"loaded": bool(ok), "grids": names, "is_sequence": bool(vol.is_sequence),
                                    "frame_duration": vol.frame_duration, "error": vol.grids.error_message}
        if not ok: fail("Blender could not load the volume: %s" % vol.grids.error_message)
        if sorted(names) != ["density", "flame", "temperature", "vel"]: fail("Blender grids %s" % names)
        if vol.frame_duration != len(seq): fail("frame_duration %d != %d" % (vol.frame_duration, len(seq)))

with open(os.path.join(d, "report.json"), "w") as f:
    json.dump(report, f, indent=1)
print("VFXTOOL_VDB_CHECK failures=%d" % len(report["failures"]))
)PY";

void writeDump(const std::string& path, const std::vector<float>& values, const std::vector<uint8_t>& active, int comps) {
    std::vector<float> v(values);
    for (size_t q = 0; q < active.size(); ++q)
        if (!active[q])
            for (int c = 0; c < comps; ++c) v[q * (size_t)comps + (size_t)c] = 0.0f;
    std::ofstream(path, std::ios::binary).write((const char*)v.data(), (std::streamsize)(v.size() * sizeof(float)));
}

} // namespace

TEST_CASE("REQ-VDB-040: Blender's OpenVDB reads the files back (set VFX_BLENDER to run)") {
    const char* blender = std::getenv("VFX_BLENDER");
    if (!blender || !*blender) {
        MESSAGE("VFX_BLENDER not set: skipping the Blender read-back (VFX_BLENDER=/Applications/Blender.app/Contents/MacOS/Blender)");
        return;
    }
    const char* outEnv = std::getenv("VFX_VDB_CHECK_DIR");
    const std::string dir = outEnv && *outEnv ? std::string(outEnv) : freshDir("blender_check");
    if (outEnv && *outEnv) {
        fs::remove_all(dir);
        fs::create_directories(dir);
    }
    json cases = json::array();
    auto addCase = [&](const std::string& file, const Field& f, bool half, bool zip, bool vec, const vdb::Transform& xf, bool extraScalars = false) {
        std::vector<vdb::GridData> grids;
        json g = json::array();
        auto scalarGrid = [&](const std::string& name, float scale) {
            std::vector<float> v(f.scalar);
            for (float& x : v) x *= scale;
            grids.push_back(vdb::denseGrid(name, 1, f.dims, v));
            writeDump(at(dir, file + "." + name + ".f32"), v, f.active, 1);
            g.push_back(json{{"name", name}, {"components", 1}, {"class_name", "fog_volume"}, {"dump", file + "." + name + ".f32"}});
        };
        scalarGrid("density", 1.0f);
        if (extraScalars) {
            scalarGrid("temperature", 2.0f);
            scalarGrid("flame", 0.5f);
        }
        if (vec) {
            grids.push_back(vdb::denseGrid("vel", 3, f.dims, f.vec, "unknown"));
            writeDump(at(dir, file + ".vel.f32"), f.vec, f.active, 3);
            g.push_back(json{{"name", "vel"}, {"components", 3}, {"class_name", "unknown"}, {"dump", file + ".vel.f32"}});
        }
        const auto bytes = vdb::encode(f.dims, f.active, grids, xf,
                                       encodeOptions(half ? vdb::Precision::Half : vdb::Precision::Float, zip ? vdb::Compression::Zip : vdb::Compression::None, file));
        REQUIRE(writeFileBytes(at(dir, file), bytes.data(), bytes.size()));
        size_t activeCount = 0;
        for (uint8_t a : f.active) activeCount += a ? 1 : 0;
        cases.push_back(json{{"file", file}, {"dims", {f.dims[0], f.dims[1], f.dims[2]}}, {"half", half}, {"grids", g},
                             {"voxel", {xf.voxel[0], xf.voxel[1], xf.voxel[2]}}, {"translation", {xf.translation[0], xf.translation[1], xf.translation[2]}},
                             {"leaves", expectedLeaves(f)}, {"active", activeCount}});
    };
    const Field f = randomField(37, 19, 64, 0.25f, 11);
    vdb::Transform xf;
    xf.voxel[0] = xf.voxel[1] = xf.voxel[2] = 0.05;
    xf.translation[0] = -1.5; xf.translation[1] = 0.25; xf.translation[2] = 3.0;
    for (bool half : {false, true})
        for (bool zip : {false, true})
            addCase(std::string("rand_") + (half ? "half" : "float") + "_" + (zip ? "zip" : "none") + ".vdb", f, half, zip, true, xf);
    addCase("smooth_half_zip.vdb", randomField(64, 40, 33, 0.0f, 2, true), true, true, false, xf);
    addCase("empty.vdb", randomField(9, 9, 9, 0.0f, 2), true, true, true, xf);
    vdb::Transform aniso = xf;
    aniso.voxel[1] = 0.0625;
    addCase("aniso_float_zip.vdb", randomField(20, 12, 30, 0.4f, 5), false, true, false, aniso);
    // A 3-frame sequence with the out.vdb grid set, for Blender's volume import.
    for (int fr = 0; fr < 3; ++fr) {
        char name[64];
        std::snprintf(name, sizeof name, "SEQ_Test_%04d.vdb", fr);
        addCase(name, randomField(24, 24, 24, 0.2f + 0.1f * (float)fr, 20 + (uint32_t)fr), true, true, true, xf, true);
    }
    // Keep the grid order of out.vdb in the sequence: density, temperature, flame, vel.
    std::ofstream(at(dir, "cases.json")) << cases.dump(1);
    std::ofstream(at(dir, "check_vdb.py")) << kBlenderChecker;
    const std::string cmd = "\"" + std::string(blender) + "\" -b --factory-startup --python-exit-code 3 --python \"" + at(dir, "check_vdb.py") + "\" -- \"" + dir +
                            "\" > \"" + at(dir, "blender.log") + "\" 2>&1";
    const int rc = std::system(cmd.c_str());
    const std::string log = readText(at(dir, "blender.log"));
    CAPTURE(log);
    CHECK(rc == 0);
    REQUIRE(fs::exists(at(dir, "report.json")));
    const json report = json::parse(readText(at(dir, "report.json")));
    CAPTURE(report.dump(1));
    CHECK(report["failures"].empty());
    CHECK(report["cases"].size() == cases.size());
    CHECK(report["blender_volume"]["loaded"] == true);
    CHECK(report["blender_volume"]["frame_duration"] == 3);
}

// ================================================================ REQ-VDB-010..014: the out.vdb node

namespace {

// test.vdbvol: a scalar or vector volume with analytic, frame-dependent values.
//   scalar (x, y, z) = amp * (1 + 0.5 F) * (0.25 + x + 10 y + 100 z)
//   vector           = amp * (1, 2, 3)
struct RegisterVdbTestNodes {
    RegisterVdbTestNodes() {
        NodeTypeDef d;
        d.name = "test.vdbvol";
        d.outputs = {volumeOut()};
        d.time = TimeBehavior::Dependent;
        d.params = {P::Int("nx", 3), P::Int("ny", 2), P::Int("nz", 4), P::Int("components", 1), P::Float("amp", 1),
                    P::Vec3("bmin", -1, 0, -2), P::Vec3("bmax", 2, 2, 2)};
        d.cook = [](CookContext& ctx) {
            const int nx = ctx.i("nx"), ny = ctx.i("ny"), nz = ctx.i("nz"), comps = ctx.i("components");
            auto v = std::make_shared<Volume>(nx, ny, nz, comps, ctx.v3("bmin"), ctx.v3("bmax"));
            const float amp = ctx.f("amp"), f = (float)ctx.frame();
            for (int z = 0; z < nz; ++z)
                for (int y = 0; y < ny; ++y)
                    for (int x = 0; x < nx; ++x)
                        v->setVector(x, y, z, comps >= 3 ? amp * Vec3(1, 2, 3) : Vec3(amp * (1 + 0.5f * f) * (0.25f + x + 10.0f * y + 100.0f * z)));
            ctx.setOutput(v);
        };
        NodeRegistry::instance().add(d);
    }
} registerVdbTestNodes;

ExportSink runExport(TestGraph& t, const Node& n, const std::string& dir, double frame = 0) {
    ExportSink s;
    s.directory = dir;
    t.eval.runExport(n.id, frame, s);
    return s;
}
std::string exportError(TestGraph& t, const Node& n, const std::string& dir) {
    try {
        runExport(t, n, dir);
    } catch (const CookError& e) {
        return e.what();
    }
    return {};
}
std::string warningsOf(TestGraph& t, const Node& n) {
    std::string w;
    if (const NodeStatus* s = t.eval.status(n.id))
        for (const std::string& m : s->warnings) w += m + "\n";
    return w;
}

// density / temperature / flame / velocity sources feeding one out.vdb node.
struct VdbGraph {
    TestGraph t;
    Node* density = nullptr;
    Node* temperature = nullptr;
    Node* flame = nullptr;
    Node* velocity = nullptr;
    Node* out = nullptr;
    explicit VdbGraph(std::initializer_list<std::pair<std::string, json>> outParams, bool temp = true, bool fl = true, bool vel = true,
                      int frameEnd = 3) {
        t.graph.settings.frameStart = 0;
        t.graph.settings.frameEnd = frameEnd;
        t.graph.settings.fps = 30;
        density = &t.add("test.vdbvol", {}, "dens");
        out = &t.add("out.vdb", outParams, "vdb_out");
        t.link(*density, "volume", *out, "density");
        if (temp) {
            temperature = &t.add("test.vdbvol", {{"amp", 0.01}}, "temp");
            t.link(*temperature, "volume", *out, "temperature");
        }
        if (fl) {
            flame = &t.add("test.vdbvol", {{"amp", 0.001}}, "flame");
            t.link(*flame, "volume", *out, "flame");
        }
        if (vel) {
            velocity = &t.add("test.vdbvol", {{"components", 3}}, "vel");
            t.link(*velocity, "volume", *out, "velocity");
        }
    }
};

vdb::DecodedFile decodeFile(const std::string& path) { return decodeOk(readBytes(path)); }
const vdb::DecodedGrid& gridNamed(const vdb::DecodedFile& f, const std::string& name) {
    for (const vdb::DecodedGrid& g : f.grids)
        if (g.name == name) return g;
    FAIL("no grid " << name);
    return f.grids.front();
}
float maxValue(const vdb::DecodedGrid& g) {
    float m = 0;
    for (const auto& [ijk, v] : g.active) m = std::max(m, std::abs(v[0]));
    return m;
}

} // namespace

TEST_CASE("REQ-VDB-010: out.vdb writes a numbered sequence, its manifest entry and validates its inputs") {
    const std::string dir = freshDir("node_basic");
    VdbGraph g({{"name", "Smoke"}});
    // Stale files of an earlier export are removed; other files are left alone.
    fs::create_directories(at(dir, "VDB_Smoke"));
    for (const char* f : {"VDB_Smoke_0007.vdb", "VDB_Smoke.vdb", "other.vdb", "VDB_Smoke_notes.txt", "VDB_Smokey_0001.vdb"})
        std::ofstream(at(at(dir, "VDB_Smoke"), f)) << "x";
    const ExportSink s = runExport(g.t, *g.out, dir);
    REQUIRE(s.files.size() == 1);
    const ExportedFile& e = s.files[0];
    CHECK(e.kind == "sparse_volume");
    CHECK(e.path == at(at(dir, "VDB_Smoke"), "VDB_Smoke_0000.vdb"));
    std::set<std::string> present;
    for (const auto& de : fs::directory_iterator(at(dir, "VDB_Smoke"))) present.insert(de.path().filename().string());
    CHECK(present == std::set<std::string>{"VDB_Smoke_0000.vdb", "VDB_Smoke_0001.vdb", "VDB_Smoke_0002.vdb", "VDB_Smoke_0003.vdb", "other.vdb",
                                           "VDB_Smoke_notes.txt", "VDB_Smokey_0001.vdb"});
    const json& m = e.meta;
    for (const char* key : {"name", "node", "format", "frames", "frame_numbers", "start_frame", "frame_step", "fps", "loop", "sequence", "grids", "space",
                            "pivot", "voxel_origin", "voxel_size", "resolution", "bounds_min", "bounds_max", "density_scale", "density_max",
                            "clip_threshold", "active_voxels_max", "svt_channels", "svt_formats", "material", "heterogeneous_volume_steps", "notes"})
        CHECK_MESSAGE(m.contains(key), key);
    CHECK(m["name"] == "VDB_Smoke");
    CHECK(m["node"] == "vdb_out");
    CHECK(m["format"] == "vdb");
    CHECK(m["frames"] == 4);
    CHECK(m["frame_numbers"] == json::array({0.0, 1.0, 2.0, 3.0}));
    CHECK(m["fps"] == 30.0);
    CHECK(m["sequence"] == json::array({"VDB_Smoke/VDB_Smoke_0000.vdb", "VDB_Smoke/VDB_Smoke_0001.vdb", "VDB_Smoke/VDB_Smoke_0002.vdb",
                                         "VDB_Smoke/VDB_Smoke_0003.vdb"}));
    CHECK(m["grids"].size() == 4);
    CHECK(m["grids"][3] == json{{"name", "vel"}, {"input", "velocity"}, {"type", "vec3s"}, {"storage", "half"}});
    CHECK(!m["heterogeneous_volume_steps"].empty());
    // Every file has the same grids in the same order (UE needs identical grids across a sequence).
    for (const json& rel : m["sequence"]) {
        const vdb::DecodedFile f = decodeFile(at(dir, rel.get<std::string>()));
        REQUIRE(f.grids.size() == 4);
        CHECK(f.grids[0].name == "density");
        CHECK(f.grids[1].name == "temperature");
        CHECK(f.grids[2].name == "flame");
        CHECK(f.grids[3].name == "vel");
        CHECK(f.grids[0].half);
        CHECK((f.grids[0].compression & vdb::kCompressZip) != 0);
    }
    // cook passes density through.
    CHECK(g.t.volume(*g.out)->data == g.t.volume(*g.density)->data);
    // Deterministic: a second export is byte-identical.
    const std::string dir2 = freshDir("node_basic2");
    runExport(g.t, *g.out, dir2);
    for (const json& rel : m["sequence"]) CHECK(readBytes(at(dir, rel.get<std::string>())) == readBytes(at(dir2, rel.get<std::string>())));

    // One frame: VDB_<name>.vdb (a static texture), stale numbered frames removed.
    {
        g.t.set(*g.out, "start_frame", 2);
        g.t.set(*g.out, "end_frame", 2);
        const ExportSink one = runExport(g.t, *g.out, dir);
        CHECK(one.files[0].path == at(at(dir, "VDB_Smoke"), "VDB_Smoke.vdb"));
        CHECK(one.files[0].meta["frames"] == 1);
        CHECK(!fs::exists(at(at(dir, "VDB_Smoke"), "VDB_Smoke_0000.vdb")));
    }
    // frame_step 2: contiguous numbers, frame numbers in the manifest, fps / step.
    {
        VdbGraph h({{"name", "Step"}, {"frame_step", 2}}, false, false, false, 6);
        const ExportSink st = runExport(h.t, *h.out, dir);
        CHECK(st.files[0].meta["frame_numbers"] == json::array({0.0, 2.0, 4.0, 6.0}));
        CHECK(st.files[0].meta["fps"] == 15.0);
        for (int k = 0; k < 4; ++k) CHECK(fs::exists(at(at(dir, "VDB_Step"), "VDB_Step_000" + std::to_string(k) + ".vdb")));
        CHECK(!fs::exists(at(at(dir, "VDB_Step"), "VDB_Step_0004.vdb")));
        CHECK(st.files[0].meta["grids"].size() == 1);
    }
    // Validation.
    {
        VdbGraph h({{"name", "Bad"}}, false, false, false);
        h.t.set(*h.density, "nx", 0);
        CHECK(exportError(h.t, *h.out, dir).find("density input is empty") != std::string::npos);
        h.t.set(*h.density, "nx", 3);
        h.t.set(*h.density, "components", 3);
        CHECK(exportError(h.t, *h.out, dir).find("density must be a scalar volume") != std::string::npos);
    }
    {
        TestGraph t;
        Node& out = t.add("out.vdb", {{"name", "Missing"}});
        CHECK(!exportError(t, out, dir).empty()); // required input not connected
    }
    {
        VdbGraph h({{"name", "Bad"}}, true, true, true);
        h.t.set(*h.velocity, "components", 1);
        CHECK(exportError(h.t, *h.out, dir).find("velocity must be a vector volume") != std::string::npos);
        h.t.set(*h.velocity, "components", 3);
        h.t.set(*h.temperature, "components", 3);
        CHECK(exportError(h.t, *h.out, dir).find("temperature must be a scalar volume") != std::string::npos);
        h.t.set(*h.temperature, "components", 1);
        h.t.set(*h.flame, "components", 3);
        CHECK(exportError(h.t, *h.out, dir).find("flame must be a scalar volume") != std::string::npos);
        h.t.set(*h.flame, "components", 1);
        h.t.set(*h.out, "density_name", "flame");
        CHECK(exportError(h.t, *h.out, dir).find("density_name") != std::string::npos);
        // Every grid is checked, velocity ("vel") included: two grids of one name are refused.
        h.t.set(*h.out, "density_name", "vel");
        const std::string err = exportError(h.t, *h.out, dir);
        CHECK(err.find("density_name 'vel'") != std::string::npos);
        CHECK(err.find("velocity") != std::string::npos);
        h.t.set(*h.out, "density_name", "temperature");
        CHECK(exportError(h.t, *h.out, dir).find("density_name") != std::string::npos);
    }
    // A long name is not truncated: every frame gets its own file.
    {
        const std::string longName(100, 'L');
        VdbGraph h({{"name", longName}}, false, false, false);
        const ExportSink ls = runExport(h.t, *h.out, dir);
        const std::string asset = "VDB_" + longName;
        REQUIRE(ls.files.size() == 1);
        CHECK(ls.files[0].path == at(at(dir, asset), asset + "_0000.vdb"));
        for (int k = 0; k < 4; ++k) CHECK(fs::exists(at(at(dir, asset), asset + "_000" + std::to_string(k) + ".vdb")));
        CHECK(ls.files[0].meta["sequence"].size() == 4);
        CHECK(ls.files[0].meta["sequence"][3] == asset + "/" + asset + "_0003.vdb");
    }
    // A grid that differs from the density grid is resampled onto it, with a warning.
    {
        VdbGraph h({{"name", "Resample"}, {"density_scale", 1}, {"precision", "float"}}, true, false, false, 0);
        h.t.set(*h.temperature, "nx", 6); // same bounds, twice the cells along x
        const ExportSink rs = runExport(h.t, *h.out, dir);
        CHECK(warningsOf(h.t, *h.out).find("temperature grid (6x2x4) differs from the density grid (3x2x4): resampled") != std::string::npos);
        const vdb::DecodedFile f = decodeFile(rs.files[0].path);
        const vdb::DecodedGrid& tg = gridNamed(f, "temperature");
        // density cell x = 1 (centre 0.5 m) is halfway between the 6-cell grid's cells 2 and 3: 0.01 * (0.25 + 2.5)
        CHECK(tg.active.at({1, 0, 0})[0] == doctest::Approx(0.01 * 2.75).epsilon(1e-5));
    }
}

TEST_CASE("REQ-VDB-011: out.vdb space, pivot and units") {
    const std::string dir = freshDir("node_space");
    VdbGraph g({{"name", "S"}, {"density_scale", 1}, {"precision", "float"}, {"clip_threshold", 0}}, false, false, true, 0);
    // bounds (-1,0,-2)..(2,2,2), 3x2x4 cells of 1 m.
    auto exportMeta = [&]() { return runExport(g.t, *g.out, dir).files[0]; };
    ExportedFile e = exportMeta();
    CHECK(e.meta["space"] == "unreal");
    CHECK(e.meta["resolution"] == json::array({3, 4, 2}));
    CHECK(e.meta["voxel_size"] == json::array({100.0, 100.0, 100.0}));
    CHECK(e.meta["voxel_origin"] == "corner");
    CHECK(e.meta["bounds_min"] == json::array({-100.0, -200.0, 0.0}));
    CHECK(e.meta["bounds_max"] == json::array({200.0, 200.0, 200.0}));
    vdb::DecodedFile f = decodeFile(e.path);
    const vdb::DecodedGrid& d = gridNamed(f, "density");
    CHECK(d.mapType == "UniformScaleTranslateMap");
    for (int c = 0; c < 3; ++c) CHECK(d.voxel[c] == 100.0);
    CHECK(d.translation[0] == -100.0);
    CHECK(d.translation[1] == -200.0);
    CHECK(d.translation[2] == 0.0);
    // The value of internal voxel (x, y, z) is at index (x, z, y).
    for (int x = 0; x < 3; ++x)
        for (int y = 0; y < 2; ++y)
            for (int z = 0; z < 4; ++z) CHECK(d.active.at({x, z, y})[0] == 0.25f + x + 10.0f * y + 100.0f * z);
    // Velocity (1, 2, 3) m/s -> UE (100, 300, 200) cm/s.
    const auto v = gridNamed(f, "vel").active.at({1, 2, 1});
    CHECK(v[0] == 100.0f);
    CHECK(v[1] == 300.0f);
    CHECK(v[2] == 200.0f);

    // internal: identity axes, metres, translation = bmin + half a cell.
    g.t.set(*g.out, "space", "internal");
    e = exportMeta();
    CHECK(e.meta["resolution"] == json::array({3, 2, 4}));
    CHECK(e.meta["voxel_origin"] == "center");
    f = decodeFile(e.path);
    const vdb::DecodedGrid& di = gridNamed(f, "density");
    CHECK(di.translation[0] == -0.5);
    CHECK(di.translation[1] == 0.5);
    CHECK(di.translation[2] == -1.5);
    CHECK(di.voxel[0] == 1.0);
    CHECK(di.active.at({2, 1, 3})[0] == 0.25f + 2 + 10.0f + 300.0f);
    const auto vi = gridNamed(f, "vel").active.at({0, 0, 0});
    CHECK(vi[0] == 1.0f);
    CHECK(vi[1] == 2.0f);
    CHECK(vi[2] == 3.0f);

    // Pivots (unreal space): centre (0.5, 1, 0) and bottom centre (0.5, 0, 0) of the domain become the origin.
    g.t.set(*g.out, "space", "unreal");
    g.t.set(*g.out, "pivot", "center");
    f = decodeFile(exportMeta().path);
    CHECK(gridNamed(f, "density").translation[0] == -150.0);
    CHECK(gridNamed(f, "density").translation[1] == -200.0);
    CHECK(gridNamed(f, "density").translation[2] == -100.0);
    g.t.set(*g.out, "pivot", "bottom_center");
    e = exportMeta();
    f = decodeFile(e.path);
    CHECK(gridNamed(f, "density").translation[0] == -150.0);
    CHECK(gridNamed(f, "density").translation[1] == -200.0);
    CHECK(gridNamed(f, "density").translation[2] == 0.0);
    CHECK(e.meta["pivot"] == "bottom_center");
    CHECK(e.meta["bounds_min"] == json::array({-150.0, -200.0, 0.0}));

    // Non-uniform cells: ScaleTranslateMap.
    g.t.set(*g.out, "pivot", "world");
    g.t.set(*g.density, "bmax", json::array({2, 1, 2}));
    g.t.set(*g.velocity, "bmax", json::array({2, 1, 2}));
    f = decodeFile(exportMeta().path);
    CHECK(gridNamed(f, "density").mapType == "ScaleTranslateMap");
    CHECK(gridNamed(f, "density").voxel[2] == 50.0);
}

TEST_CASE("REQ-VDB-012: out.vdb density scale and clip threshold") {
    const std::string dir = freshDir("node_scale");
    // Automatic: the largest density over the sequence becomes 1.
    VdbGraph g({{"name", "A"}}, false, false, false, 3);
    ExportedFile e = runExport(g.t, *g.out, dir).files[0];
    const double rawMax = 2.5 * (0.25 + 2 + 10 + 300); // frame 3, voxel (2, 1, 3)
    CHECK(e.meta["density_max"].get<double>() == doctest::Approx(rawMax));
    CHECK(e.meta["density_scale"].get<double>() == doctest::Approx(1.0 / rawMax));
    CHECK(e.meta["density_scale_mode"] == "auto");
    float seqMax = 0;
    for (const json& rel : e.meta["sequence"]) seqMax = std::max(seqMax, maxValue(gridNamed(decodeFile(at(dir, rel.get<std::string>())), "density")));
    CHECK(seqMax == doctest::Approx(1.0).epsilon(1e-3));
    CHECK(maxValue(gridNamed(decodeFile(at(dir, e.meta["sequence"][0].get<std::string>())), "density")) < 0.5f);
    // Fixed scale.
    g.t.set(*g.out, "density_scale", 0.002);
    g.t.set(*g.out, "precision", "float");
    e = runExport(g.t, *g.out, dir).files[0];
    CHECK(e.meta["density_scale"].get<double>() == doctest::Approx(0.002));
    const vdb::DecodedFile f0 = decodeFile(at(dir, e.meta["sequence"][0].get<std::string>()));
    CHECK(gridNamed(f0, "density").active.at({2, 3, 1})[0] == doctest::Approx(0.002 * (0.25 + 2 + 10 + 300)));
    // Larger clip_threshold -> fewer active voxels; voxels at or below the threshold are dropped.
    g.t.set(*g.out, "density_scale", 0.01);
    g.t.set(*g.out, "clip_threshold", 0.001);
    const size_t many = runExport(g.t, *g.out, dir).files[0].meta["active_voxels_max"].get<size_t>();
    g.t.set(*g.out, "clip_threshold", 1.0);
    e = runExport(g.t, *g.out, dir).files[0];
    const size_t few = e.meta["active_voxels_max"].get<size_t>();
    CHECK(many == 24);
    CHECK(few < many);
    CHECK(few > 0);
    for (const json& rel : e.meta["sequence"]) {
        const vdb::DecodedFile df = decodeFile(at(dir, rel.get<std::string>()));
        for (const auto& [ijk, v] : gridNamed(df, "density").active) CHECK(v[0] > 1.0f);
    }
    // All-zero density: scale 1, empty but valid files.
    VdbGraph z({{"name", "Z"}}, false, false, false, 1);
    z.t.set(*z.density, "amp", 0);
    e = runExport(z.t, *z.out, dir).files[0];
    CHECK(e.meta["density_scale"] == 1.0);
    CHECK(e.meta["active_voxels_max"] == 0);
    CHECK(gridNamed(decodeFile(e.path), "density").leafCount == 0);
}

TEST_CASE("REQ-VDB-013: out.vdb records the UE channel assignment of the grids it writes") {
    const std::string dir = freshDir("node_channels");
    VdbGraph all({{"name", "All"}});
    json m = runExport(all.t, *all.out, dir).files[0].meta;
    CHECK(m["svt_channels"] == vdb::svtChannelMapping({{"density", 1}, {"temperature", 1}, {"flame", 1}, {"vel", 3}})["channels"]);
    CHECK(m["svt_formats"] == json{{"A", "float16"}, {"B", "float16"}});
    VdbGraph dtf({{"name", "DTF"}}, true, true, false);
    m = runExport(dtf.t, *dtf.out, dir).files[0].meta;
    CHECK(m["svt_channels"] == json{{"density", "A.r"}, {"temperature", "B.r"}, {"flame", "B.g"}});
    CHECK(m["svt_formats"] == json{{"A", "unorm8"}, {"B", "float16"}});
    // Another density name: float16 density, and the material reads it from there.
    dtf.t.set(*dtf.out, "density_name", "smoke");
    m = runExport(dtf.t, *dtf.out, dir).files[0].meta;
    CHECK(m["svt_channels"] == json{{"smoke", "A.r"}, {"temperature", "A.g"}, {"flame", "A.b"}});
    CHECK(m["svt_formats"] == json{{"A", "float16"}});
    CHECK(m["grids"][0]["name"] == "smoke");
    CHECK(decodeFile(at(dir, m["sequence"][0].get<std::string>())).grids[0].name == "smoke");
}

TEST_CASE("REQ-VDB-014: out.vdb material plan for a Heterogeneous Volume") {
    const std::string dir = freshDir("node_material");
    auto planOf = [&](VdbGraph& g) { return runExport(g.t, *g.out, dir).files[0].meta; };
    auto nodeWith = [](const json& plan, const std::string& cls, const std::string& param = "") -> json {
        for (const json& n : plan["nodes"])
            if (n["class"] == cls && (param.empty() || n["props"].value("parameter_name", std::string()) == param)) return n;
        return json();
    };
    auto outputProps = [](const json& plan) {
        std::set<std::string> s;
        for (const json& o : plan["outputs"]) s.insert(o["property"].get<std::string>());
        return s;
    };
    auto linkInto = [](const json& plan, const std::string& to) {
        for (const json& l : plan["links"])
            if (l["to"] == to) return l;
        return json();
    };
    VdbGraph g({{"name", "Fire"}, {"extinction", 30}}, true, true, false);
    json meta = planOf(g);
    const json plan = meta["material"];
    CHECK(plan["name"] == "M_VDB_Fire");
    CHECK(plan["blend_mode"]["members"][0] == "BLEND_ADDITIVE");
    CHECK(plan["material_props"]["material_domain"]["members"][0] == "MD_VOLUME");
    CHECK(plan["material_props"]["used_with_heterogeneous_volumes"] == true);
    const json svt = nodeWith(plan, "MaterialExpressionSparseVolumeTextureSampleParameter");
    REQUIRE(svt.is_object());
    CHECK(svt["props"]["parameter_name"] == "SparseVolumeTexture");
    CHECK(svt["texture_property"] == "sparse_volume_texture");
    CHECK(svt["texture"]["asset"] == "VDB_Fire");
    CHECK(svt["texture"]["out_node"] == "vdb_out");
    CHECK(outputProps(plan) == std::set<std::string>{"MP_SUBSURFACE_COLOR", "MP_BASE_COLOR", "MP_EMISSIVE_COLOR"});
    // DensityScale = extinction x voxel edge (m) / k: extinction per voxel, the unit of UE's Heterogeneous Volume march
    // (docs/spec/22-vdb.md §3.4). voxel_size is in cm in Unreal space.
    const json ds = nodeWith(plan, "MaterialExpressionScalarParameter", "DensityScale");
    const json vs = meta["voxel_size"];
    const double voxelM = std::cbrt(vs[0].get<double>() * vs[1].get<double>() * vs[2].get<double>()) / 100.0;
    CHECK(voxelM > 0);
    CHECK(ds["props"]["default_value"].get<double>() == doctest::Approx(30.0 * voxelM / meta["density_scale"].get<double>()).epsilon(1e-5));
    // Masks follow svt_channels: density A.r, flame (preferred over temperature) B.g.
    std::vector<json> masks;
    for (const json& n : plan["nodes"])
        if (n["class"] == "MaterialExpressionComponentMask") masks.push_back(n);
    REQUIRE(masks.size() == 2);
    CHECK(masks[0]["props"] == json{{"r", true}, {"g", false}, {"b", false}, {"a", false}});
    CHECK(linkInto(plan, masks[0]["id"].get<std::string>())["out"] == "Attributes A");
    CHECK(masks[1]["props"] == json{{"r", false}, {"g", true}, {"b", false}, {"a", false}});
    CHECK(linkInto(plan, masks[1]["id"].get<std::string>())["out"] == "Attributes B");
    CHECK(nodeWith(plan, "MaterialExpressionVectorParameter", "FireColor").is_object());
    CHECK(nodeWith(plan, "MaterialExpressionScalarParameter", "FireIntensity").is_object());
    // Temperature only: emission from temperature (B.r).
    VdbGraph t({{"name", "Hot"}}, true, false, false);
    const json tp = planOf(t)["material"];
    CHECK(outputProps(tp).count("MP_EMISSIVE_COLOR") == 1);
    CHECK(tp["features"].back() == "emission:temperature");
    // Density only: no emission; Extinction and Albedo always.
    VdbGraph d({{"name", "Smoke"}}, false, false, false);
    const json dp = planOf(d)["material"];
    CHECK(outputProps(dp) == std::set<std::string>{"MP_SUBSURFACE_COLOR", "MP_BASE_COLOR"});
    // Every link names nodes of the plan.
    std::set<std::string> ids;
    for (const json& n : plan["nodes"]) ids.insert(n["id"].get<std::string>());
    for (const json& l : plan["links"]) {
        CHECK(ids.count(l["from"].get<std::string>()));
        CHECK(ids.count(l["to"].get<std::string>()));
    }
}

// ================================================================ REQ-VDB-020: import script (fake `unreal` module)

namespace {

// A stand-in for the editor's `unreal` module with what the sparse-volume path uses. Imported .vdb files become
// a fake Sparse Volume Texture whose frame count is the number of numbered .vdb files with the same prefix next
// to the imported file (UE's sequence detection). The state (assets, import tasks, expressions) is dumped to
// $VFX_STUB_STATE when the script ends.
const char* const kFakeUnrealVdb = R"PY(
import atexit, json as _json, os, re
_assets = {}
_tasks = []
_exprs = []
def log(m): print("LOG " + m)
def log_warning(m): print("WARN " + m)
def log_error(m): print("ERROR " + m)
class _Obj:
    def __init__(self, name="obj", path=""):
        self._name, self._path, self.props = name, path, {}
    def set_editor_property(self, k, v): self.props[k] = v
    def get_editor_property(self, k): return self.props.get(k)
    def get_name(self): return self._name
    def get_path_name(self): return self._path + "." + self._name
class _Enum:
    def __init__(self, *members):
        for m in members: setattr(self, m, m)
BlendMode = _Enum("BLEND_ADDITIVE", "BLEND_TRANSLUCENT")
MaterialShadingModel = _Enum("MSM_DEFAULT_LIT", "MSM_UNLIT")
MaterialDomain = _Enum("MD_SURFACE", "MD_VOLUME")
MaterialProperty = _Enum("MP_SUBSURFACE_COLOR", "MP_BASE_COLOR", "MP_EMISSIVE_COLOR")
class LinearColor:
    def __init__(self, r, g, b, a): self.r, self.g, self.b, self.a = r, g, b, a
class Material(_Obj): pass
class MaterialFactoryNew(_Obj): pass
class SparseVolumeTextureFactory(_Obj): pass
class AnimatedSparseVolumeTexture(_Obj):
    def get_num_frames(self): return self.props["_frames"]
class AssetImportTask(_Obj):
    def get_objects(self): return self.props.get("_objects", [])
class _Tools:
    def import_asset_tasks(self, tasks):
        for t in tasks:
            fn = t.props["filename"]
            _tasks.append({k: (type(v).__name__ if k == "factory" else v) for k, v in t.props.items()})
            name = t.props.get("destination_name") or os.path.splitext(os.path.basename(fn))[0]
            path = t.props["destination_path"] + "/" + name
            obj = AnimatedSparseVolumeTexture(name, path)
            stem = re.sub(r"_?\d+$", "", os.path.splitext(os.path.basename(fn))[0])
            obj.props["_frames"] = len([f for f in os.listdir(os.path.dirname(fn)) if f.startswith(stem) and f.endswith(".vdb")])
            _assets[path] = obj
            t.props["_objects"] = [obj]
    def create_asset(self, name, dest, cls, factory):
        _assets[dest + "/" + name] = cls(name, dest + "/" + name)
        return _assets[dest + "/" + name]
class AssetToolsHelpers:
    @staticmethod
    def get_asset_tools(): return _Tools()
class EditorAssetLibrary:
    @staticmethod
    def save_loaded_asset(obj, only_if_dirty): return True
    @staticmethod
    def does_asset_exist(path): return path in _assets
def load_asset(path): return _assets.get(path)
def _create(mat, cls, x, y):
    e = cls(cls.__name__)
    e.props["_material"] = mat.get_name()
    _exprs.append(e)
    return e
class MaterialEditingLibrary:
    create_material_expression = staticmethod(_create)
    @staticmethod
    def delete_all_material_expressions(mat): pass
    @staticmethod
    def connect_material_expressions(a, ao, b, bi): return True
    @staticmethod
    def connect_material_property(a, ao, prop): return True
    @staticmethod
    def recompile_material(mat): raise RuntimeError("Failed to compile: this editor has no renderer")
class SystemLibrary:
    @staticmethod
    def get_engine_version(): return "5.8.4-fake"
def __getattr__(name):
    if name.startswith("MaterialExpression"):
        cls = type(name, (_Obj,), {})
        globals()[name] = cls
        return cls
    raise AttributeError(name)
def _dump():
    mats = {p: a.props for p, a in _assets.items() if isinstance(a, Material)}
    with open(os.environ["VFX_STUB_STATE"], "w") as f:
        _json.dump({"materials": mats, "tasks": _tasks, "expressions": [dict(e.props, _class=e.get_name()) for e in _exprs]}, f, default=str)
atexit.register(_dump)
)PY";

} // namespace

TEST_CASE("REQ-VDB-020: the import script imports out.vdb sequences or skips them, and builds the volume material") {
    if (!havePython()) {
        MESSAGE("python3 not found: skipping the import script run");
        return;
    }
    const std::string dir = freshDir("script_vdb");
    const std::string stub = freshDir("script_vdb_stub");
    std::ofstream(at(stub, "unreal.py")) << kFakeUnrealVdb;
    VdbGraph g({{"name", "Smoke"}}, true, true, false);
    ProjectSettings s;
    s.name = "Vdb";
    s.ueContentPath = "/Game/VFX/V";
    s.frameStart = 0;
    s.frameEnd = 3;
    const ExportSink sink = runExport(g.t, *g.out, dir);
    writeExportPackage(dir, s, sink.files);
    const json manifest = json::parse(readText(at(dir, "export_manifest.json")));
    REQUIRE(manifest["files"].size() == 1);
    CHECK(manifest["files"][0]["path"] == "VDB_Smoke/VDB_Smoke_0000.vdb");
    CHECK(manifest["files"][0]["kind"] == "sparse_volume");
    const std::string state = at(dir, "stub_state.json");
    auto run = [&](const std::string& mode) {
        const std::string cmd = (mode.empty() ? std::string() : "VFXTOOL_VDB_IMPORT=" + mode + " ") + "VFX_STUB_STATE=\"" + state + "\" PYTHONPATH=\"" + stub +
                                "\" PYTHONDONTWRITEBYTECODE=1 python3 \"" + at(dir, "import_to_unreal.py") + "\" > \"" + at(dir, "out.txt") + "\" 2>&1";
        std::system(cmd.c_str());
        return std::make_pair(json::parse(readText(at(dir, "import_result.json"))), json::parse(readText(state)));
    };
    auto exprProps = [](const json& st, const std::string& cls) {
        for (const json& e : st["expressions"])
            if (e.value("_class", "") == cls) return e;
        return json();
    };

    // Skipped: the material is still built, the missing texture is reported, the steps are recorded.
    {
        const auto [r, st] = run("0");
        const std::string out = readText(at(dir, "out.txt"));
        CAPTURE(out);
        CHECK(r["ok"] == true);
        CHECK(r["skipped"] == 1);
        const json& f = r["files"][0];
        CHECK(f["status"] == "skipped");
        const std::string msg = f["message"].get<std::string>();
        CHECK(msg.find("VFXTOOL_VDB_IMPORT=0") != std::string::npos);
        CHECK(msg.find("Windows or Linux") != std::string::npos);
        CHECK(msg.find("macOS") != std::string::npos);
        CHECK(f["material"] == "/Game/VFX/V/M_VDB_Smoke");
        std::string problems;
        for (const json& p : f["material_problems"]) problems += p.get<std::string>() + "\n";
        CHECK(problems.find("texture VDB_Smoke not imported") != std::string::npos);
        CHECK(problems.find("assign it to SparseVolumeTexture") != std::string::npos);
        CHECK(f["steps"].size() == manifest["files"][0]["meta"]["heterogeneous_volume_steps"].size());
        CHECK(st["tasks"].empty());
        CHECK(st["materials"]["/Game/VFX/V/M_VDB_Smoke"]["material_domain"] == "MD_VOLUME");
        CHECK(st["materials"]["/Game/VFX/V/M_VDB_Smoke"]["blend_mode"] == "BLEND_ADDITIVE");
        CHECK(st["materials"]["/Game/VFX/V/M_VDB_Smoke"]["used_with_heterogeneous_volumes"] == true);
        CHECK(out.find("How to show VDB_Smoke in a level") != std::string::npos);
    }
    // Imported: fixed destination name, the SVT goes into the parameter's sparse_volume_texture property.
    {
        const auto [r, st] = run("1");
        CAPTURE(readText(at(dir, "out.txt")));
        CHECK(r["ok"] == true);
        const json& f = r["files"][0];
        CHECK(f["status"] == "imported");
        CHECK(f["asset"] == "/Game/VFX/V/VDB_Smoke");
        CHECK(f["material_problems"].empty());
        CHECK(!f.contains("notes"));
        REQUIRE(st["tasks"].size() == 1);
        CHECK(st["tasks"][0]["destination_name"] == "VDB_Smoke");
        CHECK(st["tasks"][0]["factory"] == "SparseVolumeTextureFactory");
        const json svt = exprProps(st, "MaterialExpressionSparseVolumeTextureSampleParameter");
        CHECK(svt["parameter_name"] == "SparseVolumeTexture");
        CHECK(svt.contains("sparse_volume_texture"));
        CHECK(!svt.contains("texture"));
    }
    // A stray numbered file next to the sequence changes UE's frame count: a warning note.
    {
        std::ofstream(at(at(dir, "VDB_Smoke"), "VDB_Smoke_0004.vdb")) << "x";
        const auto [r, st] = run("1");
        std::string notes;
        for (const json& n : r["files"][0].value("notes", json::array())) notes += n.get<std::string>();
        CHECK(notes.find("has 5 frame(s) but 4 were exported") != std::string::npos);
        fs::remove(at(at(dir, "VDB_Smoke"), "VDB_Smoke_0004.vdb"));
    }
    // Default (auto): skipped on macOS only.
    {
        const auto [r, st] = run("");
#if defined(__APPLE__)
        CHECK(r["files"][0]["status"] == "skipped");
        CHECK(r["files"][0]["message"].get<std::string>().find("macOS cannot import OpenVDB") != std::string::npos);
#else
        CHECK(r["files"][0]["status"] == "imported");
#endif
    }
}

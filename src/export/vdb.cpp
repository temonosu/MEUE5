// OpenVDB writer / reader for out.vdb. Layout and sources: docs/spec/22-vdb.md §3 and appendix A.
#include "export/vdb.h"

#include "core/hash.h"
#include "core/image_io.h" // floatToHalf / halfToFloat

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <stdexcept>

#include "stb_image.h" // stbi_zlib_decode_buffer (implementation compiled in core/image_io.cpp)

// zlib-format deflate from stb_image_write (implementation compiled in core/image_io.cpp, C linkage).
// The result is allocated with malloc and released with free.
extern "C" unsigned char* stbi_zlib_compress(unsigned char* data, int data_len, int* out_len, int quality);

namespace vfx::vdb {
namespace {

constexpr int64_t kMagic = 0x56444220;
constexpr int kLeafWords = 8;    // 8^3 bits
constexpr int kInt4Words = 64;   // 16^3 bits
constexpr int kInt5Words = 512;  // 32^3 bits

// ---------------------------------------------------------------- writing

class Writer {
public:
    std::vector<uint8_t> b;
    size_t pos() const { return b.size(); }
    void raw(const void* p, size_t n) {
        const uint8_t* c = (const uint8_t*)p;
        b.insert(b.end(), c, c + n);
    }
    void u8(uint8_t v) { b.push_back(v); }
    void u32(uint32_t v) { for (int k = 0; k < 4; ++k) b.push_back((uint8_t)(v >> (8 * k))); }
    void i32(int32_t v) { u32((uint32_t)v); }
    void u64(uint64_t v) { for (int k = 0; k < 8; ++k) b.push_back((uint8_t)(v >> (8 * k))); }
    void i64(int64_t v) { u64((uint64_t)v); }
    void f32(float v) { uint32_t u; std::memcpy(&u, &v, 4); u32(u); }
    void f64(double v) { uint64_t u; std::memcpy(&u, &v, 8); u64(u); }
    void str(const std::string& s) { u32((uint32_t)s.size()); raw(s.data(), s.size()); }
    void patchI64(size_t at, int64_t v) { for (int k = 0; k < 8; ++k) b[at + k] = (uint8_t)((uint64_t)v >> (8 * k)); }
    void words(const uint64_t* w, int n) { for (int k = 0; k < n; ++k) u64(w[k]); }
};

struct Leaf {
    int o[3];            // origin (multiple of 8)
    uint64_t mask[kLeafWords];
    int rootKey[3];      // origin >> 12
    int i5, i4;          // child offsets in the 32^3 and 16^3 internal nodes
};

int int5Offset(int x, int y, int z) { return (((x & 4095) >> 7) << 10) | (((y & 4095) >> 7) << 5) | ((z & 4095) >> 7); }
int int4Offset(int x, int y, int z) { return (((x & 127) >> 3) << 8) | (((y & 127) >> 3) << 4) | ((z & 127) >> 3); }
int leafBit(int x, int y, int z) { return ((x & 7) << 6) | ((y & 7) << 3) | (z & 7); } // z fastest

bool sameRoot(const Leaf& a, const Leaf& b) { return a.rootKey[0] == b.rootKey[0] && a.rootKey[1] == b.rootKey[1] && a.rootKey[2] == b.rootKey[2]; }

// Values block of an internal node: no tiles, every inactive value is the background 0, so the
// mask-compression code is 0 and no value is stored. Zip writes the size of the 0-byte block; half
// writes nothing at all (HalfWriter returns before writeData for an empty array).
void writeEmptyNodeValues(Writer& w, bool half, bool zip) {
    w.u8(0);
    if (zip && !half) w.i64(0);
}

void writeBlock(Writer& w, const uint8_t* data, size_t n, bool zip) {
    if (!zip) {
        w.raw(data, n);
        return;
    }
    int zlen = 0;
    unsigned char* z = n > 0 ? stbi_zlib_compress(const_cast<unsigned char*>(data), (int)n, &zlen, 6) : nullptr;
    if (z && zlen > 0 && (size_t)zlen < n) {
        w.i64(zlen);
        w.raw(z, (size_t)zlen);
    } else { // not smaller: stored raw with a negative size, as zipToStream does
        w.i64(-(int64_t)n);
        w.raw(data, n);
    }
    std::free(z);
}

void writeStringMeta(Writer& w, const std::string& name, const std::string& value) {
    w.str(name);
    w.str("string");
    w.u32((uint32_t)value.size());
    w.raw(value.data(), value.size());
}

bool uniformVoxel(const Transform& xf) {
    const double a = xf.voxel[0];
    for (int c = 1; c < 3; ++c)
        if (std::abs(xf.voxel[c] - a) > 1e-6 * std::max(std::abs(a), std::abs(xf.voxel[c]))) return false;
    return true;
}

} // namespace

std::string uuidFromSeed(const std::string& seed) {
    const uint64_t a = Hasher().str("vfxtool.vdb.uuid.0").str(seed).value();
    const uint64_t b = Hasher().str("vfxtool.vdb.uuid.1").str(seed).value();
    static const char* hex = "0123456789ABCDEF";
    std::string digits;
    for (int k = 15; k >= 0; --k) digits += hex[(a >> (4 * k)) & 15];
    for (int k = 15; k >= 0; --k) digits += hex[(b >> (4 * k)) & 15];
    return digits.substr(0, 8) + "-" + digits.substr(8, 4) + "-" + digits.substr(12, 4) + "-" + digits.substr(16, 4) + "-" + digits.substr(20, 12);
}

GridData denseGrid(std::string name, int components, const int dims[3], std::vector<float> data, std::string gridClass) {
    const size_t need = (size_t)dims[0] * dims[1] * dims[2] * (size_t)components;
    if (data.size() != need) throw std::invalid_argument("denseGrid '" + name + "': " + std::to_string(data.size()) + " values for " + std::to_string(need));
    GridData g;
    g.name = std::move(name);
    g.gridClass = std::move(gridClass);
    g.components = components;
    auto shared = std::make_shared<std::vector<float>>(std::move(data));
    const int ni = dims[0], nj = dims[1];
    g.value = [shared, ni, nj, components](int i, int j, int k, float* out) {
        const float* p = &(*shared)[(((size_t)k * nj + j) * ni + i) * components];
        for (int c = 0; c < components; ++c) out[c] = p[c];
    };
    return g;
}

std::vector<uint8_t> encode(const int dims[3], const std::vector<uint8_t>& active, const std::vector<GridData>& grids, const Transform& xf,
                            const EncodeOptions& opt) {
    for (int c = 0; c < 3; ++c)
        if (dims[c] < 0 || dims[c] > (1 << 20)) throw std::invalid_argument("vdb::encode: bad dimension " + std::to_string(dims[c]));
    const int ni = dims[0], nj = dims[1], nk = dims[2];
    const size_t total = (size_t)ni * nj * nk;
    if (active.size() != total) throw std::invalid_argument("vdb::encode: active mask has " + std::to_string(active.size()) + " entries, expected " + std::to_string(total));
    for (const GridData& g : grids) {
        if (g.components != 1 && g.components != 3) throw std::invalid_argument("vdb::encode: grid '" + g.name + "' has " + std::to_string(g.components) + " components (1 or 3)");
        if (!g.value) throw std::invalid_argument("vdb::encode: grid '" + g.name + "' has no value function");
        if (g.name.empty()) throw std::invalid_argument("vdb::encode: unnamed grid");
    }
    for (int c = 0; c < 3; ++c)
        if (!(xf.voxel[c] != 0) || !std::isfinite(xf.voxel[c])) throw std::invalid_argument("vdb::encode: voxel size must be finite and non-zero");

    // Leaves: every 8^3 block with an active voxel, in depth-first tree order.
    std::vector<Leaf> leaves;
    for (int bk = 0; bk < nk; bk += 8)
        for (int bj = 0; bj < nj; bj += 8)
            for (int bi = 0; bi < ni; bi += 8) {
                Leaf L{};
                bool any = false;
                for (int k = bk; k < std::min(bk + 8, nk); ++k)
                    for (int j = bj; j < std::min(bj + 8, nj); ++j) {
                        const uint8_t* row = &active[((size_t)k * nj + j) * ni];
                        for (int i = bi; i < std::min(bi + 8, ni); ++i)
                            if (row[i]) {
                                const int bit = leafBit(i, j, k);
                                L.mask[bit >> 6] |= 1ull << (bit & 63);
                                any = true;
                            }
                    }
                if (!any) continue;
                L.o[0] = bi; L.o[1] = bj; L.o[2] = bk;
                for (int c = 0; c < 3; ++c) L.rootKey[c] = L.o[c] >> 12;
                L.i5 = int5Offset(bi, bj, bk);
                L.i4 = int4Offset(bi, bj, bk);
                leaves.push_back(L);
            }
    std::sort(leaves.begin(), leaves.end(), [](const Leaf& a, const Leaf& b) {
        for (int c = 0; c < 3; ++c)
            if (a.rootKey[c] != b.rootKey[c]) return a.rootKey[c] < b.rootKey[c];
        if (a.i5 != b.i5) return a.i5 < b.i5;
        return a.i4 < b.i4;
    });

    const bool half = opt.precision == Precision::Half;
    const bool zip = opt.compression == Compression::Zip;
    Writer w;
    // ---- file header (io/Archive.cc writeHeader)
    w.i64(kMagic);
    w.u32(kFileVersion);
    w.u32(10); // library major / minor: informational only
    w.u32(0);
    w.u8(1);   // has grid offsets
    const std::string uuid = uuidFromSeed(opt.uuidSeed);
    w.raw(uuid.data(), 36);
    if (opt.creator.empty()) {
        w.u32(0);
    } else {
        w.u32(1);
        writeStringMeta(w, "creator", opt.creator);
    }
    w.i32((int32_t)grids.size());

    std::vector<float> vals;
    std::vector<uint8_t> bytes;
    for (const GridData& g : grids) {
        const int comps = g.components;
        // ---- grid descriptor (io/GridDescriptor.cc writeHeader + writeStreamPos)
        w.str(g.name);
        w.str(std::string(comps == 1 ? "Tree_float_5_4_3" : "Tree_vec3s_5_4_3") + (half ? "_HalfFloat" : ""));
        w.str("");
        const size_t posSlot = w.pos();
        w.i64(0); w.i64(0); w.i64(0);
        const int64_t gridPos = (int64_t)w.pos();
        w.u32(kCompressActiveMask | (zip ? kCompressZip : 0u));
        // ---- grid metadata (MetaMap, sorted by name). OpenVDB keeps the half flag in the grid metadata
        // ("is_saved_as_half_float") and reading the metadata replaces the flag the descriptor's "_HalfFloat"
        // suffix set, so a half grid needs both or readers decode its half values as floats.
        w.u32(half ? 3 : 2);
        writeStringMeta(w, "class", g.gridClass.empty() ? std::string("unknown") : g.gridClass);
        if (half) {
            w.str("is_saved_as_half_float");
            w.str("bool");
            w.u32(1);
            w.u8(1);
        }
        writeStringMeta(w, "name", g.name);
        // ---- transform (math/Maps.h ScaleTranslateMap::write)
        w.str(uniformVoxel(xf) ? "UniformScaleTranslateMap" : "ScaleTranslateMap");
        for (int c = 0; c < 3; ++c) w.f64(xf.translation[c]);
        for (int c = 0; c < 3; ++c) w.f64(xf.voxel[c]);               // scale values
        for (int c = 0; c < 3; ++c) w.f64(std::abs(xf.voxel[c]));     // voxel size
        for (int c = 0; c < 3; ++c) w.f64(1.0 / xf.voxel[c]);         // inverse scale
        for (int c = 0; c < 3; ++c) w.f64(1.0 / (xf.voxel[c] * xf.voxel[c]));
        for (int c = 0; c < 3; ++c) w.f64(0.5 / xf.voxel[c]);
        // ---- topology (Tree.h writeTopology, RootNode.h, InternalNode.h, LeafNode.h)
        w.i32(1); // buffer count
        for (int c = 0; c < comps; ++c) w.f32(0.0f); // background
        w.u32(0);  // tiles
        size_t rootChildren = 0;
        for (size_t a = 0; a < leaves.size(); ++a)
            if (a == 0 || !sameRoot(leaves[a], leaves[a - 1])) ++rootChildren;
        w.u32((uint32_t)rootChildren);
        for (size_t r0 = 0; r0 < leaves.size();) {
            size_t r1 = r0;
            while (r1 < leaves.size() && sameRoot(leaves[r1], leaves[r0])) ++r1;
            for (int c = 0; c < 3; ++c) w.i32(leaves[r0].rootKey[c] << 12);
            std::vector<uint64_t> mask5(kInt5Words, 0), zero5(kInt5Words, 0);
            for (size_t a = r0; a < r1; ++a) mask5[(size_t)leaves[a].i5 >> 6] |= 1ull << (leaves[a].i5 & 63);
            w.words(mask5.data(), kInt5Words);
            w.words(zero5.data(), kInt5Words);
            writeEmptyNodeValues(w, half, zip);
            for (size_t a0 = r0; a0 < r1;) {
                size_t a1 = a0;
                while (a1 < r1 && leaves[a1].i5 == leaves[a0].i5) ++a1;
                uint64_t mask4[kInt4Words] = {}, zero4[kInt4Words] = {};
                for (size_t a = a0; a < a1; ++a) mask4[leaves[a].i4 >> 6] |= 1ull << (leaves[a].i4 & 63);
                w.words(mask4, kInt4Words);
                w.words(zero4, kInt4Words);
                writeEmptyNodeValues(w, half, zip);
                for (size_t a = a0; a < a1; ++a) w.words(leaves[a].mask, kLeafWords);
                a0 = a1;
            }
            r0 = r1;
        }
        // ---- buffers (LeafNode.h writeBuffers)
        const int64_t blockPos = (int64_t)w.pos();
        float tmp[3];
        for (const Leaf& L : leaves) {
            w.words(L.mask, kLeafWords);
            w.u8(0); // NO_MASK_OR_INACTIVE_VALS: every inactive value is the background
            vals.clear();
            for (int bit = 0; bit < 512; ++bit) {
                if (!(L.mask[bit >> 6] >> (bit & 63) & 1)) continue;
                g.value(L.o[0] + (bit >> 6), L.o[1] + ((bit >> 3) & 7), L.o[2] + (bit & 7), tmp);
                for (int c = 0; c < comps; ++c) vals.push_back(tmp[c]);
            }
            bytes.clear();
            if (half) {
                for (float v : vals) {
                    const uint16_t h = floatToHalf(v);
                    bytes.push_back((uint8_t)(h & 0xff));
                    bytes.push_back((uint8_t)(h >> 8));
                }
            } else {
                bytes.resize(vals.size() * 4);
                for (size_t q = 0; q < vals.size(); ++q) {
                    uint32_t u;
                    std::memcpy(&u, &vals[q], 4);
                    for (int k = 0; k < 4; ++k) bytes[q * 4 + k] = (uint8_t)(u >> (8 * k));
                }
            }
            writeBlock(w, bytes.data(), bytes.size(), zip);
        }
        const int64_t endPos = (int64_t)w.pos();
        w.patchI64(posSlot, gridPos);
        w.patchI64(posSlot + 8, blockPos);
        w.patchI64(posSlot + 16, endPos);
    }
    return std::move(w.b);
}

// ---------------------------------------------------------------- reading

namespace {

struct DecodeError {
    std::string message;
};

class Reader {
public:
    Reader(const uint8_t* d, size_t n) : d_(d), n_(n) {}
    size_t pos() const { return p_; }
    size_t size() const { return n_; }
    size_t remaining() const { return n_ - p_; }
    void seek(int64_t at, const char* what) {
        if (at < 0 || (uint64_t)at > n_) fail(std::string(what) + " offset " + std::to_string(at) + " is outside the file (" + std::to_string(n_) + " bytes)");
        p_ = (size_t)at;
    }
    void need(size_t k, const char* what) const {
        if (k > n_ - p_) fail(std::string("truncated: ") + what + " needs " + std::to_string(k) + " bytes at offset " + std::to_string(p_) + ", file has " + std::to_string(n_));
    }
    const uint8_t* take(size_t k, const char* what) {
        need(k, what);
        const uint8_t* r = d_ + p_;
        p_ += k;
        return r;
    }
    uint8_t u8(const char* what) { return *take(1, what); }
    uint32_t u32(const char* what) {
        const uint8_t* q = take(4, what);
        return (uint32_t)q[0] | ((uint32_t)q[1] << 8) | ((uint32_t)q[2] << 16) | ((uint32_t)q[3] << 24);
    }
    int32_t i32(const char* what) { return (int32_t)u32(what); }
    uint64_t u64(const char* what) {
        const uint8_t* q = take(8, what);
        uint64_t v = 0;
        for (int k = 7; k >= 0; --k) v = (v << 8) | q[k];
        return v;
    }
    int64_t i64(const char* what) { return (int64_t)u64(what); }
    float f32(const char* what) { uint32_t u = u32(what); float f; std::memcpy(&f, &u, 4); return f; }
    double f64(const char* what) { uint64_t u = u64(what); double f; std::memcpy(&f, &u, 8); return f; }
    std::string str(const char* what) {
        const uint32_t len = u32(what);
        const uint8_t* q = take(len, what);
        return std::string((const char*)q, len);
    }
    void words(uint64_t* w, int count, const char* what) {
        need((size_t)count * 8, what);
        for (int k = 0; k < count; ++k) w[k] = u64(what);
    }
    [[noreturn]] static void fail(const std::string& m) { throw DecodeError{m}; }

private:
    const uint8_t* d_;
    size_t n_;
    size_t p_ = 0;
};

int countOn(const uint64_t* w, int words) {
    int n = 0;
    for (int k = 0; k < words; ++k) n += std::popcount(w[k]);
    return n;
}
bool isOn(const uint64_t* w, int bit) { return (w[bit >> 6] >> (bit & 63)) & 1; }

json readMetaMap(Reader& r, const char* what) {
    json m = json::object();
    const uint32_t count = r.u32(what);
    if ((uint64_t)count * 12 > r.remaining()) Reader::fail(std::string("truncated: ") + what + " claims " + std::to_string(count) + " entries");
    for (uint32_t e = 0; e < count; ++e) {
        const std::string name = r.str(what);
        const std::string type = r.str(what);
        const uint32_t size = r.u32(what);
        const uint8_t* p = r.take(size, what);
        auto rd32 = [&](size_t at) { uint32_t u = (uint32_t)p[at] | ((uint32_t)p[at + 1] << 8) | ((uint32_t)p[at + 2] << 16) | ((uint32_t)p[at + 3] << 24); return u; };
        auto rd64 = [&](size_t at) { uint64_t v = 0; for (int k = 7; k >= 0; --k) v = (v << 8) | p[at + k]; return v; };
        auto f32 = [&](size_t at) { uint32_t u = rd32(at); float f; std::memcpy(&f, &u, 4); return f; };
        auto f64 = [&](size_t at) { uint64_t u = rd64(at); double f; std::memcpy(&f, &u, 8); return f; };
        if (type == "string") m[name] = std::string((const char*)p, size);
        else if (type == "bool" && size == 1) m[name] = p[0] != 0;
        else if (type == "int32" && size == 4) m[name] = (int32_t)rd32(0);
        else if (type == "int64" && size == 8) m[name] = (int64_t)rd64(0);
        else if (type == "float" && size == 4) m[name] = f32(0);
        else if (type == "double" && size == 8) m[name] = f64(0);
        else if (type == "vec3i" && size == 12) m[name] = json::array({(int32_t)rd32(0), (int32_t)rd32(4), (int32_t)rd32(8)});
        else if (type == "vec3s" && size == 12) m[name] = json::array({f32(0), f32(4), f32(8)});
        else if (type == "vec3d" && size == 24) m[name] = json::array({f64(0), f64(8), f64(16)});
        else m[name] = json{{"type", type}, {"size", size}};
    }
    return m;
}

struct ReadLeaf {
    int o[3];
    uint64_t mask[kLeafWords];
};

// io::readCompressedValues for `count` values of `comps` floats (half when `half`).
void readValues(Reader& r, std::vector<float>& out, int count, const uint64_t* valueMask, int comps, bool half, uint32_t compression,
                const float* background, const char* what) {
    const bool maskCompressed = compression & kCompressActiveMask;
    const int meta = r.u8(what);
    if (meta > 6) Reader::fail(std::string(what) + ": bad mask-compression code " + std::to_string(meta));
    float inactive0[3], inactive1[3];
    for (int c = 0; c < comps; ++c) {
        inactive1[c] = background[c];
        inactive0[c] = meta == 0 ? background[c] : -background[c];
    }
    if (meta == 2 || meta == 4 || meta == 5) { // one or two inactive values, always stored at full precision
        for (int c = 0; c < comps; ++c) inactive0[c] = r.f32(what);
        if (meta == 5)
            for (int c = 0; c < comps; ++c) inactive1[c] = r.f32(what);
    }
    std::vector<uint64_t> selection((size_t)count / 64, 0);
    if (meta == 3 || meta == 4 || meta == 5) r.words(selection.data(), count / 64, what);
    const int stored = (maskCompressed && meta != 6) ? countOn(valueMask, count / 64) : count;
    const size_t valueBytes = half ? 2 : 4;
    const size_t nbytes = (size_t)stored * comps * valueBytes;
    std::vector<uint8_t> raw(nbytes);
    const bool skipAll = half && stored < 1; // HalfReader returns before reading anything
    if (!skipAll) {
        if (compression & kCompressZip) {
            const int64_t n = r.i64(what);
            if (n <= 0) {
                if ((uint64_t)(-n) != nbytes) Reader::fail(std::string(what) + ": expected a " + std::to_string(nbytes) + "-byte chunk, got " + std::to_string(-n));
                std::memcpy(raw.data(), r.take(nbytes, what), nbytes);
            } else {
                const uint8_t* z = r.take((size_t)n, what);
                if (nbytes > 0 || n > 0) {
                    std::vector<char> outBuf(nbytes + 1);
                    const int got = stbi_zlib_decode_buffer(outBuf.data(), (int)nbytes + 1, (const char*)z, (int)n);
                    if (got != (int)nbytes) Reader::fail(std::string(what) + ": zip block decodes to " + std::to_string(got) + " bytes, expected " + std::to_string(nbytes));
                    std::memcpy(raw.data(), outBuf.data(), nbytes);
                }
            }
        } else {
            std::memcpy(raw.data(), r.take(nbytes, what), nbytes);
        }
    }
    auto value = [&](size_t q) -> float {
        const uint8_t* p = &raw[q * valueBytes];
        if (half) return halfToFloat((uint16_t)(p[0] | (p[1] << 8)));
        uint32_t u = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
        float f;
        std::memcpy(&f, &u, 4);
        return f;
    };
    out.assign((size_t)count * comps, 0.0f);
    if (stored == count) {
        for (size_t q = 0; q < (size_t)count * comps; ++q) out[q] = value(q);
        return;
    }
    size_t t = 0;
    for (int idx = 0; idx < count; ++idx) {
        for (int c = 0; c < comps; ++c) {
            if (isOn(valueMask, idx)) out[(size_t)idx * comps + c] = value(t * comps + c);
            else out[(size_t)idx * comps + c] = isOn(selection.data(), idx) ? inactive1[c] : inactive0[c];
        }
        if (isOn(valueMask, idx)) ++t;
    }
}

void readInternal(Reader& r, int level, const int origin[3], DecodedGrid& g, std::vector<ReadLeaf>& leaves, const float* bg) {
    const int words = level == 5 ? kInt5Words : kInt4Words;
    const int count = words * 64;
    const char* what = level == 5 ? "internal node (32^3)" : "internal node (16^3)";
    std::vector<uint64_t> childMask(words), valueMask(words);
    r.words(childMask.data(), words, what);
    r.words(valueMask.data(), words, what);
    if (countOn(valueMask.data(), words) > 0) Reader::fail(std::string(what) + " has active tiles, which this reader does not support");
    std::vector<float> ignored;
    readValues(r, ignored, count, valueMask.data(), g.components, g.half, g.compression, bg, what);
    (level == 5 ? g.int5Count : g.int4Count) += 1;
    const int log2 = level == 5 ? 5 : 4, childShift = level == 5 ? 7 : 3;
    for (int n = 0; n < count; ++n) {
        if (!isOn(childMask.data(), n)) continue;
        const int cx = (n >> (2 * log2)) & ((1 << log2) - 1), cy = (n >> log2) & ((1 << log2) - 1), cz = n & ((1 << log2) - 1);
        const int child[3] = {origin[0] + (cx << childShift), origin[1] + (cy << childShift), origin[2] + (cz << childShift)};
        if (level == 5) {
            readInternal(r, 4, child, g, leaves, bg);
        } else {
            ReadLeaf L{};
            std::memcpy(L.o, child, sizeof(child));
            r.words(L.mask, kLeafWords, "leaf topology");
            leaves.push_back(L);
        }
    }
}

void readTransform(Reader& r, DecodedGrid& g) {
    g.mapType = r.str("transform");
    double v[6][3] = {};
    auto vec = [&](int slot) { for (int c = 0; c < 3; ++c) v[slot][c] = r.f64("transform"); };
    if (g.mapType == "UniformScaleTranslateMap" || g.mapType == "ScaleTranslateMap") {
        for (int s = 0; s < 6; ++s) vec(s);
        for (int c = 0; c < 3; ++c) { g.translation[c] = v[0][c]; g.voxel[c] = v[1][c]; }
    } else if (g.mapType == "UniformScaleMap" || g.mapType == "ScaleMap") {
        for (int s = 0; s < 5; ++s) vec(s);
        for (int c = 0; c < 3; ++c) { g.translation[c] = 0; g.voxel[c] = v[0][c]; }
    } else if (g.mapType == "TranslationMap") {
        vec(0);
        for (int c = 0; c < 3; ++c) { g.translation[c] = v[0][c]; g.voxel[c] = 1; }
    } else {
        Reader::fail("unsupported transform map type '" + g.mapType + "'");
    }
}

void readGrid(Reader& r, DecodedGrid& g, bool offsets) {
    if (offsets) r.seek(g.gridPos, "grid");
    g.compression = r.u32("grid compression");
    if (g.compression & kCompressBlosc) Reader::fail("grid '" + g.name + "' uses blosc compression, which this reader does not support (write with zip or none)");
    g.metadata = readMetaMap(r, "grid metadata");
    if (g.metadata.contains("class") && g.metadata["class"].is_string()) g.gridClass = g.metadata["class"].get<std::string>();
    readTransform(r, g);
    const int32_t bufferCount = r.i32("tree");
    if (bufferCount != 1) Reader::fail("grid '" + g.name + "': buffer count " + std::to_string(bufferCount) + " (expected 1)");
    for (int c = 0; c < g.components; ++c) g.background[c] = r.f32("background");
    const uint32_t tiles = r.u32("root");
    const uint32_t children = r.u32("root");
    if (tiles != 0) Reader::fail("grid '" + g.name + "' has " + std::to_string(tiles) + " root tiles, which this reader does not support");
    if ((uint64_t)children * 12 > r.remaining()) Reader::fail("truncated: root claims " + std::to_string(children) + " children");
    g.rootChildren = children;
    std::vector<ReadLeaf> leaves;
    for (uint32_t ch = 0; ch < children; ++ch) {
        int origin[3];
        for (int c = 0; c < 3; ++c) origin[c] = r.i32("root child");
        readInternal(r, 5, origin, g, leaves, g.background);
    }
    if (offsets && (int64_t)r.pos() != g.blockPos)
        Reader::fail("grid '" + g.name + "': topology ends at " + std::to_string(r.pos()) + " but the block offset is " + std::to_string(g.blockPos));
    std::vector<float> vals;
    for (const ReadLeaf& L : leaves) {
        uint64_t mask[kLeafWords];
        r.words(mask, kLeafWords, "leaf buffer");
        if (std::memcmp(mask, L.mask, sizeof(mask)) != 0) Reader::fail("grid '" + g.name + "': leaf buffer mask differs from its topology mask");
        readValues(r, vals, 512, mask, g.components, g.half, g.compression, g.background, "leaf buffer");
        for (int bit = 0; bit < 512; ++bit) {
            if (!isOn(mask, bit)) continue;
            std::array<float, 3> v{0, 0, 0};
            for (int c = 0; c < g.components; ++c) v[(size_t)c] = vals[(size_t)bit * g.components + c];
            g.active[{L.o[0] + (bit >> 6), L.o[1] + ((bit >> 3) & 7), L.o[2] + (bit & 7)}] = v;
        }
    }
    g.leafCount = leaves.size();
    if (offsets && (int64_t)r.pos() != g.endPos)
        Reader::fail("grid '" + g.name + "': data ends at " + std::to_string(r.pos()) + " but the end offset is " + std::to_string(g.endPos));
}

} // namespace

bool decode(const uint8_t* data, size_t size, DecodedFile& out, std::string* error) {
    out = DecodedFile{};
    try {
        Reader r(data, size);
        if (r.i64("header") != kMagic) Reader::fail("not an OpenVDB file (bad magic number)");
        out.fileVersion = r.u32("header");
        if (out.fileVersion < 222 || out.fileVersion > 225)
            Reader::fail("unsupported VDB file version " + std::to_string(out.fileVersion) + " (this reader handles 222-225)");
        out.libraryMajor = r.u32("header");
        out.libraryMinor = r.u32("header");
        out.hasGridOffsets = r.u8("header") != 0;
        const uint8_t* u = r.take(36, "UUID");
        out.uuid.assign((const char*)u, 36);
        out.metadata = readMetaMap(r, "file metadata");
        const int32_t count = r.i32("grid count");
        if (count < 0 || (uint64_t)count * 36 > r.remaining()) Reader::fail("bad grid count " + std::to_string(count));
        for (int32_t gi = 0; gi < count; ++gi) {
            DecodedGrid g;
            g.name = r.str("grid descriptor");
            g.type = r.str("grid descriptor");
            const std::string parent = r.str("grid descriptor");
            if (!parent.empty()) Reader::fail("grid '" + g.name + "' is an instance of '" + parent + "' (instancing is not supported)");
            g.gridPos = r.i64("grid descriptor");
            g.blockPos = r.i64("grid descriptor");
            g.endPos = r.i64("grid descriptor");
            std::string base = g.type;
            const std::string suffix = "_HalfFloat";
            if (base.size() > suffix.size() && base.compare(base.size() - suffix.size(), suffix.size(), suffix) == 0) {
                g.half = true;
                base.resize(base.size() - suffix.size());
            }
            if (base == "Tree_float_5_4_3") g.components = 1;
            else if (base == "Tree_vec3s_5_4_3") g.components = 3;
            else Reader::fail("unsupported grid type '" + g.type + "' (grid '" + g.name + "'): only Tree_float_5_4_3 and Tree_vec3s_5_4_3");
            if (!out.hasGridOffsets) g.gridPos = (int64_t)r.pos();
            readGrid(r, g, out.hasGridOffsets);
            if (out.hasGridOffsets) r.seek(g.endPos, "grid end");
            out.grids.push_back(std::move(g));
        }
        if (r.pos() != r.size()) Reader::fail(std::to_string(r.size() - r.pos()) + " unread bytes after the last grid");
    } catch (const DecodeError& e) {
        if (error) *error = e.message;
        return false;
    } catch (const std::exception& e) {
        if (error) *error = e.what();
        return false;
    }
    return true;
}

json svtChannelMapping(const std::vector<std::pair<std::string, int>>& grids) {
    struct Comp {
        std::string label;
    };
    std::vector<Comp> comps;
    int densityIndex = -1;
    for (const auto& [name, n] : grids)
        for (int c = 0; c < n; ++c) {
            const std::string label = n == 1 ? name : name + "." + std::string(1, "xyzw"[c & 3]);
            if (densityIndex < 0 && name == "density") densityIndex = (int)comps.size();
            comps.push_back({label});
        }
    const int nonDensity = (int)comps.size() - (densityIndex >= 0 ? 1 : 0);
    const bool optimized = densityIndex >= 0 && nonDensity <= 4 && nonDensity != 3;
    json channels = json::object(), formats = json::object();
    static const char* rgba = "rgba";
    if (optimized) {
        channels[comps[(size_t)densityIndex].label] = "A.r";
        formats["A"] = "unorm8";
        int dst = 0;
        for (int k = 0; k < (int)comps.size(); ++k) {
            if (k == densityIndex || dst > 3) continue;
            channels[comps[(size_t)k].label] = std::string("B.") + rgba[dst++];
        }
        if (dst > 0) formats["B"] = "float16";
    } else {
        int attr = 0, comp = 0;
        for (const Comp& c : comps) {
            channels[c.label] = std::string(attr == 0 ? "A." : "B.") + rgba[comp];
            formats[attr == 0 ? "A" : "B"] = "float16";
            if (++comp == 4) {
                comp = 0;
                if (++attr == 2) break;
            }
        }
    }
    return json{{"channels", channels}, {"formats", formats}};
}

} // namespace vfx::vdb

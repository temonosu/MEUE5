// Hashing helpers: content signatures for the cook cache and integer hashes for procedural randomness.
#pragma once
#include <cstdint>
#include <cstring>
#include <string_view>

namespace vfx {

// 64-bit FNV-1a streaming hasher with a final avalanche mix.
class Hasher {
public:
    Hasher& bytes(const void* p, size_t n) {
        const unsigned char* b = (const unsigned char*)p;
        for (size_t i = 0; i < n; ++i) { h_ ^= b[i]; h_ *= 1099511628211ull; }
        return *this;
    }
    Hasher& str(std::string_view s) { u64(s.size()); return bytes(s.data(), s.size()); }
    Hasher& u64(uint64_t v) { return bytes(&v, sizeof(v)); }
    Hasher& i32(int32_t v) { return bytes(&v, sizeof(v)); }
    Hasher& f64(double v) { if (v == 0) v = 0; return bytes(&v, sizeof(v)); } // normalise -0
    uint64_t value() const {
        uint64_t x = h_;
        x ^= x >> 33; x *= 0xff51afd7ed558ccdull; x ^= x >> 33; x *= 0xc4ceb9fe1a85ec53ull; x ^= x >> 33;
        return x;
    }

private:
    uint64_t h_ = 14695981039346656037ull;
};

// PCG-style integer hash (good avalanche, cheap).
inline uint32_t hashU32(uint32_t v) {
    v = v * 747796405u + 2891336453u;
    uint32_t w = ((v >> ((v >> 28u) + 4u)) ^ v) * 277803737u;
    return (w >> 22u) ^ w;
}
inline uint32_t hashCombine(uint32_t a, uint32_t b) { return hashU32(a ^ (b + 0x9e3779b9u + (a << 6) + (a >> 2))); }
inline uint32_t hash2(int x, int y, uint32_t seed = 0) { return hashCombine(hashCombine(hashU32((uint32_t)x + seed), (uint32_t)y), seed); }
inline uint32_t hash3(int x, int y, int z, uint32_t seed = 0) { return hashCombine(hash2(x, y, seed), (uint32_t)z); }
inline uint32_t hash4(int x, int y, int z, int w, uint32_t seed = 0) { return hashCombine(hash3(x, y, z, seed), (uint32_t)w); }
// Uniform float in [0,1).
inline float hashToFloat(uint32_t h) { return (float)(h >> 8) * (1.0f / 16777216.0f); }
inline uint32_t floatBits(float f) { uint32_t u; if (f == 0) f = 0; std::memcpy(&u, &f, 4); return u; }

// Deterministic random in [0,1) from an element index and a seed (stream selects independent sequences).
inline float rand01(uint32_t index, uint32_t seed, uint32_t stream = 0) {
    return hashToFloat(hashCombine(hashCombine(hashU32(index), seed), stream * 0x632be5abu + 1u));
}

} // namespace vfx

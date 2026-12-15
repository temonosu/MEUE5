#include "core/noise.h"

#include "core/hash.h"

#include <cmath>

namespace vfx {
namespace {

inline float fade(float t) { return t * t * t * (t * (t * 6 - 15) + 10); }
inline int fastFloor(float v) { int i = (int)v; return v < (float)i ? i - 1 : i; }
// Coordinates outside the int range (or NaN) are evaluated at 0: the int cast would be undefined, and
// noise that far out has lost all float precision anyway. Every basis returns a finite value.
inline void safeCoord(float& v) {
    if (!(v > -2.0e9f && v < 2.0e9f)) v = 0.0f;
}
inline int wrapP(int v, int period) { return period > 0 ? wrapi(v, period) : v; }

// Gradient directions. None of them is axis aligned (and no 3D/4D direction has a zero component), so
// the noise has no straight zero lines along the lattice: with the classic +-1/0 gradient sets a 2D
// slice is exactly zero along many cell edges, which shows up as a grid in ridged/billow noise and in
// normal maps made from it. Lengths match the classic sets (sqrt(2), sqrt(2), sqrt(3)) so the
// amplitude statistics are unchanged.
struct GradTables {
    float g2[16][2];
    float g3[64][3];
    float g4[128][4];
    GradTables() {
        const double pi = 3.14159265358979323846;
        for (int k = 0; k < 16; ++k) {
            const double a = (k + 0.5) * (2.0 * pi / 16.0) + 0.0613; // half a step plus a small skew
            g2[k][0] = (float)(std::cos(a) * 1.41421356237);
            g2[k][1] = (float)(std::sin(a) * 1.41421356237);
        }
        // Fibonacci sphere, tilted so that no point sits on an axis or in a coordinate plane.
        const double golden = pi * (3.0 - std::sqrt(5.0));
        for (int k = 0; k < 64; ++k) {
            const double y = 1.0 - (2.0 * k + 1.0) / 64.0, r = std::sqrt(1.0 - y * y), t = golden * k + 0.37;
            double v[3] = {std::cos(t) * r, y, std::sin(t) * r};
            // fixed rotation about (1,1,1)/sqrt(3) by ~23 degrees, then about x by ~17 degrees
            const double c1 = std::cos(0.41), s1 = std::sin(0.41), n = 0.57735026919;
            const double d = (v[0] + v[1] + v[2]) * n;
            double w[3];
            const double cr[3] = {n * (v[2] - v[1]), n * (v[0] - v[2]), n * (v[1] - v[0])};
            for (int i = 0; i < 3; ++i) w[i] = v[i] * c1 + cr[i] * s1 + n * d * (1.0 - c1);
            const double c2 = std::cos(0.29), s2 = std::sin(0.29);
            g3[k][0] = (float)(w[0] * 1.41421356237);
            g3[k][1] = (float)((w[1] * c2 - w[2] * s2) * 1.41421356237);
            g3[k][2] = (float)((w[1] * s2 + w[2] * c2) * 1.41421356237);
        }
        // Uniform directions on the 4D sphere by rejection sampling of a fixed sequence.
        uint32_t state = 0x9e3779b9u;
        auto next = [&] {
            state = state * 1664525u + 1013904223u;
            return (double)(state >> 8) / 8388608.0 - 1.0; // [-1, 1)
        };
        for (int k = 0; k < 128;) {
            const double v[4] = {next(), next(), next(), next()};
            const double l2 = v[0] * v[0] + v[1] * v[1] + v[2] * v[2] + v[3] * v[3];
            if (l2 > 1.0 || l2 < 0.01) continue;
            const double inv = 1.73205080757 / std::sqrt(l2);
            for (int i = 0; i < 4; ++i) g4[k][i] = (float)(v[i] * inv);
            ++k;
        }
    }
};

inline const GradTables& gradTables() {
    static const GradTables t;
    return t;
}

inline float grad2(uint32_t h, float x, float y) {
    const float* g = gradTables().g2[(h >> 7) & 15u];
    return g[0] * x + g[1] * y;
}

inline float grad3(uint32_t hash, float x, float y, float z) {
    const float* g = gradTables().g3[(hash >> 7) & 63u];
    return g[0] * x + g[1] * y + g[2] * z;
}

inline float grad4(uint32_t hash, float x, float y, float z, float w) {
    const float* g = gradTables().g4[(hash >> 7) & 127u];
    return g[0] * x + g[1] * y + g[2] * z + g[3] * w;
}

} // namespace

float perlin2(float x, float y, int px, int py, uint32_t seed) {
    safeCoord(x); safeCoord(y);
    int xi = fastFloor(x), yi = fastFloor(y);
    float xf = x - xi, yf = y - yi;
    float u = fade(xf), v = fade(yf);
    int x0 = wrapP(xi, px), x1 = wrapP(xi + 1, px), y0 = wrapP(yi, py), y1 = wrapP(yi + 1, py);
    float n00 = grad2(hash2(x0, y0, seed), xf, yf);
    float n10 = grad2(hash2(x1, y0, seed), xf - 1, yf);
    float n01 = grad2(hash2(x0, y1, seed), xf, yf - 1);
    float n11 = grad2(hash2(x1, y1, seed), xf - 1, yf - 1);
    return lerp(lerp(n00, n10, u), lerp(n01, n11, u), v) * 0.7071f;
}

float perlin3(float x, float y, float z, int px, int py, int pz, uint32_t seed) {
    safeCoord(x); safeCoord(y); safeCoord(z);
    int xi = fastFloor(x), yi = fastFloor(y), zi = fastFloor(z);
    float xf = x - xi, yf = y - yi, zf = z - zi;
    float u = fade(xf), v = fade(yf), w = fade(zf);
    int x0 = wrapP(xi, px), x1 = wrapP(xi + 1, px);
    int y0 = wrapP(yi, py), y1 = wrapP(yi + 1, py);
    int z0 = wrapP(zi, pz), z1 = wrapP(zi + 1, pz);
    float n000 = grad3(hash3(x0, y0, z0, seed), xf, yf, zf);
    float n100 = grad3(hash3(x1, y0, z0, seed), xf - 1, yf, zf);
    float n010 = grad3(hash3(x0, y1, z0, seed), xf, yf - 1, zf);
    float n110 = grad3(hash3(x1, y1, z0, seed), xf - 1, yf - 1, zf);
    float n001 = grad3(hash3(x0, y0, z1, seed), xf, yf, zf - 1);
    float n101 = grad3(hash3(x1, y0, z1, seed), xf - 1, yf, zf - 1);
    float n011 = grad3(hash3(x0, y1, z1, seed), xf, yf - 1, zf - 1);
    float n111 = grad3(hash3(x1, y1, z1, seed), xf - 1, yf - 1, zf - 1);
    float a = lerp(lerp(n000, n100, u), lerp(n010, n110, u), v);
    float b = lerp(lerp(n001, n101, u), lerp(n011, n111, u), v);
    return lerp(a, b, w);
}

float perlin4(float x, float y, float z, float w, int px, int py, int pz, int pw, uint32_t seed) {
    safeCoord(x); safeCoord(y); safeCoord(z); safeCoord(w);
    int xi = fastFloor(x), yi = fastFloor(y), zi = fastFloor(z), wi = fastFloor(w);
    float f[4] = {x - xi, y - yi, z - zi, w - wi};
    float t[4] = {fade(f[0]), fade(f[1]), fade(f[2]), fade(f[3])};
    int c0[4] = {wrapP(xi, px), wrapP(yi, py), wrapP(zi, pz), wrapP(wi, pw)};
    int c1[4] = {wrapP(xi + 1, px), wrapP(yi + 1, py), wrapP(zi + 1, pz), wrapP(wi + 1, pw)};
    float n[16];
    for (int k = 0; k < 16; ++k) {
        int ix = (k & 1) ? c1[0] : c0[0], iy = (k & 2) ? c1[1] : c0[1], iz = (k & 4) ? c1[2] : c0[2], iw = (k & 8) ? c1[3] : c0[3];
        n[k] = grad4(hash4(ix, iy, iz, iw, seed), f[0] - ((k & 1) ? 1 : 0), f[1] - ((k & 2) ? 1 : 0), f[2] - ((k & 4) ? 1 : 0),
                     f[3] - ((k & 8) ? 1 : 0));
    }
    for (int k = 0; k < 8; ++k) n[k] = lerp(n[k * 2], n[k * 2 + 1], t[0]);
    for (int k = 0; k < 4; ++k) n[k] = lerp(n[k * 2], n[k * 2 + 1], t[1]);
    for (int k = 0; k < 2; ++k) n[k] = lerp(n[k * 2], n[k * 2 + 1], t[2]);
    return lerp(n[0], n[1], t[3]) * 0.8f;
}

float value3(float x, float y, float z, int px, int py, int pz, uint32_t seed) {
    safeCoord(x); safeCoord(y); safeCoord(z);
    int xi = fastFloor(x), yi = fastFloor(y), zi = fastFloor(z);
    float u = fade(x - xi), v = fade(y - yi), w = fade(z - zi);
    int x0 = wrapP(xi, px), x1 = wrapP(xi + 1, px);
    int y0 = wrapP(yi, py), y1 = wrapP(yi + 1, py);
    int z0 = wrapP(zi, pz), z1 = wrapP(zi + 1, pz);
    auto r = [&](int a, int b, int c) { return hashToFloat(hash3(a, b, c, seed)) * 2.0f - 1.0f; };
    float a = lerp(lerp(r(x0, y0, z0), r(x1, y0, z0), u), lerp(r(x0, y1, z0), r(x1, y1, z0), u), v);
    float b = lerp(lerp(r(x0, y0, z1), r(x1, y0, z1), u), lerp(r(x0, y1, z1), r(x1, y1, z1), u), v);
    return lerp(a, b, w);
}

WorleyResult worley2(float x, float y, int px, int py, uint32_t seed, float jitter) {
    safeCoord(x); safeCoord(y);
    int xi = fastFloor(x), yi = fastFloor(y);
    WorleyResult r;
    float d1 = 1e30f, d2 = 1e30f;
    for (int dy = -1; dy <= 1; ++dy)
        for (int dx = -1; dx <= 1; ++dx) {
            int cx = xi + dx, cy = yi + dy;
            uint32_t h = hash2(wrapP(cx, px), wrapP(cy, py), seed);
            float fx = (float)cx + 0.5f + (hashToFloat(h) - 0.5f) * jitter;
            float fy = (float)cy + 0.5f + (hashToFloat(hashU32(h)) - 0.5f) * jitter;
            float d = (fx - x) * (fx - x) + (fy - y) * (fy - y);
            if (d < d1) { d2 = d1; d1 = d; r.id = h; r.nearest = Vec3(fx, fy, 0); }
            else if (d < d2) d2 = d;
        }
    r.f1 = std::sqrt(d1);
    r.f2 = std::sqrt(d2);
    return r;
}

WorleyResult worley3(float x, float y, float z, int px, int py, int pz, uint32_t seed, float jitter) {
    safeCoord(x); safeCoord(y); safeCoord(z);
    int xi = fastFloor(x), yi = fastFloor(y), zi = fastFloor(z);
    WorleyResult r;
    float d1 = 1e30f, d2 = 1e30f;
    for (int dz = -1; dz <= 1; ++dz)
        for (int dy = -1; dy <= 1; ++dy)
            for (int dx = -1; dx <= 1; ++dx) {
                int cx = xi + dx, cy = yi + dy, cz = zi + dz;
                uint32_t h = hash3(wrapP(cx, px), wrapP(cy, py), wrapP(cz, pz), seed);
                uint32_t h2 = hashU32(h), h3 = hashU32(h2);
                float fx = (float)cx + 0.5f + (hashToFloat(h) - 0.5f) * jitter;
                float fy = (float)cy + 0.5f + (hashToFloat(h2) - 0.5f) * jitter;
                float fz = (float)cz + 0.5f + (hashToFloat(h3) - 0.5f) * jitter;
                float d = (fx - x) * (fx - x) + (fy - y) * (fy - y) + (fz - z) * (fz - z);
                if (d < d1) { d2 = d1; d1 = d; r.id = h; r.nearest = Vec3(fx, fy, fz); }
                else if (d < d2) d2 = d;
            }
    r.f1 = std::sqrt(d1);
    r.f2 = std::sqrt(d2);
    return r;
}

bool parseNoiseBasis(std::string_view s, NoiseBasis& out) {
    if (s == "perlin") out = NoiseBasis::Perlin;
    else if (s == "value") out = NoiseBasis::Value;
    else if (s == "worley_f1" || s == "worley") out = NoiseBasis::WorleyF1;
    else if (s == "worley_f2") out = NoiseBasis::WorleyF2;
    else if (s == "worley_f2f1" || s == "cracks") out = NoiseBasis::WorleyF2F1;
    else if (s == "cell") out = NoiseBasis::Cell;
    else return false;
    return true;
}

bool parseFractalMode(std::string_view s, FractalMode& out) {
    if (s == "fbm") out = FractalMode::FBM;
    else if (s == "turbulence") out = FractalMode::Turbulence;
    else if (s == "ridged") out = FractalMode::Ridged;
    else if (s == "billow") out = FractalMode::Billow;
    else return false;
    return true;
}

namespace {

// One octave. Signed bases return [-1,1]; Worley/Cell return [0,1].
inline float basis3(NoiseBasis b, Vec3 p, const int period[3], uint32_t seed, float jitter) {
    switch (b) {
        case NoiseBasis::Perlin: return perlin3(p.x, p.y, p.z, period[0], period[1], period[2], seed);
        case NoiseBasis::Value: return value3(p.x, p.y, p.z, period[0], period[1], period[2], seed);
        case NoiseBasis::WorleyF1: return saturate(worley3(p.x, p.y, p.z, period[0], period[1], period[2], seed, jitter).f1);
        case NoiseBasis::WorleyF2: return saturate(worley3(p.x, p.y, p.z, period[0], period[1], period[2], seed, jitter).f2 * 0.8f);
        case NoiseBasis::WorleyF2F1: {
            WorleyResult w = worley3(p.x, p.y, p.z, period[0], period[1], period[2], seed, jitter);
            return saturate(w.f2 - w.f1);
        }
        default: return hashToFloat(hashU32(worley3(p.x, p.y, p.z, period[0], period[1], period[2], seed, jitter).id));
    }
}

inline bool isSigned(NoiseBasis b) { return b == NoiseBasis::Perlin || b == NoiseBasis::Value; }

} // namespace

float fractalNoise3(const NoiseParams& np, Vec3 p) {
    const bool periodic = np.period[0] > 0 || np.period[1] > 0 || np.period[2] > 0;
    float lac = periodic ? std::max(1.0f, std::round(np.lacunarity)) : np.lacunarity;
    int period[3] = {np.period[0], np.period[1], np.period[2]};
    int octaves = clampT(np.octaves, 1, 16);
    float amp = 1.0f, sum = 0.0f, norm = 0.0f, freq = 1.0f;
    const bool sgn = isSigned(np.basis);
    float ridgeWeight = 1.0f;
    for (int o = 0; o < octaves; ++o) {
        float n = basis3(np.basis, p * freq, period, np.seed + (uint32_t)o * 1013u, np.jitter);
        float s = sgn ? n : n * 2.0f - 1.0f; // signed view
        switch (np.fractal) {
            case FractalMode::FBM: sum += (sgn ? n * 0.5f + 0.5f : n) * amp; break;
            case FractalMode::Turbulence: sum += std::abs(s) * amp; break;
            case FractalMode::Billow: sum += (std::abs(s) * 2.0f - 1.0f) * 0.5f * amp + 0.5f * amp; break;
            case FractalMode::Ridged: {
                float r = 1.0f - std::abs(s);
                r = r * r * ridgeWeight;
                ridgeWeight = saturate(r * 2.0f);
                sum += r * amp;
                break;
            }
        }
        norm += amp;
        amp *= np.gain;
        freq *= lac;
        for (int& pr : period)
            if (pr > 0) pr = (int)((float)pr * lac);
    }
    return norm > 0 ? sum / norm : 0.0f;
}

Vec3 fractalNoise3v(const NoiseParams& np, Vec3 p) {
    NoiseParams a = np, b = np, c = np;
    b.seed = np.seed + 7919u;
    c.seed = np.seed + 104729u;
    return {fractalNoise3(a, p) * 2.0f - 1.0f, fractalNoise3(b, p) * 2.0f - 1.0f, fractalNoise3(c, p) * 2.0f - 1.0f};
}

Vec3 curlNoise3(const NoiseParams& np, Vec3 p) {
    const float e = 1e-2f;
    Vec3 dx(e, 0, 0), dy(0, e, 0), dz(0, 0, e);
    Vec3 px0 = fractalNoise3v(np, p - dx), px1 = fractalNoise3v(np, p + dx);
    Vec3 py0 = fractalNoise3v(np, p - dy), py1 = fractalNoise3v(np, p + dy);
    Vec3 pz0 = fractalNoise3v(np, p - dz), pz1 = fractalNoise3v(np, p + dz);
    float inv = 1.0f / (2.0f * e);
    // curl = (dPz/dy - dPy/dz, dPx/dz - dPz/dx, dPy/dx - dPx/dy)
    return {((py1.z - py0.z) - (pz1.y - pz0.y)) * inv, ((pz1.x - pz0.x) - (px1.z - px0.z)) * inv,
            ((px1.y - px0.y) - (py1.x - py0.x)) * inv};
}

} // namespace vfx

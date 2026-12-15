// Shared helpers of the GPU renderer tests: scenes, CPU-vs-GPU image comparison, backend scoping.
#pragma once
#include "test_util.h"

#include "render/render.h"

#include <cmath>
#include <cstring>
#include <random>
#include <sstream>
#include <string>

namespace gputest {

using namespace vfx;

// Image difference metrics (docs/spec/18-gpu-renderer.md §3).
struct Diff {
    double mad = 0;        // mean absolute difference over all RGBA values
    double coverage = 1;   // fraction of pixels whose (alpha > 0.5) agrees
    double big = 0;        // fraction of pixels with any channel differing by more than 0.1
    double maxAbs = 0;
    bool sameSize = true;
    std::string str() const {
        std::ostringstream s;
        s << "MAD " << mad << ", coverage agreement " << coverage * 100 << "%, big-difference pixels " << big * 100 << "%, max " << maxAbs;
        return s.str();
    }
};

inline Diff compare(const Image& a, const Image& b) {
    Diff d;
    if (a.width != b.width || a.height != b.height) {
        d.sameSize = false;
        d.mad = 1e9;
        d.coverage = 0;
        return d;
    }
    const size_t n = a.pixelCount();
    double sum = 0;
    size_t agree = 0, big = 0;
    for (size_t i = 0; i < n; ++i) {
        float m = 0;
        for (int c = 0; c < 4; ++c) {
            float va = a.data[i * 4 + c], vb = b.data[i * 4 + c];
            float e = (std::isfinite(va) && std::isfinite(vb)) ? std::abs(va - vb) : 1.0f;
            sum += e;
            m = std::max(m, e);
        }
        d.maxAbs = std::max(d.maxAbs, (double)m);
        if (m > 0.1f) ++big;
        if ((a.data[i * 4 + 3] > 0.5f) == (b.data[i * 4 + 3] > 0.5f)) ++agree;
    }
    d.mad = sum / (double)(n * 4);
    d.coverage = (double)agree / (double)n;
    d.big = (double)big / (double)n;
    return d;
}

inline bool sameBits(const Image& a, const Image& b) {
    return a.width == b.width && a.height == b.height && a.data.size() == b.data.size() &&
           std::memcmp(a.data.data(), b.data.data(), a.data.size() * sizeof(float)) == 0;
}

// Sets the process-wide backend for the lifetime of the scope (tests must not leak the preference).
struct BackendScope {
    RenderBackend prev;
    explicit BackendScope(RenderBackend b) : prev(renderBackend()) { setRenderBackend(b); }
    ~BackendScope() { setRenderBackend(prev); }
};

inline std::shared_ptr<Image> gpuGeometry(const Geometry& g, const GeoRenderOptions& o, std::string* reason = nullptr) {
    BackendScope s(RenderBackend::Gpu);
    auto img = renderGeometry(g, o);
    if (reason) *reason = renderFallbackReason();
    return img;
}
inline std::shared_ptr<Image> gpuVolume(const Volume& v, const VolumeRenderOptions& o, std::string* reason = nullptr) {
    BackendScope s(RenderBackend::Gpu);
    auto img = renderVolume(v, o);
    if (reason) *reason = renderFallbackReason();
    return img;
}

// ------------------------------------------------------------------------------------------------ scenes
inline void addQuad(Geometry& g, Vec3 c, Vec3 ax, Vec3 ay, Vec3 color, float alpha) {
    const int base = g.addPoints(4);
    const Vec3 p[4] = {c - ax - ay, c + ax - ay, c + ax + ay, c - ax + ay};
    const Vec2 uvs[4] = {{0, 1}, {1, 1}, {1, 0}, {0, 0}};
    Attribute& cd = g.points.addFloat("Cd", 3, 1.0f);
    Attribute& al = g.points.addFloat("Alpha", 1, 1.0f);
    Attribute& uv = g.points.addFloat("uv", 2);
    for (int i = 0; i < 4; ++i) {
        g.setP(base + i, p[i]);
        cd.setVec3(base + i, color);
        al.setFloat(base + i, alpha);
        uv.setVec2(base + i, uvs[i]);
    }
    g.addQuad(base, base + 1, base + 2, base + 3);
}

// Torus (quads) with a colour gradient and uv.
inline Geometry torus(int rows = 24, int cols = 48, float R = 1.0f, float r = 0.35f) {
    Geometry g;
    const int base = g.addPoints((size_t)rows * cols);
    Attribute& cd = g.points.addFloat("Cd", 3, 1.0f);
    Attribute& uv = g.points.addFloat("uv", 2);
    for (int i = 0; i < cols; ++i)
        for (int j = 0; j < rows; ++j) {
            const float u = (float)i / cols * 6.2831853f, v = (float)j / rows * 6.2831853f;
            const Vec3 p((R + r * std::cos(v)) * std::cos(u), r * std::sin(v), (R + r * std::cos(v)) * std::sin(u));
            const int k = base + i * rows + j;
            g.setP(k, p);
            cd.setVec3(k, Vec3(0.5f + 0.5f * std::cos(u), 0.5f + 0.5f * std::sin(v), 0.7f));
            uv.setVec2(k, Vec2((float)i / cols * 2, (float)j / rows));
        }
    for (int i = 0; i < cols; ++i)
        for (int j = 0; j < rows; ++j) {
            const int a = base + i * rows + j, b = base + ((i + 1) % cols) * rows + j;
            const int c = base + ((i + 1) % cols) * rows + (j + 1) % rows, d = base + i * rows + (j + 1) % rows;
            g.addQuad(a, d, c, b);
        }
    return g;
}

// Loose points with pscale / Cd / Alpha in a box.
inline Geometry particles(int n, uint32_t seed = 1, float size = 0.06f) {
    Geometry g;
    std::mt19937 rng(seed);
    std::uniform_real_distribution<float> U(-1.0f, 1.0f), U01(0.0f, 1.0f);
    const int base = g.addPoints((size_t)n);
    Attribute& cd = g.points.addFloat("Cd", 3, 1.0f);
    Attribute& al = g.points.addFloat("Alpha", 1, 1.0f);
    Attribute& ps = g.points.addFloat("pscale", 1, 0.05f);
    for (int i = 0; i < n; ++i) {
        g.setP(base + i, Vec3(U(rng), U(rng) * 0.7f, U(rng)));
        cd.setVec3(base + i, Vec3(U01(rng), U01(rng), U01(rng)));
        al.setFloat(base + i, 0.3f + 0.7f * U01(rng));
        ps.setFloat(base + i, size * (0.3f + U01(rng)));
    }
    return g;
}

// Open polylines (a helix and zig-zags) with Cd and width.
inline Geometry polylines() {
    Geometry g;
    Attribute& cd = g.points.addFloat("Cd", 3, 1.0f);
    Attribute& wd = g.points.addFloat("width", 1, 1.0f);
    for (int l = 0; l < 4; ++l) {
        const int n = 60;
        const int base = g.addPoints(n);
        std::vector<int> idx;
        for (int i = 0; i < n; ++i) {
            const float t = (float)i / (n - 1);
            const float a = t * 12.0f + l * 1.3f;
            g.setP(base + i, Vec3(std::cos(a) * (0.3f + 0.2f * l), t * 2.0f - 1.0f, std::sin(a) * (0.3f + 0.2f * l)));
            cd.setVec3(base + i, Vec3(t, 1.0f - t, 0.3f * l));
            wd.setFloat(base + i, 0.5f + 2.0f * t);
            idx.push_back(base + i);
        }
        g.addPrim(idx, false);
    }
    return g;
}

inline std::shared_ptr<Image> checkerTexture(int n = 16) {
    auto img = std::make_shared<Image>(n, n);
    for (int y = 0; y < n; ++y)
        for (int x = 0; x < n; ++x) {
            const bool odd = ((x / 2 + y / 2) & 1) != 0;
            img->set(x, y, odd ? Vec4(1.0f, 0.8f, 0.2f, 1.0f) : Vec4(0.1f, 0.3f, 0.9f, 0.6f));
        }
    return img;
}

inline Volume sphereVolume(int n = 32, float value = 1.0f) {
    Volume v(n, n, n, 1, Vec3(-1), Vec3(1));
    for (int z = 0; z < n; ++z)
        for (int y = 0; y < n; ++y)
            for (int x = 0; x < n; ++x) v.data[v.index(x, y, z)] = length(v.cellCenter(x, y, z)) < 0.8f ? value : 0.0f;
    return v;
}

// Smooth, billowy density (and a matching temperature when `temperature` is true).
inline Volume plumeVolume(int n, bool temperature = false, Vec3 offset = Vec3(0)) {
    Volume v(n, n + n / 4, n, 1, Vec3(-1, 0, -1) + offset, Vec3(1, 2.5f, 1) + offset);
    for (int z = 0; z < v.nz; ++z)
        for (int y = 0; y < v.ny; ++y)
            for (int x = 0; x < v.nx; ++x) {
                const Vec3 p = v.cellCenter(x, y, z) - offset;
                const float r = std::sqrt(p.x * p.x + p.z * p.z);
                const float wdt = 0.55f - 0.12f * p.y + 0.12f * std::sin(p.y * 6.0f + p.x * 3.0f);
                float d = std::max(0.0f, 1.0f - r / std::max(wdt, 0.05f));
                d *= 0.6f + 0.4f * std::sin(p.x * 9 + p.z * 7 + p.y * 5);
                d = std::max(0.0f, d) * 1.6f;
                v.data[v.index(x, y, z)] = temperature ? std::max(0.0f, d * (1.3f - p.y * 0.55f)) : d;
            }
    return v;
}

} // namespace gputest

// Helpers shared by the decal texture generators img.cracks / img.splatter / img.scorch.
// Spec: docs/spec/24-decals.md §3. Everything here is header-only, deterministic (hash based) and
// optionally periodic (tileable).
#pragma once
#include "core/hash.h"
#include "core/math.h"
#include "core/noise.h"

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdint>

namespace vfx {
namespace decalgen {

// ---- periodic fractal noise

// Fractal Perlin noise in roughly [-1, 1]. px / py > 0 make it repeat every px / py units (0 = not periodic).
inline float fbm2(float x, float y, int px, int py, int octaves, uint32_t seed) {
    float sum = 0, amp = 1, norm = 0;
    int f = 1;
    for (int o = 0; o < octaves; ++o) {
        sum += amp * perlin2(x * (float)f, y * (float)f, px * f, py * f, seed + (uint32_t)o * 1013u);
        norm += amp;
        amp *= 0.5f;
        f *= 2;
    }
    return norm > 0 ? sum / norm * 1.6f : 0.0f; // perlin2 rarely exceeds +-0.6; stretch to about +-1
}
// 1D fractal noise along x, repeating every `period` units (period >= 1).
inline float fbm1(float x, int period, int octaves, uint32_t seed) { return fbm2(x, 0.37f, period, 0, octaves, seed); }

// ---- Voronoi edges (Quilez two-pass)

struct VoronoiEdge {
    float dist = 1e30f;   // distance (lattice units) from the point to the nearest kept cell border
    Vec2 normal{1, 0};    // unit normal of that border (lattice space), pointing from the cell into the neighbour
    uint32_t edgeId = 0;  // hash of the unordered cell pair of that border
    uint32_t cellId = 0;  // hash of the cell the point lies in
    bool found = false;   // false when no kept border was in reach
};

inline int wrapCell(int c, int period) { return period > 0 ? wrapi(c, period) : c; }
inline uint32_t voronoiCellHash(int cx, int cy, int px, int py, uint32_t seed) { return hash2(wrapCell(cx, px), wrapCell(cy, py), seed); }
inline Vec2 voronoiFeature(int cx, int cy, uint32_t h, float jitter) {
    return Vec2((float)cx + 0.5f + (hashToFloat(h) - 0.5f) * jitter, (float)cy + 0.5f + (hashToFloat(hashU32(h)) - 0.5f) * jitter);
}

// Distance to the nearest border of the Voronoi cell containing q. Feature point of cell (i, j) =
// (i, j) + 0.5 + jitter * (hash - 0.5); cell indices are wrapped by (px, py) when positive, so the
// pattern tiles. Rows with an index below `minRow` have no feature point (used by the polar domain).
// `keep(edgeId, featureDelta)` decides whether a border exists (featureDelta = neighbour feature -
// own feature); a dropped border is simply not a candidate, so the distance comes from the next kept one.
template <class Keep>
inline VoronoiEdge voronoiEdge(Vec2 q, int px, int py, uint32_t seed, float jitter, int minRow, Keep&& keep) {
    const int ix = (int)std::floor(q.x), iy = (int)std::floor(q.y);
    // Pass 1: nearest feature point.
    float best = 1e30f;
    int bx = ix, by = iy;
    Vec2 bf(0, 0);
    uint32_t bh = 0;
    for (int dy = -1; dy <= 1; ++dy)
        for (int dx = -1; dx <= 1; ++dx) {
            const int cx = ix + dx, cy = iy + dy;
            if (cy < minRow) continue;
            const uint32_t h = voronoiCellHash(cx, cy, px, py, seed);
            const Vec2 f = voronoiFeature(cx, cy, h, jitter);
            const Vec2 r = f - q;
            const float d = dot(r, r);
            if (d < best) { best = d; bx = cx; by = cy; bf = f; bh = h; }
        }
    VoronoiEdge e;
    e.cellId = bh;
    if (best >= 1e29f) return e;
    // Pass 2: distance to the bisector of every neighbour around the nearest cell.
    const Vec2 mr = bf - q;
    for (int dy = -2; dy <= 2; ++dy)
        for (int dx = -2; dx <= 2; ++dx) {
            const int cx = bx + dx, cy = by + dy;
            if (cy < minRow || (dx == 0 && dy == 0)) continue;
            const uint32_t h = voronoiCellHash(cx, cy, px, py, seed);
            const Vec2 f = voronoiFeature(cx, cy, h, jitter);
            const Vec2 r = f - q;
            const Vec2 diff = r - mr;
            if (dot(diff, diff) < 1e-10f) continue;
            const uint32_t eid = hashCombine(std::min(bh, h), std::max(bh, h));
            if (!keep(eid, diff)) continue;
            const Vec2 n = normalize(diff);
            const float d = dot((mr + r) * 0.5f, n);
            if (d < e.dist) { e.dist = d; e.normal = n; e.edgeId = eid; e.found = true; }
        }
    if (e.dist < 0) e.dist = 0;
    return e;
}

// ---- anti-aliased line / disc coverage

// Coverage of a pixel at distance d (px) from the centre line of a stroke w px wide, with an edge ramp
// of +-s px. Thin strokes (w < 2s) fade in intensity instead of staying half covered, so the coverage
// goes to 0 as w -> 0.
inline float strokeCoverage(float d, float w, float s) {
    if (!(w > 0)) return 0.0f;
    if (s <= 1e-6f) return d <= 0.5f * w ? 1.0f : 0.0f;
    const float c = 1.0f - smoothstep(0.5f * w - s, 0.5f * w + s, d);
    return c * std::min(1.0f, w / (2.0f * s));
}

// ---- stamp helpers (coordinates in units of the shorter image side S, origin top-left)

// Distance from `c` along the unit direction `dir` to the border of the rectangle [0, wS] x [0, hS].
inline float reachToBorder(Vec2 c, Vec2 dir, float wS, float hS) {
    float t = 1e30f;
    if (dir.x > 1e-9f) t = std::min(t, (wS - c.x) / dir.x);
    if (dir.x < -1e-9f) t = std::min(t, -c.x / dir.x);
    if (dir.y > 1e-9f) t = std::min(t, (hS - c.y) / dir.y);
    if (dir.y < -1e-9f) t = std::min(t, -c.y / dir.y);
    return std::max(0.0f, t);
}
// Polynomial smooth minimum (k = blend width).
inline float smin(float a, float b, float k) {
    if (k <= 0) return std::min(a, b);
    const float h = saturate(0.5f + 0.5f * (b - a) / k);
    return lerp(b, a, h) - k * h * (1.0f - h);
}

// ---- 2D signed distances

inline float sdCircle(Vec2 p, Vec2 c, float r) { return length(p - c) - r; }
// Capsule from a (radius ra) to b (radius rb), Quilez "uneven capsule". Requires |b - a| > |ra - rb|.
inline float sdUnevenCapsule(Vec2 p, Vec2 a, Vec2 b, float ra, float rb) {
    p = p - a;
    const Vec2 pb = b - a;
    const float h = dot(pb, pb);
    const float diffR = ra - rb;
    if (h <= diffR * diffR + 1e-12f) return std::min(length(p) - ra, length(p - pb) - rb);
    Vec2 q = Vec2(dot(p, Vec2(pb.y, -pb.x)), dot(p, pb)) / h;
    q.x = std::abs(q.x);
    const Vec2 c(std::sqrt(h - diffR * diffR), diffR);
    const float k = c.x * q.y - c.y * q.x;
    const float m = dot(c, q);
    const float n = dot(q, q);
    if (k < 0.0f) return std::sqrt(h * n) - ra;
    if (k > c.x) return std::sqrt(h * (n + 1.0f - 2.0f * q.y)) - rb;
    return m - ra;
}

// ---- exponential smooth union: d = -k ln sum exp(-d_i / k), as a stable log-sum-exp around the running
// minimum m: d = m - k ln sum exp(-(d_i - m) / k), so a tiny k cannot overflow the exponent (no clamp that
// flattens the inside). Deterministic for a fixed accumulation order (elements in index order per pixel).
struct ExpSmin {
    double m = 0, s = 0; // running minimum distance and sum of exp(-(d_i - m) / k); s = 0 = empty
    void add(float d, float k) {
        const double dd = d, kk = k;
        if (s == 0) {
            m = dd;
            s = 1;
        } else if (dd < m) {
            s = s * std::exp(-(m - dd) / kk) + 1.0;
            m = dd;
        } else {
            s += std::exp(-(dd - m) / kk);
        }
    }
    float resolve(float k) const { return s > 0 ? (float)(m - (double)k * std::log(s)) : 1e30f; }
};

} // namespace decalgen
} // namespace vfx

// Shared helpers for volume nodes: the common resolution/size/center parameters, grid construction,
// parallel voxel loops, type checks, finite differences and sampling. Spec: docs/spec/08-nodes-sim-volume.md
#pragma once
#include "core/node.h"
#include "core/parallel.h"

#include <cmath>
#include <string>

namespace vfx {
namespace volnode {

constexpr int kMaxRes = 256;

// The three common parameters of every volume generator.
inline std::vector<ParamDef> gridParams() {
    return {
        P::Int("resolution", 32).hardRange(1, kMaxRes).tip("Number of cells along the longest axis of size (max 256). The other axes get proportionally fewer cells (at least 1)."),
        P::Vec3("size", 2, 2, 2).range(0.01, 20).tip("Size of the volume box in metres (x, y, z)."),
        P::Vec3("center", 0, 0, 0).range(-10, 10).tip("Centre of the volume box in world space (metres, Y-up)."),
    };
}

// Appends `extra` to `base` (helper to build parameter lists).
inline std::vector<ParamDef> withParams(std::vector<ParamDef> base, std::initializer_list<ParamDef> extra) {
    for (const ParamDef& p : extra) base.push_back(p);
    return base;
}

// Cell counts for a box: `res` cells along the longest axis, the others proportional (>= 1).
inline void gridDims(int res, Vec3 size, int out[3]) {
    res = clampT(res, 1, kMaxRes);
    const float smax = std::max(size.x, std::max(size.y, size.z));
    for (int a = 0; a < 3; ++a) {
        const float r = smax > 0 ? (float)res * size[a] / smax : 1.0f;
        out[a] = clampT((int)std::lround(r), 1, kMaxRes);
    }
}

// Sanitised box size: absolute values, at least 0.1 mm, NaN-safe.
inline Vec3 safeSize(Vec3 s) {
    for (int a = 0; a < 3; ++a) {
        float v = std::abs(s[a]);
        s[a] = (v == v && v > 1e-4f) ? std::min(v, 1e6f) : 1e-4f;
    }
    return s;
}

inline std::shared_ptr<Volume> newGrid(int res, Vec3 size, Vec3 center, int components) {
    size = safeSize(size);
    int n[3];
    gridDims(res, size, n);
    return std::make_shared<Volume>(n[0], n[1], n[2], components, center - size * 0.5f, center + size * 0.5f);
}

// New zero grid from the common parameters of the cooking node.
inline std::shared_ptr<Volume> newGrid(CookContext& ctx, int components) {
    auto v = newGrid(ctx.i("resolution"), ctx.v3("size"), ctx.v3("center"), components);
    v->name = components == 3 ? "vel" : "density";
    return v;
}

// New zero grid with the same layout as `src`.
inline std::shared_ptr<Volume> gridLike(const Volume& src, int components) {
    auto v = std::make_shared<Volume>(src.nx, src.ny, src.nz, components, src.bmin, src.bmax);
    v->name = components == 3 ? "vel" : "density";
    return v;
}

// Calls fn(x, y, z) for every voxel, parallel over z-slices (each voxel is visited exactly once).
template <class F> inline void forEachVoxel(const Volume& v, F&& fn) {
    if (v.empty()) return;
    parallelFor(0, v.nz, 1, [&](int64_t z0, int64_t z1) {
        for (int z = (int)z0; z < (int)z1; ++z)
            for (int y = 0; y < v.ny; ++y)
                for (int x = 0; x < v.nx; ++x) fn(x, y, z);
    });
}

// Stores fn(x, y, z, P) -> Vec3 into every voxel (scalar volumes keep .x).
template <class F> inline void fillVoxels(Volume& v, F&& fn) {
    forEachVoxel(v, [&](int x, int y, int z) { v.setVector(x, y, z, fn(x, y, z, v.cellCenter(x, y, z))); });
}

inline void requireVector(const CookContext& ctx, const VolumePtr& v, const std::string& what = "input volume") {
    if (v && !v->empty() && v->components != 3)
        ctx.fail(what + " is a scalar volume but a vector volume is required (e.g. vol.curlnoise, vol.vortex, or vol.uniform with type=vector)");
}
inline void requireScalar(const CookContext& ctx, const VolumePtr& v, const std::string& what = "input volume") {
    if (v && !v->empty() && v->components != 1)
        ctx.fail(what + " is a vector volume but a scalar volume is required (use vol.math operation=length to convert)");
}

// Derivative of the voxel value along `axis` (world units): central differences inside, one-sided
// at the boundary, zero when the axis has a single cell.
inline Vec3 derivative(const Volume& v, int x, int y, int z, int axis) {
    const int n = axis == 0 ? v.nx : axis == 1 ? v.ny : v.nz;
    if (n < 2) return Vec3(0);
    int i = axis == 0 ? x : axis == 1 ? y : z;
    const int i0 = std::max(i - 1, 0), i1 = std::min(i + 1, n - 1);
    auto at = [&](int k) { return axis == 0 ? v.vector(k, y, z) : axis == 1 ? v.vector(x, k, z) : v.vector(x, y, k); };
    const float h = v.cellSize()[axis] * (float)(i1 - i0);
    return (at(i1) - at(i0)) / h;
}

inline bool insideBounds(const Volume& v, Vec3 p) {
    return p.x >= v.bmin.x && p.x <= v.bmax.x && p.y >= v.bmin.y && p.y <= v.bmax.y && p.z >= v.bmin.z && p.z <= v.bmax.z;
}

// Trilinear sample that is zero outside the volume bounds (edge-clamped inside the outer half cell).
inline Vec3 sampleOrZero(const Volume& v, Vec3 p) { return insideBounds(v, p) ? v.sampleVector(p) : Vec3(0); }

// Lattice mapping for noise over a grid. Non-tileable: q = P * frequency + offset. Tileable: each
// axis gets an integer number of noise periods across the box so opposite faces match.
struct NoiseLattice {
    Vec3 scale, origin, offset;
    int period[3] = {0, 0, 0};
    Vec3 map(Vec3 p) const { return (p - origin) * scale + offset; }
};
inline NoiseLattice noiseLattice(const Volume& v, float frequency, Vec3 offset, bool tileable) {
    NoiseLattice l;
    l.offset = offset;
    frequency = std::isfinite(frequency) ? clampT(frequency, 0.0f, 1e4f) : 0.0f;
    if (!tileable) {
        l.scale = Vec3(frequency);
        return l;
    }
    l.origin = v.bmin;
    const Vec3 size = v.bmax - v.bmin;
    for (int a = 0; a < 3; ++a) {
        const int per = clampT((int)std::lround(frequency * size[a]), 1, 1 << 20);
        l.period[a] = per;
        l.scale[a] = size[a] > 0 ? (float)per / size[a] : 0.0f;
    }
    return l;
}

// Largest absolute lattice coordinate the noise is sampled at over the grid (for limitNoise).
inline double latticeExtent(const Volume& v, const NoiseLattice& l) {
    double m = 0;
    for (int a = 0; a < 3; ++a) {
        const double span = std::max(std::abs((double)v.bmin[a] - l.origin[a]), std::abs((double)v.bmax[a] - l.origin[a]));
        m = std::max(m, span * std::abs((double)l.scale[a]) + std::abs((double)l.offset[a]));
    }
    return m + 1.0; // finite-difference steps of the curl
}

// Encodes a vector as a colour (RG(B) = 0.5 + 0.5 v), the project-wide vector image convention.
inline Vec3 encodeVector(Vec3 v) { return v * 0.5f + Vec3(0.5f); }

} // namespace volnode
} // namespace vfx

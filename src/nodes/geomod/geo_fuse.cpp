// geo.fuse — merge points closer than a distance and remove degenerate primitives. Spec: docs/spec/06-nodes-geometry.md
#include "nodes/geomod/geomod_util.h"

#include <cmath>
#include <numeric>
#include <unordered_map>

namespace vfx {
namespace {

int findRoot(std::vector<int>& parent, int x) {
    while (parent[x] != x) { parent[x] = parent[parent[x]]; x = parent[x]; }
    return x;
}

void cookFuse(CookContext& ctx) {
    GeometryPtr in = ctx.geo(0);
    const float dist = std::max(0.0f, ctx.f("distance"));
    const size_t n = in->pointCount();
    if (n == 0) { ctx.setOutput(in); return; }

    // Spatial hash with cell size = distance; candidates are in the 27 neighbouring cells.
    const double cell = std::max((double)dist, 1e-6);
    auto cellOf = [&](Vec3 p, int k) { return (int64_t)std::clamp(std::floor((double)p[k] / cell), -1e15, 1e15); };
    auto cellKey = [](int64_t x, int64_t y, int64_t z) {
        return ((uint64_t)x * 73856093ull) ^ ((uint64_t)y * 19349663ull) ^ ((uint64_t)z * 83492791ull);
    };
    std::unordered_map<uint64_t, std::vector<int>> grid;
    for (size_t i = 0; i < n; ++i) {
        const Vec3 p = in->P(i);
        grid[cellKey(cellOf(p, 0), cellOf(p, 1), cellOf(p, 2))].push_back((int)i);
    }
    std::vector<int> parent(n);
    std::iota(parent.begin(), parent.end(), 0);
    const float d2 = dist * dist;
    for (size_t i = 0; i < n; ++i) {
        const Vec3 p = in->P(i);
        const int64_t cx = cellOf(p, 0), cy = cellOf(p, 1), cz = cellOf(p, 2);
        for (int64_t dx = -1; dx <= 1; ++dx)
            for (int64_t dy = -1; dy <= 1; ++dy)
                for (int64_t dz = -1; dz <= 1; ++dz) {
                    auto it = grid.find(cellKey(cx + dx, cy + dy, cz + dz));
                    if (it == grid.end()) continue;
                    for (int j : it->second) {
                        if (j <= (int)i || length2(in->P((size_t)j) - p) > d2) continue;
                        const int a = findRoot(parent, (int)i), b = findRoot(parent, j);
                        if (a != b) parent[std::max(a, b)] = std::min(a, b); // lowest index is the root
                    }
                }
    }
    // Clusters in order of their lowest point index; fused attributes are averaged (ints: first member).
    std::vector<int> clusterOf(n, -1);
    std::vector<std::vector<int>> members;
    for (size_t i = 0; i < n; ++i) {
        const int r = findRoot(parent, (int)i);
        if (clusterOf[(size_t)r] < 0) { clusterOf[(size_t)r] = (int)members.size(); members.emplace_back(); }
        clusterOf[i] = clusterOf[(size_t)r];
        members[(size_t)clusterOf[i]].push_back((int)i);
    }
    geomod::GeoBuilder bld(*in);
    std::vector<float> w;
    for (const auto& m : members) {
        w.assign(m.size(), 1.0f / (float)m.size());
        bld.addPoint(m, w);
    }
    // Rebuild primitives, dropping consecutive duplicate corners and degenerate results.
    std::vector<int> pts, verts;
    for (size_t r = 0; r < in->primCount(); ++r) {
        pts.clear();
        verts.clear();
        const int s = in->primVertexStart(r), c = in->primVertexCount(r);
        for (int k = 0; k < c; ++k) {
            const int p = clusterOf[(size_t)in->vertexPoint[s + k]];
            if (!pts.empty() && pts.back() == p) continue;
            pts.push_back(p);
            verts.push_back(s + k);
        }
        const bool closed = in->primClosed[r];
        if (closed)
            while (pts.size() > 1 && pts.back() == pts.front()) { pts.pop_back(); verts.pop_back(); }
        if ((closed && pts.size() < 3) || (!closed && pts.size() < 2)) continue;
        const int v0 = bld.addPrim(pts, closed, (int)r);
        for (size_t k = 0; k < verts.size(); ++k) bld.setVertex(v0 + (int)k, verts[k]);
    }
    geomod::normalizeNormals(*bld.out);
    if (in->primCount() > 0 && bld.out->primCount() > 0) bld.out->removeUnusedPoints();
    ctx.setOutput(bld.out);
}

NodeTypeDef makeFuse() {
    NodeTypeDef d;
    d.name = "geo.fuse";
    d.label = "Fuse";
    d.category = "Geometry/Topology";
    d.description = "Merge points that lie within `distance` of each other (position and float attributes averaged), then "
                    "remove repeated corners and degenerate polygons. Use it to weld seams between merged pieces.";
    d.inputs = {geoIn()};
    d.outputs = {geoOut()};
    d.params = {
        P::Float("distance", 0.001).minHard(0).range(0, 0.1).tip("Points closer than this (metres) are fused into one."),
    };
    d.cook = cookFuse;
    return d;
}
VFX_REGISTER_NODE(makeFuse);

} // namespace
} // namespace vfx

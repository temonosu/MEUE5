// Mesh -> distance field (exact narrow band + closest-triangle propagation, winding-number sign) and
// small shared helpers of the liquid module. Spec: docs/spec/20-liquids.md §3 (vol.frommesh).
#include "nodes/liquid/liquid_common.h"

#include "core/parallel.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace vfx::liquid {

TriMesh trianglesOf(const Geometry& g) {
    TriMesh m;
    m.v.resize(g.pointCount());
    for (size_t i = 0; i < g.pointCount(); ++i) m.v[i] = g.P(i);
    std::vector<int32_t> tv;
    g.triangleVertices(tv);
    m.t.reserve(tv.size() / 3);
    for (size_t k = 0; k + 2 < tv.size(); k += 3) {
        std::array<int, 3> t = {g.vertexPoint[(size_t)tv[k]], g.vertexPoint[(size_t)tv[k + 1]], g.vertexPoint[(size_t)tv[k + 2]]};
        bool finite = true;
        for (int c = 0; c < 3; ++c) {
            const Vec3 p = m.v[(size_t)t[c]];
            finite = finite && std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z);
        }
        if (finite) m.t.push_back(t);
    }
    return m;
}

std::shared_ptr<Volume> cubicGridVoxel(Vec3 lo, Vec3 hi, float voxel, int components) {
    const Vec3 size = vmax(hi - lo, Vec3(0));
    const float h = std::max(voxel, 1e-6f);
    int n[3];
    for (int a = 0; a < 3; ++a) n[a] = std::max(1, (int)std::ceil(size[a] / h - 1e-4f));
    const Vec3 c = (lo + hi) * 0.5f;
    const Vec3 half(n[0] * h * 0.5f, n[1] * h * 0.5f, n[2] * h * 0.5f);
    return std::make_shared<Volume>(n[0], n[1], n[2], components, c - half, c + half);
}

std::shared_ptr<Volume> cubicGrid(Vec3 lo, Vec3 hi, int resolution, int components) {
    const Vec3 size = vmax(hi - lo, Vec3(0));
    const float longest = std::max(std::max(size.x, size.y), std::max(size.z, 1e-6f));
    return cubicGridVoxel(lo, hi, longest / (float)std::max(1, resolution), components);
}

double deterministicSum(int64_t n, const std::function<double(int64_t)>& term) {
    constexpr int64_t kChunk = 4096;
    const int64_t chunks = (n + kChunk - 1) / kChunk;
    if (chunks <= 0) return 0.0;
    std::vector<double> part((size_t)chunks, 0.0);
    parallelFor(0, chunks, 1, [&](int64_t c0, int64_t c1) {
        for (int64_t c = c0; c < c1; ++c) {
            double s = 0;
            const int64_t e = std::min(n, (c + 1) * kChunk);
            for (int64_t i = c * kChunk; i < e; ++i) s += term(i);
            part[(size_t)c] = s;
        }
    });
    double s = 0;
    for (double v : part) s += v;
    return s;
}

// Ericson, Real-Time Collision Detection 5.1.5.
float pointTriangleDistance2(Vec3 p, Vec3 a, Vec3 b, Vec3 c) {
    const Vec3 ab = b - a, ac = c - a, ap = p - a;
    const float d1 = dot(ab, ap), d2 = dot(ac, ap);
    if (d1 <= 0 && d2 <= 0) return length2(ap);
    const Vec3 bp = p - b;
    const float d3 = dot(ab, bp), d4 = dot(ac, bp);
    if (d3 >= 0 && d4 <= d3) return length2(bp);
    const float vc = d1 * d4 - d3 * d2;
    if (vc <= 0 && d1 >= 0 && d3 <= 0) {
        const float v = d1 / (d1 - d3);
        return length2(p - (a + ab * v));
    }
    const Vec3 cp = p - c;
    const float d5 = dot(ab, cp), d6 = dot(ac, cp);
    if (d6 >= 0 && d5 <= d6) return length2(cp);
    const float vb = d5 * d2 - d1 * d6;
    if (vb <= 0 && d2 >= 0 && d6 <= 0) {
        const float w = d2 / (d2 - d6);
        return length2(p - (a + ac * w));
    }
    const float va = d3 * d6 - d5 * d4;
    if (va <= 0 && (d4 - d3) >= 0 && (d5 - d6) >= 0) {
        const float w = (d4 - d3) / ((d4 - d3) + (d5 - d6));
        return length2(p - (b + (c - b) * w));
    }
    const float denom = 1.0f / (va + vb + vc);
    const float v = vb * denom, w = vc * denom;
    return length2(p - (a + ab * v + ac * w));
}

namespace {

struct P2 {
    double u, v;
};
// Orientation of q against the directed edge a->b, computed from a canonical endpoint order so that
// orient(b, a, q) == -orient(a, b, q) exactly (shared edges agree bit for bit).
double orientCanon(P2 a, P2 b, P2 q) {
    const bool swap = (b.u < a.u) || (b.u == a.u && b.v < a.v);
    if (swap) std::swap(a, b);
    const double o = (b.u - a.u) * (q.v - a.v) - (b.v - a.v) * (q.u - a.u);
    return swap ? -o : o;
}
// Tie rule for a point exactly on an edge: exactly one of the two directions a->b / b->a includes it.
bool edgeIncludes(double o, P2 a, P2 b) {
    if (o != 0) return o > 0;
    const double du = b.u - a.u, dv = b.v - a.v;
    return dv > 0 || (dv == 0 && du < 0);
}

struct Crossing {
    int ray;      // index along the inner axis b
    float coord;  // position along the ray axis a
    int sign;     // +1 / -1 (orientation of the triangle projected on the ray's plane)
    int tri;
};

} // namespace

bool meshToDistance(const TriMesh& mesh, Volume& vol, DistanceMode mode, float band, const std::function<bool()>& cancelled) {
    const int n[3] = {vol.nx, vol.ny, vol.nz};
    const size_t N = vol.voxelCount();
    vol.components = 1;
    vol.data.assign(N, 0.0f);
    if (N == 0) return true;
    const Vec3 cs = vol.cellSize();
    const Vec3 ext = vol.bmax - vol.bmin;
    const float farDist = band > 0 ? band : std::max(length(ext), 1e-6f) * 2.0f;
    if (mesh.empty()) {
        std::fill(vol.data.begin(), vol.data.end(), farDist);
        return true;
    }
    auto stop = [&]() { return cancelled && cancelled(); };
    auto centre = [&](int x, int y, int z) { return vol.cellCenter(x, y, z); };
    const size_t sx = 1, sy = (size_t)n[0], sz = (size_t)n[0] * n[1];
    const size_t stride[3] = {sx, sy, sz};

    std::vector<float> d2(N, std::numeric_limits<float>::infinity());
    std::vector<int> tri(N, -1);
    const size_t T = mesh.t.size();

    // Grid index range covered by a world interval (cell centres at bmin + (i + 0.5) * cs).
    auto idxLo = [&](float w, int a, int pad) { return clampT((int)std::floor((w - vol.bmin[a]) / cs[a] - 0.5f) - pad, 0, n[a] - 1); };
    auto idxHi = [&](float w, int a, int pad) { return clampT((int)std::ceil((w - vol.bmin[a]) / cs[a] - 0.5f) + pad, 0, n[a] - 1); };

    // ---- 1. exact distances in a band of kBand voxels around every triangle (per z slice, triangle order)
    constexpr int kBand = 2;
    {
        std::vector<std::vector<int>> slices((size_t)n[2]);
        for (size_t t = 0; t < T; ++t) {
            const auto& tr = mesh.t[t];
            const float zlo = std::min({mesh.v[(size_t)tr[0]].z, mesh.v[(size_t)tr[1]].z, mesh.v[(size_t)tr[2]].z});
            const float zhi = std::max({mesh.v[(size_t)tr[0]].z, mesh.v[(size_t)tr[1]].z, mesh.v[(size_t)tr[2]].z});
            if (zhi < vol.bmin.z - (kBand + 1) * cs.z || zlo > vol.bmax.z + (kBand + 1) * cs.z) continue;
            for (int z = idxLo(zlo, 2, kBand); z <= idxHi(zhi, 2, kBand); ++z) slices[(size_t)z].push_back((int)t);
        }
        parallelFor(0, n[2], 1, [&](int64_t z0, int64_t z1) {
            for (int z = (int)z0; z < (int)z1; ++z)
                for (int t : slices[(size_t)z]) {
                    const auto& tr = mesh.t[(size_t)t];
                    const Vec3 a = mesh.v[(size_t)tr[0]], b = mesh.v[(size_t)tr[1]], c = mesh.v[(size_t)tr[2]];
                    const Vec3 lo = vmin(a, vmin(b, c)), hi = vmax(a, vmax(b, c));
                    if (hi.x < vol.bmin.x - (kBand + 1) * cs.x || lo.x > vol.bmax.x + (kBand + 1) * cs.x) continue;
                    if (hi.y < vol.bmin.y - (kBand + 1) * cs.y || lo.y > vol.bmax.y + (kBand + 1) * cs.y) continue;
                    const int x0 = idxLo(lo.x, 0, kBand), x1 = idxHi(hi.x, 0, kBand);
                    const int y0 = idxLo(lo.y, 1, kBand), y1 = idxHi(hi.y, 1, kBand);
                    for (int y = y0; y <= y1; ++y)
                        for (int x = x0; x <= x1; ++x) {
                            const size_t i = (size_t)x + sy * (size_t)y + sz * (size_t)z;
                            const float dd = pointTriangleDistance2(centre(x, y, z), a, b, c);
                            if (dd < d2[i]) { d2[i] = dd; tri[i] = t; }
                        }
                }
        });
    }
    if (stop()) return false;

    // ---- 2. propagate the closest triangle along rows (forward and backward per axis, two rounds)
    const float minCs = std::min(cs.x, std::min(cs.y, cs.z));
    if (!(band > 0 && band <= kBand * minCs)) {
        for (int round = 0; round < 2; ++round)
            for (int a = 0; a < 3; ++a) {
                const int b = (a + 1) % 3, c = (a + 2) % 3;
                const int64_t rows = (int64_t)n[b] * n[c];
                parallelFor(0, rows, 16, [&](int64_t r0, int64_t r1) {
                    for (int64_t r = r0; r < r1; ++r) {
                        int idx[3];
                        idx[b] = (int)(r % n[b]);
                        idx[c] = (int)(r / n[b]);
                        auto visit = [&](int ia, int nbOff) {
                            idx[a] = ia;
                            const size_t i = (size_t)idx[0] + sy * (size_t)idx[1] + sz * (size_t)idx[2];
                            const size_t j = (size_t)((int64_t)i + nbOff * (int64_t)stride[a]);
                            const int t = tri[j];
                            if (t < 0 || t == tri[i]) return;
                            const auto& tr = mesh.t[(size_t)t];
                            const float dd = pointTriangleDistance2(centre(idx[0], idx[1], idx[2]), mesh.v[(size_t)tr[0]], mesh.v[(size_t)tr[1]], mesh.v[(size_t)tr[2]]);
                            if (dd < d2[i] || (dd == d2[i] && t < tri[i])) { d2[i] = dd; tri[i] = t; }
                        };
                        for (int ia = 1; ia < n[a]; ++ia) visit(ia, -1);
                        for (int ia = n[a] - 2; ia >= 0; --ia) visit(ia, +1);
                    }
                });
                if (stop()) return false;
            }
    }

    for (size_t i = 0; i < N; ++i) vol.data[i] = tri[i] < 0 ? farDist : std::min(std::sqrt(d2[i]), farDist);
    if (mode == DistanceMode::Unsigned) return true;

    // ---- 3. sign: nonzero winding number along rays parallel to x, y and z; majority vote
    std::vector<uint8_t> votes(N, 0);
    for (int a = 0; a < 3; ++a) {
        const int b = (a + 1) % 3, c = (a + 2) % 3; // cyclic: projected area sign == sign of normal[a]
        std::vector<std::vector<int>> rowsOf((size_t)n[c]);
        for (size_t t = 0; t < T; ++t) {
            const auto& tr = mesh.t[t];
            float lo = 1e30f, hi = -1e30f;
            for (int k = 0; k < 3; ++k) { lo = std::min(lo, mesh.v[(size_t)tr[k]][c]); hi = std::max(hi, mesh.v[(size_t)tr[k]][c]); }
            if (hi < vol.bmin[c] || lo > vol.bmax[c]) continue;
            for (int ic = idxLo(lo, c, 0); ic <= idxHi(hi, c, 0); ++ic) rowsOf[(size_t)ic].push_back((int)t);
        }
        parallelFor(0, n[c], 1, [&](int64_t c0, int64_t c1) {
            std::vector<Crossing> xs;
            for (int ic = (int)c0; ic < (int)c1; ++ic) {
                xs.clear();
                const double qc = vol.bmin[c] + (ic + 0.5) * cs[c];
                for (int t : rowsOf[(size_t)ic]) {
                    const auto& tr = mesh.t[(size_t)t];
                    P2 p[3];
                    float pa[3];
                    float blo = 1e30f, bhi = -1e30f;
                    for (int k = 0; k < 3; ++k) {
                        const Vec3 v = mesh.v[(size_t)tr[k]];
                        p[k] = {v[b], v[c]};
                        pa[k] = v[a];
                        blo = std::min(blo, v[b]);
                        bhi = std::max(bhi, v[b]);
                    }
                    const double area = (p[1].u - p[0].u) * (p[2].v - p[0].v) - (p[1].v - p[0].v) * (p[2].u - p[0].u);
                    if (area == 0) continue;
                    int s = 1;
                    if (area < 0) { std::swap(p[1], p[2]); std::swap(pa[1], pa[2]); s = -1; }
                    if (bhi < vol.bmin[b] || blo > vol.bmax[b]) continue;
                    for (int ib = idxLo(blo, b, 0); ib <= idxHi(bhi, b, 0); ++ib) {
                        const P2 q = {vol.bmin[b] + (ib + 0.5) * cs[b], qc};
                        const double e0 = orientCanon(p[1], p[2], q), e1 = orientCanon(p[2], p[0], q), e2 = orientCanon(p[0], p[1], q);
                        if (!edgeIncludes(e0, p[1], p[2]) || !edgeIncludes(e1, p[2], p[0]) || !edgeIncludes(e2, p[0], p[1])) continue;
                        const double wsum = e0 + e1 + e2;
                        const float coord = wsum != 0 ? (float)((e0 * pa[0] + e1 * pa[1] + e2 * pa[2]) / wsum) : pa[0];
                        xs.push_back({ib, coord, s, t});
                    }
                }
                std::sort(xs.begin(), xs.end(), [](const Crossing& l, const Crossing& r) {
                    if (l.ray != r.ray) return l.ray < r.ray;
                    if (l.coord != r.coord) return l.coord < r.coord;
                    return l.tri < r.tri;
                });
                size_t k = 0;
                for (int ib = 0; ib < n[b]; ++ib) {
                    while (k < xs.size() && xs[k].ray < ib) ++k;
                    int w = 0;
                    int idx[3];
                    idx[b] = ib;
                    idx[c] = ic;
                    for (int ia = 0; ia < n[a]; ++ia) {
                        const float qa = vol.bmin[a] + (ia + 0.5f) * cs[a];
                        while (k < xs.size() && xs[k].ray == ib && xs[k].coord < qa) { w += xs[k].sign; ++k; }
                        if (w != 0) {
                            idx[a] = ia;
                            votes[(size_t)idx[0] + sy * (size_t)idx[1] + sz * (size_t)idx[2]] += 1;
                        }
                    }
                    while (k < xs.size() && xs[k].ray == ib) ++k;
                }
            }
        });
        if (stop()) return false;
    }
    for (size_t i = 0; i < N; ++i)
        if (votes[i] >= 2) vol.data[i] = -vol.data[i];
    return true;
}

} // namespace vfx::liquid

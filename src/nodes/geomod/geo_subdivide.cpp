// geo.subdivide — linear or Catmull-Clark subdivision of polygon meshes. Spec: docs/spec/06-nodes-geometry.md
#include "nodes/geomod/geomod_util.h"

#include <cfloat>
#include <cmath>
#include <unordered_map>

namespace vfx {
namespace {

// Catmull-Clark needs the surface topology, but many generators give every face (or every side of a uv
// seam) its own points: geo.box has 24 points, so each face would be an open patch that the boundary rule
// keeps flat. Points at the same position therefore form one weld class; the smoothing rules work on the
// classes while the points themselves (and their uv / Cd ...) stay separate.
std::vector<int> weldClasses(const Geometry& g, int& count) {
    const size_t n = g.pointCount();
    std::vector<int> cls(n, -1);
    count = 0;
    BBox box;
    float maxAbs = 0;
    for (size_t i = 0; i < n; ++i) {
        const Vec3 p = g.P(i);
        if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z)) continue;
        box.expand(p);
        maxAbs = std::max({maxAbs, std::abs(p.x), std::abs(p.y), std::abs(p.z)});
    }
    // Tolerance: a few float steps at the largest coordinate (the same corner computed on two faces
    // differs by rounding), at least a millionth of the size.
    const double tol = std::max({box.valid() ? 1e-6 * (double)length(box.size()) : 0.0, 4.0 * FLT_EPSILON * (double)maxAbs, 1e-30});
    const double cell = tol * 64.0; // most points then need a single cell lookup
    auto cellOf = [&](double v) { return (int64_t)std::floor(v / cell); };
    auto cellKey = [](int64_t x, int64_t y, int64_t z) {
        return ((uint64_t)x * 73856093ull) ^ ((uint64_t)y * 19349663ull) ^ ((uint64_t)z * 83492791ull);
    };
    std::unordered_map<uint64_t, int> head; // cell -> first class representative, chained through `next`
    head.reserve(n);
    std::vector<int> next(n, -1);
    for (size_t i = 0; i < n; ++i) {
        const Vec3 p = g.P(i);
        if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z)) { cls[i] = count++; continue; }
        int64_t lo[3], hi[3];
        for (int k = 0; k < 3; ++k) { lo[k] = cellOf((double)p[k] - tol); hi[k] = cellOf((double)p[k] + tol); }
        int found = -1;
        for (int64_t x = lo[0]; x <= hi[0] && found < 0; ++x)
            for (int64_t y = lo[1]; y <= hi[1] && found < 0; ++y)
                for (int64_t z = lo[2]; z <= hi[2] && found < 0; ++z) {
                    auto it = head.find(cellKey(x, y, z));
                    if (it == head.end()) continue;
                    for (int j = it->second; j >= 0 && found < 0; j = next[(size_t)j])
                        if ((double)length2(g.P((size_t)j) - p) <= tol * tol) found = j;
                }
        if (found >= 0) { cls[i] = cls[(size_t)found]; continue; }
        cls[i] = count++;
        auto [it, isNew] = head.try_emplace(cellKey(cellOf(p.x), cellOf(p.y), cellOf(p.z)), -1);
        next[i] = it->second;
        it->second = (int)i;
    }
    return cls;
}

// Area-weighted point normals that are shared by all points of a weld class (smooth across split points).
void weldedPointNormals(Geometry& g, const std::vector<int>& cls, int classCount) {
    std::vector<Vec3> sum((size_t)classCount, Vec3(0));
    for (size_t r = 0; r < g.primCount(); ++r) {
        if (!geomod::isPolygon(g, r)) continue;
        const Vec3 n = geomod::polyNormalRaw(g, r);
        for (int k = 0; k < g.primVertexCount(r); ++k) sum[(size_t)cls[(size_t)g.primPoint(r, k)]] += n;
    }
    Attribute& N = g.points.addFloat("N", 3, 0.0f);
    for (size_t p = 0; p < g.pointCount(); ++p) {
        const Vec3 v = sum[(size_t)cls[p]];
        const float l = length(v);
        N.setVec3(p, l > 1e-20f ? v / l : Vec3(0, 1, 0));
    }
}

// One subdivision step. Every n-gon becomes n quads (corner, edge point, face point, edge point).
// smooth: `cls` holds the weld class of every input point (classCount classes) and is updated for the output.
std::shared_ptr<Geometry> subdivideOnce(const Geometry& in, bool smooth, std::vector<int>& cls, int& classCount) {
    const size_t np = in.pointCount();
    geomod::GeoBuilder bld(in, true); // original points keep their indices; face and edge points follow
    Geometry& out = *bld.out;

    // Unique edges between points (each owns one new edge point) and, for smoothing, the unique edges
    // between weld classes with their adjacent faces.
    struct Edge { int a, b, point = -1, weld = -1; };
    struct WeldEdge { int a, b, faces = 0; Vec3 faceSum{0}; };
    std::vector<Edge> edges;
    std::vector<WeldEdge> weldEdges;
    std::unordered_map<uint64_t, int> edgeIndex, weldIndex;
    std::vector<int> facePoint(in.primCount(), -1);
    std::vector<Vec3> faceCentre(in.primCount(), Vec3(0));
    std::vector<int> idx;
    std::vector<float> w;
    for (size_t r = 0; r < in.primCount(); ++r) {
        if (!geomod::isPolygon(in, r)) continue;
        const int c = in.primVertexCount(r);
        idx.clear();
        for (int k = 0; k < c; ++k) idx.push_back(in.primPoint(r, k));
        w.assign((size_t)c, 1.0f / (float)c);
        facePoint[r] = bld.addPoint(idx, w);
        faceCentre[r] = out.P((size_t)facePoint[r]);
        for (int k = 0; k < c; ++k) {
            const int a = idx[(size_t)k], b = idx[(size_t)((k + 1) % c)];
            auto [it, isNew] = edgeIndex.try_emplace(geomod::edgeKey(a, b), (int)edges.size());
            if (isNew) edges.push_back({a, b});
            if (!smooth) continue;
            const int ca = cls[(size_t)a], cb = cls[(size_t)b];
            if (ca == cb) continue; // collapsed edge: no smoothing
            auto [wt, weldNew] = weldIndex.try_emplace(geomod::edgeKey(ca, cb), (int)weldEdges.size());
            if (weldNew) weldEdges.push_back({ca, cb});
            edges[(size_t)it->second].weld = wt->second;
            WeldEdge& e = weldEdges[(size_t)wt->second];
            e.faces++;
            e.faceSum += faceCentre[r];
        }
    }
    for (Edge& e : edges) {
        const int id[2] = {e.a, e.b};
        const float hw[2] = {0.5f, 0.5f};
        e.point = bld.addPoint(id, hw);
    }
    if (smooth) {
        const size_t nc = (size_t)classCount;
        std::vector<Vec3> pos(nc, Vec3(0)); // class position = its first point
        for (size_t p = np; p-- > 0;) pos[(size_t)cls[p]] = in.P(p);
        // Edge points: average of the end points and the two face points; boundary edges keep the midpoint.
        // Split points of one class edge get the same position, so the surface stays closed.
        for (const Edge& e : edges) {
            if (e.weld < 0) continue;
            const WeldEdge& we = weldEdges[(size_t)e.weld];
            const Vec3 ends = pos[(size_t)we.a] + pos[(size_t)we.b];
            out.setP((size_t)e.point, we.faces == 2 ? (ends + we.faceSum) * 0.25f : ends * 0.5f);
        }
        // Catmull-Clark vertex rule; boundary points follow the cubic B-spline boundary rule, corners stay.
        std::vector<Vec3> faceAvg(nc, Vec3(0)), edgeMid(nc, Vec3(0)), bndSum(nc, Vec3(0));
        std::vector<int> nFaces(nc, 0), nEdges(nc, 0), nBnd(nc, 0);
        std::vector<uint8_t> inPolygon(np, 0);
        for (size_t r = 0; r < in.primCount(); ++r)
            if (facePoint[r] >= 0)
                for (int k = 0; k < in.primVertexCount(r); ++k) {
                    const int p = in.primPoint(r, k);
                    inPolygon[(size_t)p] = 1;
                    faceAvg[(size_t)cls[(size_t)p]] += faceCentre[r];
                    nFaces[(size_t)cls[(size_t)p]]++;
                }
        for (const WeldEdge& e : weldEdges) {
            const Vec3 mid = (pos[(size_t)e.a] + pos[(size_t)e.b]) * 0.5f;
            for (int c : {e.a, e.b}) { edgeMid[(size_t)c] += mid; nEdges[(size_t)c]++; }
            if (e.faces != 2) {
                bndSum[(size_t)e.a] += pos[(size_t)e.b]; nBnd[(size_t)e.a]++;
                bndSum[(size_t)e.b] += pos[(size_t)e.a]; nBnd[(size_t)e.b]++;
            }
        }
        std::vector<uint8_t> moved(nc, 0);
        for (size_t c = 0; c < nc; ++c) {
            if (nFaces[c] == 0) continue;
            const Vec3 S = pos[c];
            if (nBnd[c] == 0 && nEdges[c] > 0) {
                const float n = (float)nEdges[c];
                const Vec3 Q = faceAvg[c] / (float)nFaces[c], R = edgeMid[c] / n;
                pos[c] = (Q + R * 2.0f + S * (n - 3.0f)) / n;
                moved[c] = 1;
            } else if (nBnd[c] == 2 && nFaces[c] > 1) {
                pos[c] = S * 0.75f + bndSum[c] * 0.125f;
                moved[c] = 1;
            } // corners (one face) and non-manifold points stay fixed
        }
        for (size_t p = 0; p < np; ++p)
            if (inPolygon[p] && moved[(size_t)cls[p]]) out.setP(p, pos[(size_t)cls[p]]);
        // Weld classes of the new points: one per class edge, one per face point.
        cls.resize(out.pointCount());
        int nextClass = classCount + (int)weldEdges.size();
        for (const Edge& e : edges) cls[(size_t)e.point] = e.weld >= 0 ? classCount + e.weld : nextClass++;
        for (int fp : facePoint)
            if (fp >= 0) cls[(size_t)fp] = nextClass++;
        classCount = nextClass;
    }
    // New primitives.
    for (size_t r = 0; r < in.primCount(); ++r) {
        const int s = in.primVertexStart(r), c = in.primVertexCount(r);
        if (facePoint[r] < 0) { // polylines / degenerate prims are copied unchanged
            idx.assign(in.vertexPoint.begin() + s, in.vertexPoint.begin() + s + c);
            const int v0 = bld.addPrim(idx, in.primClosed[r], (int)r);
            for (int k = 0; k < c; ++k) bld.setVertex(v0 + k, s + k);
            continue;
        }
        std::vector<int> allV(c);
        for (int k = 0; k < c; ++k) allV[(size_t)k] = s + k;
        w.assign((size_t)c, 1.0f / (float)c);
        for (int k = 0; k < c; ++k) {
            const int kp = (k + 1) % c, km = (k + c - 1) % c;
            const int p = in.vertexPoint[s + k];
            const int eNext = edges[(size_t)edgeIndex[geomod::edgeKey(p, in.vertexPoint[s + kp])]].point;
            const int ePrev = edges[(size_t)edgeIndex[geomod::edgeKey(in.vertexPoint[s + km], p)]].point;
            const int quad[4] = {p, eNext, facePoint[r], ePrev};
            const int v0 = bld.addPrim(quad, true, (int)r);
            const float hw[2] = {0.5f, 0.5f};
            const int vn[2] = {s + k, s + kp}, vp[2] = {s + km, s + k};
            bld.setVertex(v0, s + k);
            bld.setVertex(v0 + 1, vn, hw);
            bld.setVertex(v0 + 2, allV, w);
            bld.setVertex(v0 + 3, vp, hw);
        }
    }
    return bld.out;
}

void cookSubdivide(CookContext& ctx) {
    GeometryPtr in = ctx.geo(0);
    const int iters = clampT(ctx.i("iterations"), 0, 8);
    const bool smooth = ctx.menuIs("mode", "catmull_clark");
    if (iters == 0 || in->primCount() == 0) { ctx.setOutput(in); return; }
    std::shared_ptr<const Geometry> cur = in;
    std::vector<int> cls;
    int classCount = 0;
    if (smooth) cls = weldClasses(*in, classCount);
    for (int it = 0; it < iters; ++it) {
        if (cur->vertexCount() > 50'000'000) ctx.fail("subdivision would exceed 200M vertices; lower iterations");
        if (ctx.cancelled()) ctx.fail("cancelled");
        cur = subdivideOnce(*cur, smooth, cls, classCount);
    }
    auto g = std::const_pointer_cast<Geometry>(cur);
    geomod::normalizeNormals(*g);
    if (smooth && g->points.has("N")) weldedPointNormals(*g, cls, classCount);
    ctx.setOutput(g);
}

NodeTypeDef makeSubdivide() {
    NodeTypeDef d;
    d.name = "geo.subdivide";
    d.label = "Subdivide";
    d.category = "Geometry/Topology";
    d.description = "Split every polygon into quads (n-gon -> n quads per iteration). linear keeps the shape; catmull_clark "
                    "smooths it. Point and vertex attributes are interpolated, primitive attributes copied. Smoothing treats "
                    "points at the same position as one (a geo.box rounds although its faces do not share points; uv seams stay).";
    d.inputs = {geoIn()};
    d.outputs = {geoOut()};
    d.params = {
        P::Int("iterations", 1).hardRange(0, 8).tip("Number of subdivision steps (each multiplies the quad count by 4)."),
        P::Menu("mode", {"linear", "catmull_clark"}, 1).tip("linear = split only (shape unchanged); catmull_clark = smooth subdivision surface (coincident points move together)."),
    };
    d.cook = cookSubdivide;
    return d;
}
VFX_REGISTER_NODE(makeSubdivide);

} // namespace
} // namespace vfx

// Shared helpers for the generator / curve nodes in src/nodes/geo. Spec: docs/spec/06-nodes-geometry.md §A1
#pragma once
#include "core/node.h"

#include <vector>

namespace vfx::geoutil {

// Orthonormal basis of a plane for the `orientation` menu {xz, xy, zy}. Angles measured from e1 toward e2
// run counter-clockwise when seen from the normal n (cross(e1, e2) == n).
inline void planeBasis(int orient, Vec3& e1, Vec3& e2, Vec3& n) {
    switch (orient) {
        case 1: e1 = {1, 0, 0}; e2 = {0, 1, 0}; n = {0, 0, 1}; break;  // xy, facing +Z
        case 2: e1 = {0, 0, -1}; e2 = {0, 1, 0}; n = {1, 0, 0}; break; // zy, facing +X
        default: e1 = {1, 0, 0}; e2 = {0, 0, -1}; n = {0, 1, 0}; break; // xz, facing +Y
    }
}

// Unit vector for the `axis` menu {x, y, z}.
inline Vec3 axisVec(int a) { return a == 0 ? Vec3(1, 0, 0) : a == 2 ? Vec3(0, 0, 1) : Vec3(0, 1, 0); }
// A unit vector perpendicular to axisVec(a), used as the "zero angle" direction around that axis.
inline Vec3 axisPerp(int a) { return a == 0 ? Vec3(0, 1, 0) : Vec3(1, 0, 0); }

// Cumulative arc length at each point of a point sequence (closed adds the closing segment as a last entry).
inline std::vector<float> arcLengths(const Geometry& g, const std::vector<int>& pts, bool closed = false) {
    std::vector<float> s(pts.size() + (closed && !pts.empty() ? 1 : 0), 0.0f);
    for (size_t k = 1; k < s.size(); ++k) s[k] = s[k - 1] + distance(g.P(pts[k - 1]), g.P(pts[k % pts.size()]));
    return s;
}

// Write point float `curveu` = arc-length ratio along `pts` (for closed loops the ratio of the full loop).
inline void writeCurveu(Geometry& g, const std::vector<int>& pts, bool closed = false) {
    Attribute& cu = g.points.addFloat("curveu", 1);
    const std::vector<float> s = arcLengths(g, pts, closed);
    const float total = s.empty() ? 0.0f : s.back();
    for (size_t k = 0; k < pts.size(); ++k)
        cu.setFloat(pts[k], total > 1e-20f ? s[k] / total : (pts.size() > 1 ? (float)k / (float)(pts.size() - 1) : 0.0f));
}

// A primitive viewed as a curve: its point sequence.
struct CurveRef {
    int prim = 0;
    bool closed = false;
    std::vector<int> pts;
};
inline std::vector<CurveRef> curvesOf(const Geometry& g, bool includeClosed) {
    std::vector<CurveRef> out;
    for (size_t r = 0; r < g.primCount(); ++r) {
        if (g.primClosed[r] && !includeClosed) continue;
        CurveRef c;
        c.prim = (int)r;
        c.closed = g.primClosed[r] != 0;
        for (int k = 0; k < g.primVertexCount(r); ++k) c.pts.push_back(g.primPoint(r, k));
        if (c.pts.size() >= 2) out.push_back(std::move(c));
    }
    return out;
}

// Copy of `in` with every open polyline removed, together with the points only those polylines used.
// Closed polygons and loose points pass through unchanged (resample / carve).
inline std::shared_ptr<Geometry> withoutPolylines(const GeometryPtr& in) {
    auto g = cloneGeo(in);
    std::vector<uint8_t> delPrim(g->primCount(), 0), usedOpen(g->pointCount(), 0), usedClosed(g->pointCount(), 0);
    for (size_t r = 0; r < g->primCount(); ++r) {
        delPrim[r] = g->primClosed[r] ? 0 : 1;
        for (int k = 0; k < g->primVertexCount(r); ++k) (g->primClosed[r] ? usedClosed : usedOpen)[g->primPoint(r, k)] = 1;
    }
    g->deletePrims(delPrim, false);
    std::vector<uint8_t> delPt(g->pointCount(), 0);
    for (size_t i = 0; i < delPt.size(); ++i) delPt[i] = usedOpen[i] && !usedClosed[i];
    g->deletePoints(delPt);
    return g;
}

// Append to `out` a point interpolated at arc length `s` along `pts` of `in` (all point attributes blended).
// `cum` is arcLengths(in, pts). `out.points` must already match `in.points`.
inline int addPointAtArc(Geometry& out, const Geometry& in, const std::vector<int>& pts, const std::vector<float>& cum, float s) {
    size_t k = 0;
    while (k + 2 < cum.size() && cum[k + 1] < s) ++k;
    const float seg = cum[k + 1] - cum[k];
    const float t = seg > 1e-20f ? clampT((s - cum[k]) / seg, 0.0f, 1.0f) : 0.0f;
    const int idx[2] = {pts[k], pts[(k + 1) % pts.size()]};
    const float w[2] = {1.0f - t, t};
    const int p = out.addPoints(1);
    for (Attribute& a : out.points.all())
        if (const Attribute* src = in.points.find(a.name)) a.blendFrom(*src, idx, w, (size_t)p);
    return p;
}

// Parallel-transport frames along a polyline: unit tangent T, normal N = cross(T, B) and binormal B
// (the "up" vector). The first B is `upHint` made perpendicular to the first tangent.
inline void transportFrames(const std::vector<Vec3>& P, bool closed, Vec3 upHint, std::vector<Vec3>& T, std::vector<Vec3>& N,
                            std::vector<Vec3>& B) {
    const size_t n = P.size();
    T.assign(n, Vec3(0)), N.assign(n, Vec3(0)), B.assign(n, Vec3(0));
    if (n == 0) return;
    for (size_t k = 0; k < n; ++k) {
        Vec3 a = (k > 0) ? P[k - 1] : (closed ? P[n - 1] : P[k]);
        Vec3 b = (k + 1 < n) ? P[k + 1] : (closed ? P[0] : P[k]);
        Vec3 t = normalize(b - a);
        if (length(t) < 0.5f) t = k > 0 ? T[k - 1] : Vec3(0);
        T[k] = t;
    }
    // Back-fill leading zero tangents (duplicate points at the start), default +X for degenerate curves.
    Vec3 firstValid(1, 0, 0);
    for (size_t k = 0; k < n; ++k)
        if (length(T[k]) > 0.5f) { firstValid = T[k]; break; }
    for (size_t k = 0; k < n && length(T[k]) < 0.5f; ++k) T[k] = firstValid;

    Vec3 up = upHint - T[0] * dot(upHint, T[0]);
    if (length(up) < 1e-5f) {
        Vec3 x, y, z;
        orthoFrame(T[0], Vec3(0, 1, 0), x, y, z);
        up = y;
    }
    B[0] = normalize(up);
    for (size_t k = 1; k < n; ++k) {
        Vec3 b = B[k - 1];
        const Vec3 axis = cross(T[k - 1], T[k]);
        const float sn = length(axis);
        if (sn > 1e-7f) b = rotateAround(b, axis / sn, std::atan2(sn, dot(T[k - 1], T[k])));
        b = normalize(b - T[k] * dot(b, T[k]));
        if (length(b) < 0.5f) b = B[k - 1];
        B[k] = b;
    }
    for (size_t k = 0; k < n; ++k) N[k] = normalize(cross(T[k], B[k]));
}

} // namespace vfx::geoutil

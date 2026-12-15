// geo.clip — cut geometry with a plane and keep one side. Spec: docs/spec/06-nodes-geometry.md
#include "nodes/geomod/geomod_util.h"

#include <unordered_map>

namespace vfx {
namespace {

void cookClip(CookContext& ctx) {
    GeometryPtr in = ctx.geo(0);
    Vec3 nrm = ctx.v3("direction");
    if (length2(nrm) < 1e-20f) ctx.fail("direction must be a non-zero vector (the plane normal)");
    nrm = normalize(nrm);
    if (ctx.menuIs("keep", "below")) nrm = -nrm;
    const Vec3 origin = ctx.v3("origin");

    // Signed distance; points within eps of the plane count as kept and are never split.
    const BBox bb = in->bounds();
    const float eps = 1e-6f * std::max(1.0f, length(bb.size()));
    std::vector<float> d(in->pointCount());
    for (size_t i = 0; i < d.size(); ++i) {
        d[i] = dot(in->P(i) - origin, nrm);
        if (std::abs(d[i]) <= eps) d[i] = 0;
    }

    geomod::GeoBuilder bld(*in, true); // keep all points (indices stable); cut points are appended
    std::unordered_map<uint64_t, int> cutPoint;
    auto cut = [&](int a, int b) { // new point on edge a-b (shared between neighbouring polygons)
        auto it = cutPoint.find(geomod::edgeKey(a, b));
        if (it != cutPoint.end()) return it->second;
        const float t = d[(size_t)a] / (d[(size_t)a] - d[(size_t)b]);
        const int idx[2] = {a, b};
        const float w[2] = {1 - t, t};
        const int p = bld.addPoint(idx, w);
        cutPoint[geomod::edgeKey(a, b)] = p;
        return p;
    };
    // A polygon corner: point + the source vertices/weights its attributes come from.
    struct Corner { int p; int va, vb; float t; };
    std::vector<Corner> out;
    auto emit = [&](size_t r, const std::vector<Corner>& cs) {
        std::vector<int> pts;
        for (const Corner& c : cs) pts.push_back(c.p);
        const int v0 = bld.addPrim(pts, in->primClosed[r], (int)r);
        for (size_t k = 0; k < cs.size(); ++k) {
            const int idx[2] = {cs[k].va, cs[k].vb};
            const float w[2] = {1 - cs[k].t, cs[k].t};
            bld.setVertex(v0 + (int)k, idx, w);
        }
    };
    for (size_t r = 0; r < in->primCount(); ++r) {
        const int s = in->primVertexStart(r), c = in->primVertexCount(r);
        const bool closed = in->primClosed[r];
        out.clear();
        const int edges = closed ? c : c - 1;
        if (c > 0 && !closed && d[(size_t)in->vertexPoint[s]] >= 0) out.push_back({in->vertexPoint[s], s, s, 0});
        for (int k = 0; k < edges; ++k) {
            const int va = s + k, vb = s + (k + 1) % c;
            const int a = in->vertexPoint[va], b = in->vertexPoint[vb];
            const float da = d[(size_t)a], db = d[(size_t)b];
            if (closed && da >= 0) out.push_back({a, va, va, 0});
            if ((da > 0 && db < 0) || (da < 0 && db > 0)) out.push_back({cut(a, b), va, vb, da / (da - db)});
            if (!closed && db >= 0) out.push_back({b, vb, vb, 0});
            if (!closed && db < 0) { // polyline is on the removed side: finish the current piece
                if (out.size() >= 2) emit(r, out);
                out.clear();
            }
        }
        if (closed && out.size() >= 3) emit(r, out);
        if (!closed && out.size() >= 2) emit(r, out);
    }
    auto g = bld.out;
    // Drop the points on the removed side (and points no longer used by any primitive).
    std::vector<uint8_t> del(g->pointCount(), 0);
    for (size_t i = 0; i < d.size(); ++i) del[i] = d[i] < 0;
    g->deletePoints(del);
    if (in->primCount() > 0) {
        std::vector<uint8_t> used(g->pointCount(), 0);
        for (int vp : g->vertexPoint) used[(size_t)vp] = 1;
        // Keep loose points of the input that were loose already; remove points orphaned by the clip.
        std::vector<uint8_t> wasUsed(in->pointCount(), 0);
        for (int vp : in->vertexPoint) wasUsed[(size_t)vp] = 1;
        std::vector<uint8_t> del2(g->pointCount(), 0);
        size_t k = 0;
        for (size_t i = 0; i < in->pointCount(); ++i)
            if (d[i] >= 0) { del2[k] = wasUsed[i] && !used[k]; ++k; }
        g->deletePoints(del2);
    }
    ctx.setOutput(g);
}

NodeTypeDef makeClip() {
    NodeTypeDef d;
    d.name = "geo.clip";
    d.label = "Clip";
    d.category = "Geometry/Topology";
    d.description = "Cut geometry with a plane (origin + normal direction) and keep the part above or below it. Polygons and "
                    "polylines crossing the plane are split; point and vertex attributes are interpolated at the cut.";
    d.inputs = {geoIn()};
    d.outputs = {geoOut()};
    d.params = {
        P::Vec3("origin", 0, 0, 0).range(-10, 10).tip("A point on the clipping plane."),
        P::Vec3("direction", 0, 1, 0).range(-1, 1).tip("Plane normal; 'above' is the side it points to."),
        P::Menu("keep", {"above", "below"}, 0).tip("Which side of the plane to keep."),
    };
    d.cook = cookClip;
    return d;
}
VFX_REGISTER_NODE(makeClip);

} // namespace
} // namespace vfx

// geo.triangulate — split every polygon into triangles (ear clipping, handles concave polygons). Spec: docs/spec/06-nodes-geometry.md
#include "nodes/geomod/geomod_util.h"

namespace vfx {
namespace {

// Ear-clip a simple polygon given in 2D (CCW after projection). Returns corner index triples.
std::vector<int> earClip(const std::vector<Vec2>& p) {
    const int n = (int)p.size();
    std::vector<int> idx(n), tris;
    for (int k = 0; k < n; ++k) idx[k] = k;
    auto cross2 = [](Vec2 a, Vec2 b, Vec2 c) { return (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x); };
    int guard = 0;
    while (idx.size() > 3 && guard++ < n * n + 8) {
        bool clipped = false;
        const int m = (int)idx.size();
        for (int k = 0; k < m; ++k) {
            const int a = idx[(k + m - 1) % m], b = idx[k], c = idx[(k + 1) % m];
            if (cross2(p[a], p[b], p[c]) <= 1e-12f) continue; // reflex or degenerate
            bool inside = false;
            for (int q : idx) {
                if (q == a || q == b || q == c) continue;
                if (cross2(p[a], p[b], p[q]) >= 0 && cross2(p[b], p[c], p[q]) >= 0 && cross2(p[c], p[a], p[q]) >= 0) { inside = true; break; }
            }
            if (inside) continue;
            tris.insert(tris.end(), {a, b, c});
            idx.erase(idx.begin() + k);
            clipped = true;
            break;
        }
        if (!clipped) break;
    }
    if (idx.size() == 3) { tris.insert(tris.end(), {idx[0], idx[1], idx[2]}); return tris; }
    // Fallback for degenerate / self-intersecting input: fan over the remaining corners.
    for (size_t k = 1; k + 1 < idx.size(); ++k) tris.insert(tris.end(), {idx[0], idx[k], idx[k + 1]});
    return tris;
}

void cookTriangulate(CookContext& ctx) {
    GeometryPtr in = ctx.geo(0);
    geomod::GeoBuilder bld(*in, true);
    std::vector<int> pts;
    for (size_t r = 0; r < in->primCount(); ++r) {
        const int s = in->primVertexStart(r), c = in->primVertexCount(r);
        std::vector<int> tris;
        if (!in->primClosed[r] || c <= 3) {
            for (int k = 0; k < c; ++k) tris.push_back(k);
        } else if (length2(geomod::polyNormalRaw(*in, r)) < 1e-30f) {
            for (int k = 1; k + 1 < c; ++k) tris.insert(tris.end(), {0, k, k + 1}); // zero-area polygon: fan
        } else {
            Vec3 x, y, z;
            orthoFrame(normalize(geomod::polyNormalRaw(*in, r)), Vec3(0, 1, 0), x, y, z);
            std::vector<Vec2> p2(c);
            for (int k = 0; k < c; ++k) { const Vec3 p = in->P(in->vertexPoint[s + k]); p2[k] = Vec2(dot(p, x), dot(p, y)); }
            // Ensure CCW in the projected frame (z = polygon normal, so it already should be).
            float area = 0;
            for (int k = 0; k < c; ++k) area += p2[k].x * p2[(k + 1) % c].y - p2[(k + 1) % c].x * p2[k].y;
            if (area < 0)
                for (auto& q : p2) q.x = -q.x;
            tris = earClip(p2);
        }
        const size_t step = (!in->primClosed[r] || c <= 3) ? tris.size() : 3;
        for (size_t t = 0; t + step <= tris.size() && step > 0; t += step) {
            pts.clear();
            for (size_t k = 0; k < step; ++k) pts.push_back(in->vertexPoint[s + tris[t + k]]);
            const int v0 = bld.addPrim(pts, in->primClosed[r], (int)r);
            for (size_t k = 0; k < step; ++k) bld.setVertex(v0 + (int)k, s + tris[t + k]);
        }
        if (step == 0) bld.addPrim(pts = {}, in->primClosed[r], (int)r); // keep empty prims as they were
    }
    ctx.setOutput(bld.out);
}

NodeTypeDef makeTriangulate() {
    NodeTypeDef d;
    d.name = "geo.triangulate";
    d.label = "Triangulate";
    d.category = "Geometry/Topology";
    d.description = "Convert every polygon into triangles using ear clipping (concave polygons stay correct). Polylines are kept; "
                    "vertex and primitive attributes are carried to the new triangles.";
    d.inputs = {geoIn()};
    d.outputs = {geoOut()};
    d.cook = cookTriangulate;
    return d;
}
VFX_REGISTER_NODE(makeTriangulate);

} // namespace
} // namespace vfx

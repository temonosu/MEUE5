// geo.normal — recompute point or cusped vertex normals. Spec: docs/spec/06-nodes-geometry.md
#include "nodes/geomod/geomod_util.h"

namespace vfx {
namespace {

void cookNormal(CookContext& ctx) {
    auto g = cloneGeo(ctx.geo(0));
    const bool reverse = ctx.b("reverse");
    if (ctx.menuIs("mode", "point")) {
        g->computePointNormals();
        g->vertices.remove("N");
    } else {
        const float cosCusp = std::cos(clampT(ctx.f("cusp_angle"), 0.0f, 180.0f) * kDegToRad);
        const size_t np = g->primCount();
        std::vector<Vec3> fn(np, Vec3(0)), fu(np, Vec3(0));
        std::vector<std::vector<int>> pointPrims(g->pointCount());
        for (size_t r = 0; r < np; ++r) {
            if (!geomod::isPolygon(*g, r)) continue;
            fn[r] = geomod::polyNormalRaw(*g, r);
            fu[r] = normalize(fn[r]);
            for (int k = 0; k < g->primVertexCount(r); ++k) pointPrims[g->primPoint(r, k)].push_back((int)r);
        }
        Attribute& vn = g->vertices.addFloat("N", 3);
        for (size_t r = 0; r < np; ++r) {
            const int s = g->primVertexStart(r);
            for (int k = 0; k < g->primVertexCount(r); ++k) {
                if (!geomod::isPolygon(*g, r)) { vn.setVec3(s + k, Vec3(0, 1, 0)); continue; }
                // Area-weighted average over the faces around the point within the cusp angle of this face.
                Vec3 sum(0);
                for (int q : pointPrims[g->primPoint(r, k)])
                    if (dot(fu[q], fu[r]) >= cosCusp - 1e-6f) sum += fn[q];
                const Vec3 n = normalize(sum);
                vn.setVec3(s + k, length2(n) > 0 ? n : fu[r]);
            }
        }
        g->points.remove("N");
    }
    if (reverse)
        for (AttribOwner o : {AttribOwner::Point, AttribOwner::Vertex})
            if (Attribute* n = g->attribs(o).find("N"))
                for (float& v : n->f) v = -v;
    ctx.setOutput(g);
}

NodeTypeDef makeNormal() {
    NodeTypeDef d;
    d.name = "geo.normal";
    d.label = "Normal";
    d.category = "Geometry/Topology";
    d.description = "Recompute normals. point: area-weighted smooth point N. vertex: per-corner N that is split (hard edge) "
                    "wherever adjacent faces meet at more than cusp_angle degrees.";
    d.inputs = {geoIn()};
    d.outputs = {geoOut()};
    d.params = {
        P::Menu("mode", {"point", "vertex"}, 0).tip("point = smooth point normals; vertex = per-corner normals with cusping."),
        P::Float("cusp_angle", 60).hardRange(0, 180).tip("Faces meeting at more than this angle (degrees) get separate vertex normals.").showIf("mode==vertex"),
        P::Bool("reverse", false).tip("Negate the resulting normals."),
    };
    d.cook = cookNormal;
    return d;
}
VFX_REGISTER_NODE(makeNormal);

} // namespace
} // namespace vfx

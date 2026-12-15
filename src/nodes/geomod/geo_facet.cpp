// geo.facet — give every face its own points and flat normals. Spec: docs/spec/06-nodes-geometry.md
#include "nodes/geomod/geomod_util.h"

namespace vfx {
namespace {

void cookFacet(CookContext& ctx) {
    GeometryPtr in = ctx.geo(0);
    const bool unique = ctx.b("unique_points"), flat = ctx.b("flat_normals");
    std::shared_ptr<Geometry> g;
    if (unique && in->primCount() > 0) {
        // One point per vertex; vertex and prim attributes are copied unchanged.
        geomod::GeoBuilder bld(*in);
        g = bld.out;
        std::vector<int> pts;
        for (size_t r = 0; r < in->primCount(); ++r) {
            pts.clear();
            for (int k = 0; k < in->primVertexCount(r); ++k) pts.push_back(bld.addPoint(in->primPoint(r, k)));
            const int v0 = bld.addPrim(pts, in->primClosed[r], (int)r);
            for (int k = 0; k < (int)pts.size(); ++k) bld.setVertex(v0 + k, in->primVertexStart(r) + k);
        }
    } else {
        g = cloneGeo(in);
    }
    if (flat && g->primCount() > 0) {
        std::vector<Vec3> fn(g->primCount(), Vec3(0, 1, 0));
        for (size_t r = 0; r < g->primCount(); ++r)
            if (geomod::isPolygon(*g, r)) {
                const Vec3 n = normalize(geomod::polyNormalRaw(*g, r));
                if (length2(n) > 0) fn[r] = n;
            }
        if (unique) {
            // Every point belongs to exactly one face: store the flat normal on the points.
            Attribute& pn = g->points.addFloat("N", 3);
            for (size_t r = 0; r < g->primCount(); ++r)
                for (int k = 0; k < g->primVertexCount(r); ++k)
                    if (geomod::isPolygon(*g, r)) pn.setVec3(g->primPoint(r, k), fn[r]);
            g->vertices.remove("N");
        } else {
            Attribute& vn = g->vertices.addFloat("N", 3);
            for (size_t r = 0; r < g->primCount(); ++r)
                for (int k = 0; k < g->primVertexCount(r); ++k) vn.setVec3(g->primVertexStart(r) + k, fn[r]);
        }
    }
    ctx.setOutput(g);
}

NodeTypeDef makeFacet() {
    NodeTypeDef d;
    d.name = "geo.facet";
    d.label = "Facet";
    d.category = "Geometry/Topology";
    d.description = "Unshare points so that each face owns its corners (point count = vertex count) and/or assign flat "
                    "per-face normals for a faceted, low-poly look.";
    d.inputs = {geoIn()};
    d.outputs = {geoOut()};
    d.params = {
        P::Bool("unique_points", true).tip("Give every vertex its own point (attributes are copied)."),
        P::Bool("flat_normals", true).tip("Set N to the face normal (point N with unique points, otherwise vertex N)."),
    };
    d.cook = cookFacet;
    return d;
}
VFX_REGISTER_NODE(makeFacet);

} // namespace
} // namespace vfx

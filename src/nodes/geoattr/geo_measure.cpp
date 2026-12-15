// geo.measure — primitive area / perimeter and polyline curveu. Spec: docs/spec/06-nodes-geometry.md (REQ-GEO-082)
#include "core/node.h"

namespace vfx {
namespace {

void cookMeasure(CookContext& ctx) {
    auto g = cloneGeo(ctx.geo(0));
    const size_t np = g->primCount();
    if (ctx.b("area")) {
        Attribute& a = g->prims.addFloat("area", 1);
        for (size_t r = 0; r < np; ++r) {
            const int s = g->primStart[r], c = g->primVertexCount(r);
            Vec3 nn(0); // Newell's normal: its length is twice the (planar or non-planar) polygon area
            if (g->primClosed[r] && c >= 3)
                for (int k = 0; k < c; ++k) nn += cross(g->P((size_t)g->vertexPoint[(size_t)(s + k)]), g->P((size_t)g->vertexPoint[(size_t)(s + (k + 1) % c)]));
            a.setFloat(r, 0.5f * length(nn));
        }
    }
    if (ctx.b("perimeter")) {
        Attribute& a = g->prims.addFloat("perimeter", 1);
        for (size_t r = 0; r < np; ++r) {
            const int s = g->primStart[r], c = g->primVertexCount(r);
            const int edges = g->primClosed[r] ? (c >= 2 ? c : 0) : c - 1;
            double len = 0;
            for (int k = 0; k < edges; ++k)
                len += distance(g->P((size_t)g->vertexPoint[(size_t)(s + k)]), g->P((size_t)g->vertexPoint[(size_t)(s + (k + 1) % c)]));
            a.setFloat(r, (float)len);
        }
    }
    if (ctx.b("curveu")) {
        Attribute& cu = g->points.addFloat("curveu", 1);
        int curves = 0;
        for (size_t r = 0; r < np; ++r) {
            if (g->primClosed[r]) continue; // only open polylines get curveu
            ++curves;
            const int s = g->primStart[r], c = g->primVertexCount(r);
            std::vector<double> acc((size_t)std::max(c, 0), 0.0);
            for (int k = 1; k < c; ++k)
                acc[(size_t)k] = acc[(size_t)k - 1] + distance(g->P((size_t)g->vertexPoint[(size_t)(s + k - 1)]), g->P((size_t)g->vertexPoint[(size_t)(s + k)]));
            const double total = c > 0 ? acc.back() : 0.0;
            for (int k = 0; k < c; ++k) {
                const double u = total > 1e-20 ? acc[(size_t)k] / total : (c > 1 ? (double)k / (c - 1) : 0.0);
                cu.setFloat((size_t)g->vertexPoint[(size_t)(s + k)], (float)u);
            }
        }
        if (curves == 0 && np > 0) ctx.warn("curveu: the input has no open polylines; curveu is 0 everywhere");
    }
    ctx.setOutput(g);
}

NodeTypeDef makeMeasure() {
    NodeTypeDef d;
    d.name = "geo.measure";
    d.label = "Measure";
    d.category = "Geometry/Attribute";
    d.description =
        "Measure primitives: float prim attributes 'area' (polygons) and 'perimeter' (closed: including the closing edge; polylines: "
        "length), and optionally recompute point 'curveu' (0-1 arc-length ratio) along open polylines.";
    d.inputs = {geoIn()};
    d.outputs = {geoOut()};
    d.params = {
        P::Bool("area", true).tip("Write prim float 'area' (0 for polylines)."),
        P::Bool("perimeter", true).tip("Write prim float 'perimeter' (polyline length for open curves)."),
        P::Bool("curveu", false).tip("Recompute point float 'curveu' as the arc-length ratio along each open polyline."),
    };
    d.cook = cookMeasure;
    return d;
}
VFX_REGISTER_NODE(makeMeasure);

} // namespace
} // namespace vfx

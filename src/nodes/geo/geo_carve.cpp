// geo.carve — cut curves to the curveu range [start, end] (growing beams and trails).
// Spec: docs/spec/06-nodes-geometry.md §A1 REQ-GEO-027
#include "geo_common.h"

namespace vfx {
namespace {

void cookCarve(CookContext& ctx) {
    GeometryPtr in = ctx.geo(0);
    const float s0 = saturate(ctx.f("start")), s1 = saturate(ctx.f("end"));
    auto g = geoutil::withoutPolylines(in); // polygons pass through
    if (s0 < s1) {
        for (const geoutil::CurveRef& c : geoutil::curvesOf(*in, false)) {
            const std::vector<float> cum = geoutil::arcLengths(*in, c.pts);
            const float L = cum.back(), a = s0 * L, b = s1 * L;
            std::vector<int> pts;
            pts.push_back(geoutil::addPointAtArc(*g, *in, c.pts, cum, a)); // interpolated cut point
            const float eps = 1e-6f * std::max(1.0f, L);
            for (size_t k = 1; k + 1 < cum.size(); ++k)
                if (cum[k] > a + eps && cum[k] < b - eps) pts.push_back(geoutil::addPointAtArc(*g, *in, c.pts, cum, cum[k]));
            pts.push_back(geoutil::addPointAtArc(*g, *in, c.pts, cum, b));
            const int prim = g->addPrim(pts, false);
            g->prims.copyElement(in->prims, c.prim, prim);
            geoutil::writeCurveu(*g, pts);
        }
    }
    ctx.setOutput(g);
}

NodeTypeDef makeCarve() {
    NodeTypeDef d;
    d.name = "geo.carve";
    d.label = "Carve";
    d.category = "Geometry/Curve";
    d.description = "Keeps the part of every open curve between arc-length ratios start and end, adding interpolated cut points. "
                    "Animate end for growing beams and trails. start >= end removes the curves.";
    d.inputs = {geoIn("curve")};
    d.outputs = {geoOut()};
    d.params = {
        P::Float("start", 0).hardRange(0, 1).tip("Start of the kept range as a fraction of the curve length."),
        P::Float("end", 1).hardRange(0, 1).tip("End of the kept range as a fraction of the curve length."),
    };
    d.cook = cookCarve;
    return d;
}
VFX_REGISTER_NODE(makeCarve);

} // namespace
} // namespace vfx

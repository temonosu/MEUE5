// geo.resample — re-sample polylines at equal arc-length spacing, interpolating all point attributes.
// Spec: docs/spec/06-nodes-geometry.md §A1 REQ-GEO-019
#include "geo_common.h"

namespace vfx {
namespace {

void cookResample(CookContext& ctx) {
    GeometryPtr in = ctx.geo(0);
    const bool byLength = ctx.menuIs("mode", "length");
    const int segments = clampT(ctx.i("segments"), 1, 1000000);
    const float segLen = std::max(1e-5f, ctx.f("length"));
    auto g = geoutil::withoutPolylines(in); // polygons and loose points pass through
    bool clamped = false;
    for (const geoutil::CurveRef& c : geoutil::curvesOf(*in, false)) {
        const std::vector<float> cum = geoutil::arcLengths(*in, c.pts);
        const float L = cum.back();
        double want = byLength ? std::max(1.0, std::round((double)L / segLen)) : segments; // equal spacing: round the count
        if (want > 1000000) { want = 1000000; clamped = true; }
        const int n = (int)want;
        std::vector<int> pts(n + 1);
        for (int k = 0; k <= n; ++k) pts[k] = geoutil::addPointAtArc(*g, *in, c.pts, cum, L * (float)k / n);
        const int prim = g->addPrim(pts, false);
        g->prims.copyElement(in->prims, c.prim, prim);
        geoutil::writeCurveu(*g, pts);
    }
    if (clamped) ctx.warn("resample: more than 1,000,000 segments requested on a curve; clamped. Increase `length`.");
    ctx.setOutput(g);
}

NodeTypeDef makeResample() {
    NodeTypeDef d;
    d.name = "geo.resample";
    d.label = "Resample";
    d.category = "Geometry/Curve";
    d.description = "Re-samples every open polyline at equal arc-length spacing, linearly interpolating all point attributes "
                    "and recomputing curveu. Closed polygons pass through unchanged.";
    d.inputs = {geoIn()};
    d.outputs = {geoOut()};
    d.params = {
        P::Menu("mode", {"count", "length"}, 0).tip("count: fixed number of segments per curve; length: segments of about `length` metres."),
        P::Int("segments", 16).hardRange(1, 1000000).tip("Segments per curve in count mode.").showIf("mode==count"),
        P::Float("length", 0.1).range(0.001, 10).minHard(1e-5).tip("Target segment length in length mode (rounded so spacing is exactly equal).").showIf("mode==length"),
    };
    d.cook = cookResample;
    return d;
}
VFX_REGISTER_NODE(makeResample);

} // namespace
} // namespace vfx

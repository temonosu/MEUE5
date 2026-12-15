// geo.line — straight polyline with evenly spaced points and curveu.
// Spec: docs/spec/06-nodes-geometry.md §A1 REQ-GEO-016
#include "geo_common.h"

namespace vfx {
namespace {

void cookLine(CookContext& ctx) {
    const Vec3 origin = ctx.v3("origin");
    Vec3 dir = normalize(ctx.v3("direction"));
    if (length(dir) < 0.5f) {
        ctx.warn("direction is zero; using +Y");
        dir = Vec3(0, 1, 0);
    }
    const float len = ctx.f("length");
    const int n = clampT(ctx.i("points"), 2, 1000000);
    auto g = std::make_shared<Geometry>();
    g->addPoints(n);
    Attribute& cu = g->points.addFloat("curveu", 1);
    std::vector<int> pts(n);
    for (int k = 0; k < n; ++k) {
        const float t = (float)k / (n - 1);
        g->setP(k, origin + dir * (len * t));
        cu.setFloat(k, t);
        pts[k] = k;
    }
    g->addPrim(pts, false);
    ctx.setOutput(g);
}

NodeTypeDef makeLine() {
    NodeTypeDef d;
    d.name = "geo.line";
    d.label = "Line";
    d.category = "Geometry/Curve";
    d.description = "Straight open polyline from origin along direction with evenly spaced points and curveu 0->1.";
    d.outputs = {geoOut()};
    d.params = {
        P::Vec3("origin", 0, 0, 0).range(-10, 10).tip("Start point."),
        P::Vec3("direction", 0, 1, 0).range(-1, 1).tip("Direction (normalised internally)."),
        P::Float("length", 1).range(0, 10).tip("Length in metres (negative goes backwards)."),
        P::Int("points", 2).hardRange(2, 1000000).tip("Number of points including both ends."),
    };
    d.cook = cookLine;
    return d;
}
VFX_REGISTER_NODE(makeLine);

} // namespace
} // namespace vfx

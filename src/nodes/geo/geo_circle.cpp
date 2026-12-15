// geo.circle — circle or arc as one polyline (closed = polygon) with curveu.
// Spec: docs/spec/06-nodes-geometry.md §A1 REQ-GEO-015
#include "geo_common.h"

namespace vfx {
namespace {

void cookCircle(CookContext& ctx) {
    const float r = std::max(0.0f, ctx.f("radius"));
    const int segs = clampT(ctx.i("segments"), 3, 100000);
    const Vec2 arc = ctx.v2("arc") * kDegToRad;
    const bool closed = ctx.b("closed");
    const bool full = std::abs(arc.y - arc.x) >= kTwoPi - 1e-5f;
    Vec3 e1, e2, n;
    geoutil::planeBasis(ctx.menu("orientation"), e1, e2, n);

    auto g = std::make_shared<Geometry>();
    // A closed full circle does not repeat its first point; everything else includes both arc ends.
    const int count = (closed && full) ? segs : segs + 1;
    g->addPoints(count);
    Attribute& N = g->points.addFloat("N", 3);
    std::vector<int> pts(count);
    for (int k = 0; k < count; ++k) {
        const float th = lerp(arc.x, arc.y, (float)k / segs);
        g->setP(k, (e1 * std::cos(th) + e2 * std::sin(th)) * r);
        N.setVec3(k, n);
        pts[k] = k;
    }
    g->addPrim(pts, closed);
    Attribute& cu = g->points.addFloat("curveu", 1);
    for (int k = 0; k < count; ++k) cu.setFloat(k, closed && full ? (float)k / segs : (float)k / (count - 1)); // equal arcs
    ctx.setOutput(g);
}

NodeTypeDef makeCircle() {
    NodeTypeDef d;
    d.name = "geo.circle";
    d.label = "Circle";
    d.category = "Geometry/Curve";
    d.description = "Circle or arc as a single polyline primitive with curveu (arc-length ratio). closed makes it a polygon.";
    d.outputs = {geoOut()};
    d.params = {
        P::Float("radius", 1).range(0, 10).minHard(0).tip("Circle radius in metres."),
        P::Int("segments", 48).hardRange(3, 100000).tip("Number of segments over the arc."),
        P::Vec2("arc", 0, 360).range(-360, 360).tip("Start and end angle in degrees (counter-clockwise seen from the normal)."),
        P::Bool("closed", true).tip("Output a closed primitive (polygon) instead of an open polyline."),
        P::Menu("orientation", {"xz", "xy", "zy"}, 0).tip("Plane of the circle: xz = normal +Y, xy = normal +Z, zy = normal +X."),
    };
    d.cook = cookCircle;
    return d;
}
VFX_REGISTER_NODE(makeCircle);

} // namespace
} // namespace vfx

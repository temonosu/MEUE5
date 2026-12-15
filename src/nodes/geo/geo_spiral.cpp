// geo.spiral — helix / spiral polyline around Y (tornado and swirl trail axes).
// Spec: docs/spec/06-nodes-geometry.md §A1 REQ-GEO-017
#include "geo_common.h"

namespace vfx {
namespace {

void cookSpiral(CookContext& ctx) {
    const float r0 = ctx.f("radius_start"), r1 = ctx.f("radius_end");
    const float height = ctx.f("height"), turns = ctx.f("turns");
    const int n = clampT(ctx.i("points"), 2, 1000000);
    auto g = std::make_shared<Geometry>();
    g->addPoints(n);
    std::vector<int> pts(n);
    for (int k = 0; k < n; ++k) {
        const float t = (float)k / (n - 1);
        const float th = t * turns * kTwoPi, r = lerp(r0, r1, t);
        g->setP(k, Vec3(r * std::cos(th), t * height, -r * std::sin(th))); // counter-clockwise seen from +Y
        pts[k] = k;
    }
    g->addPrim(pts, false);
    geoutil::writeCurveu(*g, pts);
    ctx.setOutput(g);
}

NodeTypeDef makeSpiral() {
    NodeTypeDef d;
    d.name = "geo.spiral";
    d.label = "Spiral";
    d.category = "Geometry/Curve";
    d.description = "Helix or flat spiral polyline around the Y axis starting at +X, turning counter-clockwise seen from +Y. "
                    "Use it as the axis of tornadoes and swirling trails.";
    d.outputs = {geoOut()};
    d.params = {
        P::Float("radius_start", 1).range(0, 10).tip("Radius at the start (y = 0)."),
        P::Float("radius_end", 1).range(0, 10).tip("Radius at the end (y = height)."),
        P::Float("height", 2).range(-10, 10).tip("Rise along Y over the whole spiral (0 = flat spiral)."),
        P::Float("turns", 3).range(-20, 20).tip("Number of revolutions (negative turns clockwise)."),
        P::Int("points", 128).hardRange(2, 1000000).tip("Number of points."),
    };
    d.cook = cookSpiral;
    return d;
}
VFX_REGISTER_NODE(makeSpiral);

} // namespace
} // namespace vfx

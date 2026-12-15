// geo.slash — crescent mesh for sword slashes (u along the arc, v inner -> outer, Alpha from a ramp).
// Spec: docs/spec/06-nodes-geometry.md §A1 REQ-GEO-023
#include "geo_common.h"

namespace vfx {
namespace {

void cookSlash(CookContext& ctx) {
    const float radius = std::max(0.0f, ctx.f("radius"));
    const float arc = clampT(ctx.f("arc_angle"), -360.0f, 360.0f) * kDegToRad;
    const float width = ctx.f("width");
    const Ramp& wr = ctx.ramp("width_ramp");
    const Ramp& ar = ctx.ramp("alpha_ramp");
    const int segs = clampT(ctx.i("segments"), 1, 10000), rows = clampT(ctx.i("rows"), 1, 1000);
    const float cone = clampT(ctx.f("cone_angle"), -89.0f, 89.0f) * kDegToRad;
    Vec3 e1, e2, n;
    geoutil::planeBasis(ctx.menu("orientation"), e1, e2, n);

    auto g = std::make_shared<Geometry>();
    Attribute& uv = g->points.addFloat("uv", 2);
    Attribute& N = g->points.addFloat("N", 3);
    Attribute& alpha = g->points.addFloat("Alpha", 1);
    const int px = segs + 1;
    g->addPoints((size_t)px * (rows + 1));
    for (int j = 0; j <= rows; ++j)
        for (int i = 0; i < px; ++i) {
            const float u = (float)i / segs, v = (float)j / rows;
            const float th = arc * (u - 0.5f); // the arc is centred on e1
            const Vec3 dir = e1 * std::cos(th) + e2 * std::sin(th);
            // Crescent: the outer edge stays on `radius`, the inner edge moves in by width * width_ramp(u).
            const float rho = radius - width * wr.evalFloat(u) * (1.0f - v);
            // cone_angle tilts the surface out of the plane (a cone with its apex at the origin).
            const size_t idx = (size_t)j * px + i;
            g->setP(idx, (dir * std::cos(cone) + n * std::sin(cone)) * rho);
            N.setVec3(idx, n * std::cos(cone) - dir * std::sin(cone));
            uv.setVec2(idx, Vec2(u, v));
            alpha.setFloat(idx, ar.evalFloat(u));
        }
    for (int j = 0; j < rows; ++j)
        for (int i = 0; i < segs; ++i) {
            const int p00 = j * px + i, p10 = p00 + 1, p01 = p00 + px, p11 = p01 + 1;
            if (arc >= 0) g->addQuad(p00, p01, p11, p10); // counter-clockwise seen from the normal
            else g->addQuad(p00, p10, p11, p01);
        }
    ctx.setOutput(g);
}

NodeTypeDef makeSlash() {
    NodeTypeDef d;
    d.name = "geo.slash";
    d.label = "Slash";
    d.category = "Geometry/Effect";
    d.description = "Crescent mesh for sword slashes: the outer edge lies on radius, the inner edge is width x width_ramp(u) "
                    "inside it. uv: u along the arc 0-1, v = 0 inner to 1 outer. Alpha = alpha_ramp(u).";
    d.outputs = {geoOut()};
    d.params = {
        P::Float("radius", 1).range(0, 10).minHard(0).tip("Radius of the outer edge in metres."),
        P::Float("arc_angle", 140).range(0, 360).tip("Angle covered by the arc in degrees, centred on +X (xz/xy) or -Z (zy)."),
        P::Float("width", 0.35).range(0, 2).tip("Maximum radial width of the crescent."),
        P::Ramp("width_ramp", Ramp::floatKeys({{0.0f, 0.0f}, {0.5f, 1.0f}, {1.0f, 0.0f}})).tip("Width multiplier along the arc (u); 0 at the ends makes pointed tips."),
        P::Int("segments", 32).hardRange(1, 10000).tip("Divisions along the arc."),
        P::Int("rows", 2).hardRange(1, 1000).tip("Divisions across the width."),
        P::Float("cone_angle", 0).range(-60, 60).tip("Tilts the surface into a cone (degrees) for a scooped slash."),
        P::Ramp("alpha_ramp", Ramp::floatKeys({{0.0f, 0.0f}, {0.5f, 1.0f}, {1.0f, 0.0f}})).tip("Point Alpha along the arc (u)."),
        P::Menu("orientation", {"xz", "xy", "zy"}, 0).tip("Plane of the slash: xz = normal +Y, xy = normal +Z, zy = normal +X."),
    };
    d.cook = cookSlash;
    return d;
}
VFX_REGISTER_NODE(makeSlash);

} // namespace
} // namespace vfx

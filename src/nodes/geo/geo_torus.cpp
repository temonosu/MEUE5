// geo.torus — torus in the XZ plane (u = around the major circle, v = around the tube).
// Spec: docs/spec/06-nodes-geometry.md §A1 REQ-GEO-013
#include "core/node.h"

namespace vfx {
namespace {

void cookTorus(CookContext& ctx) {
    const float R = std::max(0.0f, ctx.f("radius_major")), r = std::max(0.0f, ctx.f("radius_minor"));
    const int rows = clampT(ctx.i("rows"), 3, 2000), cols = clampT(ctx.i("columns"), 3, 4000);
    const Vec2 arc = ctx.v2("arc") * kDegToRad;

    auto g = std::make_shared<Geometry>();
    Attribute& uv = g->points.addFloat("uv", 2);
    Attribute& N = g->points.addFloat("N", 3);
    const int px = cols + 1, py = rows + 1; // seams duplicated in both directions
    g->addPoints((size_t)px * py);
    for (int j = 0; j < py; ++j)
        for (int i = 0; i < px; ++i) {
            const float u = (float)i / cols, v = (float)j / rows;
            const float th = lerp(arc.x, arc.y, u), ph = v * kTwoPi;
            const Vec3 dir(std::cos(th), 0, -std::sin(th));
            // v grows "downward" on the outer equator so (u right, v down) quads are CCW from outside.
            const Vec3 n = dir * std::cos(ph) - Vec3(0, std::sin(ph), 0);
            const size_t idx = (size_t)j * px + i;
            g->setP(idx, dir * R + n * r);
            N.setVec3(idx, n);
            uv.setVec2(idx, Vec2(u, v));
        }
    for (int j = 0; j < rows; ++j)
        for (int i = 0; i < cols; ++i) {
            const int p00 = j * px + i, p10 = p00 + 1, p01 = p00 + px, p11 = p01 + 1;
            g->addQuad(p00, p01, p11, p10);
        }
    ctx.setOutput(g);
}

NodeTypeDef makeTorus() {
    NodeTypeDef d;
    d.name = "geo.torus";
    d.label = "Torus";
    d.category = "Geometry/Primitive";
    d.description = "Torus lying in the XZ plane around the origin, with uv (u = around the ring, v = around the tube) and N.";
    d.outputs = {geoOut()};
    d.params = {
        P::Float("radius_major", 1).range(0, 10).minHard(0).tip("Distance from the centre to the middle of the tube."),
        P::Float("radius_minor", 0.25).range(0, 5).minHard(0).tip("Radius of the tube."),
        P::Int("rows", 12).hardRange(3, 2000).tip("Divisions around the tube."),
        P::Int("columns", 32).hardRange(3, 4000).tip("Divisions around the ring."),
        P::Vec2("arc", 0, 360).range(-360, 360).tip("Start and end angle of the ring in degrees (counter-clockwise seen from +Y)."),
    };
    d.cook = cookTorus;
    return d;
}
VFX_REGISTER_NODE(makeTorus);

} // namespace
} // namespace vfx

// geo.tube — cylinder / cone around Y (u = around, v = 0 top -> 1 bottom), optional caps.
// Spec: docs/spec/06-nodes-geometry.md §A1 REQ-GEO-012
#include "core/node.h"

namespace vfx {
namespace {

void cookTube(CookContext& ctx) {
    const Vec2 rad = ctx.v2("radius");
    const float rBottom = std::max(0.0f, rad.x), rTop = std::max(0.0f, rad.y);
    const float height = std::max(0.0f, ctx.f("height"));
    const int rows = clampT(ctx.i("rows"), 1, 2000), cols = clampT(ctx.i("columns"), 3, 4000);
    const Vec2 arc = ctx.v2("arc") * kDegToRad;
    const Vec3 center = ctx.v3("center");

    auto g = std::make_shared<Geometry>();
    Attribute& uv = g->points.addFloat("uv", 2);
    Attribute& N = g->points.addFloat("N", 3);
    const int px = cols + 1;
    g->addPoints((size_t)px * (rows + 1));
    for (int j = 0; j <= rows; ++j)
        for (int i = 0; i < px; ++i) {
            const float u = (float)i / cols, v = (float)j / rows;
            const float th = lerp(arc.x, arc.y, u);
            const Vec3 dir(std::cos(th), 0, -std::sin(th)); // counter-clockwise seen from +Y
            const float r = lerp(rTop, rBottom, v);
            const size_t idx = (size_t)j * px + i;
            g->setP(idx, center + dir * r + Vec3(0, (0.5f - v) * height, 0));
            uv.setVec2(idx, Vec2(u, v));
            // Side normal of the cone: radial * height + Y * (rBottom - rTop).
            Vec3 n = normalize(dir * height + Vec3(0, rBottom - rTop, 0));
            N.setVec3(idx, length(n) > 0.5f ? n : dir);
        }
    for (int j = 0; j < rows; ++j)
        for (int i = 0; i < cols; ++i) {
            const int p00 = j * px + i, p10 = p00 + 1, p01 = p00 + px, p11 = p01 + 1;
            g->addQuad(p00, p01, p11, p10);
        }
    if (ctx.b("caps")) {
        // Fans with their own points: flat normals and a planar uv (seen from outside, image top toward -Z).
        auto cap = [&](float r, float y, bool top) {
            if (r <= 0.0f) return;
            const Vec3 n(0, top ? 1.0f : -1.0f, 0);
            const int c = g->addPoints(1 + px);
            for (int i = -1; i < px; ++i) {
                const float th = i < 0 ? 0.0f : lerp(arc.x, arc.y, (float)i / cols);
                const Vec3 dir = i < 0 ? Vec3(0) : Vec3(std::cos(th), 0, -std::sin(th));
                const size_t idx = (size_t)(c + 1 + i);
                g->setP(idx, center + dir * r + Vec3(0, y, 0));
                uv.setVec2(idx, Vec2(0.5f + 0.5f * dir.x, 0.5f + (top ? 0.5f : -0.5f) * dir.z));
                N.setVec3(idx, n);
            }
            for (int i = 0; i < cols; ++i) {
                if (top) g->addTriangle(c, c + 1 + i, c + 2 + i);
                else g->addTriangle(c, c + 2 + i, c + 1 + i);
            }
        };
        cap(rTop, 0.5f * height, true);
        cap(rBottom, -0.5f * height, false);
    }
    ctx.setOutput(g);
}

NodeTypeDef makeTube() {
    NodeTypeDef d;
    d.name = "geo.tube";
    d.label = "Tube";
    d.category = "Geometry/Primitive";
    d.description = "Open cylinder or cone around the Y axis with uv (u = around, v = 0 at the top to 1 at the bottom) "
                    "and outward N. A top radius of 0 makes a cone; caps add triangle fans.";
    d.outputs = {geoOut()};
    d.params = {
        P::Vec2("radius", 1, 1).range(0, 10).tip("Bottom and top radius in metres. Set one to 0 for a cone."),
        P::Float("height", 2).range(0, 10).minHard(0).tip("Height along Y, centred on `center`."),
        P::Int("rows", 1).hardRange(1, 2000).tip("Divisions along the height."),
        P::Int("columns", 24).hardRange(3, 4000).tip("Divisions around the axis."),
        P::Vec2("arc", 0, 360).range(-360, 360).tip("Start and end angle in degrees (counter-clockwise seen from +Y, 0 = +X)."),
        P::Bool("caps", false).tip("Close the ends with triangle fans (ends with radius 0 get no cap)."),
        P::Vec3("center", 0, 0, 0).range(-10, 10).tip("Centre of the tube."),
    };
    d.cook = cookTube;
    return d;
}
VFX_REGISTER_NODE(makeTube);

} // namespace
} // namespace vfx

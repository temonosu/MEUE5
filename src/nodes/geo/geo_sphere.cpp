// geo.sphere — UV sphere (u = longitude, v = 0 north pole -> 1 south pole), partial ranges for domes.
// Spec: docs/spec/06-nodes-geometry.md §A1 REQ-GEO-011
#include "core/node.h"

namespace vfx {
namespace {

void cookSphere(CookContext& ctx) {
    const float radius = std::max(0.0f, ctx.f("radius"));
    const int rows = clampT(ctx.i("rows"), 2, 2000), cols = clampT(ctx.i("columns"), 3, 4000);
    Vec2 ur = ctx.v2("u_range"), vr = ctx.v2("v_range");
    ur = Vec2(saturate(std::min(ur.x, ur.y)), saturate(std::max(ur.x, ur.y)));
    vr = Vec2(saturate(std::min(vr.x, vr.y)), saturate(std::max(vr.x, vr.y)));
    const Vec3 center = ctx.v3("center");

    auto g = std::make_shared<Geometry>();
    const int px = cols + 1, py = rows + 1; // the u seam is duplicated so uv.x reaches both 0 and 1
    g->addPoints((size_t)px * py);
    Attribute& uv = g->points.addFloat("uv", 2);
    Attribute& N = g->points.addFloat("N", 3);
    for (int j = 0; j < py; ++j)
        for (int i = 0; i < px; ++i) {
            const float u = (float)i / cols, v = (float)j / rows;
            const float theta = lerp(ur.x, ur.y, u) * kTwoPi, phi = lerp(vr.x, vr.y, v) * kPi;
            // theta grows from +X toward -Z (counter-clockwise seen from +Y): outward quads are CCW.
            const Vec3 n(std::sin(phi) * std::cos(theta), std::cos(phi), -std::sin(phi) * std::sin(theta));
            const size_t idx = (size_t)j * px + i;
            g->setP(idx, center + n * radius);
            N.setVec3(idx, n);
            uv.setVec2(idx, Vec2(u, v));
        }
    const bool northPole = vr.x <= 0.0f, southPole = vr.y >= 1.0f;
    // Pole points sit in the middle of their triangle's uv span (the extra seam point is removed below).
    for (int i = 0; i < cols; ++i) {
        if (northPole) uv.setVec2(i, Vec2((i + 0.5f) / cols, 0.0f));
        if (southPole) uv.setVec2((size_t)rows * px + i, Vec2((i + 0.5f) / cols, 1.0f));
    }
    for (int j = 0; j < rows; ++j)
        for (int i = 0; i < cols; ++i) {
            const int p00 = j * px + i, p10 = p00 + 1, p01 = p00 + px, p11 = p01 + 1;
            if (j == 0 && northPole) g->addTriangle(p00, p01, p11);           // collapse the pole edge
            else if (j == rows - 1 && southPole) g->addTriangle(p00, p01, p10);
            else g->addQuad(p00, p01, p11, p10);
        }
    g->removeUnusedPoints(); // the last point of a pole row belongs to no triangle
    ctx.setOutput(g);
}

NodeTypeDef makeSphere() {
    NodeTypeDef d;
    d.name = "geo.sphere";
    d.label = "Sphere";
    d.category = "Geometry/Primitive";
    d.description = "UV sphere with uv (u = longitude, v = 0 at the north pole to 1 at the south pole) and N. "
                    "Use u_range / v_range for partial spheres, e.g. v_range 0-0.5 for a dome; uv is stretched to cover "
                    "0-1 over the chosen ranges, so a partial sphere still uses the whole texture.";
    d.outputs = {geoOut()};
    d.params = {
        P::Float("radius", 1).range(0, 10).minHard(0).tip("Sphere radius in metres."),
        P::Int("rows", 16).hardRange(2, 2000).tip("Latitude divisions (pole to pole)."),
        P::Int("columns", 32).hardRange(3, 4000).tip("Longitude divisions."),
        P::Vec2("u_range", 0, 1).hardRange(0, 1).tip("Fraction of the longitude to build (0-1). The output uv is renormalised to 0-1."),
        P::Vec2("v_range", 0, 1).hardRange(0, 1).tip("Fraction of the latitude to build, 0 = north pole, 1 = south pole. 0-0.5 makes a dome."),
        P::Vec3("center", 0, 0, 0).range(-10, 10).tip("Centre of the sphere."),
    };
    d.cook = cookSphere;
    return d;
}
VFX_REGISTER_NODE(makeSphere);

} // namespace
} // namespace vfx

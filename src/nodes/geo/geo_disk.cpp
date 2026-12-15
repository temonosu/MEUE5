// geo.disk — disk / ring / sector, the base shape of shockwave rings.
// Spec: docs/spec/06-nodes-geometry.md §A1 REQ-GEO-014
#include "geo_common.h"

namespace vfx {
namespace {

void cookDisk(CookContext& ctx) {
    const float ro = std::max(0.0f, ctx.f("outer_radius"));
    const float ri = clampT(ctx.f("inner_radius"), 0.0f, ro);
    const int segs = clampT(ctx.i("segments"), 3, 10000), rings = clampT(ctx.i("rings"), 1, 2000);
    const Vec2 arc = ctx.v2("arc") * kDegToRad;
    const bool planar = ctx.menuIs("uv_mode", "planar");
    Vec3 e1, e2, n;
    geoutil::planeBasis(ctx.menu("orientation"), e1, e2, n);

    auto g = std::make_shared<Geometry>();
    Attribute& uv = g->points.addFloat("uv", 2);
    Attribute& N = g->points.addFloat("N", 3);
    const int px = segs + 1; // u seam duplicated for the radial uv
    g->addPoints((size_t)px * (rings + 1));
    for (int j = 0; j <= rings; ++j)
        for (int i = 0; i < px; ++i) {
            const float u = (float)i / segs, v = (float)j / rings;
            const float th = lerp(arc.x, arc.y, u), r = lerp(ri, ro, v);
            const float a = std::cos(th) * r, b = std::sin(th) * r;
            const size_t idx = (size_t)j * px + i;
            g->setP(idx, e1 * a + e2 * b);
            N.setVec3(idx, n);
            // planar: the bounding square of the outer circle maps to 0-1 (image top = +e2)
            uv.setVec2(idx, planar ? Vec2(ro > 0 ? 0.5f + 0.5f * a / ro : 0.5f, ro > 0 ? 0.5f - 0.5f * b / ro : 0.5f) : Vec2(u, v));
        }
    for (int j = 0; j < rings; ++j)
        for (int i = 0; i < segs; ++i) {
            const int p00 = j * px + i, p10 = p00 + 1, p01 = p00 + px, p11 = p01 + 1;
            if (j == 0 && ri <= 0.0f) g->addTriangle(p00, p01, p11); // centre: avoid degenerate quads
            else g->addQuad(p00, p01, p11, p10);
        }
    if (ri <= 0.0f) {
        if (!planar) // centre points sit in the middle of their triangle's u span
            for (int i = 0; i < segs; ++i) uv.setVec2(i, Vec2((i + 0.5f) / segs, 0.0f));
        g->removeUnusedPoints(); // the last centre point belongs to no triangle
    }
    ctx.setOutput(g);
}

NodeTypeDef makeDisk() {
    NodeTypeDef d;
    d.name = "geo.disk";
    d.label = "Disk";
    d.category = "Geometry/Primitive";
    d.description = "Flat disk, ring (inner_radius > 0) or sector (arc). Radial uv: u = angle 0-1, v = 0 inner to 1 outer, "
                    "ideal for scrolling shockwave rings in UE.";
    d.outputs = {geoOut()};
    d.params = {
        P::Float("inner_radius", 0).range(0, 10).minHard(0).tip("Inner radius; > 0 makes a ring (clamped to outer_radius)."),
        P::Float("outer_radius", 1).range(0, 10).minHard(0).tip("Outer radius in metres."),
        P::Int("segments", 48).hardRange(3, 10000).tip("Divisions around the circle."),
        P::Int("rings", 1).hardRange(1, 2000).tip("Divisions from inner to outer radius."),
        P::Vec2("arc", 0, 360).range(-360, 360).tip("Start and end angle in degrees (counter-clockwise seen from the normal)."),
        P::Menu("uv_mode", {"radial", "planar"}, 0).tip("radial: u = angle, v = inner->outer. planar: the outer bounding square maps to 0-1."),
        P::Menu("orientation", {"xz", "xy", "zy"}, 0).tip("Plane of the disk: xz = normal +Y, xy = normal +Z, zy = normal +X."),
    };
    d.cook = cookDisk;
    return d;
}
VFX_REGISTER_NODE(makeDisk);

} // namespace
} // namespace vfx

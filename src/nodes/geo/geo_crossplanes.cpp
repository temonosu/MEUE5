// geo.crossplanes — planes sharing an axis at equal angles (cheap pseudo-volumes / billboards).
// Spec: docs/spec/06-nodes-geometry.md §A1 REQ-GEO-025
#include "geo_common.h"

namespace vfx {
namespace {

void cookCrossPlanes(CookContext& ctx) {
    const int count = clampT(ctx.i("count"), 1, 360);
    const Vec2 size = ctx.v2("size");
    const int ax = ctx.menu("axis");
    const Vec3 A = geoutil::axisVec(ax), d0 = geoutil::axisPerp(ax);
    auto g = std::make_shared<Geometry>();
    Attribute& uv = g->points.addFloat("uv", 2);
    Attribute& N = g->points.addFloat("N", 3);
    for (int k = 0; k < count; ++k) {
        const Vec3 r = rotateAround(d0, A, kPi * (float)k / count); // plane k: right = r, up = axis
        const Vec3 n = cross(r, A);
        const int b = g->addPoints(4);
        const Vec2 uvs[4] = {{0, 0}, {0, 1}, {1, 1}, {1, 0}}; // TL, BL, BR, TR: counter-clockwise seen from n
        for (int c = 0; c < 4; ++c) {
            g->setP(b + c, r * ((uvs[c].x - 0.5f) * size.x) + A * ((0.5f - uvs[c].y) * size.y));
            uv.setVec2(b + c, uvs[c]);
            N.setVec3(b + c, n);
        }
        g->addQuad(b, b + 1, b + 2, b + 3);
    }
    ctx.setOutput(g);
}

NodeTypeDef makeCrossPlanes() {
    NodeTypeDef d;
    d.name = "geo.crossplanes";
    d.label = "Cross Planes";
    d.category = "Geometry/Primitive";
    d.description = "count quads that share the chosen axis and are rotated 180/count degrees apart (a cheap pseudo-volume for "
                    "smoke, fire or foliage cards). Each plane has a full 0-1 uv.";
    d.outputs = {geoOut()};
    d.params = {
        P::Int("count", 2).hardRange(1, 360).tip("Number of planes."),
        P::Vec2("size", 1, 1).range(0, 10).tip("Width (across) and height (along the axis) of each plane, centred on the origin."),
        P::Menu("axis", {"x", "y", "z"}, 1).tip("Shared axis; the planes contain it."),
    };
    d.cook = cookCrossPlanes;
    return d;
}
VFX_REGISTER_NODE(makeCrossPlanes);

} // namespace
} // namespace vfx

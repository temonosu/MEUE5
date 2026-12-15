// geo.box — axis-aligned box with independent points per face (flat normals, 0-1 UVs per face).
// Spec: docs/spec/06-nodes-geometry.md §A1 REQ-GEO-010
#include "core/node.h"

namespace vfx {
namespace {

void cookBox(CookContext& ctx) {
    const Vec3 size = vmax(ctx.v3("size"), Vec3(0));
    const Vec3 center = ctx.v3("center");
    const int div = clampT(ctx.i("divisions"), 1, 500);
    // Each face: normal n, right r, up t with cross(r, t) == n so (r, t) runs counter-clockwise seen from n.
    struct Face { Vec3 n, r, t; };
    const Face faces[6] = {{{1, 0, 0}, {0, 0, -1}, {0, 1, 0}}, {{-1, 0, 0}, {0, 0, 1}, {0, 1, 0}},
                           {{0, 1, 0}, {1, 0, 0}, {0, 0, -1}}, {{0, -1, 0}, {1, 0, 0}, {0, 0, 1}},
                           {{0, 0, 1}, {1, 0, 0}, {0, 1, 0}},  {{0, 0, -1}, {-1, 0, 0}, {0, 1, 0}}};
    auto extent = [&](Vec3 d) { return std::abs(d.x) * size.x + std::abs(d.y) * size.y + std::abs(d.z) * size.z; };

    auto g = std::make_shared<Geometry>();
    const int side = div + 1;
    g->addPoints((size_t)6 * side * side);
    Attribute& uv = g->points.addFloat("uv", 2);
    Attribute& N = g->points.addFloat("N", 3);
    for (int f = 0; f < 6; ++f) {
        const Face& F = faces[f];
        const float hn = extent(F.n) * 0.5f, wr = extent(F.r), wt = extent(F.t);
        const int base = f * side * side;
        for (int j = 0; j < side; ++j)
            for (int i = 0; i < side; ++i) {
                const float u = (float)i / div, v = (float)j / div; // v = 0 is the top edge (+t)
                const int idx = base + j * side + i;
                g->setP(idx, center + F.n * hn + F.r * ((u - 0.5f) * wr) + F.t * ((0.5f - v) * wt));
                uv.setVec2(idx, Vec2(u, v));
                N.setVec3(idx, F.n);
            }
        for (int j = 0; j < div; ++j)
            for (int i = 0; i < div; ++i) {
                const int p00 = base + j * side + i, p10 = p00 + 1, p01 = p00 + side, p11 = p01 + 1;
                g->addQuad(p00, p01, p11, p10);
            }
    }
    ctx.setOutput(g);
}

NodeTypeDef makeBox() {
    NodeTypeDef d;
    d.name = "geo.box";
    d.label = "Box";
    d.category = "Geometry/Primitive";
    d.description = "Axis-aligned box. Every face has its own points, flat normals N and a full 0-1 uv square.";
    d.outputs = {geoOut()};
    d.params = {
        P::Vec3("size", 1, 1, 1).range(0, 10).tip("Edge lengths along X, Y and Z in metres (negative values are clamped to 0)."),
        P::Vec3("center", 0, 0, 0).range(-10, 10).tip("Centre of the box."),
        P::Int("divisions", 1).hardRange(1, 500).tip("Quads per edge on every face."),
    };
    d.cook = cookBox;
    return d;
}
VFX_REGISTER_NODE(makeBox);

} // namespace
} // namespace vfx

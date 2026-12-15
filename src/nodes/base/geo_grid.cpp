// geo.grid — reference implementation of a generator node. Spec: docs/spec/06-nodes-geometry.md
#include "core/node.h"

namespace vfx {
namespace {

void cookGrid(CookContext& ctx) {
    const Vec2 size = ctx.v2("size");
    const int rows = std::max(1, ctx.i("rows")), cols = std::max(1, ctx.i("columns"));
    const Vec3 center = ctx.v3("center");
    const int orient = ctx.menu("orientation"); // 0 = xz (ground), 1 = xy (facing +Z), 2 = zy (facing +X)

    auto g = std::make_shared<Geometry>();
    const int px = cols + 1, py = rows + 1;
    g->addPoints((size_t)px * py);
    Attribute& uv = g->points.addFloat("uv", 2);
    Attribute& N = g->points.addFloat("N", 3);
    for (int j = 0; j < py; ++j)
        for (int i = 0; i < px; ++i) {
            const float u = (float)i / cols, v = (float)j / rows; // UV origin is the top-left (v grows downward)
            const float a = (u - 0.5f) * size.x, b = (v - 0.5f) * size.y;
            Vec3 p, n;
            switch (orient) {
                case 1: p = Vec3(a, -b, 0); n = Vec3(0, 0, 1); break;  // image top (v=0) is +Y
                case 2: p = Vec3(0, -b, -a); n = Vec3(1, 0, 0); break; // seen from +X: u runs toward -Z
                default: p = Vec3(a, 0, b); n = Vec3(0, 1, 0); break;  // seen from above: v runs toward +Z
            }
            const size_t idx = (size_t)j * px + i;
            g->setP(idx, p + center);
            uv.setVec2(idx, Vec2(u, v));
            N.setVec3(idx, n);
        }
    for (int j = 0; j < rows; ++j)
        for (int i = 0; i < cols; ++i) {
            const int p00 = j * px + i, p10 = p00 + 1, p01 = p00 + px, p11 = p01 + 1;
            g->addQuad(p00, p01, p11, p10); // counter-clockwise seen from the normal side
        }
    ctx.setOutput(g);
}

NodeTypeDef makeGrid() {
    NodeTypeDef d;
    d.name = "geo.grid";
    d.label = "Grid";
    d.category = "Geometry/Primitive";
    d.description = "Flat rectangular grid of quads with UVs (0-1, origin at the top-left) and normals.";
    d.outputs = {geoOut()};
    d.params = {
        P::Vec2("size", 2, 2).range(0, 10).tip("Width and depth in metres."),
        P::Int("rows", 10).hardRange(1, 2000).tip("Number of quads along V."),
        P::Int("columns", 10).hardRange(1, 2000).tip("Number of quads along U."),
        P::Menu("orientation", {"xz", "xy", "zy"}, 0).tip("Plane of the grid: xz = ground (normal +Y), xy = facing +Z, zy = facing +X."),
        P::Vec3("center", 0, 0, 0).range(-10, 10),
    };
    d.cook = cookGrid;
    return d;
}
VFX_REGISTER_NODE(makeGrid);

} // namespace
} // namespace vfx

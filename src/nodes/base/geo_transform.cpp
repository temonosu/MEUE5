// geo.transform — reference implementation of a modifier node. Spec: docs/spec/06-nodes-geometry.md
#include "core/node.h"

namespace vfx {
namespace {

void cookTransform(CookContext& ctx) {
    auto g = cloneGeo(ctx.geo(0)); // inputs are immutable: copy, then modify
    const float us = ctx.f("uniform_scale");
    Mat4 m = Mat4::trs(ctx.v3("translate"), ctx.v3("rotate"), ctx.v3("scale") * us, ctx.v3("pivot"));
    if (ctx.b("invert")) m = m.inverse();
    g->transform(m);
    ctx.setOutput(g);
}

NodeTypeDef makeTransform() {
    NodeTypeDef d;
    d.name = "geo.transform";
    d.label = "Transform";
    d.category = "Geometry/Modify";
    d.description = "Translate, rotate (XYZ Euler, degrees) and scale geometry around a pivot. Normals and velocity follow.";
    d.inputs = {geoIn()};
    d.outputs = {geoOut()};
    d.params = {
        P::Vec3("translate", 0, 0, 0).range(-10, 10),
        P::Vec3("rotate", 0, 0, 0).range(-360, 360).tip("Euler angles in degrees, applied X then Y then Z."),
        P::Vec3("scale", 1, 1, 1).range(0, 10),
        P::Float("uniform_scale", 1).range(0, 10),
        P::Vec3("pivot", 0, 0, 0).range(-10, 10),
        P::Bool("invert", false).tip("Apply the inverse transformation."),
    };
    d.cook = cookTransform;
    return d;
}
VFX_REGISTER_NODE(makeTransform);

} // namespace
} // namespace vfx

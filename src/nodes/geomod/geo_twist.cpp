// geo.twist — rotate around an axis by an angle that grows linearly along it. Spec: docs/spec/06-nodes-geometry.md
#include "nodes/geomod/geomod_util.h"

namespace vfx {
namespace {

void cookTwist(CookContext& ctx) {
    auto g = cloneGeo(ctx.geo(0));
    const int a = ctx.menu("axis");
    const float angle = ctx.f("angle") * kDegToRad;
    const Vec3 origin = ctx.v3("origin");
    const BBox bb = g->bounds();
    const float len = bb.size()[a];
    if (len <= 1e-12f || angle == 0.0f) { ctx.setOutput(g); return; }
    const Vec3 ax = geomod::axisVec(a);
    const std::vector<float> mask = geomod::pointMask(ctx, *g, ctx.s("mask"));
    std::vector<float> ang(g->pointCount());
    std::vector<Vec3> axes(g->pointCount(), ax);
    for (size_t i = 0; i < g->pointCount(); ++i) {
        const Vec3 p = g->P(i);
        ang[i] = angle * (p[a] - bb.min[a]) / len * mask[i];
        Vec3 q = rotateAround(p - origin, ax, ang[i]) + origin;
        q[a] = p[a]; // the axis coordinate is exactly preserved
        g->setP(i, q);
    }
    geomod::rotateDirections(*g, axes, ang);
    ctx.setOutput(g);
}

NodeTypeDef makeTwist() {
    NodeTypeDef d;
    d.name = "geo.twist";
    d.label = "Twist";
    d.category = "Geometry/Deform";
    d.description = "Twist geometry around an axis line through `origin`: the rotation grows linearly from 0 at the "
                    "bounding-box minimum to `angle` at the maximum along the axis. N/v/up are rotated too.";
    d.inputs = {geoIn()};
    d.outputs = {geoOut()};
    d.params = {
        P::Menu("axis", {"x", "y", "z"}, 1).tip("Twist axis (world axis direction)."),
        P::Float("angle", 90).range(-720, 720).tip("Rotation in degrees over the full bounding-box length along the axis."),
        P::Vec3("origin", 0, 0, 0).range(-10, 10).tip("A point on the twist axis line."),
        P::String("mask", "").tip("Float point attribute that scales the effect (empty = 1 everywhere)."),
    };
    d.cook = cookTwist;
    return d;
}
VFX_REGISTER_NODE(makeTwist);

} // namespace
} // namespace vfx

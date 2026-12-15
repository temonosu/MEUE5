// geo.bend — bend the bounding-box length along an axis into a circular arc. Spec: docs/spec/06-nodes-geometry.md
#include "nodes/geomod/geomod_util.h"

namespace vfx {
namespace {

void cookBend(CookContext& ctx) {
    auto g = cloneGeo(ctx.geo(0));
    const int a = ctx.menu("axis"), dir = ctx.menu("direction");
    if (a == dir) ctx.fail("axis and direction must be different axes (e.g. axis = y, direction = x)");
    const float theta = ctx.f("angle") * kDegToRad;
    const BBox bb = g->bounds();
    const float len = bb.size()[a];
    if (std::abs(theta) < 1e-6f || len <= 1e-12f) { ctx.setOutput(g); return; }
    const Vec3 c = bb.center();
    const float R = len / theta; // signed radius: negative angles bend toward -direction
    const Vec3 rotAxis = cross(geomod::axisVec(a), geomod::axisVec(dir)); // rotates +axis toward +direction
    std::vector<float> ang(g->pointCount());
    std::vector<Vec3> axes(g->pointCount(), rotAxis);
    for (size_t i = 0; i < g->pointCount(); ++i) {
        Vec3 p = g->P(i);
        const float s = p[a] - bb.min[a], off = p[dir] - c[dir];
        const float phi = s / R;
        p[a] = bb.min[a] + (R - off) * std::sin(phi);
        p[dir] = c[dir] + R - (R - off) * std::cos(phi);
        ang[i] = phi;
        g->setP(i, p);
    }
    geomod::rotateDirections(*g, axes, ang);
    ctx.setOutput(g);
}

NodeTypeDef makeBend() {
    NodeTypeDef d;
    d.name = "geo.bend";
    d.label = "Bend";
    d.category = "Geometry/Deform";
    d.description = "Bend geometry so that its bounding-box length along `axis` becomes a circular arc of `angle` degrees "
                    "curving toward `direction`. The centre line keeps its length; N/v/up are rotated.";
    d.inputs = {geoIn()};
    d.outputs = {geoOut()};
    d.params = {
        P::Menu("axis", {"x", "y", "z"}, 1).tip("Length direction that is bent into an arc."),
        P::Menu("direction", {"x", "y", "z"}, 0).tip("Direction the geometry curves toward (must differ from axis)."),
        P::Float("angle", 90).range(-360, 360).tip("Total bend angle in degrees (the end tangent rotates by this much)."),
    };
    d.cook = cookBend;
    return d;
}
VFX_REGISTER_NODE(makeBend);

} // namespace
} // namespace vfx

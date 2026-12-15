// geo.matchsize — fits geometry into a target size and aligns its bounding box (centre it, drop it on
// the ground). Mostly used on imported assets. Spec: docs/spec/15-mesh-import.md REQ-MESHIO-017 / 021
#include "core/node.h"

#include <algorithm>
#include <cmath>

namespace vfx {
namespace {

void cookMatchSize(CookContext& ctx) {
    GeometryPtr in = ctx.geo(0);
    if (in->pointCount() == 0) { ctx.setOutput(in); return; }
    const BBox b = in->bounds();
    const Vec3 ext = b.max - b.min;
    const Vec3 size = ctx.v3("size");
    Vec3 s(1, 1, 1);
    if (ctx.menuIs("fit", "uniform")) {
        const float big = std::max({ext.x, ext.y, ext.z});
        const float want = std::max({size.x, size.y, size.z});
        if (!(want > 0)) ctx.fail("size must have a positive component for fit = uniform");
        if (big > 0) s = Vec3(want / big);
    } else if (ctx.menuIs("fit", "stretch")) {
        if (!(size.x > 0 && size.y > 0 && size.z > 0)) ctx.fail("all size components must be positive for fit = stretch");
        // A flat axis cannot be stretched; it keeps scale 1.
        s = Vec3(ext.x > 0 ? size.x / ext.x : 1.0f, ext.y > 0 ? size.y / ext.y : 1.0f, ext.z > 0 ? size.z / ext.z : 1.0f);
    }
    const Vec3 target = ctx.v3("target");
    const Vec3 smin = b.min * s, smax = b.max * s;
    Vec3 t(0);
    const char* names[3] = {"justify_x", "justify_y", "justify_z"};
    for (int a = 0; a < 3; ++a) {
        const std::string& j = ctx.s(names[a]);
        const float lo = a == 0 ? smin.x : a == 1 ? smin.y : smin.z;
        const float hi = a == 0 ? smax.x : a == 1 ? smax.y : smax.z;
        const float tg = a == 0 ? target.x : a == 1 ? target.y : target.z;
        float d = 0;
        if (j == "center") d = tg - 0.5f * (lo + hi);
        else if (j == "min") d = tg - lo;
        else if (j == "max") d = tg - hi;
        if (a == 0) t.x = d; else if (a == 1) t.y = d; else t.z = d;
    }
    if (s.x == 1 && s.y == 1 && s.z == 1 && t.x == 0 && t.y == 0 && t.z == 0) { ctx.setOutput(in); return; }
    auto g = cloneGeo(in);
    g->transform(Mat4::translate(t) * Mat4::scale(s));
    ctx.setOutput(g);
}

NodeTypeDef makeMatchSize() {
    NodeTypeDef d;
    d.name = "geo.matchsize";
    d.label = "Match Size";
    d.category = "Geometry/Transform";
    d.description =
        "Scales geometry to a target size (uniformly or per axis) and moves its bounding box so that its centre, minimum or maximum "
        "lands on a target point per axis. The defaults centre it in X/Z and put it on the ground (y = 0): the usual first step after geo.load.";
    d.inputs = {geoIn()};
    d.outputs = {geoOut()};
    const std::vector<std::string> just = {"center", "min", "max", "none"};
    d.params = {
        P::Vec3("target", 0, 0, 0).range(-10, 10).tip("Point the bounding box is aligned to (per axis, see justify_*)."),
        P::Menu("justify_x", just, 0).tip("X alignment: centre, minimum or maximum of the bounds on target.x; none leaves X alone."),
        P::Menu("justify_y", just, 1).tip("Y alignment: min puts the bottom on target.y (on the ground)."),
        P::Menu("justify_z", just, 0).tip("Z alignment: centre, minimum or maximum of the bounds on target.z."),
        P::Menu("fit", {"none", "uniform", "stretch"}, 0).tip("none keeps the size; uniform scales so the largest side equals the largest size component; stretch scales each axis to size."),
        P::Vec3("size", 1, 1, 1).range(0, 10).tip("Target size in metres for fit."),
    };
    d.cook = cookMatchSize;
    return d;
}
VFX_REGISTER_NODE(makeMatchSize);

} // namespace
} // namespace vfx

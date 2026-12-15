// geo.taper — scale cross-sections along an axis. Spec: docs/spec/06-nodes-geometry.md
#include "nodes/geomod/geomod_util.h"

namespace vfx {
namespace {

void cookTaper(CookContext& ctx) {
    auto g = cloneGeo(ctx.geo(0));
    const int a = ctx.menu("axis");
    const float s0 = ctx.f("scale_start"), s1 = ctx.f("scale_end");
    const Ramp& ramp = ctx.ramp("ramp");
    const BBox bb = g->bounds();
    const float len = bb.size()[a];
    if (g->pointCount() == 0) { ctx.setOutput(g); return; }
    const Vec3 c = bb.center();
    for (size_t i = 0; i < g->pointCount(); ++i) {
        Vec3 p = g->P(i);
        const float t = len > 1e-12f ? (p[a] - bb.min[a]) / len : 0.0f;
        const float s = lerp(s0, s1, ramp.evalFloat(t));
        for (int k = 0; k < 3; ++k)
            if (k != a) p[k] = c[k] + (p[k] - c[k]) * s;
        g->setP(i, p);
    }
    if (g->points.has("N") && g->primCount() > 0) g->computePointNormals();
    if (g->vertices.has("N")) g->vertices.remove("N"); // stale after a non-rigid deformation
    ctx.setOutput(g);
}

NodeTypeDef makeTaper() {
    NodeTypeDef d;
    d.name = "geo.taper";
    d.label = "Taper";
    d.category = "Geometry/Deform";
    d.description = "Scale the cross-section perpendicular to `axis` around the bounding-box centre, from scale_start at "
                    "the minimum end to scale_end at the maximum end, shaped by a ramp. Point normals are recomputed.";
    d.inputs = {geoIn()};
    d.outputs = {geoOut()};
    d.params = {
        P::Menu("axis", {"x", "y", "z"}, 1).tip("Axis along which the scale changes."),
        P::Float("scale_start", 1).range(0, 4).tip("Cross-section scale at the bounding-box minimum along the axis."),
        P::Float("scale_end", 0).range(0, 4).tip("Cross-section scale at the bounding-box maximum along the axis."),
        P::Ramp("ramp", Ramp::linear01()).tip("Blend from scale_start (0) to scale_end (1) as a function of position along the axis (0-1)."),
    };
    d.cook = cookTaper;
    return d;
}
VFX_REGISTER_NODE(makeTaper);

} // namespace
} // namespace vfx

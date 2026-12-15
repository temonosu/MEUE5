// geo.peak — move points along their normal. Spec: docs/spec/06-nodes-geometry.md
#include "nodes/geomod/geomod_util.h"

namespace vfx {
namespace {

void cookPeak(CookContext& ctx) {
    auto g = cloneGeo(ctx.geo(0));
    const float dist = ctx.f("distance");
    const std::vector<Vec3> N = geomod::pointNormals(*g);
    const std::vector<float> mask = geomod::pointMask(ctx, *g, ctx.s("mask"));
    for (size_t i = 0; i < g->pointCount(); ++i) g->setP(i, g->P(i) + N[i] * (dist * mask[i]));
    ctx.setOutput(g);
}

NodeTypeDef makePeak() {
    NodeTypeDef d;
    d.name = "geo.peak";
    d.label = "Peak";
    d.category = "Geometry/Deform";
    d.description = "Move every point along its normal N by `distance` (inflate / deflate). Normals are computed when missing; "
                    "an optional float mask attribute scales the move.";
    d.inputs = {geoIn()};
    d.outputs = {geoOut()};
    d.params = {
        P::Float("distance", 0.1).range(-1, 1).tip("Distance in metres along the normal (negative moves inward)."),
        P::String("mask", "").tip("Float point attribute that scales the effect (empty = 1 everywhere)."),
    };
    d.cook = cookPeak;
    return d;
}
VFX_REGISTER_NODE(makePeak);

} // namespace
} // namespace vfx

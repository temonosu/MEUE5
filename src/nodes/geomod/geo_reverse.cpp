// geo.reverse — flip polygon winding and normals. Spec: docs/spec/06-nodes-geometry.md
#include "core/node.h"

namespace vfx {
namespace {

void cookReverse(CookContext& ctx) {
    auto g = cloneGeo(ctx.geo(0));
    g->reverseWinding(); // also negates point and vertex N
    ctx.setOutput(g);
}

NodeTypeDef makeReverse() {
    NodeTypeDef d;
    d.name = "geo.reverse";
    d.label = "Reverse";
    d.category = "Geometry/Topology";
    d.description = "Reverse the winding of every polygon (keeping the first corner) and negate the N attribute, turning "
                    "surfaces inside out.";
    d.inputs = {geoIn()};
    d.outputs = {geoOut()};
    d.cook = cookReverse;
    return d;
}
VFX_REGISTER_NODE(makeReverse);

} // namespace
} // namespace vfx

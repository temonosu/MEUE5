// geo.merge — reference implementation of a multi-input node. Spec: docs/spec/06-nodes-geometry.md
#include "core/node.h"

namespace vfx {
namespace {

void cookMerge(CookContext& ctx) {
    auto g = std::make_shared<Geometry>();
    for (int k = 0; k < ctx.inputCount(0); ++k)
        if (GeometryPtr in = ctx.geo(0, k)) g->merge(*in);
    ctx.setOutput(g);
}

NodeTypeDef makeMerge() {
    NodeTypeDef d;
    d.name = "geo.merge";
    d.label = "Merge";
    d.category = "Geometry/Modify";
    d.description = "Combine any number of geometries into one. Attributes are unioned; missing values take defaults.";
    d.inputs = {PortDef{"geometry", DataType::Geometry, true, true, "Any number of geometries."}};
    d.outputs = {geoOut()};
    d.cook = cookMerge;
    return d;
}
VFX_REGISTER_NODE(makeMerge);

} // namespace
} // namespace vfx

// geo.blend — morph between two geometries with identical topology. Spec: docs/spec/06-nodes-geometry.md
#include "nodes/geomod/geomod_util.h"

namespace vfx {
namespace {

void cookBlend(CookContext& ctx) {
    GeometryPtr a = ctx.geo(0), b = ctx.geo(1);
    if (a->pointCount() != b->pointCount())
        ctx.fail("point counts differ (" + std::to_string(a->pointCount()) + " vs " + std::to_string(b->pointCount()) +
                 "); both inputs must share the same topology");
    auto g = cloneGeo(a);
    const float t = ctx.f("blend");
    bool blendedN = false;
    for (const std::string& name : geomod::splitNames(ctx.s("attributes"))) {
        bool found = false;
        for (AttribOwner o : {AttribOwner::Point, AttribOwner::Vertex}) {
            Attribute* da = g->attribs(o).find(name);
            const Attribute* db = b->attribs(o).find(name);
            if (!da || !db || da->type != AttribType::Float || db->type != AttribType::Float || da->tupleSize != db->tupleSize ||
                da->size() != db->size())
                continue;
            for (size_t k = 0; k < da->f.size(); ++k) da->f[k] = lerp(da->f[k], db->f[k], t);
            found = true;
            if (name == "N") blendedN = true;
        }
        if (!found) ctx.warn("attribute '" + name + "' is not a matching float point/vertex attribute on both inputs; skipped");
    }
    if (blendedN) geomod::normalizeNormals(*g);
    ctx.setOutput(g);
}

NodeTypeDef makeBlend() {
    NodeTypeDef d;
    d.name = "geo.blend";
    d.label = "Blend Shape";
    d.category = "Geometry/Deform";
    d.description = "Interpolate float point/vertex attributes (P N Cd by default) between two inputs with the same point "
                    "count (morph target). blend = 0 gives the first input, 1 the second; N is re-normalised.";
    d.inputs = {geoIn("geometry"), geoIn("target")};
    d.outputs = {geoOut()};
    d.params = {
        P::Float("blend", 0.5).range(0, 1).tip("Blend weight: 0 = first input, 1 = second input (values outside extrapolate)."),
        P::String("attributes", "P N Cd").tip("Space separated attribute names to interpolate."),
    };
    d.cook = cookBlend;
    return d;
}
VFX_REGISTER_NODE(makeBlend);

} // namespace
} // namespace vfx

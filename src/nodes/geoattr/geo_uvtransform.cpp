// geo.uvtransform — translate / rotate / scale a UV attribute around a pivot. Spec: docs/spec/06-nodes-geometry.md (REQ-GEO-071)
#include "core/node.h"

namespace vfx {
namespace {

void cookUVTransform(CookContext& ctx) {
    auto g = cloneGeo(ctx.geo(0));
    const Vec2 t = ctx.v2("translate"), s = ctx.v2("scale"), pivot = ctx.v2("pivot");
    const float a = ctx.f("rotate") * kDegToRad, c = std::cos(a), sn = std::sin(a);
    const std::string& name = ctx.s("attribute");
    if (name == "P") ctx.fail("attribute 'P' is a position, not a UV; choose a UV attribute such as 'uv'");

    int touched = 0;
    for (AttribOwner o : {AttribOwner::Point, AttribOwner::Vertex}) {
        Attribute* uv = g->attribs(o).find(name);
        if (!uv) continue;
        if (uv->type != AttribType::Float || uv->tupleSize < 2)
            ctx.fail("attribute '" + name + "' on " + attribOwnerName(o) + " must be a float vector (vec2 or larger)");
        ++touched;
        for (size_t i = 0; i < uv->size(); ++i) {
            const Vec2 q = (uv->getVec2(i) - pivot) * s; // scale, then rotate around the pivot, then translate
            uv->setVec2(i, Vec2(q.x * c - q.y * sn, q.x * sn + q.y * c) + pivot + t);
        }
    }
    if (!touched && g->pointCount() > 0) ctx.warn("no point or vertex attribute '" + name + "' found; geometry passed through unchanged");
    ctx.setOutput(g);
}

NodeTypeDef makeUVTransform() {
    NodeTypeDef d;
    d.name = "geo.uvtransform";
    d.label = "UV Transform";
    d.category = "Geometry/UV";
    d.description =
        "Translate, rotate and scale a UV attribute (point and/or vertex) around a pivot: uv' = R(S(uv - pivot)) + pivot + translate. "
        "Animate translate with $T for UV scrolling.";
    d.inputs = {geoIn()};
    d.outputs = {geoOut()};
    d.params = {
        P::Vec2("translate", 0, 0).range(-1, 1).tip("Offset added to the UVs (after rotation and scale)."),
        P::Float("rotate", 0).range(-180, 180).tip("Rotation in degrees around the pivot (counter-clockwise in u/v axes)."),
        P::Vec2("scale", 1, 1).range(-4, 4).tip("Scale around the pivot."),
        P::Vec2("pivot", 0.5, 0.5).range(0, 1).tip("Centre of rotation and scale in UV space."),
        P::String("attribute", "uv").tip("Name of the UV attribute (point or vertex float vector)."),
    };
    d.cook = cookUVTransform;
    return d;
}
VFX_REGISTER_NODE(makeUVTransform);

} // namespace
} // namespace vfx

// geo.mirror — reflect geometry across an axis-aligned plane (winding and normals fixed up).
// Spec: docs/spec/06-nodes-geometry.md §A1 REQ-GEO-030
#include "geo_common.h"

namespace vfx {
namespace {

void cookMirror(CookContext& ctx) {
    GeometryPtr in = ctx.geo(0);
    const int ax = ctx.menu("axis");
    const float offset = ctx.f("offset");
    Vec3 s(1), t(0);
    s[ax] = -1.0f;
    t[ax] = 2.0f * offset; // p' = 2 * offset - p on the mirror axis
    auto m = cloneGeo(in);
    m->transform(Mat4::translate(t) * Mat4::scale(s)); // reflects P, and N / v / up as directions
    m->reverseWinding();                                // a reflection flips the winding...
    for (AttribOwner o : {AttribOwner::Point, AttribOwner::Vertex})   // ...and reverseWinding negated N: undo that
        if (Attribute* n = m->attribs(o).find("N"); n && n->type == AttribType::Float)
            for (float& v : n->f) v = -v;
    if (ctx.b("keep_original")) {
        auto g = cloneGeo(in);
        g->merge(*m);
        ctx.setOutput(g);
    } else {
        ctx.setOutput(m);
    }
}

NodeTypeDef makeMirror() {
    NodeTypeDef d;
    d.name = "geo.mirror";
    d.label = "Mirror";
    d.category = "Geometry/Modify";
    d.description = "Reflects the input across the plane axis = offset. The mirrored copy has reversed winding and reflected N, "
                    "so normals still point outward. keep_original also outputs the input.";
    d.inputs = {geoIn()};
    d.outputs = {geoOut()};
    d.params = {
        P::Menu("axis", {"x", "y", "z"}, 0).tip("Axis perpendicular to the mirror plane."),
        P::Float("offset", 0).range(-10, 10).tip("Position of the mirror plane along the axis."),
        P::Bool("keep_original", true).tip("Output the original together with the mirrored copy."),
    };
    d.cook = cookMirror;
    return d;
}
VFX_REGISTER_NODE(makeMirror);

} // namespace
} // namespace vfx

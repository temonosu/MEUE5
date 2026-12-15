// geo.wrangle — runs a VEXpr snippet over geometry elements. Spec: docs/spec/06-nodes-geometry.md
#include "core/node.h"
#include "core/wrangle.h"

namespace vfx {
namespace {

void cookWrangle(CookContext& ctx) {
    auto g = cloneGeo(ctx.geo(0));
    static const AttribOwner owners[] = {AttribOwner::Point, AttribOwner::Vertex, AttribOwner::Primitive, AttribOwner::Detail};
    runAttribWrangle(ctx, *g, owners[ctx.menu("run_over")], ctx.s("code"));
    ctx.setOutput(g);
}

NodeTypeDef makeWrangle() {
    NodeTypeDef d;
    d.name = "geo.wrangle";
    d.label = "Attribute Wrangle";
    d.category = "Geometry/Attribute";
    d.description =
        "Run a VEX-like snippet once per element. Read and write attributes with @name (e.g. @P.y += sin(@P.x + $T); "
        "@Cd = {1,0,0}; f@mask = noise(@P * 2);). ch(\"a\") reads this node's parameters; chramp(\"ramp\", t) samples its ramps.";
    d.inputs = {geoIn()};
    d.outputs = {geoOut()};
    d.params = {
        P::Menu("run_over", {"points", "vertices", "primitives", "detail"}, 0),
        P::Code("code", "@P.y += sin(@P.x * 4 + $T * 2) * 0.1;"),
        P::Float("a", 0).range(-1, 1).tip("Free parameter, read with ch(\"a\")."),
        P::Float("b", 0).range(-1, 1),
        P::Float("c", 0).range(-1, 1),
        P::Float("d", 0).range(-1, 1),
        P::Vec3("va", 0, 0, 0).tip("Free vector parameter, read with ch(\"va\")."),
        P::Vec3("vb", 0, 0, 0),
        P::Ramp("ramp").tip("Float ramp, sampled with chramp(\"ramp\", t)."),
        P::ColorRamp("color_ramp").tip("Colour ramp, sampled with chramp(\"color_ramp\", t) (returns vec4)."),
    };
    d.cook = cookWrangle;
    return d;
}
VFX_REGISTER_NODE(makeWrangle);

} // namespace
} // namespace vfx

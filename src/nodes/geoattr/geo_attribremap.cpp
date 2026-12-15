// geo.attribremap — fit a float attribute from an input range to an output range through a ramp. Spec: docs/spec/06-nodes-geometry.md (REQ-GEO-078)
#include "geoattr_common.h"

namespace vfx {
namespace {

using namespace geoattr;

void cookAttribRemap(CookContext& ctx) {
    GeometryPtr in = ctx.geo(0);
    const std::string& name = ctx.s("name");
    if (name.empty()) { ctx.warn("no attribute name given; geometry passed through"); ctx.setOutput(in); return; }
    auto g = cloneGeo(in);
    Attribute* a = nullptr;
    for (AttribOwner o : {AttribOwner::Point, AttribOwner::Vertex, AttribOwner::Primitive, AttribOwner::Detail}) {
        AttributeSet& set = g->attribs(o);
        Attribute* f = set.find(name);
        if (!f) continue;
        if (f->type == AttribType::String) ctx.fail("attribute '" + name + "' is a string; only numeric attributes can be remapped");
        if (f->type == AttribType::Int) {
            ctx.warn("int attribute '" + name + "' was converted to float");
            f = &set.add(name, AttribType::Float, 1);
        }
        a = f;
        break;
    }
    if (!a) ctx.fail("attribute '" + name + "' not found on points, vertices, primitives or detail");
    if (a->f.empty()) { ctx.setOutput(g); return; }

    Vec2 ir = ctx.v2("input_range");
    if (ctx.b("auto_range")) {
        const auto [lo, hi] = std::minmax_element(a->f.begin(), a->f.end());
        ir = Vec2(*lo, *hi);
    }
    const Vec2 orange = ctx.v2("output_range");
    const bool clamp = ctx.b("clamp");
    const Ramp& ramp = ctx.ramp("ramp");
    const float r0 = ramp.evalFloat(0), r1 = ramp.evalFloat(1);
    const float span = ir.y - ir.x;
    for (float& v : a->f) {
        float t = std::abs(span) > 1e-20f ? (v - ir.x) / span : 0.0f;
        if (clamp) t = saturate(t);
        // Inside 0-1 the ramp shapes the value; outside (clamp off) it is extended linearly.
        const float r = t < 0 ? r0 + t * (r1 - r0) : t > 1 ? r1 + (t - 1) * (r1 - r0) : ramp.evalFloat(t);
        v = orange.x + r * (orange.y - orange.x);
    }
    ctx.setOutput(g);
}

NodeTypeDef makeAttribRemap() {
    NodeTypeDef d;
    d.name = "geo.attribremap";
    d.label = "Attribute Remap";
    d.category = "Geometry/Attribute";
    d.description =
        "Remap a float attribute: normalise from input_range (or its own min/max with auto_range), shape with a ramp, then scale to "
        "output_range. Searches point, vertex, primitive then detail attributes; every component of a vector attribute uses the same range.";
    d.inputs = {geoIn()};
    d.outputs = {geoOut()};
    d.params = {
        P::String("name", "").tip("Float attribute to remap."),
        P::Bool("auto_range", true).tip("Use the attribute's own minimum and maximum as the input range."),
        P::Vec2("input_range", 0, 1).range(-10, 10).tip("Input (min, max) mapped to 0-1 when auto_range is off."),
        P::Vec2("output_range", 0, 1).range(-10, 10).tip("Output (min, max) that 0 and 1 of the ramp map to."),
        P::Ramp("ramp", Ramp::linear01()).tip("Shaping curve applied to the normalised value."),
        P::Bool("clamp", true).tip("Clamp normalised values to 0-1 (off: values outside the input range extrapolate linearly)."),
    };
    d.cook = cookAttribRemap;
    return d;
}
VFX_REGISTER_NODE(makeAttribRemap);

} // namespace
} // namespace vfx

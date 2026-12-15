// geo.color — write Cd / Alpha as a constant, from a ramp or randomly. Spec: docs/spec/06-nodes-geometry.md (REQ-GEO-072)
#include "core/hash.h"
#include "geoattr_common.h"

namespace vfx {
namespace {

using namespace geoattr;

void cookColor(CookContext& ctx) {
    auto g = cloneGeo(ctx.geo(0));
    const int mode = ctx.menu("mode"); // 0 constant, 1 ramp, 2 random
    const Vec4 color = ctx.v4("color");
    const bool writeAlpha = ctx.b("write_alpha");
    const AttribOwner owner = ctx.menu("class") == 1 ? AttribOwner::Vertex : AttribOwner::Point;
    const uint32_t seed = (uint32_t)ctx.i("seed");
    const size_t n = g->attribs(owner).size();

    std::vector<Vec4> out(n, color);
    if (mode == 1) {
        // Source value per element, expected in 0-1.
        std::vector<float> t;
        const int src = ctx.menu("source");
        if (src <= 2) {
            const char* name = src == 2 ? "curveu" : "uv";
            if (!gatherFloat(*g, name, owner, src == 1 ? 1 : 0, t))
                ctx.fail(std::string("source '") + ctx.params().s("source") + "' needs a '" + name + "' attribute on the input");
        } else if (src <= 5) {
            const int axis = src - 3;
            const BBox bb = g->bounds();
            const float lo = bb.valid() ? bb.min[axis] : 0, hi = bb.valid() ? bb.max[axis] : 0;
            t.resize(n);
            for (size_t i = 0; i < n; ++i) {
                const Vec3 p = g->P(owner == AttribOwner::Vertex ? (size_t)g->vertexPoint[i] : i);
                t[i] = hi - lo > 1e-12f ? (p[axis] - lo) / (hi - lo) : 0.0f;
            }
        } else {
            const std::string& name = ctx.s("attribute");
            if (name.empty()) ctx.fail("source 'attribute' needs the 'attribute' parameter (a float attribute name)");
            if (!gatherFloat(*g, name, owner, 0, t)) ctx.fail("attribute '" + name + "' not found (or not numeric) on the input");
        }
        const Ramp& cr = ctx.ramp("color_ramp");
        const Ramp& ar = ctx.ramp("alpha_ramp");
        for (size_t i = 0; i < n; ++i) {
            const Vec4 c = cr.eval(t[i]);
            out[i] = Vec4(c.x * color.x, c.y * color.y, c.z * color.z, ar.evalFloat(t[i]) * color.w);
        }
    } else if (mode == 2) {
        for (size_t i = 0; i < n; ++i) {
            const uint32_t k = (uint32_t)i;
            out[i] = Vec4(rand01(k, seed, 0) * color.x, rand01(k, seed, 1) * color.y, rand01(k, seed, 2) * color.z, color.w);
        }
    }

    Attribute& cd = g->attribs(owner).addFloat("Cd", 3, 1.0f);
    for (size_t i = 0; i < n; ++i) cd.setVec3(i, out[i].xyz());
    if (writeAlpha) {
        Attribute& al = g->attribs(owner).addFloat("Alpha", 1, 1.0f);
        for (size_t i = 0; i < n; ++i) al.setFloat(i, out[i].w);
    }
    ctx.setOutput(g);
}

NodeTypeDef makeColor() {
    NodeTypeDef d;
    d.name = "geo.color";
    d.label = "Color";
    d.category = "Geometry/Color";
    d.description =
        "Write vertex colour Cd (and Alpha): a constant, a colour/alpha ramp driven by uv, curveu, the bounding box or any float "
        "attribute (ramp -> vertex colour/alpha fades for mesh effects), or a seeded random colour per element. "
        "An attribute source indexes the ramp with its raw value (0-1 expected): fit other ranges first with geo.attribremap.";
    d.inputs = {geoIn()};
    d.outputs = {geoOut()};
    const Vec4 white(1, 1, 1, 1);
    d.params = {
        P::Menu("mode", {"constant", "ramp", "random"}, 0).tip("constant: color; ramp: color_ramp/alpha_ramp of the source value; random: per-element random colour."),
        P::Color("color", 1, 1, 1, 1).tip("Constant colour and alpha. In ramp/random mode it tints the result (multiplied)."),
        P::Menu("source", {"uv_x", "uv_y", "curveu", "bbox_x", "bbox_y", "bbox_z", "attribute"}, 0)
            .tip("Ramp input (0-1): uv u/v, curveu, normalised position in the bounding box, or a float attribute.")
            .showIf("mode==ramp"),
        P::String("attribute", "").tip("Float attribute used when source = attribute (values expected in 0-1).").showIf("source==attribute"),
        P::ColorRamp("color_ramp", Ramp::colorKeys({{0.0f, white}, {1.0f, white}})).tip("Colour along the source value (ramp mode).").showIf("mode==ramp"),
        P::Ramp("alpha_ramp", Ramp::constant(1.0f)).tip("Alpha along the source value (ramp mode).").showIf("mode==ramp"),
        P::Bool("write_alpha", true).tip("Also write the float attribute Alpha."),
        P::Menu("class", {"point", "vertex"}, 0).tip("Write point or vertex attributes."),
        P::Int("seed", 0).range(0, 100).tip("Random seed (random mode).").showIf("mode==random"),
    };
    d.cook = cookColor;
    return d;
}
VFX_REGISTER_NODE(makeColor);

} // namespace
} // namespace vfx

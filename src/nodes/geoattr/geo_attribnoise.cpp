// geo.attribnoise — write fractal noise (sampled at P) into a point attribute. Spec: docs/spec/06-nodes-geometry.md (REQ-GEO-077)
#include "core/noise.h"
#include "core/parallel.h"
#include "geoattr_common.h"
#include "nodes/base/noise_limits.h"

namespace vfx {
namespace {

using namespace geoattr;

void cookAttribNoise(CookContext& ctx) {
    auto g = cloneGeo(ctx.geo(0));
    const std::string& name = ctx.s("name");
    const bool vec = ctx.menu("type") == 1;
    const int op = ctx.menu("operation"); // set, add, multiply
    const float amp = ctx.f("amplitude"), freq = ctx.f("frequency");
    const Vec3 offset = ctx.v3("offset");
    const Vec2 range = ctx.v2("range");
    if (!validAttribName(name)) ctx.fail("invalid attribute name '" + name + "' (use letters, digits and '_', not starting with a digit)");

    NoiseParams np;
    np.octaves = clampT(ctx.i("octaves"), 1, 12);
    np.seed = (uint32_t)ctx.i("seed");
    if (!limitNoise(np, maxAbsPosition(*g) * std::abs((double)freq) + maxAbsComponent(offset)))
        ctx.fail("frequency or offset is too large: the noise coordinates (P x frequency + offset) exceed 1e9; lower frequency or offset");

    // Target attribute: an existing float attribute keeps its tuple size (a float noise scales every component,
    // a vector noise drives the first three); otherwise a float or vec3 attribute is created.
    AttributeSet& set = g->points;
    Attribute* a = set.find(name);
    const bool existed = a && a->type == AttribType::Float;
    if (a && a->type != AttribType::Float) {
        if (op != 0) ctx.fail("attribute '" + name + "' is not a float attribute; use operation = set to replace it");
        a = nullptr;
    }
    const int want = vec ? 3 : 1;
    if (!a) a = &set.add(name, AttribType::Float, want);
    if (name == "P" && !vec) ctx.fail("a float noise cannot be written to 'P'; use type = vector to displace positions");
    Attribute& attr = *a;
    const int ts = attr.tupleSize;
    const float base = op == 2 ? 1.0f : 0.0f; // value of a newly created attribute before add / multiply

    parallelFor(0, (int64_t)g->pointCount(), 1024, [&](int64_t b, int64_t e) {
        for (int64_t i = b; i < e; ++i) {
            const Vec3 p = g->P((size_t)i) * freq + offset;
            Vec3 nv;
            if (vec) nv = fractalNoise3v(np, p) * amp;
            else nv = Vec3(range.x + (range.y - range.x) * saturate(fractalNoise3(np, p)));
            for (int c = 0; c < ts; ++c) {
                const float n = vec ? (c < 3 ? nv[c] : (op == 2 ? 1.0f : 0.0f)) : nv.x;
                if (vec && c >= 3 && op == 0) continue; // leave a 4th component alone
                const float old = existed ? attr.f[(size_t)i * ts + c] : base;
                attr.f[(size_t)i * ts + c] = op == 0 ? n : op == 1 ? old + n : old * n;
            }
        }
    });
    ctx.setOutput(g);
}

NodeTypeDef makeAttribNoise() {
    NodeTypeDef d;
    d.name = "geo.attribnoise";
    d.label = "Attribute Noise";
    d.category = "Geometry/Attribute";
    d.description =
        "Write fractal noise into a point attribute using P as the noise-space position. float noise is fitted to range; vector noise "
        "is in +/-amplitude (add it to P to displace). Animate offset for evolving noise.";
    d.inputs = {geoIn()};
    d.outputs = {geoOut()};
    d.params = {
        P::String("name", "noise").tip("Point attribute to write."),
        P::Menu("type", {"float", "vector"}, 0).tip("float: one value fitted to range; vector: three decorrelated noises in +/-amplitude."),
        P::Menu("operation", {"set", "add", "multiply"}, 0).tip("Replace the attribute, add the noise to it, or multiply it by the noise."),
        P::Float("amplitude", 1).range(0, 5).tip("Magnitude of vector noise (values in -amplitude..amplitude).").showIf("type==vector"),
        P::Float("frequency", 2).range(0, 20).tip("Noise frequency (lattice cells per metre)."),
        P::Vec3("offset", 0, 0, 0).range(-10, 10).tip("Offset in noise space; animate it (e.g. $T) to make the noise evolve."),
        P::Int("octaves", 3).hardRange(1, 12).tip("Number of fractal octaves."),
        P::Int("seed", 0).range(0, 100).tip("Random seed."),
        P::Vec2("range", 0, 1).range(-10, 10).tip("Output range of float noise (min, max).").showIf("type==float"),
    };
    d.cook = cookAttribNoise;
    return d;
}
VFX_REGISTER_NODE(makeAttribNoise);

} // namespace
} // namespace vfx

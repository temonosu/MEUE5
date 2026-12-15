// geo.mountain — displace points along their normal with fractal noise. Spec: docs/spec/06-nodes-geometry.md
#include "core/noise.h"
#include "core/parallel.h"
#include "nodes/base/noise_limits.h"
#include "nodes/geomod/geomod_util.h"

namespace vfx {
namespace {

void cookMountain(CookContext& ctx) {
    GeometryPtr in = ctx.geo(0);
    const float height = ctx.f("height");
    if (height == 0.0f || in->pointCount() == 0) { ctx.setOutput(in); return; }
    auto g = cloneGeo(in);
    NoiseParams np;
    np.octaves = clampT(ctx.i("octaves"), 1, 12);
    np.gain = ctx.f("gain");
    np.seed = (uint32_t)ctx.i("seed");
    const float freq = ctx.f("frequency");
    const Vec3 offset = ctx.v3("offset");
    if (!limitNoise(np, maxAbsPosition(*g) * std::abs((double)freq) + maxAbsComponent(offset)))
        ctx.fail("frequency or offset is too large: the noise coordinates (P x frequency + offset) exceed 1e9; lower frequency or offset");
    const std::vector<Vec3> N = geomod::pointNormals(*g);
    const std::vector<float> mask = geomod::pointMask(ctx, *g, ctx.s("mask"));
    parallelFor(0, (int64_t)g->pointCount(), 1024, [&](int64_t b, int64_t e) {
        for (int64_t i = b; i < e; ++i) {
            const Vec3 p = g->P((size_t)i);
            // fractalNoise3 is ~[0,1]; remap to [-1,1] and clamp so |displacement| <= height.
            const float n = clampT(fractalNoise3(np, p * freq + offset) * 2.0f - 1.0f, -1.0f, 1.0f);
            g->setP((size_t)i, p + N[(size_t)i] * (n * height * mask[(size_t)i]));
        }
    });
    if (ctx.b("recompute_normals") && g->primCount() > 0) {
        g->computePointNormals();
        g->vertices.remove("N"); // stale after displacement
    }
    ctx.setOutput(g);
}

NodeTypeDef makeMountain() {
    NodeTypeDef d;
    d.name = "geo.mountain";
    d.label = "Mountain";
    d.category = "Geometry/Deform";
    d.description = "Displace points along their normal N (computed when missing) by fractal Perlin noise. "
                    "Animate `offset` for a boiling surface. Reads N and an optional float mask attribute.";
    d.inputs = {geoIn()};
    d.outputs = {geoOut()};
    d.params = {
        P::Float("height", 0.2).range(-2, 2).tip("Maximum displacement distance in metres (|displacement| <= |height|)."),
        P::Float("frequency", 2).range(0, 20).tip("Noise frequency (features per metre)."),
        P::Vec3("offset", 0, 0, 0).range(-10, 10).tip("Noise space offset; animate it to make the surface move."),
        P::Int("octaves", 4).hardRange(1, 12).tip("Number of fractal octaves."),
        P::Float("gain", 0.5).hardRange(0, 1).tip("Amplitude multiplier per octave (roughness)."),
        P::Int("seed", 0).range(0, 100).tip("Random seed of the noise."),
        P::String("mask", "").tip("Float point attribute that scales the effect (empty = 1 everywhere)."),
        P::Bool("recompute_normals", true).tip("Recompute point normals after displacement."),
    };
    d.cook = cookMountain;
    return d;
}
VFX_REGISTER_NODE(makeMountain);

} // namespace
} // namespace vfx

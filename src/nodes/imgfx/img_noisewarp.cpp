// img.noisewarp — distorts UVs with built-in fractal noise. Spec: docs/spec/07-nodes-image.md §B2 (REQ-IMG-044)
#include "core/noise.h"
#include "nodes/base/noise_limits.h"
#include "nodes/imgfx/imgfx_common.h"

namespace vfx {
namespace {

void cookNoiseWarp(CookContext& ctx) {
    ImagePtr in = ctx.image(0);
    const float strength = clampT(ctx.f("strength"), -10.0f, 10.0f);
    if (in->empty() || strength == 0.0f) { ctx.setOutput(in); return; }
    NoiseParams np;
    np.octaves = clampT(ctx.i("octaves"), 1, 12);
    np.seed = (uint32_t)ctx.i("seed");
    float freq = clampT(ctx.f("scale"), 0.01f, 1024.0f);
    if (ctx.b("tileable")) { // whole number of cells across the image -> the offset field wraps seamlessly
        freq = std::max(1.0f, std::round(freq));
        np.period[0] = np.period[1] = (int)freq;
    }
    const Vec3 off = ctx.v3("offset");
    if (!limitNoise(np, std::max((double)freq * (1.0 + std::max(std::abs((double)off.x), std::abs((double)off.y))), std::abs((double)off.z))))
        ctx.fail("offset is too large: the noise coordinates exceed 1e9 lattice cells; lower offset or scale");
    const float W = (float)in->width, H = (float)in->height;
    auto out = std::make_shared<Image>(in->width, in->height);
    fillPixels(*out, [&](int x, int y, float u, float v) {
        const Vec3 n = fractalNoise3v(np, Vec3((u + off.x) * freq, (v + off.y) * freq, off.z));
        return imgfx::samplePx(*in, x + n.x * strength * W, y + n.y * strength * H, WrapMode::Repeat);
    });
    ctx.setOutput(out);
}

NodeTypeDef makeNoiseWarp() {
    NodeTypeDef d;
    d.name = "img.noisewarp";
    d.label = "Noise Warp";
    d.category = "Image/Warp";
    d.description = "Distorts the image with built-in fractal noise. Use it for the wobble of flames, smoke and magic; animate offset.z for evolving turbulence.";
    d.inputs = {imageIn()};
    d.outputs = {imageOut()};
    d.params = {
        P::Float("strength", 0.05).range(0, 0.25).hardRange(-10, 10).tip("Maximum displacement in UV units. 0 leaves the image unchanged."),
        P::Float("scale", 4).range(1, 32).hardRange(0.01, 1024).tip("Number of noise cells across the image (rounded when tileable)."),
        P::Int("octaves", 3).hardRange(1, 12).tip("Fractal octaves: more adds finer wobble."),
        P::Vec3("offset", 0, 0, 0).range(-4, 4).tip("x, y: scroll the noise in UV; z: evolution (animate with $T for turbulence)."),
        P::Int("seed", 0).range(0, 1000).tip("Random seed of the noise."),
        P::Bool("tileable", true).tip("Make the distortion field periodic so tileable inputs stay seamless."),
    };
    d.cook = cookNoiseWarp;
    return d;
}
VFX_REGISTER_NODE(makeNoiseWarp);

} // namespace
} // namespace vfx

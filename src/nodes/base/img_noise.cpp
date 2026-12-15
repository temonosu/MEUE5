// img.noise — reference implementation of an image generator. Spec: docs/spec/07-nodes-image.md
#include "core/noise.h"
#include "nodes/base/img_common.h"
#include "nodes/base/noise_limits.h"

namespace vfx {
namespace {

void cookNoise(CookContext& ctx) {
    NoiseParams np;
    parseNoiseBasis(ctx.s("basis"), np.basis);
    parseFractalMode(ctx.s("fractal"), np.fractal);
    np.octaves = ctx.i("octaves");
    np.lacunarity = ctx.f("lacunarity");
    np.gain = ctx.f("gain");
    np.seed = (uint32_t)ctx.i("seed");
    np.jitter = ctx.f("jitter");
    const bool tile = ctx.b("tileable");
    const Vec2 stretch = ctx.v2("stretch");
    Vec2 freq(ctx.f("scale") * stretch.x, ctx.f("scale") * stretch.y);
    const Vec3 offset = ctx.v3("offset");
    np.period[2] = std::max(0, ctx.i("loop_period")); // evolution (offset.z) repeats every loop_period units
    // Largest lattice coordinate of the first octave; octaves that would leave the range of the noise
    // basis are dropped (lacunarity 16 x 12 octaves, or a huge scale, used to give an all-NaN image).
    const double maxCoord = std::max({(std::abs((double)freq.x) + 1.0) * (1.0 + std::abs((double)offset.x)),
                                      (std::abs((double)freq.y) + 1.0) * (1.0 + std::abs((double)offset.y)), std::abs((double)offset.z)});
    if (!limitNoise(np, maxCoord))
        ctx.fail("scale, stretch or offset is too large: the noise coordinates exceed 1e9 lattice cells; lower scale x stretch or offset");
    if (tile) { // an integer number of lattice cells across the image makes the result wrap seamlessly
        freq.x = std::max(1.0f, std::round(freq.x));
        freq.y = std::max(1.0f, std::round(freq.y));
        np.period[0] = (int)freq.x;
        np.period[1] = (int)freq.y;
    }
    const bool invert = ctx.b("invert");

    auto img = newImage(ctx);
    fillPixels(*img, [&](int, int, float u, float v) {
        float n = fractalNoise3(np, Vec3((u + offset.x) * freq.x, (v + offset.y) * freq.y, offset.z));
        if (invert) n = 1.0f - n;
        return Vec4(n, n, n, 1.0f);
    });
    ctx.setOutput(img);
}

NodeTypeDef makeNoise() {
    NodeTypeDef d;
    d.name = "img.noise";
    d.label = "Noise";
    d.category = "Image/Generate";
    d.description =
        "Fractal noise texture (greyscale, 0-1). Tileable by default. Animate with offset (e.g. z = $T for evolution); "
        "set loop_period to make the evolution loop seamlessly.";
    d.outputs = {imageOut()};
    d.params = resolutionParams();
    for (ParamDef p : {
             P::Menu("basis", {"perlin", "value", "worley_f1", "worley_f2", "worley_f2f1", "cell"}, 0)
                 .tip("perlin/value: smooth; worley_f1: cells (distance to nearest point); worley_f2f1: cracks/veins; cell: random flat cells."),
             P::Menu("fractal", {"fbm", "turbulence", "ridged", "billow"}, 0),
             P::Float("scale", 4).range(1, 64).tip("Number of noise cells across the image (rounded when tileable)."),
             P::Vec2("stretch", 1, 1).range(0.1, 8).tip("Per-axis frequency multiplier (anisotropic noise)."),
             P::Int("octaves", 4).hardRange(1, 12),
             P::Float("lacunarity", 2).hardRange(1, 16).tip("Frequency multiplier per octave (rounded when tileable). Octaves finer than the noise lattice can resolve are dropped."),
             P::Float("gain", 0.5).hardRange(0, 1).tip("Amplitude multiplier per octave (roughness)."),
             P::Vec3("offset", 0, 0, 0).range(-4, 4).tip("x, y: scroll in UV units; z: evolution through the 3D noise."),
             P::Int("seed", 0).range(0, 1000),
             P::Bool("tileable", true),
             P::Int("loop_period", 0).hardRange(0, 4096).tip("If > 0 the noise repeats every this many units of offset.z (looping animation)."),
             P::Float("jitter", 1).hardRange(0, 1).tip("Randomness of Worley feature points."),
             P::Bool("invert", false),
         })
        d.params.push_back(std::move(p));
    d.cook = cookNoise;
    return d;
}
VFX_REGISTER_NODE(makeNoise);

} // namespace
} // namespace vfx

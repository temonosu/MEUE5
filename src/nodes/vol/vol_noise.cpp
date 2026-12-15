// vol.noise — fractal noise density, optionally combined with an input volume. Spec: docs/spec/08-nodes-sim-volume.md REQ-VOL-006
#include "core/noise.h"
#include "nodes/base/noise_limits.h"
#include "nodes/vol/vol_common.h"

namespace vfx {
namespace {
using namespace volnode;

void cookVolNoise(CookContext& ctx) {
    VolumePtr in = ctx.volume(0);
    requireScalar(ctx, in, "vol.noise input");
    auto vol = in ? gridLike(*in, 1) : newGrid(ctx, 1);
    const NoiseLattice lat = noiseLattice(*vol, ctx.f("frequency"), ctx.v3("offset"), ctx.b("tileable"));
    NoiseParams np;
    np.octaves = clampT(ctx.i("octaves"), 1, 12);
    np.gain = ctx.f("gain");
    np.seed = (uint32_t)ctx.i("seed");
    for (int a = 0; a < 3; ++a) np.period[a] = lat.period[a];
    if (!limitNoise(np, latticeExtent(*vol, lat)))
        ctx.fail("frequency or offset is too large: the noise coordinates exceed 1e9; lower frequency or offset, or move the box closer to the origin");
    const float contrast = ctx.f("contrast"), bias = ctx.f("bias");
    const int mode = in ? ctx.menu("mode") : 0; // without an input the noise is written directly
    fillVoxels(*vol, [&](int x, int y, int z, Vec3 p) {
        const float n = saturate((fractalNoise3(np, lat.map(p)) - 0.5f) * contrast + 0.5f + bias);
        const float base = mode ? in->scalar(x, y, z) : 0.0f;
        switch (mode) {
            case 1: return Vec3(base * n);                    // multiply
            case 2: return Vec3(base + n);                    // add
            case 3: return Vec3(std::max(0.0f, base - n));    // erode
            default: return Vec3(n);                          // set
        }
    });
    ctx.setOutput(vol);
}

NodeTypeDef makeVolNoise() {
    NodeTypeDef d;
    d.name = "vol.noise";
    d.label = "Volume Noise";
    d.category = "Volume/Generate";
    d.description =
        "Fractal noise density (0-1). Without an input it creates a new grid; with an input it uses that grid and multiplies, "
        "adds or erodes (subtracts, breaking edges up into wispy clouds) the input density. Use for clouds, smoke puffs "
        "and noisy masks for volume textures.";
    d.inputs = {volumeIn("volume", true)};
    d.outputs = {volumeOut()};
    d.params = withParams(gridParams(), {
        P::Float("frequency", 2).range(0.05, 16).minHard(0).tip("Noise features per metre (rounded to whole periods per box size when tileable)."),
        P::Int("octaves", 4).hardRange(1, 12).tip("Fractal octaves; more adds finer detail."),
        P::Float("gain", 0.5).hardRange(0, 1).tip("Amplitude multiplier per octave (roughness)."),
        P::Vec3("offset", 0, 0, 0).range(-10, 10).tip("Shift in noise space; animate to make the noise drift or evolve."),
        P::Int("seed", 0).range(0, 1000).tip("Random seed; the same seed always gives the same noise."),
        P::Float("contrast", 1).range(0, 8).tip("Contrast around 0.5 (applied before bias, result clamped to 0-1)."),
        P::Float("bias", 0).range(-1, 1).tip("Added after contrast (raises or lowers the overall density)."),
        P::Menu("mode", {"set", "multiply", "add", "erode"}, 0).tip("How the noise combines with the input: set = replace, multiply = mask, add, erode = subtract from the density (clamped at 0). Ignored without an input."),
        P::Bool("tileable", false).tip("Make the noise periodic over the box so opposite faces match."),
    });
    d.cook = cookVolNoise;
    return d;
}
VFX_REGISTER_NODE(makeVolNoise);

} // namespace
} // namespace vfx

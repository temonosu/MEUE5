// img.rendervolume — ray-marches a density volume to an image (smoke / fire previews, six-way lighting bakes).
// Spec: docs/spec/09-render-preview.md (REQ-RENDER-012)
#include "render/render_node_common.h"

namespace vfx {
namespace {

Ramp defaultFireRamp() {
    return Ramp::colorKeys({{0.0f, Vec4(0, 0, 0, 1)},
                            {0.35f, Vec4(0.8f, 0.08f, 0.01f, 1)},
                            {0.65f, Vec4(1.0f, 0.45f, 0.05f, 1)},
                            {1.0f, Vec4(1.0f, 0.95f, 0.85f, 1)}});
}

void cookRenderVolume(CookContext& ctx) {
    VolumePtr density = ctx.volume(0);
    VolumePtr temperature = ctx.hasInput(1) ? ctx.volume(1) : nullptr;
    if (density->components != 1)
        ctx.fail("density input is a vector volume (" + std::to_string(density->components) +
                 " components); connect a scalar density volume (e.g. extract the density field or use its length)");
    if (temperature && temperature->components != 1)
        ctx.fail("temperature input is a vector volume; connect a scalar temperature volume");

    VolumeRenderOptions o;
    o.width = clampT(ctx.i("width"), 1, 8192);
    o.height = clampT(ctx.i("height"), 1, 8192);
    if (!parseVolumeOutput(ctx.s("output"), o.output))
        ctx.fail("unknown output '" + ctx.s("output") + "' (use beauty, alpha, sixway_positive or sixway_negative)");
    o.densityScale = std::max(0.0f, ctx.f("density_scale"));
    o.shadowDensity = std::max(0.0f, ctx.f("shadow_density"));
    o.steps = clampT(ctx.i("steps"), 1, 1024);
    o.shadowSteps = clampT(ctx.i("shadow_steps"), 1, 256);
    o.lightDir = ctx.v3("light_dir");
    o.lightColor = ctx.v4("light_color").xyz();
    o.ambient = ctx.v4("ambient").xyz();
    o.albedo = ctx.v4("albedo").xyz();
    o.temperature = temperature && !temperature->empty() ? temperature.get() : nullptr;
    o.emissionRamp = &ctx.ramp("emission_ramp");
    o.emissionScale = std::max(0.0f, ctx.f("emission_scale"));
    o.background = ctx.v4("background");
    BBox b;
    if (!density->empty()) {
        b.expand(density->bmin);
        b.expand(density->bmax);
    }
    o.camera = renderCameraFromParams(ctx, b, (float)o.width / (float)o.height);
    o.autoFrame = false; // framing (with the margin parameter) is already applied
    if (ctx.cancelled()) ctx.fail("cancelled");
    ctx.setOutput(renderVolume(*density, o));
}

NodeTypeDef makeRenderVolume() {
    NodeTypeDef d;
    d.name = "img.rendervolume";
    d.label = "Render Volume";
    d.category = "Image/Render";
    d.description =
        "Ray-marches a scalar density volume (with optional temperature for fire emission) to an RGBA image. For smoke / explosion "
        "six-way lighting textures render sixway_positive and sixway_negative (orthographic, manual camera) and write both with "
        "img.flipbook -> out.flipbook; beauty gives a lit preview, alpha the opacity only.";
    d.inputs = {volumeIn("density"), volumeIn("temperature", true)};
    d.outputs = {imageOut()};
    d.params = renderCameraParams();
    for (ParamDef p : {
             P::Menu("output", {"beauty", "alpha", "sixway_positive", "sixway_negative"}, 0)
                 .tip("beauty: lit smoke + emission; alpha: opacity; sixway_positive: R/G/B = lit from right/top/back, A = opacity; "
                      "sixway_negative: R/G/B = lit from left/bottom/front, A = emission. Directions are relative to the camera."),
             P::Float("density_scale", 8).range(0, 64).minHard(0).tip("Extinction per metre for density 1 (higher = thicker smoke)."),
             P::Float("shadow_density", 1).range(0, 4).minHard(0).tip("Multiplier on extinction along shadow rays (lower = brighter, softer self-shadowing)."),
             P::Int("steps", 96).hardRange(1, 1024).tip("Ray-march steps across the volume bounds (quality vs speed)."),
             P::Int("shadow_steps", 24).hardRange(1, 256).tip("Steps of each shadow ray toward the light."),
             P::Vec3("light_dir", -0.4, -0.8, -0.45).range(-1, 1).tip("Direction the light travels in world space (beauty)."),
             P::Color("light_color", 1, 1, 1, 1).tip("Light colour and intensity (beauty)."),
             P::Color("ambient", 0.15, 0.17, 0.2, 1).tip("Ambient (sky) light added to every sample (beauty)."),
             P::Color("albedo", 1, 1, 1, 1).tip("Scattering colour of the smoke (beauty)."),
             P::ColorRamp("emission_ramp", defaultFireRamp()).tip("Emission colour by temperature (0-1): black -> red -> orange -> white."),
             P::Float("emission_scale", 1).range(0, 10).minHard(0).tip("Emission intensity multiplier (needs the temperature input)."),
             P::Color("background", 0, 0, 0, 0).tip("Background colour for beauty; alpha 0 gives a transparent background."),
         })
        d.params.push_back(std::move(p));
    d.cook = cookRenderVolume;
    return d;
}
VFX_REGISTER_NODE(makeRenderVolume);

} // namespace
} // namespace vfx

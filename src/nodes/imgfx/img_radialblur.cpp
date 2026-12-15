// img.radialblur — zoom (radial) or spin (rotational) blur around a centre. Spec: docs/spec/07-nodes-image.md §B2 (REQ-IMG-042)
#include "nodes/imgfx/imgfx_common.h"

namespace vfx {
namespace {

void cookRadialBlur(CookContext& ctx) {
    ImagePtr in = ctx.image(0);
    const float strength = clampT(ctx.f("strength"), -4.0f, 4.0f);
    const int samples = clampT(ctx.i("samples"), 1, 1024);
    if (strength == 0.0f || samples < 2 || in->empty()) { ctx.setOutput(in); return; }
    const bool spin = ctx.menuIs("mode", "spin");
    const WrapMode wrap = imgfx::wrapMode(ctx);
    const Vec2 c = ctx.v2("center");
    const float W = (float)in->width, H = (float)in->height;
    auto out = std::make_shared<Image>(in->width, in->height);
    fillPixels(*out, [&](int, int, float u, float v) {
        // Work in pixel units so that spin is round on non-square images.
        const Vec2 d((u - c.x) * W, (v - c.y) * H);
        Vec4 acc(0);
        for (int s = 0; s < samples; ++s) {
            const float t = (float)s / (samples - 1);
            Vec2 p;
            if (spin) { // rotate by up to +-strength*180 degrees / 2 around the centre
                const float a = (t - 0.5f) * strength * kPi, ca = std::cos(a), sa = std::sin(a);
                p = Vec2(d.x * ca - d.y * sa, d.x * sa + d.y * ca);
            } else { // scale towards the centre by up to `strength`
                p = d * (1.0f - strength * t);
            }
            acc += imgfx::samplePx(*in, c.x * W + p.x - 0.5f, c.y * H + p.y - 0.5f, wrap);
        }
        return acc / (float)samples;
    });
    ctx.setOutput(out);
}

NodeTypeDef makeRadialBlur() {
    NodeTypeDef d;
    d.name = "img.radialblur";
    d.label = "Radial Blur";
    d.category = "Image/Filter";
    d.description = "Zoom blur (streaks towards a centre) or spin blur (rotational smear). Use it for explosions, light rays, warp-speed and vortex textures. The result is not tileable, even for a tileable input: the blur direction depends on the position relative to the centre.";
    d.inputs = {imageIn()};
    d.outputs = {imageOut()};
    d.params = {
        P::Menu("mode", {"zoom", "spin"}, 0).tip("zoom: streaks along the radius; spin: smear around the centre."),
        P::Vec2("center", 0.5, 0.5).range(0, 1).tip("Blur centre in UV (0,0 = top-left)."),
        P::Float("strength", 0.2).range(0, 1).hardRange(-4, 4).tip("zoom: fraction of the distance to the centre that is smeared; spin: arc of strength x 180 degrees."),
        P::Int("samples", 32).range(2, 128).hardRange(1, 1024).tip("Samples per pixel; raise for strong blurs to avoid banding."),
        imgfx::wrapParam().tip("How pixels outside the image are read while blurring (edge sampling only): repeat wraps around, clamp extends the edge, "
                               "mirror reflects, black reads transparent black. It does not make the result tileable."),
    };
    d.cook = cookRadialBlur;
    return d;
}
VFX_REGISTER_NODE(makeRadialBlur);

} // namespace
} // namespace vfx

// img.directionalblur — linear motion-style blur along an angle. Spec: docs/spec/07-nodes-image.md §B2 (REQ-IMG-041)
#include "nodes/imgfx/imgfx_common.h"

namespace vfx {
namespace {

void cookDirectionalBlur(CookContext& ctx) {
    ImagePtr in = ctx.image(0);
    const float dist = clampT(ctx.f("distance"), 0.0f, 8192.0f);
    const int samples = clampT(ctx.i("samples"), 1, 1024);
    if (dist <= 0.0f || samples < 2 || in->empty()) { ctx.setOutput(in); return; }
    const float a = ctx.f("angle") * kDegToRad;
    const Vec2 dir(std::cos(a), -std::sin(a)); // angle is counter-clockwise on screen; image y points down
    const WrapMode wrap = imgfx::wrapMode(ctx);
    auto out = std::make_shared<Image>(in->width, in->height);
    // Symmetric segment of length `distance` centred on the pixel, sampled uniformly.
    fillPixels(*out, [&](int x, int y, float, float) {
        Vec4 acc(0);
        for (int s = 0; s < samples; ++s) {
            const float t = ((float)s / (samples - 1) - 0.5f) * dist;
            acc += imgfx::samplePx(*in, x + dir.x * t, y + dir.y * t, wrap);
        }
        return acc / (float)samples;
    });
    ctx.setOutput(out);
}

NodeTypeDef makeDirectionalBlur() {
    NodeTypeDef d;
    d.name = "img.directionalblur";
    d.label = "Directional Blur";
    d.category = "Image/Filter";
    d.description = "Blurs along one direction (symmetric streak). Use it for speed lines, rain streaks, stretched sparks and wind-swept smoke textures.";
    d.inputs = {imageIn()};
    d.outputs = {imageOut()};
    d.params = {
        P::Float("angle", 0).range(-180, 180).tip("Streak direction in degrees: 0 = horizontal, 90 = vertical (counter-clockwise on screen)."),
        P::Float("distance", 16).range(0, 128).hardRange(0, 8192).tip("Total streak length in pixels (centred on each pixel)."),
        P::Int("samples", 32).range(2, 128).hardRange(1, 1024).tip("Samples along the streak; raise for long distances to avoid banding."),
        imgfx::wrapParam(),
    };
    d.cook = cookDirectionalBlur;
    return d;
}
VFX_REGISTER_NODE(makeDirectionalBlur);

} // namespace
} // namespace vfx

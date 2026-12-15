// img.blend — layer blending of two images. Spec: docs/spec/07-nodes-image.md (REQ-IMG-014)
#include "nodes/img/img_util.h"

namespace vfx {
namespace {

enum Mode { Normal, Add, Subtract, Multiply, Screen, Overlay, Max, Min, Difference, Divide, SoftLight };

float blendChannel(int mode, float a, float b) {
    switch (mode) {
        case Add: return a + b;
        case Subtract: return a - b;
        case Multiply: return a * b;
        case Screen: return 1.0f - (1.0f - a) * (1.0f - b);
        case Overlay: return a < 0.5f ? 2.0f * a * b : 1.0f - 2.0f * (1.0f - a) * (1.0f - b);
        case Max: return std::max(a, b);
        case Min: return std::min(a, b);
        case Difference: return std::abs(a - b);
        case Divide: return b != 0.0f ? imgutil::finiteOr0(a / b) : 0.0f;
        case SoftLight: { // W3C compositing formula
            if (b <= 0.5f) return a - (1.0f - 2.0f * b) * a * (1.0f - a);
            const float da = a <= 0.25f ? ((16.0f * a - 12.0f) * a + 4.0f) * a : std::sqrt(std::max(a, 0.0f));
            return a + (2.0f * b - 1.0f) * (da - a);
        }
        default: return b; // normal
    }
}

void cookBlend(CookContext& ctx) {
    ImagePtr a = ctx.image(0);
    const ImagePtr b = matchSize(ctx.image(1), a->width, a->height);
    const ImagePtr mask = matchSize(ctx.image(2), a->width, a->height);
    const int mode = ctx.menu("mode");
    const float opacity = ctx.f("opacity");
    const bool rgba = ctx.menuIs("channels", "rgba");
    const bool clamp = ctx.b("clamp");

    auto out = imgutil::mapPixels(*a, [&](Vec4 ca, int x, int y) {
        const Vec4 cb = b->at(x, y);
        const float m = opacity * (mask ? luminance(mask->at(x, y)) : 1.0f);
        const float k = m * cb.w; // the foreground's alpha acts as coverage
        Vec4 r = ca;
        for (int c = 0; c < 3; ++c) r[c] = lerp(ca[c], blendChannel(mode, ca[c], cb[c]), k);
        if (rgba) r.w = mode == Normal ? lerp(ca.w, 1.0f, k) : lerp(ca.w, blendChannel(mode, ca.w, cb.w), m);
        if (clamp)
            for (int c = 0; c < 4; ++c) r[c] = saturate(r[c]);
        return r;
    });
    ctx.setOutput(out);
}

NodeTypeDef makeBlend() {
    NodeTypeDef d;
    d.name = "img.blend";
    d.label = "Blend";
    d.category = "Image/Color";
    d.description =
        "Composites image b (foreground) over a (background) with a Photoshop-style blend mode, opacity and optional "
        "mask. Use it to layer noises, add details, multiply masks or screen glows together.";
    d.inputs = {imageIn("a"), imageIn("b"), imageIn("mask", true)};
    d.outputs = {imageOut()};
    d.params = {
        P::Menu("mode", {"normal", "add", "subtract", "multiply", "screen", "overlay", "max", "min", "difference", "divide", "soft_light"}, 0)
            .tip("Blend mode applied per channel (a = background, b = foreground). divide by 0 gives 0."),
        P::Float("opacity", 1).range(0, 1).tip("Strength of the blend (0 = a unchanged). Multiplied by the mask luminance and b's alpha."),
        P::Menu("channels", {"rgb", "rgba"}, 0).tip("rgb keeps a's alpha; rgba also blends alpha (normal: alpha over)."),
        P::Bool("clamp", false).tip("Clamp the result to 0-1."),
    };
    d.cook = cookBlend;
    return d;
}
VFX_REGISTER_NODE(makeBlend);

} // namespace
} // namespace vfx

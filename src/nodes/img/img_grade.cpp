// img.grade — lift / gamma / gain, contrast around a pivot (log space), saturation. Spec: docs/spec/07-nodes-image.md
// REQ-IMG-072; design: docs/spec/21-quality.md §6.
#include "nodes/img/img_util.h"

namespace vfx {
namespace {

void cookGrade(CookContext& ctx) {
    ImagePtr in = ctx.image(0);
    const Vec4 lift = ctx.v4("lift"), gamma = ctx.v4("gamma"), gain = ctx.v4("gain");
    const float contrast = clampT(ctx.f("contrast"), 0.0f, 16.0f), pivot = clampT(ctx.f("pivot"), 1e-4f, 100.0f);
    const float sat = clampT(ctx.f("saturation"), 0.0f, 16.0f), mix = saturate(ctx.f("mix"));
    auto out = imgutil::mapPixels(*in, [&](Vec4 c, int, int) {
        Vec3 v = c.xyz();
        for (int k = 0; k < 3; ++k) {
            float x = imgutil::finiteOr0(v[k]);
            x = x * gain[k] + lift[k] * (1.0f - saturate(x)); // lift raises the blacks, gain scales the whites
            const float g = std::max(1e-3f, gamma[k]);
            if (x > 0 && g != 1.0f) x = std::pow(x, 1.0f / g);
            if (x > 0 && contrast != 1.0f) x = pivot * std::pow(x / pivot, contrast); // log-space contrast keeps HDR ratios
            v[k] = x;
        }
        if (sat != 1.0f) {
            const float l = luminance(Vec4(v, 0));
            v = lerp(Vec3(l), v, sat);
        }
        for (int k = 0; k < 3; ++k) v[k] = imgutil::finiteOr0(lerp(c[k], v[k], mix));
        return Vec4(v, c.w);
    });
    ctx.setOutput(out);
}

NodeTypeDef makeGrade() {
    NodeTypeDef d;
    d.name = "img.grade";
    d.label = "Color Grade";
    d.category = "Image/Color";
    d.description =
        "Colour grade in linear space (works on HDR values): per-channel lift (raises blacks), gamma (midtones) and gain "
        "(whites), contrast around a pivot grey in log space (keeps hot cores proportionally brighter), and saturation. "
        "Use it to give fire / smoke flipbooks a consistent, punchy look before tone mapping.";
    d.inputs = {imageIn()};
    d.outputs = {imageOut()};
    d.params = {
        P::Color("lift", 0, 0, 0, 1).tip("Added to dark values (RGB): x + lift * (1 - x)."),
        P::Color("gamma", 1, 1, 1, 1).tip("Per-channel gamma: x^(1/gamma) (> 1 brightens midtones)."),
        P::Color("gain", 1, 1, 1, 1).tip("Per-channel multiplier."),
        P::Float("contrast", 1).range(0.25, 3).hardRange(0, 16).tip("Contrast in log space around pivot: pivot * (x / pivot)^contrast."),
        P::Float("pivot", 0.18).range(0.01, 1).hardRange(1e-4, 100).tip("Grey level kept by the contrast (0.18 = scene mid grey)."),
        P::Float("saturation", 1).range(0, 3).hardRange(0, 16).tip("0 = grey, 1 = unchanged, > 1 more saturated."),
        P::Float("mix", 1).hardRange(0, 1).tip("Blend between the input (0) and the graded result (1)."),
    };
    d.cook = cookGrade;
    return d;
}
VFX_REGISTER_NODE(makeGrade);

} // namespace
} // namespace vfx

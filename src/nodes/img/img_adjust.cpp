// img.adjust — exposure / brightness / contrast / saturation / hue / gamma. Spec: docs/spec/07-nodes-image.md (REQ-IMG-017)
#include "nodes/img/img_util.h"

namespace vfx {
namespace {

void cookAdjust(CookContext& ctx) {
    ImagePtr in = ctx.image(0);
    const float gain = std::exp2(std::clamp(ctx.f("exposure"), -64.0f, 64.0f));
    const float bright = ctx.f("brightness"), contrast = ctx.f("contrast"), sat = ctx.f("saturation");
    const float hue = wrapf(ctx.f("hue_shift"), 360.0f) / 360.0f;
    const float invGamma = 1.0f / std::max(ctx.f("gamma"), 1e-3f);
    auto out = imgutil::mapPixels(*in, [&](Vec4 c, int, int) {
        Vec3 v = c.xyz() * gain + Vec3(bright);
        v = (v - Vec3(0.5f)) * contrast + Vec3(0.5f);
        if (sat != 1.0f) {
            const float l = luminance(Vec4(v, 0));
            v = lerp(Vec3(l), v, sat);
        }
        if (hue != 0.0f && hue != 1.0f) {
            // HSV hue rotation; negative values are handled by shifting the colour into the positive range.
            const float lo = std::min({v.x, v.y, v.z, 0.0f});
            Vec3 hsv = rgbToHsv(v - Vec3(lo));
            hsv.x = fract(hsv.x + hue);
            v = hsvToRgb(hsv) + Vec3(lo);
        }
        if (invGamma != 1.0f)
            for (int k = 0; k < 3; ++k) v[k] = v[k] > 0 ? std::pow(v[k], invGamma) : v[k];
        for (int k = 0; k < 3; ++k) v[k] = imgutil::finiteOr0(v[k]);
        return Vec4(v, c.w);
    });
    ctx.setOutput(out);
}

NodeTypeDef makeAdjust() {
    NodeTypeDef d;
    d.name = "img.adjust";
    d.label = "Color Adjust";
    d.category = "Image/Color";
    d.description =
        "Colour correction in linear space: exposure (stops), brightness, contrast, saturation, hue shift and gamma, "
        "applied in that order to RGB. Use it to tweak the intensity or tint of a texture without a gradient map.";
    d.inputs = {imageIn()};
    d.outputs = {imageOut()};
    d.params = {
        P::Float("exposure", 0).range(-8, 8).tip("Exposure in stops: +1 doubles the RGB values."),
        P::Float("brightness", 0).range(-1, 1).tip("Value added to RGB."),
        P::Float("contrast", 1).range(0, 4).tip("Contrast around mid grey 0.5 (1 = unchanged)."),
        P::Float("saturation", 1).range(0, 4).tip("0 = luminance grey, 1 = unchanged, > 1 more saturated."),
        P::Float("hue_shift", 0).range(-180, 180).tip("Hue rotation in degrees (120 turns red into green)."),
        P::Float("gamma", 1).range(0.1, 4).minHard(0.001).tip("Gamma applied last: x^(1/gamma) (> 1 brightens midtones)."),
    };
    d.cook = cookAdjust;
    return d;
}
VFX_REGISTER_NODE(makeAdjust);

} // namespace
} // namespace vfx

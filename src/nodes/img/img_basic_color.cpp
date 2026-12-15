// img.invert / img.clamp / img.posterize / img.premultiply — simple per-channel colour operations.
// Spec: docs/spec/07-nodes-image.md (REQ-IMG-018, 019, 023, 026)
#include "nodes/img/img_util.h"

namespace vfx {
namespace {

NodeTypeDef makeInvert() {
    NodeTypeDef d;
    d.name = "img.invert";
    d.label = "Invert";
    d.category = "Image/Color";
    d.description = "Inverts the selected channels (1 - x). Use it to flip masks, e.g. to turn an erosion map into its opposite.";
    d.inputs = {imageIn()};
    d.outputs = {imageOut()};
    d.params = {imgutil::channelsParam(0)};
    d.cook = [](CookContext& ctx) {
        ctx.setOutput(imgutil::mapChannels(*ctx.image(0), imgutil::channelMask(ctx.s("channels")), [](float x) { return 1.0f - x; }));
    };
    return d;
}
VFX_REGISTER_NODE(makeInvert);

NodeTypeDef makeClamp() {
    NodeTypeDef d;
    d.name = "img.clamp";
    d.label = "Clamp";
    d.category = "Image/Color";
    d.description = "Clamps the selected channels to [min, max]. Use it before exporting to 8-bit or to cut HDR highlights.";
    d.inputs = {imageIn()};
    d.outputs = {imageOut()};
    d.params = {
        P::Float("min", 0).range(0, 1).tip("Lower bound."),
        P::Float("max", 1).range(0, 1).tip("Upper bound (if below min, everything becomes min)."),
        imgutil::channelsParam(1),
    };
    d.cook = [](CookContext& ctx) {
        const float lo = ctx.f("min"), hi = std::max(lo, ctx.f("max"));
        ctx.setOutput(imgutil::mapChannels(*ctx.image(0), imgutil::channelMask(ctx.s("channels")),
                                           [&](float x) { return std::isnan(x) ? lo : std::clamp(x, lo, hi); }));
    };
    return d;
}
VFX_REGISTER_NODE(makeClamp);

NodeTypeDef makePosterize() {
    NodeTypeDef d;
    d.name = "img.posterize";
    d.label = "Posterize";
    d.category = "Image/Color";
    d.description =
        "Quantises the selected channels to a number of evenly spaced levels between 0 and 1. Use it for toon / "
        "stylised VFX looks with hard colour bands.";
    d.inputs = {imageIn()};
    d.outputs = {imageOut()};
    d.params = {
        P::Int("steps", 4).hardRange(2, 256).tip("Number of output levels (values 0, 1/(steps-1), ..., 1; out-of-range input is clamped)."),
        imgutil::channelsParam(0),
    };
    d.cook = [](CookContext& ctx) {
        const int n = std::clamp(ctx.i("steps"), 2, 256);
        ctx.setOutput(imgutil::mapChannels(*ctx.image(0), imgutil::channelMask(ctx.s("channels")), [&](float x) {
            const float idx = std::min(std::floor(saturate(x) * (float)n), (float)(n - 1));
            return idx / (float)(n - 1);
        }));
    };
    return d;
}
VFX_REGISTER_NODE(makePosterize);

NodeTypeDef makePremultiply() {
    NodeTypeDef d;
    d.name = "img.premultiply";
    d.label = "Premultiply";
    d.category = "Image/Channel";
    d.description =
        "Multiplies RGB by alpha (premultiply) or divides it back out (unpremultiply; alpha 0 gives black). Use it to "
        "prepare textures for additive / premultiplied blending in UE materials.";
    d.inputs = {imageIn()};
    d.outputs = {imageOut()};
    d.params = {P::Menu("mode", {"premultiply", "unpremultiply"}, 0).tip("premultiply: RGB x A. unpremultiply: RGB / A (A = 0 -> 0).")};
    d.cook = [](CookContext& ctx) {
        const bool pre = ctx.menuIs("mode", "premultiply");
        ctx.setOutput(imgutil::mapPixels(*ctx.image(0), [&](Vec4 c, int, int) {
            const float k = pre ? c.w : (c.w != 0.0f ? 1.0f / c.w : 0.0f);
            return Vec4(imgutil::finiteOr0(c.x * k), imgutil::finiteOr0(c.y * k), imgutil::finiteOr0(c.z * k), c.w);
        }));
    };
    return d;
}
VFX_REGISTER_NODE(makePremultiply);

} // namespace
} // namespace vfx

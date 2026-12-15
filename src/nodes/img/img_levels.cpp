// img.levels — levels correction. Spec: docs/spec/07-nodes-image.md (REQ-IMG-015)
#include "nodes/img/img_util.h"

namespace vfx {
namespace {

void cookLevels(CookContext& ctx) {
    ImagePtr in = ctx.image(0);
    const float inB = ctx.f("in_black"), inW = ctx.f("in_white");
    const float invGamma = 1.0f / std::max(ctx.f("gamma"), 1e-3f);
    const float outB = ctx.f("out_black"), outW = ctx.f("out_white");
    const bool clamp = ctx.b("clamp");
    const float span = inW - inB;
    auto out = imgutil::mapChannels(*in, imgutil::channelMask(ctx.s("channels")), [&](float x) {
        float t = std::abs(span) > 1e-6f ? (x - inB) / span : (x >= inB ? 1.0f : 0.0f);
        if (clamp) t = saturate(t);
        if (invGamma != 1.0f) t = t >= 0 ? std::pow(t, invGamma) : -std::pow(-t, invGamma);
        return imgutil::finiteOr0(outB + t * (outW - outB));
    });
    ctx.setOutput(out);
}

NodeTypeDef makeLevels() {
    NodeTypeDef d;
    d.name = "img.levels";
    d.label = "Levels";
    d.category = "Image/Color";
    d.description =
        "Levels correction: remaps [in_black, in_white] to [out_black, out_white] with a midtone gamma. Use it to "
        "boost the contrast of noise masks or to compress a texture into a value range.";
    d.inputs = {imageIn()};
    d.outputs = {imageOut()};
    d.params = {
        P::Float("in_black", 0).range(0, 1).tip("Input value mapped to out_black."),
        P::Float("in_white", 1).range(0, 1).tip("Input value mapped to out_white."),
        P::Float("gamma", 1).range(0.1, 4).minHard(0.001).tip("Midtone gamma (> 1 brightens, < 1 darkens): t^(1/gamma)."),
        P::Float("out_black", 0).range(0, 1).tip("Output value for in_black."),
        P::Float("out_white", 1).range(0, 1).tip("Output value for in_white."),
        imgutil::channelsParam(0),
        P::Bool("clamp", true).tip("Clamp to the input range before remapping (no values beyond out_black/out_white)."),
    };
    d.cook = cookLevels;
    return d;
}
VFX_REGISTER_NODE(makeLevels);

} // namespace
} // namespace vfx

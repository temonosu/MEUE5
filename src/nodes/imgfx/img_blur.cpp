// img.blur — separable Gaussian blur. Spec: docs/spec/07-nodes-image.md §B2 (REQ-IMG-040)
#include "nodes/imgfx/imgfx_common.h"

namespace vfx {
namespace {

void cookBlur(CookContext& ctx) {
    ImagePtr in = ctx.image(0);
    const float radius = std::max(0.0f, ctx.f("radius"));
    if (radius <= 0.0f || in->empty()) { ctx.setOutput(in); return; }
    auto out = cloneImage(in);
    imgfx::gaussianBlur(*out, radius * 0.5f, imgfx::wrapMode(ctx));
    imgfx::restoreChannels(*out, *in, imgfx::channelMask(ctx));
    ctx.setOutput(out);
}

NodeTypeDef makeBlur() {
    NodeTypeDef d;
    d.name = "img.blur";
    d.label = "Blur";
    d.category = "Image/Filter";
    d.description = "Gaussian blur. Use it to soften masks, make glows and smooth noise before a ramp; with wrap=repeat a tileable texture stays tileable.";
    d.inputs = {imageIn()};
    d.outputs = {imageOut()};
    d.params = {
        P::Float("radius", 4).range(0, 64).hardRange(0, 2048).tip("Blur radius in pixels (Gaussian sigma = radius / 2). 0 leaves the image unchanged."),
        imgfx::wrapParam(),
        imgfx::channelsParam(1),
    };
    d.cook = cookBlur;
    return d;
}
VFX_REGISTER_NODE(makeBlur);

} // namespace
} // namespace vfx

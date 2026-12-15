// img.glow — blurs the over-threshold part of the image and adds it back. Spec: docs/spec/07-nodes-image.md §B2 (REQ-IMG-053)
#include "nodes/imgfx/imgfx_common.h"

namespace vfx {
namespace {

void cookGlow(CookContext& ctx) {
    ImagePtr in = ctx.image(0);
    const float intensity = std::max(0.0f, ctx.f("intensity"));
    if (in->empty() || intensity == 0.0f) { ctx.setOutput(in); return; }
    const float threshold = ctx.f("threshold");
    const Vec4 tint = ctx.v4("tint");
    Image bright(in->width, in->height);
    for (size_t i = 0; i < in->pixelCount(); ++i)
        for (int c = 0; c < 3; ++c) bright.data[i * 4 + c] = std::max(0.0f, in->data[i * 4 + c] - threshold);
    imgfx::gaussianBlur(bright, clampT(ctx.f("radius"), 0.0f, 2048.0f) * 0.5f, WrapMode::Repeat);
    auto out = cloneImage(in);
    for (size_t i = 0; i < out->pixelCount(); ++i)
        for (int c = 0; c < 3; ++c) out->data[i * 4 + c] += intensity * std::max(0.0f, tint[c]) * std::max(0.0f, bright.data[i * 4 + c]);
    ctx.setOutput(out);
}

NodeTypeDef makeGlow() {
    NodeTypeDef d;
    d.name = "img.glow";
    d.label = "Glow";
    d.category = "Image/Filter";
    d.description = "Adds a soft bloom around the bright parts of the image (above threshold). Use it for hot cores of fire, magic and energy sprites. Alpha is unchanged.";
    d.inputs = {imageIn()};
    d.outputs = {imageOut()};
    d.params = {
        P::Float("threshold", 0.6).range(0, 2).tip("Only the part of each RGB value above this level glows."),
        P::Float("radius", 12).range(0, 64).hardRange(0, 2048).tip("Glow blur radius in pixels (sigma = radius / 2)."),
        P::Float("intensity", 1).range(0, 4).hardRange(0, 1000).tip("Amount of glow added. 0 leaves the image unchanged."),
        P::Color("tint", 1, 1, 1, 1).tip("Colour multiplier of the glow (RGB)."),
    };
    d.cook = cookGlow;
    return d;
}
VFX_REGISTER_NODE(makeGlow);

} // namespace
} // namespace vfx

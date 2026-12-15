// img.sharpen — unsharp mask. Spec: docs/spec/07-nodes-image.md §B2 (REQ-IMG-054)
#include "nodes/imgfx/imgfx_common.h"

namespace vfx {
namespace {

void cookSharpen(CookContext& ctx) {
    ImagePtr in = ctx.image(0);
    const float amount = clampT(ctx.f("amount"), -100.0f, 100.0f);
    const float radius = clampT(ctx.f("radius"), 0.0f, 2048.0f);
    if (in->empty() || amount == 0.0f || radius <= 0.0f) { ctx.setOutput(in); return; }
    Image blurred = *in;
    imgfx::gaussianBlur(blurred, radius * 0.5f, WrapMode::Repeat);
    auto out = cloneImage(in);
    for (size_t i = 0; i < out->pixelCount(); ++i)
        for (int c = 0; c < 3; ++c) out->data[i * 4 + c] += amount * (in->data[i * 4 + c] - blurred.data[i * 4 + c]);
    ctx.setOutput(out);
}

NodeTypeDef makeSharpen() {
    NodeTypeDef d;
    d.name = "img.sharpen";
    d.label = "Sharpen";
    d.category = "Image/Filter";
    d.description = "Unsharp mask: boosts detail by adding the difference to a blurred copy. Use it to crisp up downscaled flipbooks and noise textures (RGB only).";
    d.inputs = {imageIn()};
    d.outputs = {imageOut()};
    d.params = {
        P::Float("amount", 0.5).range(0, 2).hardRange(-100, 100).tip("Sharpening strength. 0 leaves the image unchanged."),
        P::Float("radius", 2).range(0, 16).hardRange(0, 2048).tip("Radius in pixels of the detail that is boosted."),
    };
    d.cook = cookSharpen;
    return d;
}
VFX_REGISTER_NODE(makeSharpen);

} // namespace
} // namespace vfx

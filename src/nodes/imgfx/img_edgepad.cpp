// img.edgepad — extends opaque colours into transparent areas. Spec: docs/spec/07-nodes-image.md §B2 (REQ-IMG-055)
#include "nodes/imgfx/imgfx_common.h"

namespace vfx {
namespace {

void cookEdgePad(CookContext& ctx) {
    ImagePtr in = ctx.image(0);
    const int W = in->width, H = in->height;
    const int pixels = clampT(ctx.i("pixels"), 0, 16384);
    if (in->empty() || pixels == 0) { ctx.setOutput(in); return; }
    const float thr = ctx.f("alpha_threshold");
    const size_t N = (size_t)W * H;
    std::vector<uint8_t> opaque(N);
    for (size_t i = 0; i < N; ++i) opaque[i] = in->data[i * 4 + 3] > thr;
    std::vector<float> d2;
    std::vector<int> nearest;
    imgfx::distanceTransform(opaque, W, H, ctx.menuIs("wrap", "repeat"), d2, &nearest);
    auto out = cloneImage(in);
    const float maxD2 = (float)pixels * (float)pixels;
    for (size_t i = 0; i < N; ++i) {
        if (opaque[i] || nearest[i] < 0 || d2[i] > maxD2) continue;
        for (int c = 0; c < 3; ++c) out->data[i * 4 + c] = in->data[(size_t)nearest[i] * 4 + c]; // RGB only, alpha untouched
    }
    ctx.setOutput(out);
}

NodeTypeDef makeEdgePad() {
    NodeTypeDef d;
    d.name = "img.edgepad";
    d.label = "Edge Padding";
    d.category = "Image/Filter";
    d.description = "Fills the RGB of transparent pixels with the nearest opaque colour (alpha unchanged). Use it on sprites and flipbooks before export to avoid dark fringes from mipmaps and compression.";
    d.inputs = {imageIn()};
    d.outputs = {imageOut()};
    d.params = {
        P::Int("pixels", 8).range(0, 64).hardRange(0, 16384).tip("How far (pixels) colours are extended into transparent areas. 0 disables."),
        P::Float("alpha_threshold", 0.01).range(0, 1).tip("Pixels with alpha at or below this value count as transparent."),
        P::Menu("wrap", {"clamp", "repeat"}, 0).tip("repeat: padding wraps across the image borders (tileable textures)."),
    };
    d.cook = cookEdgePad;
    return d;
}
VFX_REGISTER_NODE(makeEdgePad);

} // namespace
} // namespace vfx

// img.edge — Sobel edge strength. Spec: docs/spec/07-nodes-image.md §B2 (REQ-IMG-052)
#include "nodes/imgfx/imgfx_common.h"

namespace vfx {
namespace {

void cookEdge(CookContext& ctx) {
    ImagePtr in = ctx.image(0);
    const int W = in->width;
    const float strength = ctx.f("strength");
    std::vector<Vec2> g;
    imgfx::sobel(imgfx::luminancePlane(*in), W, in->height, imgfx::wrapMode(ctx), g);
    auto out = std::make_shared<Image>(W, in->height);
    fillPixels(*out, [&](int x, int y, float, float) {
        // Sobel scaled to the value difference across the 3-pixel neighbourhood: a 0->1 step gives 1.
        const float e = 2.0f * length(g[(size_t)y * W + x]) * strength;
        return Vec4(e, e, e, 1.0f);
    });
    ctx.setOutput(out);
}

NodeTypeDef makeEdge() {
    NodeTypeDef d;
    d.name = "img.edge";
    d.label = "Edge Detect";
    d.category = "Image/Filter";
    d.description = "Greyscale Sobel edge strength of the luminance. Use it to extract outlines, rims and crack lines from masks or noise.";
    d.inputs = {imageIn()};
    d.outputs = {imageOut()};
    d.params = {
        P::Float("strength", 1).range(0, 8).hardRange(-1000, 1000).tip("Multiplier of the edge strength (a hard 0->1 step gives 1 x strength)."),
        imgfx::wrapParam(),
    };
    d.cook = cookEdge;
    return d;
}
VFX_REGISTER_NODE(makeEdge);

} // namespace
} // namespace vfx

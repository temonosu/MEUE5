// img.warp — displaces the sample position by a map (gradient or vector). Spec: docs/spec/07-nodes-image.md §B2 (REQ-IMG-043)
#include "nodes/imgfx/imgfx_common.h"

namespace vfx {
namespace {

void cookWarp(CookContext& ctx) {
    ImagePtr in = ctx.image(0);
    const int W = in->width, H = in->height;
    ImagePtr map = matchSize(ctx.image(1), W, H);
    const float strength = clampT(ctx.f("strength"), -100.0f, 100.0f);
    if (in->empty() || strength == 0.0f) { ctx.setOutput(in); return; }
    const WrapMode wrap = imgfx::wrapMode(ctx);
    std::vector<Vec2> offset((size_t)W * H);
    if (ctx.menuIs("mode", "vector")) {
        for (size_t i = 0; i < offset.size(); ++i)
            offset[i] = Vec2(imgfx::decodeVec(map->data[i * 4]), imgfx::decodeVec(map->data[i * 4 + 1])) * strength;
    } else {
        std::vector<Vec2> g;
        imgfx::sobel(imgfx::luminancePlane(*map), W, H, wrap, g);
        for (size_t i = 0; i < offset.size(); ++i) offset[i] = Vec2(g[i].x * W, g[i].y * H) * strength; // gradient in UV units
    }
    auto out = std::make_shared<Image>(W, H);
    fillPixels(*out, [&](int x, int y, float, float) {
        const Vec2 o = offset[(size_t)y * W + x];
        return imgfx::samplePx(*in, x + o.x * W, y + o.y * H, wrap);
    });
    ctx.setOutput(out);
}

NodeTypeDef makeWarp() {
    NodeTypeDef d;
    d.name = "img.warp";
    d.label = "Warp";
    d.category = "Image/Warp";
    d.description = "Distorts an image with a second map: along the map's brightness gradient, or by a flow/vector map (RG, 0.5 = no offset). Use it for heat haze, liquid and organic distortion.";
    d.inputs = {imageIn(), imageIn("map")};
    d.outputs = {imageOut()};
    d.params = {
        P::Menu("mode", {"gradient", "vector"}, 0).tip("gradient: offset along the luminance gradient of map; vector: offset = map RG decoded as 2*(RG-0.5)."),
        P::Float("strength", 0.05).range(-0.5, 0.5).hardRange(-100, 100).tip("Offset scale in UV units (the sample position moves by strength x vector)."),
        imgfx::wrapParam(),
    };
    d.cook = cookWarp;
    return d;
}
VFX_REGISTER_NODE(makeWarp);

} // namespace
} // namespace vfx

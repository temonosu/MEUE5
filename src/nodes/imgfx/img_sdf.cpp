// img.sdf — mask to signed distance field (exact Euclidean distance transform). Spec: docs/spec/07-nodes-image.md §B2 (REQ-IMG-050)
#include "nodes/imgfx/imgfx_common.h"

namespace vfx {
namespace {

void cookSdf(CookContext& ctx) {
    ImagePtr in = ctx.image(0);
    const int W = in->width, H = in->height;
    const float threshold = ctx.f("threshold");
    const float spread = std::max(1e-3f, ctx.f("spread"));
    const bool periodic = ctx.menuIs("wrap", "repeat");
    const size_t N = (size_t)W * H;
    std::vector<uint8_t> inside(N), outside(N);
    for (size_t i = 0; i < N; ++i) {
        inside[i] = luminance(Vec4(in->data[i * 4], in->data[i * 4 + 1], in->data[i * 4 + 2], 0)) >= threshold;
        outside[i] = !inside[i];
    }
    std::vector<float> toInside, toOutside;
    imgfx::distanceTransform(inside, W, H, periodic, toInside);
    imgfx::distanceTransform(outside, W, H, periodic, toOutside);
    auto out = std::make_shared<Image>(W, H);
    fillPixels(*out, [&](int x, int y, float, float) {
        const size_t i = (size_t)y * W + x;
        // The boundary lies half a pixel between an inside and an outside pixel centre.
        const float d = inside[i] ? std::sqrt(toOutside[i]) - 0.5f : 0.5f - std::sqrt(toInside[i]);
        const float s = std::isfinite(d) ? saturate(0.5f + d / (2.0f * spread)) : (d > 0 ? 1.0f : 0.0f);
        return Vec4(s, s, s, 1.0f);
    });
    ctx.setOutput(out);
}

NodeTypeDef makeSdf() {
    NodeTypeDef d;
    d.name = "img.sdf";
    d.label = "Distance Field";
    d.category = "Image/Convert";
    d.description = "Converts a mask into a signed distance field (0.5 = edge, brighter inside). Use it for outlines, glows, soft dissolves and resolution-independent shapes in materials.";
    d.inputs = {imageIn("image")};
    d.outputs = {imageOut()};
    d.params = {
        P::Float("threshold", 0.5).range(0, 1).tip("Luminance at or above which a pixel counts as inside the mask."),
        P::Float("spread", 32).range(1, 256).hardRange(1e-3, 1e6).tip("Distance in pixels that maps to the full 0.5 output range (output = 0.5 + distance / (2 spread))."),
        P::Menu("wrap", {"clamp", "repeat"}, 0).tip("clamp: the image is isolated; repeat: distances wrap around (tileable masks)."),
    };
    d.cook = cookSdf;
    return d;
}
VFX_REGISTER_NODE(makeSdf);

} // namespace
} // namespace vfx

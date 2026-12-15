// img.opticalflow — dense optical flow a -> b (pyramidal Horn-Schunck). Spec: docs/spec/07-nodes-image.md §B2 (REQ-IMG-060)
#include "nodes/imgfx/imgfx_common.h"

namespace vfx {
namespace {

void cookOpticalFlow(CookContext& ctx) {
    ImagePtr a = ctx.image(0);
    const int W = a->width, H = a->height;
    ImagePtr b = matchSize(ctx.image(1), W, H);
    const float maxDisp = std::max(1e-6f, ctx.f("max_displacement"));
    imgfx::FlowSettings fs{ctx.i("levels"), ctx.i("iterations"), ctx.f("smoothness")};
    const std::vector<Vec2> flow = imgfx::opticalFlow(*a, *b, fs, [&] { return ctx.cancelled(); });
    if (ctx.cancelled()) ctx.fail("cancelled");
    auto out = std::make_shared<Image>(W, H);
    fillPixels(*out, [&](int x, int y, float, float) {
        const Vec2 f = flow[(size_t)y * W + x];
        return Vec4(imgfx::encodeVec(f.x / W / maxDisp), imgfx::encodeVec(f.y / H / maxDisp), 0.0f, 1.0f);
    });
    ctx.setOutput(out);
}

NodeTypeDef makeOpticalFlow() {
    NodeTypeDef d;
    d.name = "img.opticalflow";
    d.label = "Optical Flow";
    d.category = "Image/Time";
    d.description = "Estimates the motion from image a to image b (RG = 0.5 + flow / (2 max_displacement), +G = down). Use it to make motion vectors or flow maps from rendered frames.";
    d.inputs = {imageIn("a"), imageIn("b")};
    d.outputs = {imageOut()};
    d.params = {
        P::Int("levels", 4).hardRange(1, 10).tip("Pyramid levels; more levels track larger motions."),
        P::Int("iterations", 30).range(5, 200).hardRange(1, 1000).tip("Solver iterations per level and warp pass; more is smoother and slower."),
        P::Float("smoothness", 1).range(0.1, 10).hardRange(0, 1000).tip("Regularisation weight: higher gives smoother, less detailed flow."),
        P::Float("max_displacement", 0.05).range(0.005, 0.5).hardRange(1e-6, 10).tip("Flow length in UV that maps to a fully saturated R/G (0 or 1)."),
    };
    d.cook = cookOpticalFlow;
    return d;
}
VFX_REGISTER_NODE(makeOpticalFlow);

} // namespace
} // namespace vfx

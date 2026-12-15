// img.motionvectors — motion vector atlas for a flipbook (flow from each cell to the next).
// Spec: docs/spec/07-nodes-image.md §B2 (REQ-IMG-061)
#include "nodes/imgfx/imgfx_common.h"

namespace vfx {
namespace {

void cookMotionVectors(CookContext& ctx) {
    ImagePtr atlas = ctx.image(0);
    const int cols = clampT(ctx.i("columns"), 1, 256), rows = clampT(ctx.i("rows"), 1, 256);
    const int n = cols * rows;
    const int cw = atlas->width / cols, ch = atlas->height / rows;
    if (cw <= 0 || ch <= 0) ctx.fail("atlas is smaller than columns x rows pixels");
    const bool loop = ctx.b("loop");
    const float maxDisp = std::max(1e-6f, ctx.f("max_displacement"));
    imgfx::FlowSettings fs{ctx.i("levels"), ctx.i("iterations"), ctx.f("smoothness")};
    auto cell = [&](int i) {
        Image c(cw, ch);
        const int ox = (i % cols) * cw, oy = (i / cols) * ch;
        for (int y = 0; y < ch; ++y) std::copy(atlas->px(ox, oy + y), atlas->px(ox, oy + y) + (size_t)cw * 4, c.px(0, y));
        return c;
    };
    auto out = std::make_shared<Image>(atlas->width, atlas->height, Vec4(0.5f, 0.5f, 0.0f, 1.0f));
    Image cur = cell(0);
    for (int i = 0; i < n; ++i) {
        if (ctx.cancelled()) ctx.fail("cancelled");
        const int j = i + 1 < n ? i + 1 : (loop ? 0 : -1);
        if (j < 0) break; // last cell without looping: no motion (0.5)
        Image next = cell(j);
        const std::vector<Vec2> flow = imgfx::opticalFlow(cur, next, fs, [&] { return ctx.cancelled(); });
        const int ox = (i % cols) * cw, oy = (i / cols) * ch;
        for (int y = 0; y < ch; ++y)
            for (int x = 0; x < cw; ++x) {
                const Vec2 f = flow[(size_t)y * cw + x];
                out->set(ox + x, oy + y, Vec4(imgfx::encodeVec(f.x / cw / maxDisp), imgfx::encodeVec(f.y / ch / maxDisp), 0.0f, 1.0f));
            }
        cur = std::move(next);
    }
    ctx.setOutput(out);
}

NodeTypeDef makeMotionVectors() {
    NodeTypeDef d;
    d.name = "img.motionvectors";
    d.label = "Motion Vectors";
    d.category = "Image/Time";
    d.description = "Computes a motion vector atlas for a flipbook (flow from each cell to the next, same layout, RG 0.5-centred). Use it with UE flipbook motion-vector blending for smooth slow playback.";
    d.inputs = {imageIn("atlas")};
    d.outputs = {imageOut()};
    d.params = {
        P::Int("columns", 8).range(1, 16).hardRange(1, 256).tip("Cells per row of the flipbook atlas."),
        P::Int("rows", 8).range(1, 16).hardRange(1, 256).tip("Rows of the flipbook atlas."),
        P::Bool("loop", true).tip("The last cell flows into the first; otherwise the last cell gets zero motion."),
        P::Float("max_displacement", 0.05).range(0.005, 0.5).hardRange(1e-6, 10).tip("Cell-UV flow length that maps to a saturated R/G; use the same value as mv_strength in the material."),
        P::Int("levels", 4).hardRange(1, 10).tip("Pyramid levels of the optical flow; more levels track larger motions."),
        P::Int("iterations", 30).range(5, 200).hardRange(1, 1000).tip("Optical flow solver iterations per level."),
        P::Float("smoothness", 1).range(0.1, 10).hardRange(0, 1000).tip("Optical flow regularisation: higher gives smoother vectors."),
    };
    d.cook = cookMotionVectors;
    return d;
}
VFX_REGISTER_NODE(makeMotionVectors);

} // namespace
} // namespace vfx

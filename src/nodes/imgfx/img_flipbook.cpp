// img.flipbook — renders an animated input into a SubUV atlas. Spec: docs/spec/07-nodes-image.md §B2 (REQ-IMG-056)
#include "nodes/base/flipbook_cells.h"
#include "nodes/imgfx/imgfx_common.h"

namespace vfx {
namespace {

void cookFlipbook(CookContext& ctx) {
    const int cols = clampT(ctx.i("columns"), 1, 256), rows = clampT(ctx.i("rows"), 1, 256);
    const int n = cols * rows;
    const double start = ctx.params().d("start_frame"), step = ctx.params().d("frame_step");
    ImagePtr first = ctx.imageAt(0, start);
    const int cw = ctx.i("cell_width") > 0 ? ctx.i("cell_width") : first->width;
    const int ch = ctx.i("cell_height") > 0 ? ctx.i("cell_height") : first->height;
    if (cw <= 0 || ch <= 0) ctx.fail("the input image is empty; connect an image or set cell_width/cell_height");
    if ((int64_t)cols * cw > 8192 || (int64_t)rows * ch > 8192)
        ctx.fail("atlas would be " + std::to_string((int64_t)cols * cw) + "x" + std::to_string((int64_t)rows * ch) +
                 " pixels (max 8192); reduce columns/rows or set a smaller cell_width/cell_height");
    const int blend = ctx.i("loop_blend");
    auto fetch = [&](double frame) { return ctx.imageAt(0, frame); };
    auto out = std::make_shared<Image>(cols * cw, rows * ch);
    for (int i = 0; i < n; ++i) { // row-major from the top-left (UE SubUV order)
        if (ctx.cancelled()) ctx.fail("cancelled");
        flipbook::blit(*out, flipbook::cell(i, n, start, step, blend, cw, ch, fetch), i % cols, i / cols);
    }
    ctx.setOutput(out);
}

NodeTypeDef makeFlipbook() {
    NodeTypeDef d;
    d.name = "img.flipbook";
    d.label = "Flipbook";
    d.category = "Image/Time";
    d.description = "Renders frames of an animated input into a SubUV flipbook atlas (row-major from the top-left, like UE SubUV). Use it to bake noise, simulations and renders into sprite sheets.";
    d.inputs = {imageIn("image")};
    d.outputs = {imageOut()};
    d.params = {
        P::Int("columns", 8).range(1, 16).hardRange(1, 256).tip("Cells per row."),
        P::Int("rows", 8).range(1, 16).hardRange(1, 256).tip("Number of rows. Cell i holds frame start_frame + i x frame_step."),
        P::Float("start_frame", 0).range(0, 240).expr("$FSTART").tip("Frame of the first cell (default: project start)."),
        P::Float("frame_step", 1).range(0.25, 8).tip("Frames between consecutive cells (fractional values are allowed)."),
        P::Int("cell_width", 0).range(0, 1024).hardRange(0, 8192).tip("Cell width in pixels; 0 = input width."),
        P::Int("cell_height", 0).range(0, 1024).hardRange(0, 8192).tip("Cell height in pixels; 0 = input height."),
        P::Int("loop_blend", 0).range(0, 16).hardRange(0, 65536).tip("Cross-fade the last N cells (at most cells - 1) with the frames before start_frame so the flipbook loops seamlessly; the share of the earlier frame grows 1/(N+1) ... N/(N+1). Same rule as out.flipbook."),
    };
    d.time = TimeBehavior::Independent;
    d.cook = cookFlipbook;
    return d;
}
VFX_REGISTER_NODE(makeFlipbook);

} // namespace
} // namespace vfx

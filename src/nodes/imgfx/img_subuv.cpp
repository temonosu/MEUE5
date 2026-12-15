// img.subuv — plays back one frame of a flipbook atlas. Spec: docs/spec/07-nodes-image.md §B2 (REQ-IMG-057)
#include "nodes/imgfx/imgfx_common.h"

namespace vfx {
namespace {

// Bilinear sample of cell `i` at cell-local UV (repeat inside the cell).
Vec4 sampleCell(const Image& atlas, int cols, int rows, int i, float u, float v) {
    const int cw = atlas.width / cols, chh = atlas.height / rows;
    if (cw <= 0 || chh <= 0) return Vec4(0);
    const int ox = (i % cols) * cw, oy = (i / cols) * chh;
    const float fx = u * cw - 0.5f, fy = v * chh - 0.5f;
    const int x0 = (int)std::floor(fx), y0 = (int)std::floor(fy);
    const float tx = fx - x0, ty = fy - y0;
    auto at = [&](int x, int y) { return atlas.at(ox + wrapi(x, cw), oy + wrapi(y, chh)); };
    return lerp(lerp(at(x0, y0), at(x0 + 1, y0), tx), lerp(at(x0, y0 + 1), at(x0 + 1, y0 + 1), tx), ty);
}

void cookSubUV(CookContext& ctx) {
    ImagePtr atlas = ctx.image(0);
    ImagePtr mv = ctx.image(1); // optional
    const int cols = clampT(ctx.i("columns"), 1, 256), rows = clampT(ctx.i("rows"), 1, 256);
    const int n = cols * rows;
    const int cw = atlas->width / cols, chh = atlas->height / rows;
    if (cw <= 0 || chh <= 0) ctx.fail("atlas is smaller than columns x rows pixels");
    const std::string mode = ctx.s("mode");
    if (mode == "motion_vectors" && !mv) ctx.fail("mode 'motion_vectors' needs a motion vector atlas on input 1 (see img.motionvectors)");
    const bool loop = ctx.b("loop");
    double f = ctx.params().d("frame");
    if (!std::isfinite(f)) f = 0;
    f = loop ? f - std::floor(f / n) * n : clampT(f, 0.0, (double)(n - 1));
    int i0 = clampT((int)std::floor(f), 0, n - 1);
    const int i1 = loop ? (i0 + 1) % n : std::min(i0 + 1, n - 1);
    const float t = mode == "nearest" ? 0.0f : (float)(f - std::floor(f));
    const float mvs = ctx.f("mv_strength");
    auto out = std::make_shared<Image>(cw, chh);
    fillPixels(*out, [&](int, int, float u, float v) {
        if (t == 0.0f) return sampleCell(*atlas, cols, rows, i0, u, v);
        if (mode != "motion_vectors") return lerp(sampleCell(*atlas, cols, rows, i0, u, v), sampleCell(*atlas, cols, rows, i1, u, v), t);
        // Warp frame i0 forward and frame i1 backward along their motion vectors, then cross-fade.
        const Vec4 m0 = sampleCell(*mv, cols, rows, i0, u, v), m1 = sampleCell(*mv, cols, rows, i1, u, v);
        const Vec2 d0(imgfx::decodeVec(m0.x) * mvs, imgfx::decodeVec(m0.y) * mvs), d1(imgfx::decodeVec(m1.x) * mvs, imgfx::decodeVec(m1.y) * mvs);
        const Vec4 a = sampleCell(*atlas, cols, rows, i0, u - d0.x * t, v - d0.y * t);
        const Vec4 b = sampleCell(*atlas, cols, rows, i1, u + d1.x * (1 - t), v + d1.y * (1 - t));
        return lerp(a, b, t);
    });
    ctx.setOutput(out);
}

NodeTypeDef makeSubUV() {
    NodeTypeDef d;
    d.name = "img.subuv";
    d.label = "SubUV Playback";
    d.category = "Image/Time";
    d.description = "Extracts one frame from a flipbook atlas to preview its playback, with optional frame blending or motion-vector blending (like UE's flipbook motion vector material).";
    d.inputs = {imageIn("atlas"), imageIn("mv", true)};
    d.outputs = {imageOut()};
    d.params = {
        P::Int("columns", 8).range(1, 16).hardRange(1, 256).tip("Cells per row of the atlas."),
        P::Int("rows", 8).range(1, 16).hardRange(1, 256).tip("Rows of the atlas."),
        P::Float("frame", 0).range(0, 64).expr("$F").tip("Cell to show (fractional values blend between cells). Default: the current frame."),
        P::Menu("mode", {"nearest", "blend", "motion_vectors"}, 1).tip("nearest: whole cells; blend: linear cross-fade; motion_vectors: warp along the mv atlas, then cross-fade."),
        P::Float("mv_strength", 0.05).range(0, 0.2).tip("UV distance of a fully saturated motion vector; match the max_displacement used to make the mv atlas."),
        P::Bool("loop", true).tip("Wrap frames past the last cell to the start (otherwise hold the last cell)."),
    };
    d.cook = cookSubUV;
    return d;
}
VFX_REGISTER_NODE(makeSubUV);

} // namespace
} // namespace vfx

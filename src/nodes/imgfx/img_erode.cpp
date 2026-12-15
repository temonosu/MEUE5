// img.erode — circular min (erode) / max (dilate) filter. Spec: docs/spec/07-nodes-image.md §B2 (REQ-IMG-051)
#include "nodes/imgfx/imgfx_common.h"

namespace vfx {
namespace {

// Sliding-window min/max (van Herk / Gil-Werman) over RGBA pixels: out[x] = op(e[x .. x+k-1]).
void slidingMinMax(const std::vector<Vec4>& e, int k, bool isMax, std::vector<Vec4>& g, std::vector<Vec4>& h, Vec4* out, int n) {
    const int L = (int)e.size();
    auto op = [isMax](Vec4 a, Vec4 b) {
        for (int c = 0; c < 4; ++c) a[c] = isMax ? std::max(a[c], b[c]) : std::min(a[c], b[c]);
        return a;
    };
    g.resize(L);
    h.resize(L);
    for (int i = 0; i < L; ++i) g[i] = (i % k == 0) ? e[i] : op(g[i - 1], e[i]);
    for (int i = L - 1; i >= 0; --i) h[i] = (i % k == k - 1 || i == L - 1) ? e[i] : op(h[i + 1], e[i]);
    for (int x = 0; x < n; ++x) out[x] = op(h[x], g[x + k - 1]);
}

void cookErode(CookContext& ctx) {
    ImagePtr in = ctx.image(0);
    const int W = in->width, H = in->height;
    const float r = clampT(ctx.f("radius"), 0.0f, (float)std::max(W, H));
    if (in->empty() || r < 1.0f) { ctx.setOutput(in); return; }
    const bool dilate = ctx.menuIs("mode", "dilate");
    const WrapMode wrap = imgfx::wrapMode(ctx);
    const int ri = (int)std::floor(r);
    auto out = std::make_shared<Image>(W, H);
    parallelFor(0, H, 2, [&](int64_t y0, int64_t y1) {
        std::vector<Vec4> e, g, h, row(W), acc(W);
        for (int y = (int)y0; y < (int)y1; ++y) {
            if (ctx.cancelled()) ctx.fail("cancelled");
            for (int x = 0; x < W; ++x) acc[x] = Vec4(dilate ? -1e30f : 1e30f);
            for (int dy = -ri; dy <= ri; ++dy) { // the disc is a stack of horizontal segments
                const int hw = (int)std::floor(std::sqrt(std::max(0.0f, r * r - (float)(dy * dy))));
                const int yy = imgfx::wrapIndex(y + dy, H, wrap);
                e.resize((size_t)W + 2 * hw);
                for (int i = 0; i < (int)e.size(); ++i) {
                    const int xx = imgfx::wrapIndex(i - hw, W, wrap);
                    e[i] = (xx < 0 || yy < 0) ? Vec4(0) : in->at(xx, yy);
                }
                slidingMinMax(e, 2 * hw + 1, dilate, g, h, row.data(), W);
                for (int x = 0; x < W; ++x)
                    for (int c = 0; c < 4; ++c) acc[x][c] = dilate ? std::max(acc[x][c], row[x][c]) : std::min(acc[x][c], row[x][c]);
            }
            for (int x = 0; x < W; ++x) out->set(x, y, acc[x]);
        }
    });
    ctx.setOutput(out);
}

NodeTypeDef makeErode() {
    NodeTypeDef d;
    d.name = "img.erode";
    d.label = "Erode / Dilate";
    d.category = "Image/Filter";
    d.description = "Circular minimum (erode) or maximum (dilate) filter. Use it to shrink or grow masks, thicken lines and make outlines (dilate minus erode).";
    d.inputs = {imageIn()};
    d.outputs = {imageOut()};
    d.params = {
        P::Menu("mode", {"erode", "dilate"}, 0).tip("erode: bright areas shrink (minimum); dilate: bright areas grow (maximum)."),
        P::Float("radius", 2).range(0, 32).hardRange(0, 8192).tip("Radius of the circular neighbourhood in pixels (< 1 leaves the image unchanged)."),
        imgfx::wrapParam(),
    };
    d.cook = cookErode;
    return d;
}
VFX_REGISTER_NODE(makeErode);

} // namespace
} // namespace vfx

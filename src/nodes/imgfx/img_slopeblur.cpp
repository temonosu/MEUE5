// img.slopeblur — Substance-style slope blur: repeated samples along the gradient of a slope map.
// Spec: docs/spec/07-nodes-image.md §B2 (REQ-IMG-045)
#include "nodes/imgfx/imgfx_common.h"

namespace vfx {
namespace {

void cookSlopeBlur(CookContext& ctx) {
    ImagePtr in = ctx.image(0);
    const int W = in->width, H = in->height;
    ImagePtr slope = matchSize(ctx.image(1), W, H);
    const float intensity = clampT(ctx.f("intensity"), -4096.0f, 4096.0f);
    const int samples = clampT(ctx.i("samples"), 1, 256);
    if (in->empty() || intensity == 0.0f) { ctx.setOutput(in); return; }
    const int mode = ctx.menu("mode"); // 0 blur, 1 min, 2 max
    std::vector<Vec2> g;
    imgfx::sobel(imgfx::luminancePlane(*slope), W, H, WrapMode::Repeat, g);
    // Unit direction field (zero where the slope is flat).
    std::vector<float> gx((size_t)W * H), gy((size_t)W * H);
    for (size_t i = 0; i < g.size(); ++i) {
        const float l = length(g[i]);
        gx[i] = l > 1e-6f ? g[i].x / l : 0.0f;
        gy[i] = l > 1e-6f ? g[i].y / l : 0.0f;
    }
    const float stepLen = intensity / samples;
    auto out = std::make_shared<Image>(W, H);
    fillPixels(*out, [&](int x, int y, float, float) {
        Vec4 acc = in->at(x, y), lo = acc, hi = acc;
        float px = (float)x, py = (float)y;
        for (int s = 0; s < samples; ++s) { // march uphill along the slope (downhill for negative intensity)
            const float dx = imgfx::samplePlane(gx, W, H, px, py, WrapMode::Repeat), dy = imgfx::samplePlane(gy, W, H, px, py, WrapMode::Repeat);
            px += dx * stepLen;
            py += dy * stepLen;
            const Vec4 c = imgfx::samplePx(*in, px, py, WrapMode::Repeat);
            acc += c;
            for (int k = 0; k < 4; ++k) { lo[k] = std::min(lo[k], c[k]); hi[k] = std::max(hi[k], c[k]); }
        }
        return mode == 1 ? lo : (mode == 2 ? hi : acc / (float)(samples + 1));
    });
    ctx.setOutput(out);
}

NodeTypeDef makeSlopeBlur() {
    NodeTypeDef d;
    d.name = "img.slopeblur";
    d.label = "Slope Blur";
    d.category = "Image/Filter";
    d.description = "Smears the image along the slopes of a second (height) map, like Substance's Slope Blur. Use it for eroded, melted, burnt or streaky organic edges.";
    d.inputs = {imageIn(), imageIn("slope")};
    d.outputs = {imageOut()};
    d.params = {
        P::Float("intensity", 4).range(-32, 32).hardRange(-4096, 4096).tip("Total travel distance in pixels along the slope (negative = downhill)."),
        P::Int("samples", 16).range(1, 64).hardRange(1, 256).tip("Number of steps along the slope."),
        P::Menu("mode", {"blur", "min", "max"}, 0).tip("blur: average of the samples; min: darkest sample (erodes); max: brightest sample (grows)."),
    };
    d.cook = cookSlopeBlur;
    return d;
}
VFX_REGISTER_NODE(makeSlopeBlur);

} // namespace
} // namespace vfx

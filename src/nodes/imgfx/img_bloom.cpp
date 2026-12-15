// img.bloom — multi-scale HDR bloom with a soft-knee threshold. Spec: docs/spec/07-nodes-image.md REQ-IMG-070;
// design: docs/spec/21-quality.md §6.
#include "nodes/imgfx/imgfx_common.h"

namespace vfx {
namespace {

void cookBloom(CookContext& ctx) {
    ImagePtr in = ctx.image(0);
    const float intensity = clampT(ctx.f("intensity"), 0.0f, 1000.0f);
    if (in->empty() || intensity == 0.0f) { ctx.setOutput(in); return; }
    const float threshold = std::max(0.0f, ctx.f("threshold"));
    const float knee = clampT(ctx.f("knee"), 0.0f, 1.0f) * std::max(threshold, 1e-4f);
    const float radius = clampT(ctx.f("radius"), 0.0f, 2048.0f);
    const int levels = clampT(ctx.i("levels"), 1, 8);
    const float falloff = clampT(ctx.f("falloff"), 0.0f, 4.0f);
    const Vec4 tint = ctx.v4("tint");
    const bool alpha = ctx.b("affect_alpha");
    const WrapMode wrap = imgfx::wrapMode(ctx);
    const int W = in->width, H = in->height;
    // Soft-knee bright pass on the max RGB component (keeps hue): quadratic ramp in [t - k, t + k].
    Image bright(W, H);
    parallelFor(0, H, 8, [&](int64_t y0, int64_t y1) {
        for (int y = (int)y0; y < (int)y1; ++y)
            for (int x = 0; x < W; ++x) {
                const float* p = in->px(x, y);
                const float r = std::isfinite(p[0]) ? p[0] : 0, g = std::isfinite(p[1]) ? p[1] : 0, b = std::isfinite(p[2]) ? p[2] : 0;
                const float br = std::max(r, std::max(g, b));
                float soft = clampT(br - threshold + knee, 0.0f, 2.0f * knee);
                soft = knee > 0 ? soft * soft / (4.0f * knee) : 0.0f;
                const float contrib = br > 1e-6f ? std::max(soft, br - threshold) / br : 0.0f;
                float* q = bright.px(x, y);
                q[0] = std::max(0.0f, r * contrib);
                q[1] = std::max(0.0f, g * contrib);
                q[2] = std::max(0.0f, b * contrib);
                q[3] = 0;
            }
    });
    // Sum of Gaussians: the widest has sigma = radius / 2, each narrower level halves sigma; weights
    // (sigma_l / sigma_max)^falloff (0 = all equal; larger = more of the wide halo).
    Image sum(W, H);
    float wsum = 0;
    for (int l = 0; l < levels; ++l) {
        if (ctx.cancelled()) ctx.fail("cancelled");
        const float sigma = 0.5f * radius / (float)(1 << (levels - 1 - l));
        const float w = std::pow(sigma / std::max(0.5f * radius, 1e-6f), falloff);
        Image b = bright;
        if (sigma > 0.25f) imgfx::gaussianBlur(b, sigma, wrap);
        for (size_t i = 0; i < sum.data.size(); ++i) sum.data[i] += w * b.data[i];
        wsum += w;
    }
    auto out = cloneImage(in);
    const float k = intensity / std::max(wsum, 1e-6f);
    for (size_t i = 0; i < out->pixelCount(); ++i) {
        float* o = &out->data[i * 4];
        const float* s = &sum.data[i * 4];
        Vec3 add(s[0] * k * std::max(0.0f, tint.x), s[1] * k * std::max(0.0f, tint.y), s[2] * k * std::max(0.0f, tint.z));
        const float a0 = saturate(o[3]);
        const float a1 = alpha ? std::max(a0, saturate(luminance(Vec4(add, 0)))) : a0;
        if (alpha && a1 > a0) {
            // Straight alpha: where the glow raises the coverage, composite it over the existing pixel
            // (premultiplied sum, then divide by the new alpha). Pixels the glow does not raise keep
            // their colour (plus the glow), so alpha-0 content away from any bloom is unchanged (REQ-IMG-070).
            for (int c = 0; c < 3; ++c) o[c] = (o[c] * a0 + add[c]) / a1;
            o[3] = a1;
        } else {
            for (int c = 0; c < 3; ++c) o[c] += add[c];
        }
        for (int c = 0; c < 4; ++c)
            if (!std::isfinite(o[c])) o[c] = 0;
    }
    ctx.setOutput(out);
}

NodeTypeDef makeBloom() {
    NodeTypeDef d;
    d.name = "img.bloom";
    d.label = "Bloom";
    d.category = "Image/Filter";
    d.description =
        "HDR bloom: the part of the image above `threshold` (soft knee, works on values far above 1) is blurred at several "
        "scales (a tight core glow plus a wide halo) and added back. Put it after a render with HDR emission and before "
        "img.tonemap. With affect_alpha the glow also extends the alpha of straight-alpha sprites.";
    d.inputs = {imageIn()};
    d.outputs = {imageOut()};
    d.params = {
        P::Float("threshold", 1).range(0, 4).minHard(0).tip("Brightness (max RGB) above which pixels bloom; 1 = only HDR values."),
        P::Float("knee", 0.5).hardRange(0, 1).tip("Soft transition below the threshold, as a fraction of it (0 = hard cut)."),
        P::Float("intensity", 0.5).range(0, 4).hardRange(0, 1000).tip("Amount of bloom added (0 = unchanged)."),
        P::Float("radius", 32).range(1, 128).hardRange(0, 2048).tip("Blur radius of the widest level in pixels (sigma = radius / 2)."),
        P::Int("levels", 5).hardRange(1, 8).tip("Number of blur scales (each half the previous radius)."),
        P::Float("falloff", 0.5).range(0, 2).hardRange(0, 4).tip("Weight of the wide levels: 0 = all levels equal, higher = more halo."),
        P::Color("tint", 1, 1, 1, 1).tip("Colour multiplier of the bloom."),
        P::Bool("affect_alpha", true).tip("Raise alpha where the bloom is visible (straight-alpha sprites over transparency)."),
        imgfx::wrapParam(),
    };
    d.cook = cookBloom;
    return d;
}
VFX_REGISTER_NODE(makeBloom);

} // namespace
} // namespace vfx

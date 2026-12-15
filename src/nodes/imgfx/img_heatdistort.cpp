// img.heatdistort — refraction / heat-haze offset map from a heat (or density) image. Spec: docs/spec/07-nodes-image.md
// REQ-IMG-073; design: docs/spec/21-quality.md §6.
#include "core/noise.h"
#include "nodes/imgfx/imgfx_common.h"

namespace vfx {
namespace {

void cookHeatDistort(CookContext& ctx) {
    ImagePtr in = ctx.image(0);
    const int W = in->width, H = in->height;
    auto out = std::make_shared<Image>(W, H, Vec4(0.5f, 0.5f, 0.0f, 0.0f));
    if (in->empty()) { ctx.setOutput(out); return; }
    const WrapMode wrap = imgfx::wrapMode(ctx);
    const float gradStrength = clampT(ctx.f("strength"), -1000.0f, 1000.0f);
    const float noiseAmt = clampT(ctx.f("noise"), 0.0f, 10.0f);
    const float scale = clampT(ctx.f("noise_scale"), 0.01f, 512.0f);
    const Vec3 offset = ctx.v3("offset");
    for (int k = 0; k < 3; ++k)
        if (!(std::abs(offset[k]) < 1e6f)) ctx.fail("offset is too large (|offset| must be below 1e6)");
    const uint32_t seed = (uint32_t)ctx.i("seed");
    const bool tile = wrap == WrapMode::Repeat;
    // Heat mask: blurred luminance (soft refraction edges).
    std::vector<float> heat = imgfx::luminancePlane(*in);
    for (float& v : heat) v = std::isfinite(v) ? std::max(0.0f, v) : 0.0f;
    imgfx::gaussianBlur(heat.data(), W, H, 1, clampT(ctx.f("blur"), 0.0f, 512.0f) * 0.5f, wrap);
    std::vector<Vec2> grad;
    imgfx::sobel(heat, W, H, wrap, grad);
    float gmax = 0;
    for (const Vec2& g : grad) gmax = std::max(gmax, std::isfinite(g.x) && std::isfinite(g.y) ? length(g) : 0.0f);
    const float gk = gmax > 1e-9f ? 0.5f * gradStrength / gmax : 0.0f; // steepest edge -> offset 0.5 * strength
    // Noise: curl of a tileable 2D noise potential (divergence-free shimmer), periods = round(noise_scale).
    const int per = tile ? std::max(1, (int)std::lround(scale)) : 0;
    const float fs = tile ? (float)per : scale;
    fillPixels(*out, [&](int x, int y, float u, float v) {
        const size_t i = (size_t)y * W + x;
        const float m = saturate(heat[i]);
        Vec2 d = grad[i] * gk;
        if (noiseAmt > 0 && m > 0) {
            const float e = 1e-3f;
            auto pot = [&](float px, float py) { return perlin3(px * fs + offset.x, py * fs + offset.y, offset.z, per, per, 0, seed); };
            const float dx = (pot(u + e, v) - pot(u - e, v)) / (2 * e), dy = (pot(u, v + e) - pot(u, v - e)) / (2 * e);
            d += Vec2(dy, -dx) * (noiseAmt * m / (fs * 2.0f));
        }
        d = Vec2(clampT(d.x, -1.0f, 1.0f), clampT(d.y, -1.0f, 1.0f));
        return Vec4(imgfx::encodeVec(d.x), imgfx::encodeVec(d.y), 0.0f, m);
    });
    ctx.setOutput(out);
}

NodeTypeDef makeHeatDistort() {
    NodeTypeDef d;
    d.name = "img.heatdistort";
    d.label = "Heat Distortion";
    d.category = "Image/Filter";
    d.description =
        "Makes a refraction / heat-haze offset map from a heat or density image (e.g. a fire's temperature or alpha): RG = "
        "0.5 + 0.5 * offset (the project's vector convention; +G = down), driven by the gradient of the blurred heat plus "
        "an animated divergence-free noise shimmer; A = heat mask. Use it as the distortion texture of a UE refraction / "
        "scene-colour-offset material behind fire and explosions.";
    d.inputs = {imageIn("heat")};
    d.outputs = {imageOut()};
    d.params = {
        P::Float("strength", 1).range(0, 2).hardRange(-1000, 1000).tip("Offset along the heat gradient (lensing at the edge of the hot area); the steepest edge gets an encoded offset of 0.5 x strength."),
        P::Float("blur", 8).range(0, 64).hardRange(0, 512).tip("Blur radius of the heat mask in pixels (softer, wider distortion)."),
        P::Float("noise", 0.5).range(0, 2).hardRange(0, 10).tip("Amount of the swirling noise shimmer inside the hot area."),
        P::Float("noise_scale", 6).range(1, 32).hardRange(0.01, 512).tip("Noise cells across the image (rounded to an integer with wrap = repeat so the map tiles)."),
        P::Vec3("offset", 0, 0, 0).range(-10, 10).tip("Noise offset; animate z (e.g. $T) for rising shimmer."),
        P::Int("seed", 0).range(0, 1000).tip("Noise seed."),
        imgfx::wrapParam(),
    };
    d.cook = cookHeatDistort;
    return d;
}
VFX_REGISTER_NODE(makeHeatDistort);

} // namespace
} // namespace vfx

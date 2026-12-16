// img.toon — cel-shading stylizer for any image or flipbook: posterises a value (luminance or a channel)
// into bands through a colour ramp (or keeps the hue), hardens the alpha and draws an outline, band lines and
// a rim. Tile-safe with wrap = repeat. Spec: docs/spec/25-toon.md §4 (REQ-TOON-020)
#include "core/toon.h"
#include "nodes/imgfx/imgfx_common.h"

#include <limits>

namespace vfx {
namespace {

// Tint mode caps: gain = brightness / value at most 100 (exact for values >= 0.01), output channels at most 16.
constexpr float kTintMaxGain = 100.0f, kTintMaxChannel = 16.0f;

void cookToon(CookContext& ctx) {
    ImagePtr in = ctx.image(0);
    const int W = in->width, H = in->height;
    const size_t N = in->pixelCount();
    auto out = std::make_shared<Image>(W, H);
    if (N == 0) {
        ctx.setOutput(out);
        return;
    }
    auto fin = [](float v, float fb) { return std::isfinite(v) ? v : fb; };
    const int src = ctx.menu("source"); // 0 luminance, 1 r, 2 g, 3 b, 4 a
    const int bands = clampT(ctx.i("bands"), 0, 16);
    const float soft = clampT(fin(ctx.f("band_softness"), 0.0f), 0.0f, 1.0f);
    const bool tint = ctx.menuIs("color_mode", "tint");
    const Ramp& rampParam = ctx.ramp("color_ramp");
    const Ramp defRamp = toon::defaultRamp();
    const Ramp& ramp = rampParam.keys.empty() ? defRamp : rampParam;
    const bool maskLum = ctx.menuIs("mask_source", "luminance");
    const bool keep = ctx.menuIs("alpha_mode", "keep");
    const float th = clampT(fin(ctx.f("alpha_threshold"), 0.5f), 0.001f, 0.999f);
    const float aSoft = clampT(fin(ctx.f("alpha_softness"), 0.0f), 0.0f, 1.0f);
    const bool periodic = ctx.menuIs("wrap", "repeat");
    const float smoothing = clampT(fin(ctx.f("smoothing"), 0.0f), 0.0f, 64.0f);

    // Value plane and weights (the input alpha).
    std::vector<float> v(N), a(N), lum(maskLum ? N : 0);
    for (size_t i = 0; i < N; ++i) {
        const float* p = &in->data[i * 4];
        const Vec4 c(fin(p[0], 0.0f), fin(p[1], 0.0f), fin(p[2], 0.0f), fin(p[3], 0.0f));
        v[i] = src == 0 ? luminance(c) : c[src - 1];
        a[i] = saturate(c.w);
        if (maskLum) lum[i] = luminance(c); // the mask is the pixel's luminance whatever the source channel
    }
    std::vector<float> vs = v;
    if (smoothing > 0) {
        std::vector<float> wgt = maskLum ? std::vector<float>(N, 1.0f) : a;
        toon::smoothWeighted(vs, wgt, W, H, smoothing, periodic);
    }

    std::vector<Vec3> col(N);
    std::vector<float> A(N);
    std::vector<uint8_t> mask(N);
    std::vector<int> band(N);
    parallelFor(0, H, 8, [&](int64_t y0, int64_t y1) {
        for (size_t i = (size_t)y0 * W; i < (size_t)y1 * W; ++i) {
            const float q = toon::quantize(vs[i], bands, soft);
            if (tint) {
                // Band k of N gets the brightness (k + 1) / N (never black, so the hue survives).
                const float qt = bands >= 2 ? (q * (float)(bands - 1) + 1.0f) / (float)bands : q;
                // Gain = brightness / raw value, capped so a tiny value (or a channel far below the others) cannot blow
                // the colour up to HDR; a capped pixel gets the missing brightness as grey (value 0 -> grey qt).
                const Vec3 rgb(fin(in->data[i * 4], 0.0f), fin(in->data[i * 4 + 1], 0.0f), fin(in->data[i * 4 + 2], 0.0f));
                const float vr = std::max(v[i], 0.0f), maxc = std::max(std::max(rgb.x, rgb.y), rgb.z);
                const float cap = std::min(kTintMaxGain, maxc > 0 ? kTintMaxChannel / maxc : kTintMaxGain);
                const float g = vr > 0 ? qt / vr : std::numeric_limits<float>::infinity();
                if (g <= cap) col[i] = rgb * g;
                else col[i] = rgb * cap + Vec3(std::max(0.0f, qt - vr * cap));
            } else {
                col[i] = ramp.eval(q).xyz();
            }
            const float mv = maskLum ? saturate(lum[i]) : a[i];
            A[i] = keep ? a[i] : toon::hardAlpha(mv, th, aSoft);
            mask[i] = (keep ? mv >= th : A[i] >= 0.5f) ? 1 : 0;
            band[i] = toon::bandIndex(vs[i], bands);
        }
    });

    toon::LineOptions lo;
    lo.outlineWidth = clampT(fin(ctx.f("outline_width"), 0.0f), 0.0f, 64.0f);
    lo.outlineOutside = ctx.menuIs("outline_position", "outside");
    lo.bandLineWidth = bands > 0 ? clampT(fin(ctx.f("band_line_width"), 0.0f), 0.0f, 16.0f) : 0.0f;
    lo.rimWidth = clampT(fin(ctx.f("rim_width"), 0.0f), 0.0f, 64.0f);
    const Vec2 rd = ctx.v2("rim_direction");
    lo.rimDir = length(rd) > 1e-6f ? normalize(rd) : Vec2(0, 0);
    lo.rimFacing = clampT(fin(ctx.f("rim_facing"), 0.3f), -1.0f, 1.0f);
    lo.periodic = periodic;
    toon::LinePlanes lines;
    toon::computeLines(W, H, mask, nullptr, band.data(), lo, lines);

    const Vec4 lc4 = ctx.v4("line_color"), rc4 = ctx.v4("rim_color");
    const Vec3 lineC = lc4.xyz(), rimC = rc4.xyz();
    const float lineA = saturate(lc4.w), rimA = saturate(rc4.w);
    fillPixels(*out, [&](int x, int y, float, float) {
        const size_t i = (size_t)y * W + x;
        Vec3 c = col[i];
        float al = A[i];
        if (!lines.rim.empty()) c = lerp(c, rimC, lines.rim[i] * rimA);
        float l = lines.band.empty() ? 0.0f : lines.band[i];
        if (!lines.outline.empty() && !lo.outlineOutside) l = std::max(l, lines.outline[i]);
        c = lerp(c, lineC, l * lineA);
        if (!lines.outline.empty() && lo.outlineOutside) {
            const float lo2 = lines.outline[i] * lineA;
            const Vec3 pc = c * al + lineC * (lo2 * (1.0f - al));
            const float na = al + lo2 * (1.0f - al);
            if (na > 1e-6f) c = pc / na;
            al = na;
        }
        return Vec4(c, al);
    });
    ctx.setOutput(out);
}

NodeTypeDef makeToon() {
    NodeTypeDef d;
    d.name = "img.toon";
    d.label = "Toon Stylize";
    d.category = "Image/Filter";
    d.description =
        "Cel-shades an image or flipbook frame (anime look): posterises luminance (or a channel) into a few bands coloured by a "
        "ramp (or keeps the hue), makes the alpha crisp and draws an outline, lines between bands and a rim highlight. Use it on "
        "2D fire / smoke sims and rendered flipbooks; wrap = repeat keeps tileable textures tileable.";
    d.inputs = {imageIn("image")};
    d.outputs = {imageOut()};
    d.params = {
        P::Menu("source", {"luminance", "r", "g", "b", "a"}, 0).tip("Value that is banded: the luminance of the straight RGB or one channel."),
        P::Int("bands", 3).hardRange(0, 16).tip("Number of bands (0 = no banding: the value goes through the ramp directly)."),
        P::Float("band_softness", 0).hardRange(0, 1).tip("Softens each band step (0 = hard cel steps)."),
        P::Menu("color_mode", {"ramp", "tint"}, 0)
            .tip("ramp: band colours from color_ramp (left = dark). tint: keep each pixel's hue and set its brightness to the band level (band k of N -> (k + 1) / N)."),
        P::ColorRamp("color_ramp", toon::defaultRamp()).tip("Colour by banded value (ramp mode).").showIf("color_mode==ramp"),
        P::Menu("mask_source", {"alpha", "luminance"}, 0).tip("What defines the shape for the alpha and the lines: the input alpha or the luminance (images without alpha)."),
        P::Menu("alpha_mode", {"keep", "hard"}, 1).tip("hard: alpha is 0 or 1 at alpha_threshold (cel look). keep: the input alpha (lines still use the threshold)."),
        P::Float("alpha_threshold", 0.5).hardRange(0.001, 0.999).tip("Mask value at which the shape's edge (and the hard alpha step) is placed."),
        P::Float("alpha_softness", 0).hardRange(0, 1).tip("Softens the hard alpha edge (0 = binary).").showIf("alpha_mode==hard"),
        P::Float("outline_width", 1.5).range(0, 8).hardRange(0, 64).tip("Silhouette line width in pixels (0 = off)."),
        P::Menu("outline_position", {"inside", "outside"}, 0).tip("inside: the line covers the edge of the shape; outside: it is drawn around it (grows the alpha)."),
        P::Color("line_color", 0.08, 0.05, 0.12, 1).tip("Colour of the outline and band lines; alpha = line strength."),
        P::Float("band_line_width", 0).range(0, 4).hardRange(0, 16).tip("Lines (pixels) along the boundaries between bands, on the darker side (0 = off)."),
        P::Float("rim_width", 0).range(0, 8).hardRange(0, 64).tip("Width (pixels) of a highlight along the edges that face rim_direction (0 = off)."),
        P::Color("rim_color", 1, 1, 1, 1).tip("Rim highlight colour; alpha = strength."),
        P::Vec2("rim_direction", -0.6, -0.8).range(-1, 1).tip("Direction toward the light in image space (+x right, +y down); normalised."),
        P::Float("rim_facing", 0.3).hardRange(-1, 1).tip("How directly an edge must face rim_direction to get the rim (1 = only edges pointing at it)."),
        P::Float("smoothing", 0).range(0, 8).hardRange(0, 64).tip("Blur (pixels) of the value before banding, weighted by the alpha: removes speckled bands on noisy input."),
        P::Menu("wrap", {"clamp", "repeat"}, 0).tip("clamp: the image border is no edge; repeat: lines and smoothing wrap around (tileable textures)."),
    };
    d.cook = cookToon;
    return d;
}
VFX_REGISTER_NODE(makeToon);

} // namespace
} // namespace vfx

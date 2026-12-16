// img.scorch — burn / blast mark stamp generator for decals.
// Spec: docs/spec/24-decals.md §3.3 (REQ-DECAL-003, REQ-DECAL-004)
#include "nodes/imgfx/decal_gen_common.h"
#include "nodes/imgfx/imgfx_common.h"

namespace vfx {
namespace {

using namespace decalgen;

void cookScorch(CookContext& ctx) {
    const int W = clampT(ctx.i("width"), 1, 8192), H = clampT(ctx.i("height"), 1, 8192);
    const float S = (float)std::min(W, H);
    const float wS = (float)W / S, hS = (float)H / S;
    Vec2 c = ctx.v2("center");
    if (!std::isfinite(c.x) || !std::isfinite(c.y)) c = Vec2(0.5f, 0.5f);
    const Vec2 C(c.x * wS, c.y * hS);
    const float radius = clampT(ctx.f("radius"), 0.0f, 2.0f);
    const float core = saturate(ctx.f("core"));
    const float falloff = clampT(ctx.f("falloff"), 0.1f, 8.0f);
    const float edgeNoise = saturate(ctx.f("edge_noise"));
    const int lobes = clampT(ctx.i("edge_lobes"), 1, 64);
    const int rays = clampT(ctx.i("rays"), 0, 256);
    const float rayStrength = clampT(ctx.f("ray_strength"), 0.0f, 2.0f);
    const float rayLength = clampT(ctx.f("ray_length"), 0.0f, 2.0f);
    const float charScale = clampT(ctx.f("char_scale"), 1.0f, 256.0f);
    const float charStrength = saturate(ctx.f("char_strength"));
    const float embers = saturate(ctx.f("embers"));
    const float emberScale = clampT(ctx.f("ember_scale"), 1.0f, 512.0f);
    const uint32_t seed = (uint32_t)ctx.i("seed");
    const float margin = 3.0f / S;

    auto oSoot = std::make_shared<Image>(W, H), oEmbers = std::make_shared<Image>(W, H);
    parallelFor(0, H, 8, [&](int64_t y0, int64_t y1) {
        for (int y = (int)y0; y < (int)y1; ++y)
            for (int x = 0; x < W; ++x) {
                const Vec2 p(((float)x + 0.5f) / S, ((float)y + 0.5f) / S);
                const Vec2 rel = p - C;
                const float r = length(rel);
                const float th01 = std::atan2(rel.y, rel.x) / kTwoPi + 0.5f;
                // Outline: lumpy edge times blast rays shooting out.
                const float edge = clampT(fbm1(th01 * (float)lobes, lobes, 4, seed * 17u + 1u), -1.0f, 1.0f);
                float ray = 0;
                if (rays > 0) {
                    const float n = fbm1(th01 * (float)rays, rays, 2, seed * 17u + 2u);
                    ray = saturate(0.5f + 0.5f * n);
                    ray = ray * ray * ray;
                }
                float R = radius * (1.0f + edgeNoise * edge) * (1.0f + rayLength * rayStrength * ray);
                const Vec2 dir = r > 1e-9f ? rel / r : Vec2(1, 0);
                const float rMax = reachToBorder(C, dir, wS, hS) - margin;
                R = std::min(smin(R, rMax, 0.03f), rMax); // never reaches the image border
                float g = 0;
                if (R > 1e-9f) {
                    const float t = r / R;
                    if (t <= core) g = 1;
                    else if (core >= 1.0f) g = t < 1.0f ? 1.0f : 0.0f;
                    else g = std::pow(saturate(1.0f - (t - core) / (1.0f - core)), falloff);
                }
                float soot = 0, em = 0;
                if (g > 0) {
                    // Break the fade up: large blotches and fine grain act mostly in the fading zone, blast
                    // streaks (3x the ray frequency) run radially through it, and lumpy char (cellular bumps
                    // plus noise at char_scale) lightens the soot a little everywhere.
                    const float zone = 1.0f - g;
                    const float blotch = fbm2(p.x * 5.0f, p.y * 5.0f, 0, 0, 5, seed * 7u + 4u);
                    const float grain = fbm2(p.x * 28.0f, p.y * 28.0f, 0, 0, 3, seed * 7u + 8u);
                    float e = g * (1.0f + 0.9f * blotch * zone) * (1.0f + 0.3f * grain * zone);
                    if (rays > 0) e *= 1.0f + 0.6f * rayStrength * fbm1(th01 * (float)rays * 3.0f, rays * 3, 2, seed * 17u + 9u) * zone;
                    const WorleyResult wc = worley2(p.x * charScale, p.y * charScale, 0, 0, seed * 7u + 3u, 1.0f);
                    const float lump = 0.5f * (1.0f - saturate(wc.f1)) + 0.5f * (0.5f + 0.5f * fbm2(p.x * charScale, p.y * charScale, 0, 0, 4, seed * 7u + 10u));
                    soot = saturate(saturate(e) * (1.0f - charStrength * 0.6f * saturate(lump) * (0.3f + 0.7f * zone))); // the core stays black
                    if (embers > 0 && g >= 0.05f) {
                        // Small irregular specks of random brightness, kept per cell (never cut) where a
                        // cluster noise sampled at the cell's feature point is high.
                        const Vec2 pe = p * emberScale;
                        const Vec2 jag(fbm2(pe.x * 1.7f, pe.y * 1.7f, 0, 0, 2, seed * 7u + 11u), fbm2(pe.x * 1.7f, pe.y * 1.7f, 0, 0, 2, seed * 7u + 12u));
                        const WorleyResult we = worley2(pe.x + 0.12f * jag.x, pe.y + 0.12f * jag.y, 0, 0, seed * 7u + 5u, 1.0f);
                        const Vec2 cellP(we.nearest.x / emberScale, we.nearest.y / emberScale);
                        const float cluster = 0.5f + 0.5f * fbm2(cellP.x * 6.0f, cellP.y * 6.0f, 0, 0, 3, seed * 7u + 6u);
                        const float r1 = hashToFloat(hashU32(we.id ^ 0x2545f491u)), r2 = hashToFloat(hashU32(we.id ^ 0x9e3779b9u));
                        if (r1 < smoothstep(0.35f, 0.65f, cluster)) {
                            const float sz = 0.1f + 0.14f * r2;
                            const float wg = saturate((g - 0.05f) / 0.95f);
                            em = embers * smoothstep(sz, 0.0f, we.f1) * (0.35f + 0.65f * r2 * r2) * wg * wg * wg;
                        }
                    }
                }
                oSoot->set(x, y, Vec4(soot, soot, soot, 1));
                oEmbers->set(x, y, Vec4(em, em, em, 1));
            }
    });
    ctx.setOutput(0, oSoot);
    ctx.setOutput(1, oEmbers);
}

NodeTypeDef makeScorch() {
    NodeTypeDef d;
    d.name = "img.scorch";
    d.label = "Scorch";
    d.category = "Image/Generate";
    d.description =
        "Generates a burn / blast mark stamp for decals: a soot gradient with a lumpy edge, blast rays, mottled char and a "
        "speckle mask of glowing embers. soot = darkness / coverage, embers = emissive mask. Not tileable; the image border "
        "stays 0.";
    d.inputs = {};
    d.outputs = {imageOut("soot"), imageOut("embers")};
    d.params = resolutionParams();
    for (ParamDef p : {
             P::Vec2("center", 0.5, 0.5).range(0, 1).tip("Centre of the mark in UV."),
             P::Float("radius", 0.4).range(0, 0.5).hardRange(0, 2).tip("Radius of the mark in UV of the shorter side (before the rays)."),
             P::Float("core", 0.3).range(0, 1).hardRange(0, 1).tip("Fraction of the radius that is fully black."),
             P::Float("falloff", 1.5).range(0.1, 4).hardRange(0.1, 8).tip("Exponent of the fade from the core to the edge (higher = darker centre, fainter rim)."),
             P::Float("edge_noise", 0.25).range(0, 1).hardRange(0, 1).tip("Lumpiness of the outline."),
             P::Int("edge_lobes", 9).range(1, 32).hardRange(1, 64).tip("Number of lumps around the outline."),
             P::Int("rays", 28).range(0, 128).hardRange(0, 256).tip("Number of blast rays around the mark (0 = none)."),
             P::Float("ray_strength", 0.7).range(0, 1).hardRange(0, 2).tip("How strongly the rays stand out."),
             P::Float("ray_length", 0.35).range(0, 1).hardRange(0, 2).tip("How far the rays reach beyond the radius (fraction of it)."),
             P::Float("char_scale", 10).range(1, 64).hardRange(1, 256).tip("Size of the mottled char cells (cells per UV)."),
             P::Float("char_strength", 0.35).range(0, 1).hardRange(0, 1).tip("Contrast of the char cells."),
             P::Float("embers", 0.4).range(0, 1).hardRange(0, 1).tip("Brightness of the ember speckles (0 = none)."),
             P::Float("ember_scale", 28).range(1, 128).hardRange(1, 512).tip("Ember speckle frequency (cells per UV)."),
             P::Int("seed", 0).range(0, 1000).tip("Random seed."),
         })
        d.params.push_back(std::move(p));
    d.cook = cookScorch;
    return d;
}
VFX_REGISTER_NODE(makeScorch);

} // namespace
} // namespace vfx

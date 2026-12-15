// img.tonemap — HDR -> displayable 0..1 with an exposure and a filmic / ACES / Reinhard curve.
// Spec: docs/spec/07-nodes-image.md REQ-IMG-071; design: docs/spec/21-quality.md §6.
#include "nodes/img/img_util.h"

namespace vfx {
namespace {

// ACES RRT + ODT fit by Stephen Hill (applied in linear sRGB primaries via the ACES input / output matrices).
Vec3 acesFitted(Vec3 c) {
    const Vec3 a(0.59719f * c.x + 0.35458f * c.y + 0.04823f * c.z, 0.07600f * c.x + 0.90834f * c.y + 0.01566f * c.z,
                 0.02840f * c.x + 0.13383f * c.y + 0.83777f * c.z);
    Vec3 r;
    for (int k = 0; k < 3; ++k) {
        const float v = a[k];
        r[k] = (v * (v + 0.0245786f) - 0.000090537f) / (v * (0.983729f * v + 0.4329510f) + 0.238081f);
    }
    return Vec3(1.60475f * r.x - 0.53108f * r.y - 0.07367f * r.z, -0.10208f * r.x + 1.10813f * r.y - 0.00605f * r.z,
                -0.00327f * r.x - 0.07276f * r.y + 1.07602f * r.z);
}

// Hable / Uncharted 2 filmic curve.
float hable(float x) {
    const float A = 0.15f, B = 0.50f, C = 0.10f, D = 0.20f, E = 0.02f, F = 0.30f;
    return ((x * (A * x + C * B) + D * E) / (x * (A * x + B) + D * F)) - E / F;
}

void cookTonemap(CookContext& ctx) {
    ImagePtr in = ctx.image(0);
    const int op = ctx.menu("operator");
    const float gain = std::exp2(clampT(ctx.f("exposure"), -32.0f, 32.0f));
    const float white = clampT(ctx.f("white_point"), 0.01f, 1e4f);
    const float hableWhite = hable(2.0f * white); // the 2x exposure bias applies to the white point too: white_point maps to 1
    const bool alphaLum = ctx.b("alpha_from_luminance");
    auto out = imgutil::mapPixels(*in, [&](Vec4 c, int, int) {
        Vec3 v = c.xyz() * gain;
        for (int k = 0; k < 3; ++k) v[k] = std::max(0.0f, imgutil::finiteOr0(v[k]));
        switch (op) {
            case 0: v = acesFitted(v); break;
            case 1: for (int k = 0; k < 3; ++k) v[k] = hable(2.0f * v[k]) / hableWhite; break;
            case 2: for (int k = 0; k < 3; ++k) v[k] = v[k] / (1.0f + v[k]); break;
            case 3: { // Reinhard on luminance with a white point (keeps hue)
                const float l = luminance(Vec4(v, 0));
                if (l > 0) v = v * ((1.0f + l / (white * white)) / (1.0f + l));
                break;
            }
            default: break; // clamp
        }
        for (int k = 0; k < 3; ++k) v[k] = saturate(imgutil::finiteOr0(v[k]));
        float a = c.w;
        if (alphaLum) a = std::max(a, saturate(luminance(Vec4(v, 0))));
        return Vec4(v, a);
    });
    ctx.setOutput(out);
}

NodeTypeDef makeTonemap() {
    NodeTypeDef d;
    d.name = "img.tonemap";
    d.label = "Tone Map";
    d.category = "Image/Color";
    d.description =
        "Maps HDR (linear, values above 1) colour to 0..1 for 8-bit textures: exposure in stops, then an ACES (filmic, "
        "UE's default look), Hable filmic, Reinhard or Reinhard-with-white-point curve, or a plain clamp. Keeps hot fire "
        "cores from clipping to flat white. Alpha passes through (optionally raised to the tone-mapped luminance).";
    d.inputs = {imageIn()};
    d.outputs = {imageOut()};
    d.params = {
        P::Menu("operator", {"aces", "filmic", "reinhard", "reinhard_white", "clamp"}, 0)
            .tip("aces: ACES RRT+ODT fit (contrasty, hue-shifting highlights like UE); filmic: Hable curve; reinhard: x/(1+x); reinhard_white: luminance Reinhard reaching 1 at white_point; clamp: no curve."),
        P::Float("exposure", 0).range(-6, 6).tip("Exposure in stops applied before the curve (+1 doubles)."),
        P::Float("white_point", 4).range(1, 32).hardRange(0.01, 10000).tip("Input value that maps to white (filmic and reinhard_white)."),
        P::Bool("alpha_from_luminance", false).tip("Raise alpha to at least the tone-mapped luminance (emissive glow stays visible on translucent sprites)."),
    };
    d.cook = cookTonemap;
    return d;
}
VFX_REGISTER_NODE(makeTonemap);

} // namespace
} // namespace vfx

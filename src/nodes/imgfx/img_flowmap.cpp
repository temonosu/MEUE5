// img.flowmap — flow map generator (RG = 0.5 + 0.5 v, B = optional phase noise). Spec: docs/spec/07-nodes-image.md §B2
// (REQ-IMG-049); the along_u mode and the phase-noise channel: docs/spec/27-flowmap.md §3.1 (REQ-FLOW-030/031).
#include "core/noise.h"
#include "nodes/imgfx/imgfx_common.h"

namespace vfx {
namespace {

// Curl of a tileable scalar potential psi (fractal noise): v = (dpsi/dv, -dpsi/du) per UV unit. Central differences
// on the wrapped pixel grid keep the field exactly divergence-free for that stencil, and it tiles like psi.
// Returns the raw field in `v` and its longest vector.
float curlField(const NoiseParams& np, float freq, int W, int H, std::vector<Vec2>& v) {
    std::vector<float> psi((size_t)W * H);
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) psi[(size_t)y * W + x] = fractalNoise3(np, Vec3((x + 0.5f) / W * freq, (y + 0.5f) / H * freq, 0.0f));
    float maxLen = 0;
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) {
            const float du = (psi[(size_t)y * W + wrapi(x + 1, W)] - psi[(size_t)y * W + wrapi(x - 1, W)]) * 0.5f * W; // per UV unit
            const float dv = (psi[(size_t)wrapi(y + 1, H) * W + x] - psi[(size_t)wrapi(y - 1, H) * W + x]) * 0.5f * H;
            const Vec2 e(dv, -du);
            v[(size_t)y * W + x] = e;
            maxLen = std::max(maxLen, length(e));
        }
    return maxLen;
}

void cookFlowMap(CookContext& ctx) {
    ImagePtr in = ctx.image(0); // optional
    const std::string mode = ctx.s("mode");
    const bool fromHeight = mode == "from_height" || mode == "curl_from_height";
    if (fromHeight && !in) ctx.fail("mode '" + mode + "' needs a height image on input 0");
    const int W = in ? in->width : clampT(ctx.i("width"), 1, 8192), H = in ? in->height : clampT(ctx.i("height"), 1, 8192);
    const float strength = clampT(ctx.f("strength"), -1000.0f, 1000.0f);
    const Vec2 c = ctx.v2("center");
    std::vector<Vec2> v((size_t)W * H, Vec2(0, 0));

    if (fromHeight) {
        std::vector<Vec2> g;
        imgfx::sobel(imgfx::luminancePlane(*in), W, H, WrapMode::Repeat, g);
        for (size_t i = 0; i < v.size(); ++i) {
            const Vec2 gu(g[i].x * W, g[i].y * H); // gradient in UV units
            v[i] = (mode == "from_height" ? gu : Vec2(gu.y, -gu.x)) * strength; // curl: rotate 90 degrees (divergence-free)
        }
    } else if (mode == "noise" || mode == "along_u") {
        NoiseParams np;
        np.seed = (uint32_t)ctx.i("seed");
        np.octaves = 3;
        const float freq = std::max(1.0f, std::round(clampT(ctx.f("scale"), 1.0f, 1024.0f)));
        np.period[0] = np.period[1] = (int)freq; // tileable
        if (mode == "noise") {
            const float maxLen = curlField(np, freq, W, H, v);
            const float k = maxLen > 1e-12f ? strength / maxLen : 0.0f; // longest vector = strength
            for (Vec2& e : v) e = e * k;
        } else {
            // A jet along +u: speed 1 in the middle row, 1 - shear at the top and bottom rows (tiles in v), plus curl
            // noise of `turbulence` x the jet speed (its longest vector) that bends it (docs/spec/27 §3.1).
            const float shear = clampT(ctx.f("shear"), 0.0f, 1.0f);
            const float turb = clampT(ctx.f("turbulence"), 0.0f, 10.0f);
            std::vector<Vec2> curl;
            float k = 0;
            if (turb > 0) {
                curl.assign((size_t)W * H, Vec2(0, 0));
                const float maxLen = curlField(np, freq, W, H, curl);
                k = maxLen > 1e-12f ? turb / maxLen : 0.0f;
            }
            for (int y = 0; y < H; ++y) {
                const float s = 2.0f * ((y + 0.5f) / H) - 1.0f;
                const float jet = 1.0f - shear * s * s;
                for (int x = 0; x < W; ++x) {
                    Vec2 e(jet, 0.0f);
                    if (k > 0) e = e + curl[(size_t)y * W + x] * k;
                    v[(size_t)y * W + x] = e * strength;
                }
            }
        }
    } else {
        const Vec2 dir = ctx.v2("direction");
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x) {
                const Vec2 d((x + 0.5f) / W - c.x, (y + 0.5f) / H - c.y);
                Vec2 e;
                if (mode == "direction") e = dir;
                else if (mode == "radial") e = normalize(d);
                else e = normalize(Vec2(-d.y, d.x)); // vortex: perpendicular to the radius
                v[(size_t)y * W + x] = e * strength;
            }
    }
    for (Vec2& e : v) { // the encoding only holds |v| <= 1
        const float l = length(e);
        if (l > 1.0f) e = e / l;
    }
    const float blur = clampT(ctx.f("blur"), 0.0f, 2048.0f);
    if (blur > 0) imgfx::gaussianBlur(&v[0].x, W, H, 2, blur * 0.5f, WrapMode::Repeat);
    // Optional phase-noise channel (docs/spec/27 §3.1): tileable fractal noise normalised to 0..1, not blurred.
    std::vector<float> phase;
    if (ctx.b("phase_noise")) {
        NoiseParams pn;
        pn.seed = (uint32_t)ctx.i("seed") + 7919u;
        pn.octaves = 3;
        const float pf = std::max(1.0f, std::round(clampT(ctx.f("phase_scale"), 1.0f, 1024.0f)));
        pn.period[0] = pn.period[1] = (int)pf;
        phase.resize((size_t)W * H);
        float lo = 1e30f, hi = -1e30f;
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x) {
                const float n = fractalNoise3(pn, Vec3((x + 0.5f) / W * pf, (y + 0.5f) / H * pf, 0.37f));
                phase[(size_t)y * W + x] = n;
                lo = std::min(lo, n);
                hi = std::max(hi, n);
            }
        const float range = hi - lo;
        for (float& n : phase) n = range > 1e-12f ? saturate((n - lo) / range) : 0.0f;
    }
    auto out = std::make_shared<Image>(W, H);
    fillPixels(*out, [&](int x, int y, float, float) {
        const Vec2 e = v[(size_t)y * W + x];
        return Vec4(imgfx::encodeVec(e.x), imgfx::encodeVec(e.y), phase.empty() ? 0.0f : phase[(size_t)y * W + x], 1.0f);
    });
    ctx.setOutput(out);
}

NodeTypeDef makeFlowMap() {
    NodeTypeDef d;
    d.name = "img.flowmap";
    d.label = "Flow Map";
    d.category = "Image/Generate";
    d.description = "Generates a flow map (RG = 0.5 + 0.5 v, +G = down; B = optional phase noise) for UE flow-map materials and the flowmap "
                    "input of the fx layers: from a height image, a vortex, radial burst, constant direction, curl noise or a jet along u.";
    d.inputs = {imageIn("image", true)};
    d.outputs = {imageOut()};
    d.params = {
        P::Menu("mode", {"from_height", "curl_from_height", "radial", "vortex", "direction", "noise", "along_u"}, 3)
            .tip("from_height: along the height gradient; curl_from_height: along the contours (divergence-free); radial: outwards; vortex: around the centre; direction: constant; noise: curl of tileable fractal noise (divergence-free, swirling); along_u: a jet along +u for beams and ribbons (shear, turbulence)."),
    };
    for (ParamDef p : resolutionParams()) d.params.push_back(p.tip(p.help + " Used when no image is connected."));
    for (ParamDef p : {
             P::Float("strength", 1).range(0, 1).hardRange(-1000, 1000).tip("Vector length multiplier (vectors are clamped to length 1). For noise mode: the longest vector."),
             P::Vec2("direction", 1, 0).range(-1, 1).tip("Flow vector of the direction mode (+x right, +y down)."),
             P::Vec2("center", 0.5, 0.5).range(0, 1).tip("Centre of the radial and vortex modes in UV."),
             P::Float("scale", 3).range(1, 16).hardRange(1, 1024).tip("Noise cells across the image (noise mode, rounded to keep it tileable)."),
             P::Int("seed", 0).range(0, 1000).tip("Random seed of the noise mode."),
             P::Float("blur", 0).range(0, 32).hardRange(0, 2048).tip("Gaussian blur radius in pixels applied to the vectors."),
             P::Float("shear", 0.5).range(0, 1).hardRange(0, 1)
                 .tip("along_u: the speed at the top and bottom edges is 1 - shear of the centre speed (a jet that is fastest in the middle)."),
             P::Float("turbulence", 0).range(0, 1).hardRange(0, 10)
                 .tip("along_u: curl-noise amplitude relative to the jet (uses scale and seed); bends and swirls the stream."),
             P::Bool("phase_noise", false)
                 .tip("Write a tileable 0..1 noise into B: the fx layers' flow_phase_noise offsets the flow phase by it, which breaks up the "
                      "cross-fade pulse of two-phase flow (off: B = 0)."),
             P::Float("phase_scale", 3).range(1, 16).hardRange(1, 1024).tip("Noise cells across the image of the phase-noise channel (rounded, tileable)."),
         })
        d.params.push_back(std::move(p));
    d.cook = cookFlowMap;
    return d;
}
VFX_REGISTER_NODE(makeFlowMap);

} // namespace
} // namespace vfx

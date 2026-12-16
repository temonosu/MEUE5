// Toon (cel) shading of volumes: the screen-space resolve of the ToonData G-buffer. Both renderers call it
// after their ray march (CPU: renderVolumeCpu, GPU: src/gpu/gpu_volume.cpp), so GPU / CPU parity of the
// toon image reduces to parity of the G-buffer. Spec: docs/spec/25-toon.md §3 (REQ-TOON-010..013).
#include "core/parallel.h"
#include "core/toon.h"
#include "gpu/volume_shared.h"
#include "render/render.h"
#include "render/render_internal.h"

#include <cmath>

namespace vfx::volq {

Camera volumeCamera(const Volume& density, const VolumeRenderOptions& o) {
    const int w = clampRes(o.width), h = clampRes(o.height);
    BBox bounds;
    bounds.min = density.bmin;
    bounds.max = density.bmax;
    return o.autoFrame ? Camera::framing(bounds, o.camera, (float)w / (float)h) : o.camera;
}

float toonDepthRef(const Volume& density, Vec3 camPos, Vec3 camFwd) {
    const Vec3 centre = (density.bmin + density.bmax) * 0.5f;
    return dot(centre - camPos, camFwd) - 0.5f * length(density.bmax - density.bmin);
}

std::shared_ptr<Image> resolveToon(const Image& data, const Volume& density, const VolumeRenderOptions& o) {
    const int w = data.width, h = data.height;
    const size_t N = data.pixelCount();
    const VolumeToonOptions& t = o.toon;
    const bool alphaOut = o.output == VolumeOutput::Alpha;
    const Vec4 bg = alphaOut ? Vec4(0, 0, 0, 0) : o.background;
    auto img = std::make_shared<Image>(w, h, bg);
    if (N == 0) return img;
    auto fin = [](float v, float fb) { return std::isfinite(v) ? v : fb; };

    std::vector<float> lit(N), op(N), heat(N), z(N);
    for (size_t i = 0; i < N; ++i) {
        lit[i] = saturate(fin(data.data[i * 4], 0.0f));
        op[i] = saturate(fin(data.data[i * 4 + 1], 0.0f));
        heat[i] = saturate(fin(data.data[i * 4 + 2], 0.0f));
        z[i] = clampT(fin(data.data[i * 4 + 3], 1.0f), 0.0f, 1.0f);
    }
    const float smoothing = clampT(fin(t.smoothing, 0.0f), 0.0f, 32.0f);
    if (smoothing > 0) {
        toon::smoothWeighted(lit, op, w, h, smoothing, false);
        std::vector<float> heatW(N);
        for (size_t i = 0; i < N; ++i) heatW[i] = std::max(op[i], heat[i]); // heat may glow where the smoke is thin
        toon::smoothWeighted(heat, heatW, w, h, smoothing, false);
    }

    const Ramp defRamp = toon::defaultRamp();
    const Ramp& ramp = t.ramp && !t.ramp->keys.empty() ? *t.ramp : defRamp;
    const Ramp defEmission = defaultEmissionRamp();
    const Ramp& eramp = o.emissionRamp && !o.emissionRamp->keys.empty() ? *o.emissionRamp : defEmission;
    const bool fire = o.temperature && !o.temperature->empty();
    const int bands = clampT(t.bands, 0, 16);
    const int ebands = clampT(t.emissionBands, 2, 16);
    const float soft = saturate(fin(t.bandSoftness, 0.0f));
    const float theta = clampT(fin(t.alphaThreshold, 0.5f), 0.001f, 0.999f);
    const float aSoft = saturate(fin(t.alphaSoftness, 0.0f));

    // Shaded colour and alpha before lines.
    std::vector<Vec3> col(N);
    std::vector<float> A1(N), zm(N);
    std::vector<uint8_t> mask(N);
    parallelFor(0, h, 8, [&](int64_t y0, int64_t y1) {
        for (size_t i = (size_t)y0 * w; i < (size_t)y1 * w; ++i) {
            const float a0 = t.hardAlpha ? toon::hardAlpha(op[i], theta, aSoft) : op[i];
            Vec3 c = ramp.eval(toon::quantize(lit[i], bands, soft)).xyz();
            float m = 0.0f;
            if (fire) {
                const float qh = toon::quantize(heat[i], ebands, soft);
                m = saturate(qh * (float)(ebands - 1));
                c = lerp(c, eramp.eval(qh).xyz(), m);
            }
            col[i] = c;
            A1[i] = std::max(a0, m);
            mask[i] = A1[i] >= 0.5f ? 1 : 0;
            zm[i] = mask[i] && z[i] < 1.0f ? z[i] : 1.0f;
        }
    });

    // Lines.
    const CameraBasis cb = cameraBasis(volumeCamera(density, o));
    const Vec3 Ls = -normalize(o.lightDir);
    Vec2 rimDir(dot(Ls, cb.right), -dot(Ls, cb.up));
    rimDir = length(rimDir) < 1e-3f ? Vec2(0, 0) : normalize(rimDir);
    toon::LineOptions lo;
    lo.outlineWidth = clampT(fin(t.outlineWidth, 0.0f), 0.0f, 64.0f);
    lo.outlineOutside = t.outlineOutside;
    lo.innerWidth = clampT(fin(t.innerLineWidth, 0.0f), 0.0f, 16.0f);
    lo.depthThreshold = std::max(0.0f, fin(t.lineDepthThreshold, 0.08f));
    lo.rimWidth = clampT(fin(t.rimWidth, 0.0f), 0.0f, 64.0f);
    lo.rimDir = rimDir;
    lo.rimFacing = fin(t.rimFacing, 0.3f);
    toon::LinePlanes lines;
    toon::computeLines(w, h, mask, zm.data(), nullptr, lo, lines);

    const Vec3 lineC = t.lineColor.xyz(), rimC = t.rimColor.xyz();
    const float lineA = saturate(t.lineColor.w), rimA = saturate(t.rimColor.w);
    const float bgA = saturate(bg.w);
    parallelFor(0, h, 8, [&](int64_t y0, int64_t y1) {
        for (int y = (int)y0; y < (int)y1; ++y)
            for (int x = 0; x < w; ++x) {
                const size_t i = (size_t)y * w + x;
                Vec3 c = col[i];
                float a = A1[i];
                if (!lines.rim.empty()) c = lerp(c, rimC, lines.rim[i] * rimA);
                float inl = lines.inner.empty() ? 0.0f : lines.inner[i];
                if (!lines.outline.empty() && !lo.outlineOutside) inl = std::max(inl, lines.outline[i]);
                c = lerp(c, lineC, inl * lineA);
                if (!lines.outline.empty() && lo.outlineOutside) {
                    const float l = lines.outline[i] * lineA;
                    const Vec3 pc = c * a + lineC * (l * (1.0f - a));
                    const float na = a + l * (1.0f - a);
                    if (na > 1e-6f) c = pc / na;
                    a = na;
                }
                Vec4 out;
                if (alphaOut) {
                    out = Vec4(a, a, a, a);
                } else {
                    const Vec3 pc = c * a + bg.xyz() * (bgA * (1.0f - a));
                    const float af = a + bgA * (1.0f - a);
                    out = af > 1e-6f ? Vec4(pc / af, std::min(af, 1.0f)) : Vec4(bg.xyz(), 0.0f);
                }
                img->set(x, y, out);
            }
    });
    return img;
}

} // namespace vfx::volq

// Spec: docs/spec/29-impact.md §4 (REQ-IMP-010..012). The HLSL of the PP_ material (src/export/impact_ue.cpp) is the same
// formula: change both together.
#include "render/impact_post.h"

#include "core/parallel.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace vfx {

namespace {
constexpr int kBlurTaps = 16;
constexpr float kTwoToneSoft = 0.03f; // half width of the edge between dark and light, in display brightness

float finiteOr(float v, float def) { return std::isfinite(v) ? v : def; }
// Light above white stays (tonemap none, float output): only negative values, NaN and what no half float holds are cut.
constexpr float kMaxLight = 65504.0f;
float encode(float v) { return linearToSrgb(v > 0 ? std::min(v, kMaxLight) : 0.0f); }
float decode(float v) { return srgbToLinear(v > 0 ? v : 0.0f); }
Vec3 encode(Vec3 c) { return {encode(c.x), encode(c.y), encode(c.z)}; }
Vec3 encodeColor(Vec3 c) { return encode(Vec3(std::min(c.x, 1.0f), std::min(c.y, 1.0f), std::min(c.z, 1.0f))); } // a colour of the node: white at most, as in the HLSL
// Integer hash of a speed line: the same bits on every CPU and GPU (a float hash depends on the rounding of each).
float lineHash(uint32_t cell, uint32_t seed, uint32_t k) {
    uint32_t h = cell * 0x9E3779B1u ^ seed * 0x85EBCA77u ^ k * 0xC2B2AE3Du;
    h ^= h >> 15;
    h *= 0x2C1B3C6Du;
    h ^= h >> 12;
    h *= 0x297A2D39u;
    h ^= h >> 15;
    return (float)(h >> 8) * (1.0f / 16777216.0f);
}

struct Screen {
    int w, h;
    float cx, cy;   // centre in pixels
    float unit;     // pixels of "radius 1": half the longer image side
    float blur, chroma, lines, inner;
    uint32_t seed;
    int density;
    Vec3 lineColor, dark, light, flash;
    float frameAmount, threshold, invert, flashAmount, flashFalloff;
};

// Premultiplied bilinear lookup with clamped edges; (x, y) in pixels, texel centres at +0.5.
Vec4 sampleAt(const std::vector<Vec4>& src, const Screen& s, float x, float y) {
    x = clampT(x - 0.5f, 0.0f, (float)(s.w - 1));
    y = clampT(y - 0.5f, 0.0f, (float)(s.h - 1));
    const int x0 = (int)x, y0 = (int)y, x1 = std::min(x0 + 1, s.w - 1), y1 = std::min(y0 + 1, s.h - 1);
    const float fx = x - (float)x0, fy = y - (float)y0;
    const Vec4* r0 = &src[(size_t)y0 * s.w];
    const Vec4* r1 = &src[(size_t)y1 * s.w];
    return lerp(lerp(r0[x0], r0[x1], fx), lerp(r1[x0], r1[x1], fx), fy);
}

// Speed lines at offset (dx, dy) pixels from the centre, thin wedges that point at it: returns the coverage and sets the
// opacity of the line there.
float speedLine(const Screen& s, float dx, float dy, float& opacity) {
    const float ex = dx / (0.5f * (float)s.w), ey = dy / (0.5f * (float)s.h), rn = std::sqrt(ex * ex + ey * ey); // the clear zone has the shape of the picture
    if (rn <= s.inner) return 0.0f;
    const float n = (float)s.density;
    const float u = (std::atan2(dy, dx) / (2.0f * kPi) + 0.5f) * n;
    const float cell = clampT(std::floor(u), 0.0f, n - 1.0f);
    const uint32_t c = (uint32_t)cell;
    if (lineHash(c, s.seed, 0) >= 0.55f) return 0.0f;
    const float start = s.inner * (1.0f + 0.8f * lineHash(c, s.seed, 1));
    const float grow = saturate((rn - start) / 0.7f); // 0 at the tip of the wedge
    const float half = 0.5f * (0.15f + 0.6f * lineHash(c, s.seed, 2)) * grow;
    const float aa = n / (2.0f * kPi * std::max(std::sqrt(dx * dx + dy * dy), 1.0f)); // cells per pixel
    opacity = saturate(grow * 6.0f) * (0.55f + 0.45f * lineHash(c, s.seed, 3));
    return saturate((half - std::abs(u - cell - 0.5f)) / aa + 0.5f) * saturate(2.0f * half / aa); // thinner than a pixel: fainter
}

Vec4 shade(const std::vector<Vec4>& src, const Screen& s, int px, int py) {
    const float x = (float)px + 0.5f, y = (float)py + 0.5f, dx = x - s.cx, dy = y - s.cy;
    // 1. Radial blur towards the centre, red and blue shifted along the same line.
    Vec4 c;
    if (s.blur > 0 || s.chroma > 0) {
        const int taps = s.blur > 0 ? kBlurTaps : 1;
        Vec4 sum(0);
        float total = 0;
        for (int i = 0; i < taps; ++i) {
            const float t = taps > 1 ? (float)i / (float)(taps - 1) : 0.0f, k = 1.0f - s.blur * t, w = 1.0f - 0.7f * t;
            Vec4 v = sampleAt(src, s, s.cx + dx * k, s.cy + dy * k);
            if (s.chroma > 0) {
                const float kr = k + s.chroma, kb = k - s.chroma;
                const Vec4 r = sampleAt(src, s, s.cx + dx * kr, s.cy + dy * kr), b = sampleAt(src, s, s.cx + dx * kb, s.cy + dy * kb);
                v = Vec4(r.x, v.y, b.z, std::max(v.w, std::max(r.w, b.w)));
            }
            sum += v * w;
            total += w;
        }
        c = sum / total;
    } else {
        c = src[(size_t)py * s.w + px];
    }
    float a = saturate(c.w);
    Vec3 rgb = a > 1e-6f ? c.xyz() / a : c.xyz();
    // 2. Speed lines and 3. impact frame: two colours split at a display brightness, in which the lines are solid.
    float opacity = 0;
    const float line = s.lines > 0 ? speedLine(s, dx, dy, opacity) : 0.0f, k = s.lines * line * opacity;
    const float v = 0.5f * (0.2126f * rgb.x + 0.7152f * rgb.y + 0.0722f * rgb.z) + 0.5f * std::max(rgb.x, std::max(rgb.y, rgb.z));
    if (k > 0) {
        const float a2 = k + a * (1.0f - k);
        rgb = (s.lineColor * k + rgb * (a * (1.0f - k))) / std::max(a2, 1e-6f);
        a = a2;
    }
    if (s.frameAmount > 0) {
        const float lit = std::max(line, smoothstep(s.threshold - kTwoToneSoft, s.threshold + kTwoToneSoft, v));
        rgb = lerp(rgb, lerp(s.dark, s.light, s.invert > 0.5f ? 1.0f - lit : lit), s.frameAmount);
        a = lerp(a, std::max(a, line), s.frameAmount);
    }
    // 4. Flash.
    if (s.flashAmount > 0) {
        const float rn2 = (dx * dx + dy * dy) / (s.unit * s.unit);
        const float f = s.flashAmount * lerp(1.0f, 1.0f / (1.0f + 4.0f * rn2), s.flashFalloff), a2 = f + a * (1.0f - f);
        rgb = (s.flash * f + rgb * (a * (1.0f - f))) / std::max(a2, 1e-6f);
        a = a2;
    }
    return Vec4(rgb, a);
}
} // namespace

void applyImpactCamera(Camera& cam, const Scene& scene, const SceneRenderOptions& opt) {
    const SceneImpact& m = scene.impact;
    if (!opt.applyPost || !m.active) return;
    auto safe = [](Vec3 v, float lim) { return Vec3(clampT(finiteOr(v.x, 0), -lim, lim), clampT(finiteOr(v.y, 0), -lim, lim), clampT(finiteOr(v.z, 0), -lim, lim)); };
    cam.shakeOffset = safe(m.shakeOffset, 1e4f);
    cam.shakeRotation = safe(m.shakeRotation, 180.0f);
    const float d = finiteOr(m.fovDelta, 0);
    if (d != 0) {
        // The punch is a change of magnification: exactly fov + delta for the scene's camera, the same zoom for any other.
        const float base = clampT(scene.camera.valid ? scene.camera.fovY : 40.0f, 1.0f, 170.0f);
        auto halfTan = [](float deg) { return std::tan(clampT(deg, 1.0f, 170.0f) * kDegToRad * 0.5f); };
        const float zoom = halfTan(base + d) / halfTan(base);
        cam.fovY = clampT(2.0f * std::atan(halfTan(cam.fovY) * zoom) / kDegToRad, 1.0f, 170.0f);
        cam.orthoHeight *= zoom;
    }
}

void applyImpactPost(Image& img, const Scene& scene, const SceneRenderOptions& opt, const Mat4& viewProj) {
    const SceneImpact& m = scene.impact;
    if (!opt.applyPost || !m.active || img.empty()) return;
    Screen s;
    s.w = img.width;
    s.h = img.height;
    s.unit = 0.5f * (float)std::max(s.w, s.h);
    s.blur = clampT(finiteOr(m.radialBlur, 0), 0.0f, 0.95f);
    s.chroma = clampT(finiteOr(m.chromatic, 0), 0.0f, 0.5f);
    s.lines = saturate(finiteOr(m.speedLines, 0));
    s.inner = std::max(0.0f, finiteOr(m.lineInner, 0.35f));
    s.seed = (uint32_t)clampT(finiteOr(m.lineSeed, 0), 0.0f, 1e6f);
    s.density = clampT((int)finiteOr(m.lineDensity, 120), 1, 4096);
    s.lineColor = encodeColor(m.lineColor);
    s.dark = encodeColor(m.frameDark);
    s.light = encodeColor(m.frameLight);
    s.flash = encodeColor(m.flash.xyz());
    s.frameAmount = saturate(finiteOr(m.frameAmount, 0));
    s.threshold = finiteOr(m.frameThreshold, 0.5f);
    s.invert = m.frameInvert;
    s.flashAmount = saturate(finiteOr(m.flash.w, 0));
    s.flashFalloff = saturate(finiteOr(m.flashFalloff, 0));
    if (!(s.blur > 0 || s.chroma > 0 || s.lines > 0 || s.frameAmount > 0 || s.flashAmount > 0)) return;
    // Centre on screen; behind the camera (or not finite) = middle of the picture, far outside = clamped.
    float u = 0.5f, v = 0.5f;
    const Vec4 c = viewProj.transform(Vec4(m.center, 1.0f));
    if (c.w > 1e-4f && std::isfinite(c.x / c.w) && std::isfinite(c.y / c.w)) {
        u = clampT(0.5f + 0.5f * c.x / c.w, -1.0f, 2.0f);
        v = clampT(0.5f - 0.5f * c.y / c.w, -1.0f, 2.0f);
    }
    s.cx = u * (float)s.w;
    s.cy = v * (float)s.h;
    // Display-encoded, premultiplied copy.
    std::vector<Vec4> src(img.pixelCount());
    parallelFor(0, s.h, 16, [&](int64_t yb, int64_t ye) {
        for (int y = (int)yb; y < (int)ye; ++y)
            for (int x = 0; x < s.w; ++x) {
                const Vec4 p = img.at(x, y);
                const float a = saturate(finiteOr(p.w, 0));
                src[(size_t)y * s.w + x] = Vec4(encode(p.xyz()) * a, a);
            }
    });
    parallelFor(0, s.h, 8, [&](int64_t yb, int64_t ye) {
        for (int y = (int)yb; y < (int)ye; ++y)
            for (int x = 0; x < s.w; ++x) {
                const Vec4 o = shade(src, s, x, y);
                img.set(x, y, Vec4(decode(o.x), decode(o.y), decode(o.z), saturate(o.w)));
            }
    });
}

} // namespace vfx

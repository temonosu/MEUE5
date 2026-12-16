// Toon building blocks. See toon.h and docs/spec/25-toon.md §2.
#include "core/toon.h"

#include "core/distance_transform.h"
#include "core/parallel.h"

#include <cmath>

namespace vfx::toon {

float quantize(float v, int bands, float softness) {
    v = saturate(std::isfinite(v) ? v : 0.0f);
    if (bands <= 0) return v;
    if (bands == 1) return 1.0f;
    const float s = std::isfinite(softness) ? saturate(softness) : 0.0f;
    const float x = v * (float)bands;
    const float k = std::min(std::floor(x), (float)(bands - 1));
    const float f = x - k;
    const float ks = (s > 0 && k < (float)(bands - 1)) ? k + smoothstep(1.0f - s, 1.0f, f) : k;
    return ks / (float)(bands - 1);
}

int bandIndex(float v, int bands) {
    if (bands <= 0) return 0;
    v = saturate(std::isfinite(v) ? v : 0.0f);
    return std::min((int)std::floor(v * (float)bands), bands - 1);
}

float hardAlpha(float a, float threshold, float softness) {
    if (!std::isfinite(a)) a = 0.0f;
    if (softness > 0) return smoothstep(threshold - 0.5f * softness, threshold + 0.5f * softness, a);
    return a >= threshold ? 1.0f : 0.0f;
}

Ramp defaultRamp() {
    return Ramp::colorKeys({{0.0f, Vec4(0.30f, 0.33f, 0.48f, 1)}, {0.5f, Vec4(0.62f, 0.64f, 0.75f, 1)}, {1.0f, Vec4(1, 1, 1, 1)}});
}

namespace {

// Integer offsets (dx, dy) with dx^2 + dy^2 <= r^2, excluding (0, 0), in a fixed order.
std::vector<std::pair<int, int>> discOffsets(float r) {
    std::vector<std::pair<int, int>> o;
    const int R = (int)std::floor(r);
    const float r2 = r * r;
    for (int dy = -R; dy <= R; ++dy)
        for (int dx = -R; dx <= R; ++dx)
            if ((dx != 0 || dy != 0) && (float)(dx * dx + dy * dy) <= r2) o.push_back({dx, dy});
    return o;
}

// Maps a neighbour coordinate into the image: periodic wraps, otherwise -1 outside.
inline int nb(int c, int n, bool periodic) {
    if (c >= 0 && c < n) return c;
    return periodic ? wrapi(c, n) : -1;
}

} // namespace

void computeLines(int w, int h, const std::vector<uint8_t>& mask, const float* depth, const int* band, const LineOptions& o, LinePlanes& out) {
    out = LinePlanes{};
    if (w <= 0 || h <= 0 || mask.size() < (size_t)w * h) return;
    const size_t N = (size_t)w * h;
    const bool wantOutline = o.outlineWidth > 0, wantRim = o.rimWidth > 0 && (o.rimDir.x != 0 || o.rimDir.y != 0);
    const bool wantInner = o.innerWidth > 0 && depth, wantBand = o.bandLineWidth > 0 && band;

    // Distance (inside pixels) to the nearest outside pixel, and its index (for the rim normal).
    std::vector<float> dOut, dIn;
    std::vector<int> nearOut;
    if ((wantOutline && !o.outlineOutside) || wantRim) {
        std::vector<uint8_t> outside(N);
        for (size_t i = 0; i < N; ++i) outside[i] = mask[i] ? 0 : 1;
        distanceTransform(outside, w, h, o.periodic, dOut, wantRim ? &nearOut : nullptr);
    }
    if (wantOutline && o.outlineOutside) {
        std::vector<uint8_t> inside(N);
        for (size_t i = 0; i < N; ++i) inside[i] = mask[i] ? 1 : 0;
        distanceTransform(inside, w, h, o.periodic, dIn);
    }
    if (wantOutline) out.outline.assign(N, 0.0f);
    if (wantRim) out.rim.assign(N, 0.0f);
    if (wantInner) out.inner.assign(N, 0.0f);
    if (wantBand) out.band.assign(N, 0.0f);
    const auto innerOff = wantInner ? discOffsets(std::max(o.innerWidth, 1.0f)) : std::vector<std::pair<int, int>>{};
    const auto bandOff = wantBand ? discOffsets(std::max(o.bandLineWidth, 1.0f)) : std::vector<std::pair<int, int>>{};
    const Vec2 rd = normalize(o.rimDir);
    parallelFor(0, h, 4, [&](int64_t y0, int64_t y1) {
        for (int y = (int)y0; y < (int)y1; ++y)
            for (int x = 0; x < w; ++x) {
                const size_t i = (size_t)y * w + x;
                const bool in = mask[i] != 0;
                if (wantOutline) {
                    if (!o.outlineOutside) out.outline[i] = in ? coverage(o.outlineWidth, dOut[i]) : 0.0f;
                    else out.outline[i] = in ? 0.0f : coverage(o.outlineWidth, dIn[i]);
                }
                if (!in) continue;
                if (wantRim && nearOut[i] >= 0) {
                    float vx = (float)(nearOut[i] % w - x), vy = (float)(nearOut[i] / w - y);
                    if (o.periodic) { // shortest wrapped vector
                        if (vx > 0.5f * w) vx -= (float)w;
                        else if (vx < -0.5f * w) vx += (float)w;
                        if (vy > 0.5f * h) vy -= (float)h;
                        else if (vy < -0.5f * h) vy += (float)h;
                    }
                    const Vec2 n = normalize(Vec2(vx, vy));
                    if (dot(n, rd) >= o.rimFacing) out.rim[i] = coverage(o.rimWidth, dOut[i]);
                }
                if (wantInner) {
                    const float zp = depth[i];
                    if (zp < 1.0f) {
                        for (const auto& [dx, dy] : innerOff) {
                            const int xx = nb(x + dx, w, o.periodic), yy = nb(y + dy, h, o.periodic);
                            if (xx < 0 || yy < 0) continue;
                            const size_t j = (size_t)yy * w + xx;
                            if (!mask[j] || !(depth[j] < 1.0f)) continue;
                            if (zp - depth[j] > o.depthThreshold) { out.inner[i] = 1.0f; break; }
                        }
                    }
                }
                if (wantBand) {
                    const int bp = band[i];
                    for (const auto& [dx, dy] : bandOff) {
                        const int xx = nb(x + dx, w, o.periodic), yy = nb(y + dy, h, o.periodic);
                        if (xx < 0 || yy < 0) continue;
                        const size_t j = (size_t)yy * w + xx;
                        if (mask[j] && band[j] > bp) { out.band[i] = 1.0f; break; }
                    }
                }
            }
    });
}

namespace {
// One separable Gaussian pass of a single-channel plane (horizontal or vertical); clamp or periodic edges.
void gaussPass(const std::vector<float>& src, std::vector<float>& dst, int w, int h, const std::vector<float>& k, bool periodic, bool horizontal) {
    const int half = (int)k.size() / 2;
    const int n = horizontal ? w : h, lines = horizontal ? h : w;
    parallelFor(0, lines, 8, [&](int64_t l0, int64_t l1) {
        for (int line = (int)l0; line < (int)l1; ++line)
            for (int i = 0; i < n; ++i) {
                float acc = 0;
                for (int t = -half; t <= half; ++t) {
                    int j = i + t;
                    j = periodic ? wrapi(j, n) : clampT(j, 0, n - 1);
                    acc += k[(size_t)(t + half)] * (horizontal ? src[(size_t)line * w + j] : src[(size_t)j * w + line]);
                }
                (horizontal ? dst[(size_t)line * w + i] : dst[(size_t)i * w + line]) = acc;
            }
    });
}
void gauss(std::vector<float>& p, int w, int h, float sigma, bool periodic) {
    const int half = std::max(1, (int)std::ceil(3.0f * sigma));
    std::vector<float> k((size_t)2 * half + 1);
    double sum = 0;
    for (int i = -half; i <= half; ++i) sum += k[(size_t)(i + half)] = std::exp(-0.5f * (float)(i * i) / (sigma * sigma));
    for (float& v : k) v = (float)(v / sum);
    std::vector<float> tmp(p.size());
    gaussPass(p, tmp, w, h, k, periodic, true);
    gaussPass(tmp, p, w, h, k, periodic, false);
}
} // namespace

void smoothWeighted(std::vector<float>& v, const std::vector<float>& a, int w, int h, float sigma, bool periodic) {
    if (!(sigma > 0) || !std::isfinite(sigma) || w <= 0 || h <= 0) return;
    const size_t N = (size_t)w * h;
    if (v.size() < N || a.size() < N) return;
    sigma = std::min(sigma, (float)std::max(w, h));
    std::vector<float> va(N), aa(N);
    for (size_t i = 0; i < N; ++i) {
        const float ai = std::isfinite(a[i]) ? std::max(0.0f, a[i]) : 0.0f;
        aa[i] = ai;
        va[i] = (std::isfinite(v[i]) ? v[i] : 0.0f) * ai;
    }
    gauss(va, w, h, sigma, periodic);
    gauss(aa, w, h, sigma, periodic);
    for (size_t i = 0; i < N; ++i)
        if (std::isfinite(a[i]) && a[i] > 0) v[i] = va[i] / std::max(aa[i], 1e-6f);
}

} // namespace vfx::toon

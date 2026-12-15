#include "core/image.h"

#include "core/parallel.h"

#include <cmath>

namespace vfx {

Image::Image(int w, int h, Vec4 c) : width(std::max(w, 0)), height(std::max(h, 0)) {
    data.resize(pixelCount() * 4);
    if (c.x != 0 || c.y != 0 || c.z != 0 || c.w != 0) fill(c);
}

void Image::fill(Vec4 c) {
    for (size_t i = 0, n = pixelCount(); i < n; ++i) {
        data[i * 4] = c.x;
        data[i * 4 + 1] = c.y;
        data[i * 4 + 2] = c.z;
        data[i * 4 + 3] = c.w;
    }
}

static inline bool wrapCoord(int& c, int n, WrapMode wrap) {
    if (c >= 0 && c < n) return true;
    switch (wrap) {
        case WrapMode::Repeat: c = wrapi(c, n); return true;
        case WrapMode::Clamp: c = clampT(c, 0, n - 1); return true;
        case WrapMode::Mirror: {
            int p = wrapi(c, 2 * n);
            c = p < n ? p : 2 * n - 1 - p;
            return true;
        }
        default: return false;
    }
}

Vec4 Image::fetch(int x, int y, WrapMode wrap) const {
    if (empty()) return Vec4(0);
    if (!wrapCoord(x, width, wrap) || !wrapCoord(y, height, wrap)) return Vec4(0);
    return at(x, y);
}

Vec4 Image::sample(float u, float v, WrapMode wrap, FilterMode filter) const {
    if (empty()) return Vec4(0);
    float fx = u * width - 0.5f, fy = v * height - 0.5f;
    if (filter == FilterMode::Nearest) return fetch((int)std::floor(fx + 0.5f), (int)std::floor(fy + 0.5f), wrap);
    int x0 = (int)std::floor(fx), y0 = (int)std::floor(fy);
    float tx = fx - x0, ty = fy - y0;
    Vec4 a = fetch(x0, y0, wrap), b = fetch(x0 + 1, y0, wrap), c = fetch(x0, y0 + 1, wrap), d = fetch(x0 + 1, y0 + 1, wrap);
    return lerp(lerp(a, b, tx), lerp(c, d, tx), ty);
}

namespace {

// 1D resampling from n source samples to m output samples: an area average when shrinking, linear
// interpolation between pixel centres (clamped at the border) when enlarging.
struct ResampleTaps {
    std::vector<int> first, count;
    std::vector<size_t> offset;
    std::vector<float> weight;
    ResampleTaps(int n, int m) : first((size_t)m), count((size_t)m), offset((size_t)m) {
        const double s = (double)n / m;
        for (int i = 0; i < m; ++i) {
            offset[(size_t)i] = weight.size();
            if (s > 1.0) {
                const double f0 = i * s, f1 = (i + 1) * s;
                const int i0 = std::clamp((int)std::floor(f0), 0, n - 1), i1 = std::clamp((int)std::ceil(f1), i0 + 1, n);
                double sum = 0;
                for (int k = i0; k < i1; ++k) {
                    const double wk = std::max(1e-9, std::min<double>(k + 1, f1) - std::max<double>(k, f0));
                    weight.push_back((float)wk);
                    sum += wk;
                }
                for (size_t k = offset[(size_t)i]; k < weight.size(); ++k) weight[k] = (float)(weight[k] / sum);
                first[(size_t)i] = i0;
                count[(size_t)i] = i1 - i0;
            } else {
                const double c = (i + 0.5) * s - 0.5;
                const int i0 = (int)std::floor(c);
                const double t = c - i0;
                const int a = std::clamp(i0, 0, n - 1), b = std::clamp(i0 + 1, 0, n - 1);
                first[(size_t)i] = a;
                if (a == b) {
                    count[(size_t)i] = 1;
                    weight.push_back(1.0f);
                } else {
                    count[(size_t)i] = 2;
                    weight.push_back((float)(1.0 - t));
                    weight.push_back((float)t);
                }
            }
        }
    }
};

} // namespace

Image Image::resized(int w, int h) const {
    Image out(w, h);
    if (empty() || w <= 0 || h <= 0) return out;
    if (w == width && h == height) { out.data = data; return out; }
    // Separable: each axis is filtered on its own, so shrinking one axis never degrades the other.
    const ResampleTaps tx(width, w), ty(height, h);
    std::vector<float> rows((size_t)w * (size_t)height * 4);
    parallelFor(0, height, 16, [&](int64_t y0, int64_t y1) {
        for (int64_t y = y0; y < y1; ++y) {
            const float* src = &data[(size_t)y * (size_t)width * 4];
            float* dst = &rows[(size_t)y * (size_t)w * 4];
            for (int x = 0; x < w; ++x) {
                float acc[4] = {0, 0, 0, 0};
                const float* wt = &tx.weight[tx.offset[(size_t)x]];
                for (int k = 0; k < tx.count[(size_t)x]; ++k) {
                    const float* s = src + (size_t)(tx.first[(size_t)x] + k) * 4;
                    for (int c = 0; c < 4; ++c) acc[c] += s[c] * wt[k];
                }
                for (int c = 0; c < 4; ++c) dst[(size_t)x * 4 + (size_t)c] = acc[c];
            }
        }
    });
    parallelFor(0, h, 16, [&](int64_t y0, int64_t y1) {
        for (int64_t y = y0; y < y1; ++y) {
            float* dst = &out.data[(size_t)y * (size_t)w * 4];
            const float* wt = &ty.weight[ty.offset[(size_t)y]];
            for (int x = 0; x < w; ++x) {
                float acc[4] = {0, 0, 0, 0};
                for (int k = 0; k < ty.count[(size_t)y]; ++k) {
                    const float* s = &rows[((size_t)(ty.first[(size_t)y] + k) * (size_t)w + (size_t)x) * 4];
                    for (int c = 0; c < 4; ++c) acc[c] += s[c] * wt[k];
                }
                for (int c = 0; c < 4; ++c) dst[(size_t)x * 4 + (size_t)c] = acc[c];
            }
        }
    });
    return out;
}

Image::Stats Image::stats() const {
    Stats s;
    s.min = Vec4(1e30f);
    s.max = Vec4(-1e30f);
    double sum[4] = {0, 0, 0, 0};
    size_t count[4] = {0, 0, 0, 0};
    size_t n = pixelCount();
    for (size_t i = 0; i < n; ++i)
        for (int c = 0; c < 4; ++c) {
            float v = data[i * 4 + c];
            if (!std::isfinite(v)) {
                ++s.nonFinite;
                continue;
            }
            s.min[c] = std::min(s.min[c], v);
            s.max[c] = std::max(s.max[c], v);
            sum[c] += v;
            ++count[c];
        }
    for (int c = 0; c < 4; ++c) {
        if (count[c] == 0) s.min[c] = s.max[c] = s.mean[c] = 0;
        else s.mean[c] = (float)(sum[c] / (double)count[c]);
    }
    return s;
}

} // namespace vfx

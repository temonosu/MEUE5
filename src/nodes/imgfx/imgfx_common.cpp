// Shared helpers for the image filter / time nodes. See imgfx_common.h.
#include "nodes/imgfx/imgfx_common.h"

#include <limits>

namespace vfx {
namespace imgfx {

ParamDef wrapParam() {
    return P::Menu("wrap", {"repeat", "clamp", "mirror", "black"}, 0)
        .tip("How pixels outside the image are read. repeat keeps tileable textures tileable; black treats the outside as transparent black.");
}

WrapMode wrapMode(const CookContext& ctx, std::string_view name) {
    const std::string& s = ctx.s(name);
    if (s == "clamp") return WrapMode::Clamp;
    if (s == "mirror") return WrapMode::Mirror;
    if (s == "black") return WrapMode::Black;
    return WrapMode::Repeat;
}

ParamDef channelsParam(int defIndex) {
    return P::Menu("channels", {"rgb", "rgba", "r", "g", "b", "a"}, defIndex)
        .tip("Channels the filter is applied to; the other channels pass through unchanged.");
}

std::array<bool, 4> channelMask(const CookContext& ctx) {
    const std::string& s = ctx.s("channels");
    if (s == "rgb") return {true, true, true, false};
    if (s == "r") return {true, false, false, false};
    if (s == "g") return {false, true, false, false};
    if (s == "b") return {false, false, true, false};
    if (s == "a") return {false, false, false, true};
    return {true, true, true, true};
}

void restoreChannels(Image& dst, const Image& src, const std::array<bool, 4>& mask) {
    if (mask[0] && mask[1] && mask[2] && mask[3]) return;
    const size_t n = dst.pixelCount();
    for (size_t i = 0; i < n; ++i)
        for (int c = 0; c < 4; ++c)
            if (!mask[c]) dst.data[i * 4 + c] = src.data[i * 4 + c];
}

Vec4 samplePx(const Image& img, float fx, float fy, WrapMode wx, WrapMode wy) {
    if (img.empty() || !std::isfinite(fx) || !std::isfinite(fy)) return Vec4(0);
    // Keep the float -> int conversion in range for absurd coordinates.
    fx = clampT(fx, -1e7f, 1e7f);
    fy = clampT(fy, -1e7f, 1e7f);
    const int x0 = (int)std::floor(fx), y0 = (int)std::floor(fy);
    const float tx = fx - (float)x0, ty = fy - (float)y0;
    const int xa = wrapIndex(x0, img.width, wx), xb = wrapIndex(x0 + 1, img.width, wx);
    const int ya = wrapIndex(y0, img.height, wy), yb = wrapIndex(y0 + 1, img.height, wy);
    auto get = [&](int x, int y) { return (x < 0 || y < 0) ? Vec4(0) : img.at(x, y); };
    return lerp(lerp(get(xa, ya), get(xb, ya), tx), lerp(get(xa, yb), get(xb, yb), tx), ty);
}

float samplePlane(const std::vector<float>& p, int w, int h, float fx, float fy, WrapMode wrap) {
    if (!std::isfinite(fx) || !std::isfinite(fy)) return 0.0f;
    fx = clampT(fx, -1e7f, 1e7f);
    fy = clampT(fy, -1e7f, 1e7f);
    const int x0 = (int)std::floor(fx), y0 = (int)std::floor(fy);
    const float tx = fx - (float)x0, ty = fy - (float)y0;
    const int xa = wrapIndex(x0, w, wrap), xb = wrapIndex(x0 + 1, w, wrap);
    const int ya = wrapIndex(y0, h, wrap), yb = wrapIndex(y0 + 1, h, wrap);
    auto get = [&](int x, int y) { return (x < 0 || y < 0) ? 0.0f : p[(size_t)y * w + x]; };
    return lerp(lerp(get(xa, ya), get(xb, ya), tx), lerp(get(xa, yb), get(xb, yb), tx), ty);
}

// One 1D Gaussian pass along x (horizontal = true) or y.
static void blurPass(const float* src, float* dst, int w, int h, int nc, const std::vector<float>& k, WrapMode wrap, bool horizontal) {
    const int half = (int)k.size() / 2;
    const int n = horizontal ? w : h;
    std::vector<int> idx((size_t)n + 2 * half);
    for (int i = 0; i < (int)idx.size(); ++i) idx[i] = wrapIndex(i - half, n, wrap);
    const int lines = horizontal ? h : w;
    parallelFor(0, lines, 4, [&](int64_t l0, int64_t l1) {
        for (int line = (int)l0; line < (int)l1; ++line)
            for (int i = 0; i < n; ++i) {
                float acc[4] = {0, 0, 0, 0};
                for (int t = 0; t < (int)k.size(); ++t) {
                    const int j = idx[(size_t)i + t];
                    if (j < 0) continue;
                    const float* s = horizontal ? src + ((size_t)line * w + j) * nc : src + ((size_t)j * w + line) * nc;
                    for (int c = 0; c < nc; ++c) acc[c] += k[t] * s[c];
                }
                float* d = horizontal ? dst + ((size_t)line * w + i) * nc : dst + ((size_t)i * w + line) * nc;
                for (int c = 0; c < nc; ++c) d[c] = acc[c];
            }
    });
}

void gaussianBlur(float* data, int w, int h, int nc, float sigma, WrapMode wrap) {
    if (!(sigma > 1e-3f) || w <= 0 || h <= 0 || nc < 1 || nc > 4) return;
    sigma = std::min(sigma, (float)std::max(w, h)); // wider kernels change nothing visible but cost a lot
    const int half = std::max(1, (int)std::ceil(3.0f * sigma));
    std::vector<float> k((size_t)2 * half + 1);
    double sum = 0;
    for (int i = -half; i <= half; ++i) sum += k[(size_t)(i + half)] = std::exp(-0.5f * (float)(i * i) / (sigma * sigma));
    for (float& v : k) v = (float)(v / sum);
    std::vector<float> tmp((size_t)w * h * nc);
    blurPass(data, tmp.data(), w, h, nc, k, wrap, true);
    blurPass(tmp.data(), data, w, h, nc, k, wrap, false);
}

std::vector<float> luminancePlane(const Image& img) {
    std::vector<float> l(img.pixelCount());
    for (size_t i = 0; i < l.size(); ++i) l[i] = 0.2126f * img.data[i * 4] + 0.7152f * img.data[i * 4 + 1] + 0.0722f * img.data[i * 4 + 2];
    return l;
}

void sobel(const std::vector<float>& p, int w, int h, WrapMode wrap, std::vector<Vec2>& grad) {
    grad.assign((size_t)w * h, Vec2(0, 0));
    parallelFor(0, h, 8, [&](int64_t y0, int64_t y1) {
        for (int y = (int)y0; y < (int)y1; ++y)
            for (int x = 0; x < w; ++x) {
                float v[3][3];
                for (int dy = -1; dy <= 1; ++dy)
                    for (int dx = -1; dx <= 1; ++dx) {
                        const int xx = wrapIndex(x + dx, w, wrap), yy = wrapIndex(y + dy, h, wrap);
                        v[dy + 1][dx + 1] = (xx < 0 || yy < 0) ? 0.0f : p[(size_t)yy * w + xx];
                    }
                const float gx = (v[0][2] + 2 * v[1][2] + v[2][2]) - (v[0][0] + 2 * v[1][0] + v[2][0]);
                const float gy = (v[2][0] + 2 * v[2][1] + v[2][2]) - (v[0][0] + 2 * v[0][1] + v[0][2]);
                grad[(size_t)y * w + x] = Vec2(gx / 8.0f, gy / 8.0f);
            }
    });
}

// ---- distance transform

namespace {
constexpr double kInf = std::numeric_limits<double>::infinity();

// 1D squared distance transform over the finite samples of f (lower envelope of parabolas). Writes the
// result for positions [outBegin, outBegin + outCount) and the argmin position (or -1).
void edt1d(const double* f, int n, int outBegin, int outCount, double* d, int* arg, std::vector<int>& v, std::vector<double>& z) {
    v.resize((size_t)n);
    z.resize((size_t)n + 1);
    int k = -1;
    for (int q = 0; q < n; ++q) {
        if (f[q] == kInf) continue;
        if (k < 0) { k = 0; v[0] = q; z[0] = -kInf; z[1] = kInf; continue; }
        double s;
        for (;;) {
            const int p = v[k];
            s = ((f[q] + (double)q * q) - (f[p] + (double)p * p)) / (2.0 * (q - p));
            if (s <= z[k] && k > 0) --k;
            else break;
        }
        if (s <= z[k]) { v[k] = q; z[k + 1] = kInf; continue; } // k == 0 and the new parabola dominates
        ++k;
        v[k] = q;
        z[k] = s;
        z[k + 1] = kInf;
    }
    if (k < 0) {
        for (int i = 0; i < outCount; ++i) { d[i] = kInf; arg[i] = -1; }
        return;
    }
    int j = 0;
    for (int i = 0; i < outCount; ++i) {
        const int q = outBegin + i;
        while (z[j + 1] < q) ++j;
        const double dq = (double)q - v[j];
        d[i] = dq * dq + f[v[j]];
        arg[i] = v[j];
    }
}
} // namespace

void distanceTransform(const std::vector<uint8_t>& feature, int w, int h, bool periodic, std::vector<float>& dist2, std::vector<int>* nearest) {
    const size_t N = (size_t)w * h;
    std::vector<double> col(N);
    std::vector<int> colArg(N);
    auto pass = [&](int n, int lines, auto&& read, auto&& write) {
        parallelFor(0, lines, 4, [&](int64_t l0, int64_t l1) {
            const int m = periodic ? 3 * n : n; // periodic: three copies, keep the middle one
            std::vector<double> f((size_t)m), d((size_t)n);
            std::vector<int> a((size_t)n), v;
            std::vector<double> z;
            for (int line = (int)l0; line < (int)l1; ++line) {
                for (int q = 0; q < m; ++q) f[q] = read(line, q % n);
                edt1d(f.data(), m, periodic ? n : 0, n, d.data(), a.data(), v, z);
                for (int i = 0; i < n; ++i) write(line, i, d[i], a[i] < 0 ? -1 : a[i] % n);
            }
        });
    };
    // Columns: distance to the nearest feature in the same column.
    pass(h, w, [&](int x, int y) { return feature[(size_t)y * w + x] ? 0.0 : kInf; },
         [&](int x, int y, double d, int a) { col[(size_t)y * w + x] = d; colArg[(size_t)y * w + x] = a; });
    // Rows: combine the column distances.
    dist2.assign(N, 0.0f);
    if (nearest) nearest->assign(N, -1);
    pass(w, h, [&](int y, int x) { return col[(size_t)y * w + x]; },
         [&](int y, int x, double d, int a) {
             dist2[(size_t)y * w + x] = d == kInf ? std::numeric_limits<float>::infinity() : (float)d;
             if (nearest && a >= 0) (*nearest)[(size_t)y * w + x] = colArg[(size_t)y * w + a] * w + a;
         });
}

// ---- optical flow

namespace {
struct Plane {
    int w = 0, h = 0;
    std::vector<float> v;
    float at(int x, int y) const { return v[(size_t)wrapi(y, h) * w + wrapi(x, w)]; }
};

Plane downsample(const Plane& p) {
    Plane o;
    o.w = std::max(1, (p.w + 1) / 2);
    o.h = std::max(1, (p.h + 1) / 2);
    o.v.resize((size_t)o.w * o.h);
    for (int y = 0; y < o.h; ++y)
        for (int x = 0; x < o.w; ++x) {
            const int x0 = std::min(2 * x, p.w - 1), x1 = std::min(2 * x + 1, p.w - 1);
            const int y0 = std::min(2 * y, p.h - 1), y1 = std::min(2 * y + 1, p.h - 1);
            o.v[(size_t)y * o.w + x] = 0.25f * (p.v[(size_t)y0 * p.w + x0] + p.v[(size_t)y0 * p.w + x1] + p.v[(size_t)y1 * p.w + x0] + p.v[(size_t)y1 * p.w + x1]);
        }
    return o;
}
} // namespace

std::vector<Vec2> opticalFlow(const Image& a, const Image& b, const FlowSettings& s, const std::function<bool()>& cancelled) {
    const int W = a.width, H = a.height;
    if (a.empty() || b.width != W || b.height != H) return std::vector<Vec2>((size_t)std::max(0, W) * std::max(0, H), Vec2(0, 0));
    // Luminance, lightly pre-smoothed so that gradients are well defined.
    std::vector<Plane> pa(1), pb(1);
    pa[0] = {W, H, luminancePlane(a)};
    pb[0] = {W, H, luminancePlane(b)};
    gaussianBlur(pa[0].v.data(), W, H, 1, 1.0f, WrapMode::Repeat);
    gaussianBlur(pb[0].v.data(), W, H, 1, 1.0f, WrapMode::Repeat);
    const int levels = clampT(s.levels, 1, 10);
    while ((int)pa.size() < levels && std::min(pa.back().w, pa.back().h) >= 16) {
        pa.push_back(downsample(pa.back()));
        pb.push_back(downsample(pb.back()));
    }
    const int iters = clampT(s.iterations, 1, 1000);
    const float alpha = std::max(0.0f, s.smoothness) * 0.05f; // intensities are 0..1, gradients ~0.01-0.1 per pixel
    const float a2 = alpha * alpha + 1e-6f;

    std::vector<Vec2> flow; // at the current level, pixels
    int fw = 0, fh = 0;
    for (int L = (int)pa.size() - 1; L >= 0; --L) {
        if (cancelled && cancelled()) return std::vector<Vec2>((size_t)W * H, Vec2(0, 0));
        const Plane &A = pa[L], &B = pb[L];
        const int w = A.w, h = A.h;
        std::vector<Vec2> f((size_t)w * h, Vec2(0, 0));
        if (!flow.empty()) { // upsample the coarser estimate
            const float sx = (float)w / fw, sy = (float)h / fh;
            std::vector<float> fx(flow.size()), fy(flow.size());
            for (size_t i = 0; i < flow.size(); ++i) { fx[i] = flow[i].x; fy[i] = flow[i].y; }
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x) {
                    const float px = (x + 0.5f) / sx - 0.5f, py = (y + 0.5f) / sy - 0.5f;
                    f[(size_t)y * w + x] = Vec2(samplePlane(fx, fw, fh, px, py, WrapMode::Repeat) * sx, samplePlane(fy, fw, fh, px, py, WrapMode::Repeat) * sy);
                }
        }
        std::vector<float> Ix((size_t)w * h), Iy((size_t)w * h), It((size_t)w * h);
        Plane bw{w, h, std::vector<float>((size_t)w * h)};
        std::vector<Vec2> f0, f1((size_t)w * h);
        for (int warp = 0; warp < 3; ++warp) {
            // Warp b towards a with the current flow and linearise around it.
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x) {
                    const Vec2 u = f[(size_t)y * w + x];
                    bw.v[(size_t)y * w + x] = samplePlane(B.v, w, h, x + u.x, y + u.y, WrapMode::Repeat);
                }
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x) {
                    const size_t i = (size_t)y * w + x;
                    Ix[i] = 0.25f * (A.at(x + 1, y) - A.at(x - 1, y) + bw.at(x + 1, y) - bw.at(x - 1, y));
                    Iy[i] = 0.25f * (A.at(x, y + 1) - A.at(x, y - 1) + bw.at(x, y + 1) - bw.at(x, y - 1));
                    It[i] = bw.v[i] - A.v[i];
                }
            f0 = f;
            for (int it = 0; it < iters; ++it) { // Jacobi iterations (deterministic, parallel)
                parallelFor(0, h, 8, [&](int64_t y0, int64_t y1) {
                    for (int y = (int)y0; y < (int)y1; ++y)
                        for (int x = 0; x < w; ++x) {
                            auto F = [&](int xx, int yy) { return f[(size_t)wrapi(yy, h) * w + wrapi(xx, w)]; };
                            const Vec2 avg = (F(x - 1, y) + F(x + 1, y) + F(x, y - 1) + F(x, y + 1)) * (1.0f / 6.0f) +
                                             (F(x - 1, y - 1) + F(x + 1, y - 1) + F(x - 1, y + 1) + F(x + 1, y + 1)) * (1.0f / 12.0f);
                            const size_t i = (size_t)y * w + x;
                            const Vec2 d = avg - f0[i];
                            const float r = (Ix[i] * d.x + Iy[i] * d.y + It[i]) / (a2 + Ix[i] * Ix[i] + Iy[i] * Iy[i]);
                            f1[i] = Vec2(avg.x - Ix[i] * r, avg.y - Iy[i] * r);
                        }
                });
                f.swap(f1);
            }
        }
        flow.swap(f);
        fw = w;
        fh = h;
    }
    return flow;
}

} // namespace imgfx
} // namespace vfx

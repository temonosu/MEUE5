// Dense optical flow for flipbook motion vectors (out.flipbook). Kept inside the export module so it
// does not depend on the imgfx nodes. Coarse-to-fine Horn-Schunck with warping.
#include "export/export_internal.h"
#include "core/parallel.h"

#include <functional>

namespace vfx::exportutil {

namespace {

struct Gray {
    int w = 0, h = 0;
    std::vector<float> v;
    float at(int x, int y) const { return v[(size_t)clampT(y, 0, h - 1) * w + clampT(x, 0, w - 1)]; }
    // Bilinear sample at pixel coordinates (pixel centres at integers), clamped at the borders.
    float sample(float x, float y) const {
        const float fx = std::floor(x), fy = std::floor(y);
        const int x0 = (int)fx, y0 = (int)fy;
        const float tx = x - fx, ty = y - fy;
        const float a = lerp(at(x0, y0), at(x0 + 1, y0), tx), b = lerp(at(x0, y0 + 1), at(x0 + 1, y0 + 1), tx);
        return lerp(a, b, ty);
    }
};

// Brightness used for matching: luminance plus alpha (alpha carries the shape of sprites on black).
Gray toGray(const Image& img) {
    Gray g;
    g.w = img.width;
    g.h = img.height;
    g.v.resize(img.pixelCount());
    for (size_t i = 0; i < g.v.size(); ++i) {
        const float* p = &img.data[i * 4];
        g.v[i] = luminance(Vec4(p[0], p[1], p[2], p[3])) + p[3];
    }
    return g;
}

Gray half(const Gray& s) {
    Gray d;
    d.w = std::max(1, s.w / 2);
    d.h = std::max(1, s.h / 2);
    d.v.resize((size_t)d.w * d.h);
    for (int y = 0; y < d.h; ++y)
        for (int x = 0; x < d.w; ++x)
            d.v[(size_t)y * d.w + x] = 0.25f * (s.at(2 * x, 2 * y) + s.at(2 * x + 1, 2 * y) + s.at(2 * x, 2 * y + 1) + s.at(2 * x + 1, 2 * y + 1));
    return d;
}

} // namespace

std::vector<Vec2> opticalFlow(const Image& a, const Image& b, int levels, int iterations, float smoothness) {
    const int W = a.width, H = a.height;
    std::vector<Vec2> flow((size_t)std::max(0, W) * std::max(0, H), Vec2(0, 0));
    if (a.empty() || b.width != W || b.height != H) return flow;
    levels = clampT(levels, 1, 10);
    iterations = clampT(iterations, 1, 500);
    const float alpha2 = 0.01f * std::max(1e-3f, smoothness) * std::max(1e-3f, smoothness);

    std::vector<Gray> pa{toGray(a)}, pb{toGray(b)};
    while ((int)pa.size() < levels && pa.back().w >= 16 && pa.back().h >= 16) {
        pa.push_back(half(pa.back()));
        pb.push_back(half(pb.back()));
    }

    std::vector<float> u, v; // flow at the current level, in that level's pixels
    for (int L = (int)pa.size() - 1; L >= 0; --L) {
        const Gray& A = pa[L];
        const Gray& B = pb[L];
        const int w = A.w, h = A.h;
        const size_t n = (size_t)w * h;
        // Upsample the coarser estimate (or start at zero).
        std::vector<float> nu(n, 0.0f), nv(n, 0.0f);
        if (!u.empty()) {
            const Gray& C = pa[L + 1];
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x) {
                    const int cx = std::min(C.w - 1, x * C.w / w), cy = std::min(C.h - 1, y * C.h / h);
                    nu[(size_t)y * w + x] = u[(size_t)cy * C.w + cx] * ((float)w / C.w);
                    nv[(size_t)y * w + x] = v[(size_t)cy * C.w + cx] * ((float)h / C.h);
                }
        }
        u.swap(nu);
        v.swap(nv);

        // Linearise around the current flow: warp B back onto A, then solve for an increment.
        std::vector<float> Ix(n), Iy(n), It(n);
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                const size_t i = (size_t)y * w + x;
                const float wx = x + u[i], wy = y + v[i];
                const float gxA = 0.5f * (A.at(x + 1, y) - A.at(x - 1, y)), gyA = 0.5f * (A.at(x, y + 1) - A.at(x, y - 1));
                const float gxB = 0.5f * (B.sample(wx + 1, wy) - B.sample(wx - 1, wy)), gyB = 0.5f * (B.sample(wx, wy + 1) - B.sample(wx, wy - 1));
                Ix[i] = 0.5f * (gxA + gxB);
                Iy[i] = 0.5f * (gyA + gyB);
                It[i] = B.sample(wx, wy) - A.v[i];
            }
        std::vector<float> du(n, 0.0f), dv(n, 0.0f), tu(n), tv(n);
        auto avg = [&](const std::vector<float>& f, int x, int y) {
            auto g = [&](int xx, int yy) { return f[(size_t)clampT(yy, 0, h - 1) * w + clampT(xx, 0, w - 1)]; };
            return (g(x - 1, y) + g(x + 1, y) + g(x, y - 1) + g(x, y + 1)) * (1.0f / 6.0f) +
                   (g(x - 1, y - 1) + g(x + 1, y - 1) + g(x - 1, y + 1) + g(x + 1, y + 1)) * (1.0f / 12.0f);
        };
        for (int it = 0; it < iterations; ++it) {
            // Jacobi update (order independent, hence deterministic).
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x) {
                    const size_t i = (size_t)y * w + x;
                    const float au = avg(du, x, y), av = avg(dv, x, y);
                    const float t = (Ix[i] * au + Iy[i] * av + It[i]) / (alpha2 + Ix[i] * Ix[i] + Iy[i] * Iy[i]);
                    tu[i] = au - Ix[i] * t;
                    tv[i] = av - Iy[i] * t;
                }
            du.swap(tu);
            dv.swap(tv);
        }
        for (size_t i = 0; i < n; ++i) { u[i] += du[i]; v[i] += dv[i]; }
    }
    for (size_t i = 0; i < flow.size(); ++i) flow[i] = Vec2(u[i], v[i]);
    return flow;
}

// Higher-quality flow for flipbook motion vectors (out.flipbook mv_quality = high; docs/spec/21-quality.md §7):
// - the matching image is pre-blurred (binomial 5-tap) so the linearisation holds over larger motions;
// - flow is up-sampled bilinearly between levels (no blocky seams);
// - each level re-warps `warps` times (iterated linearisation, like Brox et al. 2004);
// - a 3x3 weighted median after each warp removes outliers (Sun, Roth & Black 2010);
// - the Jacobi iterations run in parallel over rows (deterministic).
// Returns pixels (x right, y down); polls `cancelled` between warps.
std::vector<Vec2> opticalFlowHQ(const Image& a, const Image& b, int levels, int iterations, float smoothness, int warps,
                                const std::function<bool()>& cancelled) {
    const int W = a.width, H = a.height;
    std::vector<Vec2> flow((size_t)std::max(0, W) * std::max(0, H), Vec2(0, 0));
    if (a.empty() || b.width != W || b.height != H) return flow;
    levels = clampT(levels, 1, 12);
    iterations = clampT(iterations, 1, 500);
    warps = clampT(warps, 1, 10);
    const float alpha2 = 0.01f * std::max(1e-3f, smoothness) * std::max(1e-3f, smoothness);
    auto blur = [](Gray g) {
        static const float k[5] = {1 / 16.f, 4 / 16.f, 6 / 16.f, 4 / 16.f, 1 / 16.f};
        Gray t = g;
        for (int y = 0; y < g.h; ++y)
            for (int x = 0; x < g.w; ++x) {
                float s = 0;
                for (int i = -2; i <= 2; ++i) s += k[i + 2] * g.at(x + i, y);
                t.v[(size_t)y * g.w + x] = s;
            }
        for (int y = 0; y < g.h; ++y)
            for (int x = 0; x < g.w; ++x) {
                float s = 0;
                for (int i = -2; i <= 2; ++i) s += k[i + 2] * t.at(x, y + i);
                g.v[(size_t)y * g.w + x] = s;
            }
        return g;
    };
    std::vector<Gray> pa{blur(toGray(a))}, pb{blur(toGray(b))};
    while ((int)pa.size() < levels && pa.back().w >= 8 && pa.back().h >= 8) {
        pa.push_back(blur(half(pa.back())));
        pb.push_back(blur(half(pb.back())));
    }
    std::vector<float> u, v;
    int pw = 0, ph = 0;
    for (int L = (int)pa.size() - 1; L >= 0; --L) {
        const Gray& A = pa[(size_t)L];
        const Gray& B = pb[(size_t)L];
        const int w = A.w, h = A.h;
        const size_t n = (size_t)w * h;
        std::vector<float> nu(n, 0.0f), nv(n, 0.0f);
        if (!u.empty()) {
            const float sx = (float)w / pw, sy = (float)h / ph;
            Gray U{pw, ph, u}, V{pw, ph, v};
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x) {
                    const float cx = (x + 0.5f) / sx - 0.5f, cy = (y + 0.5f) / sy - 0.5f;
                    nu[(size_t)y * w + x] = U.sample(cx, cy) * sx;
                    nv[(size_t)y * w + x] = V.sample(cx, cy) * sy;
                }
        }
        u.swap(nu);
        v.swap(nv);
        pw = w;
        ph = h;
        std::vector<float> Ix(n), Iy(n), It(n), du(n), dv(n), tu(n), tv(n);
        for (int wp = 0; wp < warps; ++wp) {
            if (cancelled && cancelled()) return flow;
            parallelFor(0, h, 8, [&](int64_t y0, int64_t y1) {
                for (int y = (int)y0; y < (int)y1; ++y)
                    for (int x = 0; x < w; ++x) {
                        const size_t i = (size_t)y * w + x;
                        const float wx = x + u[i], wy = y + v[i];
                        const float gxA = 0.5f * (A.at(x + 1, y) - A.at(x - 1, y)), gyA = 0.5f * (A.at(x, y + 1) - A.at(x, y - 1));
                        const float gxB = 0.5f * (B.sample(wx + 1, wy) - B.sample(wx - 1, wy)), gyB = 0.5f * (B.sample(wx, wy + 1) - B.sample(wx, wy - 1));
                        Ix[i] = 0.5f * (gxA + gxB);
                        Iy[i] = 0.5f * (gyA + gyB);
                        It[i] = B.sample(wx, wy) - A.v[i];
                    }
            });
            // Solve for the total flow (u + du) with the smoothness term on the total, not on the increment.
            std::fill(du.begin(), du.end(), 0.0f);
            std::fill(dv.begin(), dv.end(), 0.0f);
            auto g = [&](const std::vector<float>& f, int xx, int yy) { return f[(size_t)clampT(yy, 0, h - 1) * w + clampT(xx, 0, w - 1)]; };
            auto avg = [&](const std::vector<float>& f, const std::vector<float>& base, int x, int y) {
                auto q = [&](int xx, int yy) { return g(f, xx, yy) + g(base, xx, yy); };
                return (q(x - 1, y) + q(x + 1, y) + q(x, y - 1) + q(x, y + 1)) * (1.0f / 6.0f) +
                       (q(x - 1, y - 1) + q(x + 1, y - 1) + q(x - 1, y + 1) + q(x + 1, y + 1)) * (1.0f / 12.0f);
            };
            for (int it = 0; it < iterations; ++it) {
                parallelFor(0, h, 8, [&](int64_t y0, int64_t y1) {
                    for (int y = (int)y0; y < (int)y1; ++y)
                        for (int x = 0; x < w; ++x) {
                            const size_t i = (size_t)y * w + x;
                            // averages of the total flow, minus the current flow = target for the increment
                            const float au = avg(du, u, x, y) - u[i], av = avg(dv, v, x, y) - v[i];
                            const float t = (Ix[i] * au + Iy[i] * av + It[i]) / (alpha2 + Ix[i] * Ix[i] + Iy[i] * Iy[i]);
                            tu[i] = au - Ix[i] * t;
                            tv[i] = av - Iy[i] * t;
                        }
                });
                du.swap(tu);
                dv.swap(tv);
            }
            for (size_t i = 0; i < n; ++i) {
                u[i] += du[i];
                v[i] += dv[i];
            }
            // 3x3 median of each component (removes isolated outliers, keeps motion edges).
            auto median = [&](std::vector<float>& f) {
                std::vector<float> o(n);
                parallelFor(0, h, 8, [&](int64_t y0, int64_t y1) {
                    for (int y = (int)y0; y < (int)y1; ++y)
                        for (int x = 0; x < w; ++x) {
                            float k[9];
                            int c = 0;
                            for (int j = -1; j <= 1; ++j)
                                for (int i = -1; i <= 1; ++i) k[c++] = g(f, x + i, y + j);
                            std::nth_element(k, k + 4, k + 9);
                            o[(size_t)y * w + x] = k[4];
                        }
                });
                f.swap(o);
            };
            median(u);
            median(v);
        }
    }
    for (size_t i = 0; i < flow.size(); ++i) flow[i] = Vec2(std::isfinite(u[i]) ? u[i] : 0.0f, std::isfinite(v[i]) ? v[i] : 0.0f);
    return flow;
}

} // namespace vfx::exportutil

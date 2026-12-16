// Exact 2D Euclidean distance transform. See distance_transform.h. (Moved unchanged from
// src/nodes/imgfx/imgfx_common.cpp; imgfx::distanceTransform forwards here.)
#include "core/distance_transform.h"

#include "core/parallel.h"

#include <limits>

namespace vfx {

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

} // namespace vfx

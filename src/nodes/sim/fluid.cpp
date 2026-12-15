// Shared smoke solver. See fluid.h and docs/spec/21-quality.md §3.
#include "nodes/sim/fluid.h"

#include "core/hash.h"
#include "core/parallel.h"

#include <cmath>

namespace vfx::fluid {
namespace {

constexpr float kMaxVelocity = 1e4f;
constexpr float kMaxScalar = 1e6f;

// Runs fn(x, y, z) over every element of a d[0] x d[1] x d[2] array, parallel over rows.
template <class F> void forEach(const int d[3], F&& fn) {
    const int64_t rows = (int64_t)d[1] * d[2];
    parallelFor(0, rows, std::max<int64_t>(1, 2048 / std::max(1, d[0])), [&](int64_t r0, int64_t r1) {
        for (int64_t r = r0; r < r1; ++r) {
            const int y = (int)(r % d[1]), z = (int)(r / d[1]);
            for (int x = 0; x < d[0]; ++x) fn(x, y, z);
        }
    });
}

// Runs fn(y, z) per row in parallel; returns the sum of the per-row values in row order (deterministic).
template <class F> double sumRows(const int d[3], F&& fn) {
    const int64_t rows = (int64_t)d[1] * d[2];
    std::vector<double> part((size_t)rows, 0.0);
    parallelFor(0, rows, std::max<int64_t>(1, 2048 / std::max(1, d[0])), [&](int64_t r0, int64_t r1) {
        for (int64_t r = r0; r < r1; ++r) part[(size_t)r] = fn((int)(r % d[1]), (int)(r / d[1]));
    });
    double s = 0;
    for (double v : part) s += v;
    return s;
}

inline float sane(float v, float lim) { return std::isfinite(v) ? clampT(v, -lim, lim) : 0.0f; }

} // namespace

void Grid::init(int nx, int ny, int nz, Vec3 cellSize, Bound bx, Bound by, Bound bz) {
    n[0] = std::max(1, nx); n[1] = std::max(1, ny); n[2] = std::max(1, nz);
    for (int a = 0; a < 3; ++a) h[a] = std::max(1e-6f, cellSize[a]);
    bnd[0] = bndHi[0] = bx; bnd[1] = bndHi[1] = by; bnd[2] = bndHi[2] = bz;
    for (int a = 0; a < 3; ++a) {
        int d[3];
        faceDims(a, d);
        u[a].assign((size_t)d[0] * d[1] * d[2], 0.0f);
    }
    density.assign(cellCount(), 0.0f);
    temperature.assign(cellCount(), 0.0f);
    pressure.assign(cellCount(), 0.0f);
    fuel.clear();
    flame.clear();
    divergence.clear();
    solid.clear();
}

void Grid::setSide(int axis, bool hi, Bound b) {
    if (axis < 0 || axis > 2 || wraps(axis) || b == Bound::Wrap) return;
    (hi ? bndHi : bnd)[axis] = b;
}

bool Grid::anyOpen() const {
    for (int a = 0; a < 3; ++a)
        if (bnd[a] == Bound::Open || bndHi[a] == Bound::Open) return true;
    return false;
}

float Grid::sampleArray(const float* f, const int d[3], const float off[3], Vec3 g) const {
    int i0[3], i1[3];
    float t[3];
    for (int k = 0; k < 3; ++k) {
        const float s = g[k] - off[k];
        const float fl = std::floor(s);
        int a = (int)clampT(fl, -1e8f, 1e8f);
        t[k] = s - fl;
        int b = a + 1;
        if (bnd[k] == Bound::Wrap) {
            a = wrapi(a, n[k]);
            b = wrapi(b, n[k]);
        } else {
            const int hi = d[k] - 1;
            if (a < 0) { a = 0; b = 0; t[k] = 0; }
            else if (b > hi) { a = hi; b = hi; t[k] = 0; }
        }
        i0[k] = a; i1[k] = b;
    }
    auto at = [&](int x, int y, int z) { return f[((size_t)z * d[1] + y) * d[0] + x]; };
    const float c00 = lerp(at(i0[0], i0[1], i0[2]), at(i1[0], i0[1], i0[2]), t[0]);
    const float c10 = lerp(at(i0[0], i1[1], i0[2]), at(i1[0], i1[1], i0[2]), t[0]);
    const float c01 = lerp(at(i0[0], i0[1], i1[2]), at(i1[0], i0[1], i1[2]), t[0]);
    const float c11 = lerp(at(i0[0], i1[1], i1[2]), at(i1[0], i1[1], i1[2]), t[0]);
    return lerp(lerp(c00, c10, t[1]), lerp(c01, c11, t[1]), t[2]);
}

// Same as sampleArray, also returning the range of the (up to) eight values interpolated.
float Grid::sampleArrayMinMax(const float* f, const int d[3], const float off[3], Vec3 g, float& mn, float& mx) const {
    int i0[3], i1[3];
    float t[3];
    for (int k = 0; k < 3; ++k) {
        const float s = g[k] - off[k];
        const float fl = std::floor(s);
        int a = (int)clampT(fl, -1e8f, 1e8f);
        t[k] = s - fl;
        int b = a + 1;
        if (bnd[k] == Bound::Wrap) {
            a = wrapi(a, n[k]);
            b = wrapi(b, n[k]);
        } else {
            const int hi = d[k] - 1;
            if (a < 0) { a = 0; b = 0; t[k] = 0; }
            else if (b > hi) { a = hi; b = hi; t[k] = 0; }
        }
        i0[k] = a; i1[k] = b;
    }
    auto at = [&](int x, int y, int z) { return f[((size_t)z * d[1] + y) * d[0] + x]; };
    const float v[8] = {at(i0[0], i0[1], i0[2]), at(i1[0], i0[1], i0[2]), at(i0[0], i1[1], i0[2]), at(i1[0], i1[1], i0[2]),
                        at(i0[0], i0[1], i1[2]), at(i1[0], i0[1], i1[2]), at(i0[0], i1[1], i1[2]), at(i1[0], i1[1], i1[2])};
    mn = v[0];
    mx = v[0];
    for (int k = 1; k < 8; ++k) { mn = std::min(mn, v[k]); mx = std::max(mx, v[k]); }
    const float c00 = lerp(v[0], v[1], t[0]), c10 = lerp(v[2], v[3], t[0]), c01 = lerp(v[4], v[5], t[0]), c11 = lerp(v[6], v[7], t[0]);
    return lerp(lerp(c00, c10, t[1]), lerp(c01, c11, t[1]), t[2]);
}

float Grid::sampleFace(int a, Vec3 g) const {
    int d[3];
    faceDims(a, d);
    float off[3] = {0.5f, 0.5f, 0.5f};
    off[a] = 0.0f;
    return sampleArray(u[a].data(), d, off, g);
}

float Grid::sampleScalar(const std::vector<float>& f, Vec3 g) const {
    const float off[3] = {0.5f, 0.5f, 0.5f};
    return sampleArray(f.data(), n, off, g);
}

Vec3 Grid::velocityAt(Vec3 g) const { return {sampleFace(0, g), sampleFace(1, g), sampleFace(2, g)}; }

Vec3 Grid::cellVelocity(int x, int y, int z) const {
    const int c[3] = {x, y, z};
    Vec3 v;
    for (int a = 0; a < 3; ++a) {
        int p[3] = {c[0], c[1], c[2]};
        const float lo = u[a][face(a, p[0], p[1], p[2])];
        p[a] += 1;
        v[a] = 0.5f * (lo + u[a][face(a, p[0], p[1], p[2])]);
    }
    return v;
}

void Grid::addCellAcceleration(const std::vector<Vec3>& accel, float dt) {
    for (int a = 0; a < 3; ++a) {
        int d[3];
        faceDims(a, d);
        forEach(d, [&](int x, int y, int z) {
            int c[3] = {x, y, z};
            const int i = c[a];
            float sum = 0;
            int cnt = 0;
            auto take = [&](int k) {
                if (k < 0 || k >= n[a]) {
                    if (bnd[a] != Bound::Wrap) return;
                    k = wrapi(k, n[a]);
                }
                int q[3] = {c[0], c[1], c[2]};
                q[a] = k;
                sum += accel[cell(q[0], q[1], q[2])][a];
                ++cnt;
            };
            take(i - 1);
            take(i);
            if (cnt) u[a][face(a, x, y, z)] += dt * sum / (float)cnt;
        });
    }
    enforceBoundaries();
}

void Grid::addVorticityConfinement(std::vector<Vec3>& accel, float epsilon) const {
    if (epsilon == 0.0f) return;
    const size_t nc = cellCount();
    std::vector<Vec3> vel(nc), omega(nc);
    std::vector<float> mag(nc);
    forEach(n, [&](int x, int y, int z) { vel[cell(x, y, z)] = cellVelocity(x, y, z); });
    // Neighbour cell index and the distance (in cells) between the two samples of a central difference.
    auto nb = [&](const int c[3], int k, int dir, int& out) {
        int q[3] = {c[0], c[1], c[2]};
        q[k] += dir;
        if (q[k] < 0 || q[k] >= n[k]) {
            if (bnd[k] == Bound::Wrap) q[k] = wrapi(q[k], n[k]);
            else q[k] = c[k];
        }
        out = (int)cell(q[0], q[1], q[2]);
        return q[k];
    };
    auto deriv = [&](const int c[3], int k, auto&& get) -> Vec3 {
        if (n[k] < 2) return Vec3(0);
        int ip, im;
        const int qp = nb(c, k, +1, ip), qm = nb(c, k, -1, im);
        int span = qp - qm;
        if (bnd[k] == Bound::Wrap) span = 2;
        if (span == 0) return Vec3(0);
        return (get(ip) - get(im)) / ((float)span * h[k]);
    };
    forEach(n, [&](int x, int y, int z) {
        const int c[3] = {x, y, z};
        auto gv = [&](int i) { return vel[i]; };
        const Vec3 dx = deriv(c, 0, gv), dy = deriv(c, 1, gv), dz = deriv(c, 2, gv);
        const Vec3 w(dy.z - dz.y, dz.x - dx.z, dx.y - dy.x);
        const size_t i = cell(x, y, z);
        omega[i] = w;
        mag[i] = length(w);
    });
    const float hmin = std::min(h[0], std::min(h[1], h[2]));
    forEach(n, [&](int x, int y, int z) {
        const int c[3] = {x, y, z};
        const size_t i = cell(x, y, z);
        if (isSolid(i)) return;
        auto gm = [&](int j) { return Vec3(mag[j]); };
        const Vec3 eta(deriv(c, 0, gm).x, deriv(c, 1, gm).x, deriv(c, 2, gm).x);
        const float len = length(eta);
        if (len < 1e-12f) return;
        accel[i] += cross(eta / len, omega[i]) * (epsilon * hmin);
    });
}

void Grid::scaleVelocity(float s) {
    for (int a = 0; a < 3; ++a)
        for (float& v : u[a]) v *= s;
}

// Advects one staggered array (cells or the faces of one axis) through the current face velocities.
// Semi-Lagrangian: RK2 back-trace + trilinear sample. MacCormack (Selle et al. 2008): a forward/backward
// semi-Lagrangian pair estimates the interpolation error and corrects half of it; the result is clamped to
// the range of the values the back-traced sample interpolated, so it cannot overshoot.
void Grid::advectArray(const float* src, const int d[3], const float off[3], float dt, Advection mode, bool cells, float* out) const {
    const Vec3 inv(dt / h[0], dt / h[1], dt / h[2]);
    auto trace = [&](Vec3 g, Vec3 scale) {
        const Vec3 v1 = velocityAt(g);
        const Vec3 v2 = velocityAt(g - v1 * scale * 0.5f);
        return g - v2 * scale;
    };
    if (mode == Advection::SemiLagrangian) {
        forEach(d, [&](int x, int y, int z) {
            const size_t i = ((size_t)z * d[1] + y) * d[0] + x;
            if (cells && isSolid(i)) { out[i] = 0; return; }
            const Vec3 g((float)x + off[0], (float)y + off[1], (float)z + off[2]);
            out[i] = sampleArray(src, d, off, trace(g, inv));
        });
        return;
    }
    const size_t count = (size_t)d[0] * d[1] * d[2];
    std::vector<float> fwd(count), lo(count), hi(count);
    forEach(d, [&](int x, int y, int z) {
        const size_t i = ((size_t)z * d[1] + y) * d[0] + x;
        if (cells && isSolid(i)) { fwd[i] = 0; lo[i] = hi[i] = 0; return; }
        const Vec3 g((float)x + off[0], (float)y + off[1], (float)z + off[2]);
        fwd[i] = sampleArrayMinMax(src, d, off, trace(g, inv), lo[i], hi[i]);
    });
    forEach(d, [&](int x, int y, int z) {
        const size_t i = ((size_t)z * d[1] + y) * d[0] + x;
        if (cells && isSolid(i)) { out[i] = 0; return; }
        const Vec3 g((float)x + off[0], (float)y + off[1], (float)z + off[2]);
        const float back = sampleArray(fwd.data(), d, off, trace(g, inv * -1.0f));
        const float v = fwd[i] + 0.5f * (src[i] - back);
        out[i] = std::isfinite(v) ? clampT(v, lo[i], hi[i]) : fwd[i];
    });
}

void Grid::advectVelocity(float dt, Advection mode) {
    const Vec3 inv(dt / h[0], dt / h[1], dt / h[2]);
    std::vector<float> out[3];
    for (int a = 0; a < 3; ++a) {
        int d[3];
        faceDims(a, d);
        out[a].resize(u[a].size());
        if (mode == Advection::MacCormack) {
            float off[3] = {0.5f, 0.5f, 0.5f};
            off[a] = 0.0f;
            advectArray(u[a].data(), d, off, dt, mode, false, out[a].data());
            continue;
        }
        forEach(d, [&](int x, int y, int z) {
            Vec3 g((float)x + 0.5f, (float)y + 0.5f, (float)z + 0.5f);
            g[a] -= 0.5f;
            const Vec3 v1 = velocityAt(g);
            const Vec3 v2 = velocityAt(g - v1 * inv * 0.5f);
            out[a][face(a, x, y, z)] = sampleFace(a, g - v2 * inv);
        });
    }
    for (int a = 0; a < 3; ++a) u[a].swap(out[a]);
    enforceBoundaries();
}

void Grid::advectScalar(std::vector<float>& f, float dt, Advection mode) const {
    if (f.size() != cellCount()) return;
    std::vector<float> out(f.size());
    if (mode == Advection::MacCormack) {
        const float off[3] = {0.5f, 0.5f, 0.5f};
        advectArray(f.data(), n, off, dt, mode, true, out.data());
        f.swap(out);
        return;
    }
    const Vec3 inv(dt / h[0], dt / h[1], dt / h[2]);
    forEach(n, [&](int x, int y, int z) {
        const size_t i = cell(x, y, z);
        if (isSolid(i)) { out[i] = 0; return; }
        const Vec3 g((float)x + 0.5f, (float)y + 0.5f, (float)z + 0.5f);
        const Vec3 v1 = velocityAt(g);
        const Vec3 v2 = velocityAt(g - v1 * inv * 0.5f);
        out[i] = sampleScalar(f, g - v2 * inv);
    });
    f.swap(out);
}

float Grid::cellDivergence(int x, int y, int z) const {
    float dv = 0;
    for (int a = 0; a < 3; ++a) {
        int p[3] = {x, y, z};
        const float lo = u[a][face(a, p[0], p[1], p[2])];
        p[a] += 1;
        dv += (u[a][face(a, p[0], p[1], p[2])] - lo) / h[a];
    }
    return dv;
}

void Grid::project(int iterations, PressureSolver solver, float tolerance) {
    lastSolve = SolveStats();
    if (iterations <= 0) { divergence.clear(); return; }
    if (pressure.size() != cellCount()) pressure.assign(cellCount(), 0.0f);
    if (solver == PressureSolver::MGPCG) projectMGPCG(iterations, tolerance);
    else projectSOR(iterations);
    if (lastSolve.cancelled) { divergence.clear(); return; } // partial pressure: never applied
    subtractPressureGradient();
    divergence.clear();
}

void Grid::projectSOR(int iterations) {
    const size_t nc = cellCount();
    std::vector<float> div(nc), diag(nc);
    float w[3];
    for (int a = 0; a < 3; ++a) w[a] = 1.0f / (h[a] * h[a]);
    const bool hasTarget = divergence.size() == nc;
    // Neighbour of cell c along axis a in direction dir: >= 0 cell index, -1 = excluded (wall/solid,
    // Neumann), -2 = open boundary (Dirichlet p = 0).
    auto neighbour = [&](const int c[3], int a, int dir) -> int64_t {
        int q[3] = {c[0], c[1], c[2]};
        q[a] += dir;
        if (q[a] < 0 || q[a] >= n[a]) {
            const Bound b = side(a, dir > 0);
            if (b == Bound::Closed) return -1;
            if (b == Bound::Open) return -2;
            q[a] = wrapi(q[a], n[a]);
        }
        const size_t j = cell(q[0], q[1], q[2]);
        return isSolid(j) ? -1 : (int64_t)j;
    };
    forEach(n, [&](int x, int y, int z) {
        const int c[3] = {x, y, z};
        const size_t i = cell(x, y, z);
        float dv = 0, dg = 0;
        for (int a = 0; a < 3; ++a) {
            int p[3] = {x, y, z};
            const float lo = u[a][face(a, p[0], p[1], p[2])];
            p[a] += 1;
            dv += (u[a][face(a, p[0], p[1], p[2])] - lo) / h[a];
            if (!isSolid(i))
                for (int dir = -1; dir <= 1; dir += 2)
                    if (neighbour(c, a, dir) != -1) dg += w[a];
        }
        if (hasTarget) dv -= divergence[i];
        div[i] = isSolid(i) ? 0.0f : dv;
        diag[i] = dg;
    });
    auto relaxed = [&](int x, int y, int z, const std::vector<float>& p) {
        const int c[3] = {x, y, z};
        const size_t i = cell(x, y, z);
        if (diag[i] <= 0) return 0.0f;
        float s = 0;
        for (int a = 0; a < 3; ++a)
            for (int dir = -1; dir <= 1; dir += 2) {
                const int64_t j = neighbour(c, a, dir);
                if (j >= 0) s += w[a] * p[(size_t)j];
            }
        return (s - div[i]) / diag[i];
    };
    // Red-black colouring is only consistent when every wrapped axis has an even cell count.
    bool redBlack = true;
    for (int a = 0; a < 3; ++a)
        if (bnd[a] == Bound::Wrap && (n[a] & 1) && n[a] > 1) redBlack = false;
    std::vector<float>& p = pressure;
    for (size_t i = 0; i < nc; ++i)
        if (!std::isfinite(p[i]) || isSolid(i)) p[i] = 0;
    int done = 0;
    if (redBlack) {
        const float omega = 1.7f; // successive over-relaxation
        for (int it = 0; it < iterations; ++it, ++done) {
            if (cancelled && cancelled()) { lastSolve.cancelled = true; break; }
            for (int colour = 0; colour < 2; ++colour)
                forEach(n, [&](int x, int y, int z) {
                    if (((x + y + z) & 1) != colour) return;
                    const size_t i = cell(x, y, z);
                    p[i] += omega * (relaxed(x, y, z, p) - p[i]);
                });
        }
    } else {
        std::vector<float> q(nc);
        for (int it = 0; it < iterations; ++it, ++done) {
            if (cancelled && cancelled()) { lastSolve.cancelled = true; break; }
            forEach(n, [&](int x, int y, int z) { // damped Jacobi (0.8) also damps checkerboard modes
                const size_t i = cell(x, y, z);
                q[i] = p[i] + 0.8f * (relaxed(x, y, z, p) - p[i]);
            });
            p.swap(q);
        }
    }
    lastSolve.iterations = done;
    // Relative residual |b - A p| / |b| for reporting (r_i = diag_i * (relaxed_i - p_i)).
    const double rr = sumRows(n, [&](int y, int z) {
        double s = 0;
        for (int x = 0; x < n[0]; ++x) {
            const size_t i = cell(x, y, z);
            if (diag[i] <= 0) continue;
            const double r = (double)diag[i] * (relaxed(x, y, z, p) - p[i]);
            s += r * r;
        }
        return s;
    });
    const double bb = sumRows(n, [&](int y, int z) {
        double s = 0;
        for (int x = 0; x < n[0]; ++x) {
            const size_t i = cell(x, y, z);
            if (diag[i] > 0) s += (double)div[i] * div[i];
        }
        return s;
    });
    lastSolve.residual = bb > 0 ? std::sqrt(rr / bb) : 0.0;
}

// ----------------------------------------------------------------------------------------------------
// Multigrid-preconditioned conjugate gradients (McAdams, Sifakis & Teran 2010, "A parallel multigrid
// Poisson solver for fluids simulation on large grids"). The Poisson matrix is stored as one coefficient
// per face (1/h^2, 0 across closed walls and solids; boundary faces of open sides are Dirichlet p = 0).
// Coarse levels are the exact Galerkin products P^T A P for piecewise-constant prolongation, which reduce
// to summing the fine face coefficients that make up each coarse face, so walls, solids, open sides,
// periodic axes and anisotropic cells coarsen without special cases. The V-cycle uses red-black
// Gauss-Seidel (damped Jacobi where a periodic axis has an odd cell count), pre-smoothing red->black and
// post-smoothing black->red so the preconditioner is symmetric.
namespace {

struct Level {
    int n[3] = {1, 1, 1};
    bool wrap[3] = {false, false, false};
    bool coarsened[3] = {false, false, false}; // axis halved when going from this level to the next
    std::vector<float> cf[3];  // face coefficients, layout (n[a]+1) along axis a
    std::vector<float> diag;   // sum of the coefficients of the cell's faces (0 = inactive cell)
    std::vector<float> x, b, r;
    bool redBlack = true;

    size_t cells() const { return (size_t)n[0] * n[1] * n[2]; }
    size_t cell(int i, int j, int k) const { return ((size_t)k * n[1] + j) * n[0] + i; }
    size_t face(int a, int i, int j, int k) const {
        int d[3] = {n[0], n[1], n[2]};
        d[a] += 1;
        return ((size_t)k * d[1] + j) * d[0] + i;
    }
    // Off-diagonal part for cell (i, j, k) with linear index c: sum of c_f * v_neighbour over its faces.
    // Face layouts: x faces ((k * ny + j) * (nx + 1) + i), y faces ((k * (ny + 1) + j) * nx + i), z faces (c).
    float neighbours(const float* v, int i, int j, int k, size_t c) const {
        const int nx = n[0], ny = n[1], nz = n[2];
        const size_t sxy = (size_t)nx * ny;
        float s = 0;
        if (nx > 1) {
            const size_t f = ((size_t)k * ny + j) * (nx + 1) + i;
            const float cl = cf[0][f], ch = cf[0][f + 1];
            if (cl != 0) { if (i > 0) s += cl * v[c - 1]; else if (wrap[0]) s += cl * v[c + nx - 1]; }
            if (ch != 0) { if (i < nx - 1) s += ch * v[c + 1]; else if (wrap[0]) s += ch * v[c - (nx - 1)]; }
        }
        if (ny > 1) {
            const size_t f = ((size_t)k * (ny + 1) + j) * nx + i;
            const float cl = cf[1][f], ch = cf[1][f + nx];
            if (cl != 0) { if (j > 0) s += cl * v[c - nx]; else if (wrap[1]) s += cl * v[c + (size_t)(ny - 1) * nx]; }
            if (ch != 0) { if (j < ny - 1) s += ch * v[c + nx]; else if (wrap[1]) s += ch * v[c - (size_t)(ny - 1) * nx]; }
        }
        if (nz > 1) {
            const float cl = cf[2][c], ch = cf[2][c + sxy];
            if (cl != 0) { if (k > 0) s += cl * v[c - sxy]; else if (wrap[2]) s += cl * v[c + (size_t)(nz - 1) * sxy]; }
            if (ch != 0) { if (k < nz - 1) s += ch * v[c + sxy]; else if (wrap[2]) s += ch * v[c - (size_t)(nz - 1) * sxy]; }
        }
        return s;
    }
    float neighbours(const std::vector<float>& v, int i, int j, int k) const { return neighbours(v.data(), i, j, k, cell(i, j, k)); }
    // (A v)_i for one cell.
    float apply(const std::vector<float>& v, int i, int j, int k) const {
        const size_t c = cell(i, j, k);
        if (diag[c] <= 0) return 0.0f;
        return diag[c] * v[c] - neighbours(v.data(), i, j, k, c);
    }
};

template <class F> void forCells(const Level& L, F&& fn) {
    const int d[3] = {L.n[0], L.n[1], L.n[2]};
    forEach(d, fn);
}

void computeDiag(Level& L) {
    L.diag.assign(L.cells(), 0.0f);
    forCells(L, [&](int i, int j, int k) {
        const int q[3] = {i, j, k};
        float s = 0;
        for (int a = 0; a < 3; ++a) {
            // Boundary faces of a one-cell axis count too (open sides: Dirichlet); interior faces cannot exist.
            for (int dir = 0; dir < 2; ++dir) {
                int fq[3] = {q[0], q[1], q[2]};
                fq[a] = q[a] + dir;
                s += L.cf[a][L.face(a, fq[0], fq[1], fq[2])];
            }
        }
        L.diag[L.cell(i, j, k)] = s;
    });
    L.redBlack = true;
    for (int a = 0; a < 3; ++a)
        if (L.wrap[a] && (L.n[a] & 1) && L.n[a] > 1) L.redBlack = false;
}

// Builds the next coarser level from `F` (returns false when F is already small enough).
bool coarsen(Level& F, Level& C) {
    bool any = false;
    for (int a = 0; a < 3; ++a) {
        F.coarsened[a] = F.n[a] >= 3 || (F.n[a] == 2 && !F.wrap[a]);
        C.n[a] = F.coarsened[a] ? (F.n[a] + 1) / 2 : F.n[a];
        C.wrap[a] = F.wrap[a];
        any = any || F.coarsened[a];
    }
    if (!any) return false;
    for (int a = 0; a < 3; ++a) {
        int d[3] = {C.n[0], C.n[1], C.n[2]};
        d[a] += 1;
        C.cf[a].assign((size_t)d[0] * d[1] * d[2], 0.0f);
        forEach(d, [&](int i, int j, int k) {
            const int q[3] = {i, j, k};
            // Fine index range per axis: along a the single fine face, across a the children.
            int lo[3], hi[3];
            for (int t = 0; t < 3; ++t) {
                if (t == a) {
                    const int f = F.coarsened[a] ? std::min(2 * q[a], F.n[a]) : q[a];
                    lo[t] = hi[t] = f;
                } else if (F.coarsened[t]) {
                    lo[t] = 2 * q[t];
                    hi[t] = std::min(2 * q[t] + 1, F.n[t] - 1);
                } else {
                    lo[t] = hi[t] = q[t];
                }
            }
            float s = 0;
            for (int z = lo[2]; z <= hi[2]; ++z)
                for (int y = lo[1]; y <= hi[1]; ++y)
                    for (int x = lo[0]; x <= hi[0]; ++x) s += F.cf[a][F.face(a, x, y, z)];
            C.cf[a][C.face(a, i, j, k)] = s;
        });
    }
    computeDiag(C);
    return true;
}

// One relaxation sweep for A x = b. colourOrder: 0 = red then black, 1 = black then red.
void smooth(Level& L, int sweeps, int colourOrder) {
    if (L.redBlack) {
        const int nx = L.n[0], ny = L.n[1];
        const int64_t rows = (int64_t)ny * L.n[2];
        for (int s = 0; s < sweeps; ++s)
            for (int ci = 0; ci < 2; ++ci) {
                const int colour = colourOrder ? 1 - ci : ci;
                parallelFor(0, rows, std::max<int64_t>(1, 4096 / std::max(1, nx)), [&](int64_t r0, int64_t r1) {
                    for (int64_t r = r0; r < r1; ++r) {
                        const int j = (int)(r % ny), k = (int)(r / ny);
                        const size_t o = ((size_t)k * ny + j) * nx;
                        for (int i = (colour + j + k) & 1; i < nx; i += 2) {
                            const size_t c = o + i;
                            const float dg = L.diag[c];
                            if (dg <= 0) continue;
                            L.x[c] = (L.b[c] + L.neighbours(L.x.data(), i, j, k, c)) / dg;
                        }
                    }
                });
            }
    } else {
        std::vector<float> t(L.cells());
        for (int s = 0; s < sweeps; ++s) {
            forCells(L, [&](int i, int j, int k) {
                const size_t c = L.cell(i, j, k);
                if (L.diag[c] <= 0) { t[c] = 0; return; }
                const float jac = (L.b[c] + L.neighbours(L.x, i, j, k)) / L.diag[c];
                t[c] = L.x[c] + 0.7f * (jac - L.x[c]);
            });
            L.x.swap(t);
        }
    }
}

// x = V-cycle(b) with a zero initial guess on level l.
void vcycle(std::vector<Level>& lv, size_t l) {
    Level& L = lv[l];
    std::fill(L.x.begin(), L.x.end(), 0.0f);
    if (l + 1 == lv.size()) {
        for (int s = 0; s < 16; ++s) { smooth(L, 1, 0); smooth(L, 1, 1); }
        return;
    }
    smooth(L, 2, 0);
    forCells(L, [&](int i, int j, int k) {
        const size_t c = L.cell(i, j, k);
        L.r[c] = L.diag[c] > 0 ? L.b[c] - L.apply(L.x, i, j, k) : 0.0f;
    });
    Level& C = lv[l + 1];
    forCells(C, [&](int i, int j, int k) {
        const int q[3] = {i, j, k};
        int lo[3], hi[3];
        for (int t = 0; t < 3; ++t) {
            if (L.coarsened[t]) { lo[t] = 2 * q[t]; hi[t] = std::min(2 * q[t] + 1, L.n[t] - 1); }
            else lo[t] = hi[t] = q[t];
        }
        float s = 0;
        for (int z = lo[2]; z <= hi[2]; ++z)
            for (int y = lo[1]; y <= hi[1]; ++y)
                for (int x = lo[0]; x <= hi[0]; ++x) s += L.r[L.cell(x, y, z)];
        C.b[C.cell(i, j, k)] = s;
    });
    vcycle(lv, l + 1);
    forCells(L, [&](int i, int j, int k) {
        const size_t c = L.cell(i, j, k);
        if (L.diag[c] <= 0) return;
        const int ci = L.coarsened[0] ? i / 2 : i, cj = L.coarsened[1] ? j / 2 : j, ck = L.coarsened[2] ? k / 2 : k;
        L.x[c] += C.x[C.cell(ci, cj, ck)];
    });
    smooth(L, 2, 1);
}

} // namespace

void Grid::projectMGPCG(int maxIterations, float tolerance) {
    const size_t nc = cellCount();
    // ---- fine level operator
    std::vector<Level> levels(1);
    levels.reserve(20); // `F` below must stay valid while coarser levels are appended
    Level& F = levels[0];
    for (int a = 0; a < 3; ++a) { F.n[a] = n[a]; F.wrap[a] = wraps(a) && n[a] > 1; }
    bool dirichlet = false;
    for (int a = 0; a < 3; ++a) {
        int d[3];
        faceDims(a, d);
        F.cf[a].assign((size_t)d[0] * d[1] * d[2], 0.0f);
        // An axis one cell thick still has its two boundary faces: open sides are Dirichlet (p = 0 outside,
        // coefficient w on the diagonal) exactly as in projectSOR and subtractPressureGradient; closed and
        // periodic sides give 0 (a wrapped single cell is its own neighbour, which cancels).
        const float w = 1.0f / (h[a] * h[a]);
        const bool lowOpen = bnd[a] == Bound::Open, highOpen = bndHi[a] == Bound::Open;
        if (!F.wrap[a] && (lowOpen || highOpen)) dirichlet = true;
        forEach(d, [&](int x, int y, int z) {
            int c[3] = {x, y, z};
            const int i = c[a];
            float coef = w;
            if (i == 0 || i == n[a]) {
                if (!F.wrap[a]) {
                    const Bound b = i == 0 ? bnd[a] : bndHi[a];
                    if (b != Bound::Open) coef = 0;
                }
            }
            if (coef != 0 && !solid.empty()) {
                int lo[3] = {c[0], c[1], c[2]};
                lo[a] = i - 1;
                if (lo[a] < 0) lo[a] = F.wrap[a] ? n[a] - 1 : -1;
                int hi[3] = {c[0], c[1], c[2]};
                if (hi[a] >= n[a]) hi[a] = F.wrap[a] ? 0 : -1;
                if ((lo[a] >= 0 && solid[cell(lo[0], lo[1], lo[2])]) || (hi[a] >= 0 && solid[cell(hi[0], hi[1], hi[2])])) coef = 0;
            }
            F.cf[a][face(a, x, y, z)] = coef;
        });
    }
    computeDiag(F);
    if (!solid.empty())
        for (size_t i = 0; i < nc; ++i)
            if (solid[i]) F.diag[i] = 0;
    // ---- hierarchy
    for (int l = 0; l < 18; ++l) {
        if (levels.back().cells() <= 64) break;
        Level C;
        if (!coarsen(levels.back(), C)) break;
        levels.push_back(std::move(C));
    }
    for (Level& L : levels) { L.x.assign(L.cells(), 0.0f); L.b.assign(L.cells(), 0.0f); L.r.assign(L.cells(), 0.0f); }

    // ---- right-hand side b = target divergence - divergence (A = -Laplacian, so A p = -(div - D))
    const bool hasTarget = divergence.size() == nc;
    std::vector<float> rhs(nc, 0.0f);
    forEach(n, [&](int x, int y, int z) {
        const size_t i = cell(x, y, z);
        if (F.diag[i] <= 0) return;
        rhs[i] = (hasTarget ? divergence[i] : 0.0f) - cellDivergence(x, y, z);
    });
    auto dot = [&](const std::vector<float>& a, const std::vector<float>& b) {
        return sumRows(n, [&](int y, int z) {
            double s = 0;
            const size_t o = cell(0, y, z);
            for (int x = 0; x < n[0]; ++x) s += (double)a[o + x] * b[o + x];
            return s;
        });
    };
    // Without a Dirichlet boundary the matrix is singular (constant null space): make b consistent.
    double activeCount = 0;
    for (size_t i = 0; i < nc; ++i) activeCount += F.diag[i] > 0 ? 1.0 : 0.0;
    auto removeMean = [&](std::vector<float>& v) {
        if (dirichlet || activeCount <= 0) return;
        const double mean = sumRows(n, [&](int y, int z) {
            double s = 0;
            const size_t o = cell(0, y, z);
            for (int x = 0; x < n[0]; ++x) s += F.diag[o + x] > 0 ? v[o + x] : 0.0f;
            return s;
        }) / activeCount;
        parallelFor(0, (int64_t)nc, 8192, [&](int64_t b0, int64_t b1) {
            for (int64_t i = b0; i < b1; ++i)
                if (F.diag[i] > 0) v[i] -= (float)mean;
        });
    };
    removeMean(rhs);
    std::vector<float>& p = pressure;
    for (size_t i = 0; i < nc; ++i)
        if (!std::isfinite(p[i]) || F.diag[i] <= 0) p[i] = 0;
    std::vector<float> r(nc), z(nc), dvec(nc), q(nc);
    forEach(n, [&](int x, int y, int zz) {
        const size_t i = cell(x, y, zz);
        r[i] = F.diag[i] > 0 ? rhs[i] - F.apply(p, x, y, zz) : 0.0f;
    });
    const double bnorm = std::sqrt(dot(rhs, rhs));
    double rnorm = std::sqrt(dot(r, r));
    lastSolve.initialResidual = bnorm > 0 ? rnorm / bnorm : 0;
    if (bnorm <= 1e-30 || rnorm <= tolerance * bnorm) {
        lastSolve.residual = bnorm > 0 ? rnorm / bnorm : 0;
        return;
    }
    auto precondition = [&](const std::vector<float>& in, std::vector<float>& out) {
        F.b = in;
        vcycle(levels, 0);
        out = F.x;
        removeMean(out);
    };
    precondition(r, z);
    dvec = z;
    double rz = dot(r, z);
    int it = 0;
    for (; it < maxIterations; ++it) {
        if (cancelled && cancelled()) { lastSolve.cancelled = true; break; }
        forEach(n, [&](int x, int y, int zz) { q[cell(x, y, zz)] = F.apply(dvec, x, y, zz); });
        const double dq = dot(dvec, q);
        if (!(std::abs(dq) > 1e-300)) break;
        const float alpha = (float)(rz / dq);
        parallelFor(0, (int64_t)nc, 8192, [&](int64_t b0, int64_t b1) {
            for (int64_t i = b0; i < b1; ++i) { p[i] += alpha * dvec[i]; r[i] -= alpha * q[i]; }
        });
        rnorm = std::sqrt(dot(r, r));
        if (!std::isfinite(rnorm)) break;
        if (rnorm <= tolerance * bnorm) { ++it; break; }
        precondition(r, z);
        const double rzNew = dot(r, z);
        const float beta = (float)(rzNew / rz);
        rz = rzNew;
        parallelFor(0, (int64_t)nc, 8192, [&](int64_t b0, int64_t b1) {
            for (int64_t i = b0; i < b1; ++i) dvec[i] = z[i] + beta * dvec[i];
        });
    }
    lastSolve.iterations = it;
    lastSolve.residual = rnorm / bnorm;
    for (size_t i = 0; i < nc; ++i)
        if (!std::isfinite(p[i])) p[i] = 0;
}

// Subtract the pressure gradient from the face velocities (walls and solid faces get zero velocity).
void Grid::subtractPressureGradient() {
    const std::vector<float>& p = pressure;
    for (int a = 0; a < 3; ++a) {
        int d[3];
        faceDims(a, d);
        forEach(d, [&](int x, int y, int z) {
            int c[3] = {x, y, z};
            const int i = c[a];
            auto pr = [&](int k, bool& wall) -> float {
                if (k < 0 || k >= n[a]) {
                    const Bound b = side(a, k >= n[a]);
                    if (b == Bound::Closed) { wall = true; return 0.0f; }
                    if (b == Bound::Open) return 0.0f;
                    k = wrapi(k, n[a]);
                }
                int q[3] = {c[0], c[1], c[2]};
                q[a] = k;
                const size_t j = cell(q[0], q[1], q[2]);
                if (isSolid(j)) wall = true;
                return p[j];
            };
            bool wall = false;
            const float pl = pr(i - 1, wall), pr2 = pr(i, wall);
            float& v = u[a][face(a, x, y, z)];
            v = wall ? 0.0f : v - (pr2 - pl) / h[a];
        });
    }
    enforceBoundaries();
}

void Grid::enforceBoundaries() {
    for (int a = 0; a < 3; ++a) {
        int d[3];
        faceDims(a, d);
        forEach(d, [&](int x, int y, int z) {
            int c[3] = {x, y, z};
            float& v = u[a][face(a, x, y, z)];
            v = sane(v, kMaxVelocity);
            const int i = c[a];
            if ((i == 0 && bnd[a] == Bound::Closed) || (i == n[a] && bndHi[a] == Bound::Closed)) { v = 0; return; }
            if (bnd[a] == Bound::Wrap && i == n[a]) return; // copied from face 0 below
            if (!solid.empty()) {
                int q[3] = {c[0], c[1], c[2]};
                bool s = false;
                if (i < n[a]) s = s || solid[cell(q[0], q[1], q[2])];
                q[a] = i - 1;
                if (q[a] < 0 && bnd[a] == Bound::Wrap) q[a] = n[a] - 1;
                if (q[a] >= 0) s = s || solid[cell(q[0], q[1], q[2])];
                if (s) v = 0;
            }
        });
        if (bnd[a] == Bound::Wrap) // the last face is the first one (periodic)
            forEach(d, [&](int x, int y, int z) {
                int c[3] = {x, y, z};
                if (c[a] != n[a]) return;
                c[a] = 0;
                u[a][face(a, x, y, z)] = u[a][face(a, c[0], c[1], c[2])];
            });
    }
    const size_t nc = cellCount();
    const bool hasFuel = fuel.size() == nc, hasFlame = flame.size() == nc;
    parallelFor(0, (int64_t)nc, 8192, [&](int64_t b, int64_t e) {
        for (int64_t i = b; i < e; ++i) {
            if (isSolid((size_t)i)) {
                density[i] = 0;
                temperature[i] = 0;
                if (hasFuel) fuel[i] = 0;
                if (hasFlame) flame[i] = 0;
                continue;
            }
            density[i] = std::isfinite(density[i]) ? clampT(density[i], 0.0f, kMaxScalar) : 0.0f;
            temperature[i] = sane(temperature[i], kMaxScalar);
            if (hasFuel) fuel[i] = std::isfinite(fuel[i]) ? clampT(fuel[i], 0.0f, kMaxScalar) : 0.0f;
            if (hasFlame) flame[i] = std::isfinite(flame[i]) ? clampT(flame[i], 0.0f, kMaxScalar) : 0.0f;
        }
    });
}

double Grid::meanAbsDivergence() const {
    double sum = 0;
    size_t cnt = 0;
    for (int z = 0; z < n[2]; ++z)
        for (int y = 0; y < n[1]; ++y)
            for (int x = 0; x < n[0]; ++x) {
                if (isSolid(cell(x, y, z))) continue;
                sum += std::abs(cellDivergence(x, y, z));
                ++cnt;
            }
    return cnt ? sum / (double)cnt : 0.0;
}

void Grid::blendVelocity(const std::vector<float>& weight, const std::vector<Vec3>& target) {
    for (int a = 0; a < 3; ++a) {
        int d[3];
        faceDims(a, d);
        forEach(d, [&](int x, int y, int z) {
            int c[3] = {x, y, z};
            const int i = c[a];
            float w = 0, t = 0;
            int cnt = 0;
            for (int k = i - 1; k <= i; ++k) {
                int q[3] = {c[0], c[1], c[2]};
                q[a] = k;
                if (k < 0 || k >= n[a]) {
                    if (bnd[a] != Bound::Wrap) continue;
                    q[a] = wrapi(k, n[a]);
                }
                const size_t j = cell(q[0], q[1], q[2]);
                w += weight[j];
                t += target[j][a];
                ++cnt;
            }
            if (!cnt) return;
            w = saturate(w / (float)cnt);
            float& v = u[a][face(a, x, y, z)];
            v = lerp(v, t / (float)cnt, w);
        });
    }
    enforceBoundaries();
}

// ----------------------------------------------------------------------------------------------------
float cool(float t, float rate, float dt, Cooling model) {
    rate = std::max(0.0f, rate);
    if (model == Cooling::Radiative) {
        // dT/dt = -rate * T * (1 + |T|^3) / 2 (implicit Euler): equal to the exponential law at T = 1, much
        // faster for very hot gas (thin hot tongues tear off), slower for cool smoke.
        const float a = std::abs(t);
        return t / (1.0f + rate * dt * 0.5f * (1.0f + a * a * a));
    }
    return t * std::exp(-rate * dt);
}

void burn(Grid& g, const Combustion& c, float dt, std::vector<float>* burnt) {
    const size_t nc = g.cellCount();
    if (burnt) burnt->assign(nc, 0.0f);
    if (!c.enabled || g.fuel.size() != nc || dt <= 0) return;
    if (g.flame.size() != nc) g.flame.assign(nc, 0.0f);
    if (g.divergence.size() != nc) g.divergence.assign(nc, 0.0f);
    const float k = 1.0f - std::exp(-std::max(0.0f, c.burnRate) * dt);
    if (k <= 0) return;
    parallelFor(0, (int64_t)nc, 8192, [&](int64_t b0, int64_t b1) {
        for (int64_t i = b0; i < b1; ++i) {
            const float f = g.fuel[i];
            if (f <= 0 || g.temperature[i] < c.ignition || g.isSolid((size_t)i)) continue;
            const float b = f * k;
            g.fuel[i] = f - b;
            g.temperature[i] += c.heat * b;
            g.density[i] += c.soot * b;
            g.flame[i] = std::max(g.flame[i], f); // burning intensity ~ fuel concentration being burnt
            g.divergence[i] += c.expansion * b / dt;
            if (burnt) (*burnt)[i] = b;
        }
    });
}

void disturbanceField(const Grid& g, float strength, int block, float threshold, uint32_t seed, uint32_t stepIndex,
                      std::vector<Vec3>& accel) {
    const size_t nc = g.cellCount();
    accel.assign(nc, Vec3(0));
    if (strength == 0) return;
    block = std::max(1, block);
    const uint32_t key = hashCombine(seed * 0x9e3779b9u + 0x51ed27u, stepIndex);
    const int d[3] = {g.n[0], g.n[1], g.n[2]};
    std::vector<float> w(nc, 0.0f);
    forEach(d, [&](int x, int y, int z) {
        const size_t i = g.cell(x, y, z);
        if (g.isSolid(i)) return;
        const float den = g.density[i];
        const float wt = threshold > 0 ? smoothstep(0.0f, threshold, den) : (den > 0 ? 1.0f : 0.0f);
        if (wt <= 0) return;
        const uint32_t hb = hash3(x / block, y / block, z / block, key);
        Vec3 r(rand01(hb, key, 1) * 2 - 1, rand01(hb, key, 2) * 2 - 1, rand01(hb, key, 3) * 2 - 1);
        for (int a = 0; a < 3; ++a)
            if (g.n[a] == 1) r[a] = 0;
        accel[i] = r * (strength * wt);
        w[i] = 1;
    });
    // Remove the mean over the affected cells: zero net force (no added momentum).
    Vec3 sum(0);
    double cnt = 0;
    for (int a = 0; a < 3; ++a)
        sum[a] = (float)sumRows(d, [&](int y, int z) {
            double s = 0;
            for (int x = 0; x < d[0]; ++x) s += accel[g.cell(x, y, z)][a];
            return s;
        });
    cnt = sumRows(d, [&](int y, int z) {
        double s = 0;
        for (int x = 0; x < d[0]; ++x) s += w[g.cell(x, y, z)];
        return s;
    });
    if (cnt <= 0) return;
    const Vec3 mean = sum / (float)cnt;
    parallelFor(0, (int64_t)nc, 8192, [&](int64_t b0, int64_t b1) {
        for (int64_t i = b0; i < b1; ++i)
            if (w[i] > 0) accel[i] -= mean;
    });
}

void addShredding(const Grid& g, float strength, std::vector<Vec3>& accel) {
    if (strength == 0) return;
    const int d[3] = {g.n[0], g.n[1], g.n[2]};
    forEach(d, [&](int x, int y, int z) {
        const size_t i = g.cell(x, y, z);
        if (g.isSolid(i)) return;
        const float t = g.temperature[i];
        if (t <= 0) return;
        const int c[3] = {x, y, z};
        Vec3 grad;
        for (int a = 0; a < 3; ++a) {
            if (g.n[a] < 2) continue;
            int qp[3] = {c[0], c[1], c[2]}, qm[3] = {c[0], c[1], c[2]};
            qp[a] = c[a] + 1;
            qm[a] = c[a] - 1;
            float span = 2;
            if (g.wraps(a)) { qp[a] = wrapi(qp[a], g.n[a]); qm[a] = wrapi(qm[a], g.n[a]); }
            else {
                if (qp[a] >= g.n[a]) { qp[a] = c[a]; span -= 1; }
                if (qm[a] < 0) { qm[a] = c[a]; span -= 1; }
            }
            if (span <= 0) continue;
            grad[a] = (g.temperature[g.cell(qp[0], qp[1], qp[2])] - g.temperature[g.cell(qm[0], qm[1], qm[2])]) / (span * g.h[a]);
        }
        const float gl = length(grad);
        if (gl < 1e-6f) return;
        const Vec3 nrm = grad / gl;
        const Vec3 v = g.cellVelocity(x, y, z);
        accel[i] += nrm * (strength * dot(v, nrm) * saturate(t));
    });
}

void step(Grid& g, const StepParams& p, const std::vector<Vec3>* extraAccel) {
    const float dt = std::isfinite(p.dt) ? clampT(p.dt, 0.0f, 1.0f) : 0.0f;
    if (dt <= 0) { g.divergence.clear(); return; }
    const size_t nc = g.cellCount();
    if (p.combustion.enabled) burn(g, p.combustion, dt);
    std::vector<Vec3> accel(nc);
    parallelFor(0, (int64_t)nc, 8192, [&](int64_t b, int64_t e) {
        for (int64_t i = b; i < e; ++i) {
            Vec3 a = p.up * (p.buoyancy * g.temperature[i] - p.gravity * g.density[i]) + p.wind;
            if (extraAccel) a += (*extraAccel)[i];
            accel[i] = a;
        }
    });
    g.addVorticityConfinement(accel, p.vorticity);
    if (p.disturbance != 0) {
        std::vector<Vec3> dist;
        disturbanceField(g, p.disturbance, p.disturbanceBlock, p.disturbanceThreshold, p.seed, p.stepIndex, dist);
        for (size_t i = 0; i < nc; ++i) accel[i] += dist[i];
    }
    addShredding(g, p.shredding, accel);
    g.addCellAcceleration(accel, dt);
    if (p.damping > 0) g.scaleVelocity(std::exp(-p.damping * dt));
    g.advectVelocity(dt, p.advection);
    g.project(p.iterations, p.solver, p.tolerance);
    if (g.lastSolve.cancelled) return; // half-stepped: the caller fails and discards the grid
    // Semi-Lagrangian advection is not conservative: when nothing can leave the domain (no open side)
    // the total density is restored after advection (a sequential sum keeps this deterministic).
    const bool sealed = !g.anyOpen();
    double before = 0;
    if (sealed)
        for (float v : g.density) before += v;
    g.advectScalar(g.density, dt, p.advection);
    if (sealed && before > 0) {
        double after = 0;
        for (float v : g.density) after += v;
        if (after > 0) {
            const float k = (float)clampT(before / after, 0.5, 2.0);
            for (float& v : g.density) v *= k;
        }
    }
    g.advectScalar(g.temperature, dt, p.advection);
    if (g.fuel.size() == nc) g.advectScalar(g.fuel, dt, p.advection);
    if (g.flame.size() == nc) g.advectScalar(g.flame, dt, p.advection);
    const float kd = std::exp(-std::max(0.0f, p.dissipation) * dt);
    for (float& v : g.density) v *= kd;
    if (p.coolingModel == Cooling::Exponential) {
        const float kt = std::exp(-std::max(0.0f, p.cooling) * dt);
        for (float& v : g.temperature) v *= kt;
    } else {
        parallelFor(0, (int64_t)nc, 8192, [&](int64_t b, int64_t e) {
            for (int64_t i = b; i < e; ++i) g.temperature[i] = cool(g.temperature[i], p.cooling, dt, p.coolingModel);
        });
    }
    if (g.fuel.size() == nc && p.fuelDissipation > 0) {
        const float kf = std::exp(-p.fuelDissipation * dt);
        for (float& v : g.fuel) v *= kf;
    }
    if (g.flame.size() == nc) {
        const float kf = std::exp(-dt / std::max(1e-3f, p.combustion.flameLifetime));
        for (float& v : g.flame) v *= kf;
    }
    g.enforceBoundaries();
}

} // namespace vfx::fluid

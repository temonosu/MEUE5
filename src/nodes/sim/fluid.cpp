// Shared smoke solver. See fluid.h.
#include "nodes/sim/fluid.h"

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

inline float sane(float v, float lim) { return std::isfinite(v) ? clampT(v, -lim, lim) : 0.0f; }

} // namespace

void Grid::init(int nx, int ny, int nz, Vec3 cellSize, Bound bx, Bound by, Bound bz) {
    n[0] = std::max(1, nx); n[1] = std::max(1, ny); n[2] = std::max(1, nz);
    for (int a = 0; a < 3; ++a) h[a] = std::max(1e-6f, cellSize[a]);
    bnd[0] = bx; bnd[1] = by; bnd[2] = bz;
    for (int a = 0; a < 3; ++a) {
        int d[3];
        faceDims(a, d);
        u[a].assign((size_t)d[0] * d[1] * d[2], 0.0f);
    }
    density.assign(cellCount(), 0.0f);
    temperature.assign(cellCount(), 0.0f);
    pressure.assign(cellCount(), 0.0f);
    solid.clear();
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

void Grid::advectVelocity(float dt) {
    const Vec3 inv(dt / h[0], dt / h[1], dt / h[2]);
    std::vector<float> out[3];
    for (int a = 0; a < 3; ++a) {
        int d[3];
        faceDims(a, d);
        out[a].resize(u[a].size());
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

void Grid::advectScalar(std::vector<float>& f, float dt) const {
    const Vec3 inv(dt / h[0], dt / h[1], dt / h[2]);
    std::vector<float> out(f.size());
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

void Grid::project(int iterations) {
    const size_t nc = cellCount();
    if (iterations <= 0) return;
    std::vector<float> div(nc), diag(nc);
    float w[3];
    for (int a = 0; a < 3; ++a) w[a] = 1.0f / (h[a] * h[a]);
    // Neighbour of cell c along axis a in direction dir: >= 0 cell index, -1 = excluded (wall/solid,
    // Neumann), -2 = open boundary (Dirichlet p = 0).
    auto neighbour = [&](const int c[3], int a, int dir) -> int64_t {
        int q[3] = {c[0], c[1], c[2]};
        q[a] += dir;
        if (q[a] < 0 || q[a] >= n[a]) {
            if (bnd[a] == Bound::Closed) return -1;
            if (bnd[a] == Bound::Open) return -2;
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
    if (p.size() != nc) p.assign(nc, 0.0f);
    for (size_t i = 0; i < nc; ++i)
        if (!std::isfinite(p[i]) || isSolid(i)) p[i] = 0;
    if (redBlack) {
        const float omega = 1.7f; // successive over-relaxation
        for (int it = 0; it < iterations; ++it)
            for (int colour = 0; colour < 2; ++colour)
                forEach(n, [&](int x, int y, int z) {
                    if (((x + y + z) & 1) != colour) return;
                    const size_t i = cell(x, y, z);
                    p[i] += omega * (relaxed(x, y, z, p) - p[i]);
                });
    } else {
        std::vector<float> q(nc);
        for (int it = 0; it < iterations; ++it) {
            forEach(n, [&](int x, int y, int z) { // damped Jacobi (0.8) also damps checkerboard modes
                const size_t i = cell(x, y, z);
                q[i] = p[i] + 0.8f * (relaxed(x, y, z, p) - p[i]);
            });
            p.swap(q);
        }
    }
    // Subtract the pressure gradient from the face velocities.
    for (int a = 0; a < 3; ++a) {
        int d[3];
        faceDims(a, d);
        forEach(d, [&](int x, int y, int z) {
            int c[3] = {x, y, z};
            const int i = c[a];
            auto pr = [&](int k, bool& wall) -> float {
                if (k < 0 || k >= n[a]) {
                    if (bnd[a] == Bound::Closed) { wall = true; return 0.0f; }
                    if (bnd[a] == Bound::Open) return 0.0f;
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
            if ((i == 0 || i == n[a]) && bnd[a] == Bound::Closed) { v = 0; return; }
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
    parallelFor(0, (int64_t)nc, 8192, [&](int64_t b, int64_t e) {
        for (int64_t i = b; i < e; ++i) {
            if (isSolid((size_t)i)) { density[i] = 0; temperature[i] = 0; continue; }
            density[i] = std::isfinite(density[i]) ? clampT(density[i], 0.0f, kMaxScalar) : 0.0f;
            temperature[i] = sane(temperature[i], kMaxScalar);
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
                float dv = 0;
                for (int a = 0; a < 3; ++a) {
                    int p[3] = {x, y, z};
                    const float lo = u[a][face(a, p[0], p[1], p[2])];
                    p[a] += 1;
                    dv += (u[a][face(a, p[0], p[1], p[2])] - lo) / h[a];
                }
                sum += std::abs(dv);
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

void step(Grid& g, const StepParams& p, const std::vector<Vec3>* extraAccel) {
    const float dt = std::isfinite(p.dt) ? clampT(p.dt, 0.0f, 1.0f) : 0.0f;
    if (dt <= 0) return;
    const size_t nc = g.cellCount();
    std::vector<Vec3> accel(nc);
    parallelFor(0, (int64_t)nc, 8192, [&](int64_t b, int64_t e) {
        for (int64_t i = b; i < e; ++i) {
            Vec3 a = p.up * (p.buoyancy * g.temperature[i] - p.gravity * g.density[i]) + p.wind;
            if (extraAccel) a += (*extraAccel)[i];
            accel[i] = a;
        }
    });
    g.addVorticityConfinement(accel, p.vorticity);
    g.addCellAcceleration(accel, dt);
    if (p.damping > 0) g.scaleVelocity(std::exp(-p.damping * dt));
    g.advectVelocity(dt);
    g.project(p.iterations);
    // Semi-Lagrangian advection is not conservative: when nothing can leave the domain (no open side)
    // the total density is restored after advection (a sequential sum keeps this deterministic).
    bool sealed = true;
    for (int a = 0; a < 3; ++a) sealed = sealed && g.bnd[a] != Bound::Open;
    double before = 0;
    if (sealed)
        for (float v : g.density) before += v;
    g.advectScalar(g.density, dt);
    if (sealed && before > 0) {
        double after = 0;
        for (float v : g.density) after += v;
        if (after > 0) {
            const float k = (float)clampT(before / after, 0.5, 2.0);
            for (float& v : g.density) v *= k;
        }
    }
    g.advectScalar(g.temperature, dt);
    const float kd = std::exp(-std::max(0.0f, p.dissipation) * dt), kt = std::exp(-std::max(0.0f, p.cooling) * dt);
    for (float& v : g.density) v *= kd;
    for (float& v : g.temperature) v *= kt;
    g.enforceBoundaries();
}

} // namespace vfx::fluid

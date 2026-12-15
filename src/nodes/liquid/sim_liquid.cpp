// sim.liquid — 3D FLIP liquid: particles + staggered MAC grid, ghost-fluid free surface, solid
// boundaries (closed domain walls, ground plane, collider SDF), MIC(0)-preconditioned CG pressure
// projection, CFL substeps, position correction and reseeding. Spec: docs/spec/20-liquids.md §2.
//
// Determinism: particle -> grid scatters run over z slabs of two cells in two colours (slabs of one
// colour never write the same faces; inside a slab particles go in their sorted order), reductions
// use fixed chunks summed in order, the preconditioner sweeps are sequential, and every other pass
// writes each element from read-only data. Results therefore do not depend on the thread count.
#include "core/hash.h"
#include "core/parallel.h"
#include "core/sim.h"
#include "nodes/liquid/liquid_common.h"

#include <algorithm>
#include <cmath>
#include <numeric>

namespace vfx {
namespace {

constexpr size_t kMaxCells = 4000000;
constexpr int kMaxSubsteps = 32;
constexpr float kMaxSpeed = 200.0f;
constexpr int kExtrapLayers = 4;

enum class Shape { None = 0, Sphere, Box, Cylinder, MeshSdf, Points };

struct Source {
    Shape kind = Shape::None;
    Vec3 c, half;
    BBox box;
    std::shared_ptr<Volume> sdf;
    std::vector<Vec3> pts, ptv;
    bool inside(Vec3 p) const {
        switch (kind) {
        case Shape::Sphere: {
            const Vec3 q = (p - c) / half;
            return dot(q, q) <= 1.0f;
        }
        case Shape::Box: return std::abs(p.x - c.x) <= half.x && std::abs(p.y - c.y) <= half.y && std::abs(p.z - c.z) <= half.z;
        case Shape::Cylinder: {
            const float dx = (p.x - c.x) / half.x, dz = (p.z - c.z) / half.z;
            return dx * dx + dz * dz <= 1.0f && std::abs(p.y - c.y) <= half.y;
        }
        case Shape::MeshSdf:
            if (!sdf) return false;
            if (p.x < sdf->bmin.x || p.y < sdf->bmin.y || p.z < sdf->bmin.z || p.x > sdf->bmax.x || p.y > sdf->bmax.y || p.z > sdf->bmax.z) return false;
            return sdf->sampleScalar(p) < 0.0f;
        default: return false;
        }
    }
};

struct LiquidState {
    // fixed configuration
    int n[3] = {1, 1, 1};
    size_t nc = 0;
    float h = 1;
    Vec3 bmin, bmax;
    bool wall[6] = {true, true, true, true, true, true};
    bool ground = false;
    float groundY = 0;
    int ppc = 8;
    float spacing = 0.5f, pscale = 0.25f;
    uint32_t seed = 0;
    std::vector<uint8_t> solidCell;
    std::vector<uint8_t> faceSolid[3];
    std::shared_ptr<Volume> collider;
    Source source;
    bool sourceAnimated = false;
    // particles (kept sorted by cell at the end of every frame)
    std::vector<Vec3> P, V;
    std::vector<int> id;
    std::vector<float> age;
    int nextId = 0;
    uint32_t emitCounter = 0;
    double emitCarry = 0;
    bool capHit = false;
    std::vector<std::string> notes;
    // grid
    std::vector<float> u[3];
    std::vector<int> cellStart; // CSR over cells after sortParticles()
    double simTime = 0;

    int fd(int a, int axis) const { return n[axis] + (a == axis ? 1 : 0); }
    size_t faceCount(int a) const { return (size_t)fd(a, 0) * fd(a, 1) * fd(a, 2); }
    size_t face(int a, int x, int y, int z) const { return ((size_t)z * fd(a, 1) + y) * fd(a, 0) + x; }
    size_t cell(int x, int y, int z) const { return ((size_t)z * n[1] + y) * n[0] + x; }
    int cellOf(Vec3 p) const {
        int c[3];
        for (int a = 0; a < 3; ++a) c[a] = clampT((int)std::floor((p[a] - bmin[a]) / h), 0, n[a] - 1);
        return (int)cell(c[0], c[1], c[2]);
    }
    Vec3 cellCentre(size_t c) const {
        const int x = (int)(c % n[0]), y = (int)((c / n[0]) % n[1]), z = (int)(c / ((size_t)n[0] * n[1]));
        return bmin + Vec3((x + 0.5f) * h, (y + 0.5f) * h, (z + 0.5f) * h);
    }

    float solidPhi(Vec3 p) const {
        float d = 1e30f;
        for (int a = 0; a < 3; ++a) {
            if (wall[2 * a]) d = std::min(d, p[a] - bmin[a]);
            if (wall[2 * a + 1]) d = std::min(d, bmax[a] - p[a]);
        }
        if (ground) d = std::min(d, p.y - groundY);
        if (collider) d = std::min(d, collider->sampleScalar(p));
        return d;
    }
    Vec3 solidNormal(Vec3 p) const {
        const float e = 0.25f * h;
        Vec3 g;
        for (int a = 0; a < 3; ++a) {
            Vec3 d(0);
            d[a] = e;
            g[a] = solidPhi(p + d) - solidPhi(p - d);
        }
        const Vec3 nrm = normalize(g);
        return length2(nrm) > 0.5f ? nrm : Vec3(0, 1, 0);
    }

    // Trilinear interpolation of face component a.
    float interp(const std::vector<float>& f, int a, Vec3 p) const {
        float g[3];
        int i0[3];
        float t[3];
        for (int b = 0; b < 3; ++b) {
            g[b] = (p[b] - bmin[b]) / h - (b == a ? 0.0f : 0.5f);
            const int d = fd(a, b);
            if (d == 1) { i0[b] = 0; t[b] = 0; continue; }
            g[b] = clampT(g[b], 0.0f, (float)(d - 1));
            i0[b] = std::min((int)g[b], d - 2);
            t[b] = g[b] - (float)i0[b];
        }
        float r = 0;
        for (int k = 0; k < 8; ++k) {
            const int dx = k & 1, dy = (k >> 1) & 1, dz = (k >> 2) & 1;
            if ((dx && fd(a, 0) == 1) || (dy && fd(a, 1) == 1) || (dz && fd(a, 2) == 1)) continue;
            const float w = (dx ? t[0] : 1 - t[0]) * (dy ? t[1] : 1 - t[1]) * (dz ? t[2] : 1 - t[2]);
            r += w * f[face(a, i0[0] + dx, i0[1] + dy, i0[2] + dz)];
        }
        return r;
    }
    Vec3 velocityAt(const std::vector<float>* g, Vec3 p) const { return {interp(g[0], 0, p), interp(g[1], 1, p), interp(g[2], 2, p)}; }
};

// ---------------------------------------------------------------- particles

void sortParticles(LiquidState& s) {
    const size_t np = s.P.size();
    std::vector<int> key(np);
    s.cellStart.assign(s.nc + 1, 0);
    for (size_t i = 0; i < np; ++i) {
        key[i] = s.cellOf(s.P[i]);
        s.cellStart[(size_t)key[i] + 1]++;
    }
    for (size_t c = 0; c < s.nc; ++c) s.cellStart[c + 1] += s.cellStart[c];
    std::vector<int> pos(s.cellStart.begin(), s.cellStart.end() - 1);
    std::vector<int> order(np);
    for (size_t i = 0; i < np; ++i) order[(size_t)pos[(size_t)key[i]]++] = (int)i;
    bool identity = true;
    for (size_t i = 0; i < np && identity; ++i) identity = order[i] == (int)i;
    if (identity) return;
    std::vector<Vec3> P(np), V(np);
    std::vector<int> id(np);
    std::vector<float> age(np);
    for (size_t k = 0; k < np; ++k) {
        const size_t i = (size_t)order[k];
        P[k] = s.P[i];
        V[k] = s.V[i];
        id[k] = s.id[i];
        age[k] = s.age[i];
    }
    s.P.swap(P);
    s.V.swap(V);
    s.id.swap(id);
    s.age.swap(age);
}

void removeParticles(LiquidState& s, const std::vector<uint8_t>& del) {
    size_t w = 0;
    for (size_t i = 0; i < s.P.size(); ++i) {
        if (del[i]) continue;
        s.P[w] = s.P[i];
        s.V[w] = s.V[i];
        s.id[w] = s.id[i];
        s.age[w] = s.age[i];
        ++w;
    }
    s.P.resize(w);
    s.V.resize(w);
    s.id.resize(w);
    s.age.resize(w);
}

void addParticle(LiquidState& s, Vec3 p, Vec3 v, float age = 0) {
    s.P.push_back(p);
    s.V.push_back(v);
    s.id.push_back(s.nextId++);
    s.age.push_back(age);
}

// Runs fn(slabBegin, slabEnd) for z slabs of 2 cells, colour 0 then colour 1 (parallel within a colour).
void forSlabs(const LiquidState& s, const std::function<void(int z0, int z1)>& fn) {
    const int slabs = (s.n[2] + 1) / 2;
    for (int colour = 0; colour < 2; ++colour) {
        const int count = (slabs - colour + 1) / 2;
        if (count <= 0) continue;
        parallelFor(0, count, 1, [&](int64_t a, int64_t b) {
            for (int64_t k = a; k < b; ++k) {
                const int slab = colour + 2 * (int)k;
                fn(2 * slab, std::min(2 * slab + 2, s.n[2]));
            }
        });
    }
}

// Pushes p out of the solids (domain walls, ground, collider) to at least `margin`.
bool projectOutOfSolids(const LiquidState& s, Vec3& p, Vec3* v, float friction, float margin) {
    bool hit = false;
    for (int it = 0; it < 3; ++it) {
        const float phi = s.solidPhi(p);
        if (phi >= margin) break;
        const Vec3 nrm = s.solidNormal(p);
        p += nrm * (margin - phi);
        hit = true;
        if (v) {
            const float vn = dot(*v, nrm);
            if (vn < 0) *v -= nrm * vn;
            const Vec3 vt = *v - nrm * dot(*v, nrm);
            *v -= vt * friction;
        }
    }
    for (int a = 0; a < 3; ++a) { // hard clamp at closed walls (never leak)
        if (s.wall[2 * a]) p[a] = std::max(p[a], s.bmin[a] + 1e-4f * s.h);
        if (s.wall[2 * a + 1]) p[a] = std::min(p[a], s.bmax[a] - 1e-4f * s.h);
    }
    return hit;
}

// ---------------------------------------------------------------- grid helpers

void extrapolate(const LiquidState& s, std::vector<float>& f, std::vector<uint8_t>& valid, int a, int layers) {
    const int d0 = s.fd(a, 0), d1 = s.fd(a, 1), d2 = s.fd(a, 2);
    const size_t nf = s.faceCount(a);
    std::vector<uint8_t> nv;
    for (int layer = 0; layer < layers; ++layer) {
        nv = valid;
        bool any = false;
        parallelFor(0, d2, 1, [&](int64_t z0, int64_t z1) {
            for (int z = (int)z0; z < (int)z1; ++z)
                for (int y = 0; y < d1; ++y)
                    for (int x = 0; x < d0; ++x) {
                        const size_t i = ((size_t)z * d1 + y) * d0 + x;
                        if (valid[i] || s.faceSolid[a][i]) continue;
                        float sum = 0;
                        int cnt = 0;
                        auto take = [&](int xx, int yy, int zz) {
                            if (xx < 0 || yy < 0 || zz < 0 || xx >= d0 || yy >= d1 || zz >= d2) return;
                            const size_t j = ((size_t)zz * d1 + yy) * d0 + xx;
                            if (!valid[j]) return;
                            sum += f[j];
                            ++cnt;
                        };
                        take(x - 1, y, z);
                        take(x + 1, y, z);
                        take(x, y - 1, z);
                        take(x, y + 1, z);
                        take(x, y, z - 1);
                        take(x, y, z + 1);
                        if (cnt) {
                            f[i] = sum / (float)cnt;
                            nv[i] = 1;
                        }
                    }
        });
        for (size_t i = 0; i < nf && !any; ++i) any = nv[i] != valid[i];
        valid.swap(nv);
        if (!any) break;
    }
}

inline float thetaBetween(float phiIn, float phiOut) {
    if (phiIn < 0 && phiOut >= 0) return std::max(0.05f, phiIn / (phiIn - phiOut));
    return 1.0f;
}

struct StepParams {
    Vec3 gravity;
    float flip = 0.95f, viscosity = 0, friction = 0.1f;
    float tolerance = 1e-4f;
    int maxIterations = 300;
};

// ---------------------------------------------------------------- one substep

void substep(CookContext& ctx, LiquidState& s, float dt, const StepParams& sp) {
    const int nx = s.n[0], ny = s.n[1], nz = s.n[2];
    const size_t nc = s.nc;
    const float h = s.h;
    sortParticles(s);
    const size_t np = s.P.size();

    // ---- particle -> grid
    std::vector<float> w[3];
    std::vector<uint8_t> valid[3];
    for (int a = 0; a < 3; ++a) {
        s.u[a].assign(s.faceCount(a), 0.0f);
        w[a].assign(s.faceCount(a), 0.0f);
    }
    const size_t layer = (size_t)nx * ny;
    forSlabs(s, [&](int z0, int z1) {
        const int pb = s.cellStart[(size_t)z0 * layer], pe = s.cellStart[(size_t)z1 * layer];
        for (int i = pb; i < pe; ++i) {
            const Vec3 p = s.P[(size_t)i], v = s.V[(size_t)i];
            for (int a = 0; a < 3; ++a) {
                int i0[3];
                float t[3];
                for (int b = 0; b < 3; ++b) {
                    const float g = (p[b] - s.bmin[b]) / h - (b == a ? 0.0f : 0.5f);
                    i0[b] = (int)std::floor(g);
                    t[b] = g - (float)i0[b];
                }
                for (int k = 0; k < 8; ++k) {
                    const int x = i0[0] + (k & 1), y = i0[1] + ((k >> 1) & 1), z = i0[2] + ((k >> 2) & 1);
                    if (x < 0 || y < 0 || z < 0 || x >= s.fd(a, 0) || y >= s.fd(a, 1) || z >= s.fd(a, 2)) continue;
                    const float wk = ((k & 1) ? t[0] : 1 - t[0]) * (((k >> 1) & 1) ? t[1] : 1 - t[1]) * (((k >> 2) & 1) ? t[2] : 1 - t[2]);
                    if (wk <= 0) continue;
                    const size_t f = s.face(a, x, y, z);
                    s.u[a][f] += wk * v[a];
                    w[a][f] += wk;
                }
            }
        }
    });
    for (int a = 0; a < 3; ++a) {
        valid[a].assign(s.faceCount(a), 0);
        for (size_t f = 0; f < s.faceCount(a); ++f) {
            if (s.faceSolid[a][f]) { s.u[a][f] = 0; continue; }
            if (w[a][f] > 1e-9f) { s.u[a][f] /= w[a][f]; valid[a][f] = 1; }
            else s.u[a][f] = 0;
        }
        extrapolate(s, s.u[a], valid[a], a, kExtrapLayers);
    }
    std::vector<float> uOld[3] = {s.u[0], s.u[1], s.u[2]};

    // ---- cells
    std::vector<uint8_t> fluid(nc, 0);
    for (size_t c = 0; c < nc; ++c) fluid[c] = s.cellStart[c + 1] > s.cellStart[c] && !s.solidCell[c];

    // ---- forces
    for (int a = 0; a < 3; ++a) {
        if (sp.gravity[a] == 0) continue;
        const float dv = sp.gravity[a] * dt;
        for (size_t f = 0; f < s.faceCount(a); ++f)
            if (!s.faceSolid[a][f]) s.u[a][f] += dv;
    }
    if (sp.viscosity > 0) {
        const float alpha = sp.viscosity * dt / (h * h);
        for (int a = 0; a < 3; ++a) {
            const int d0 = s.fd(a, 0), d1 = s.fd(a, 1), d2 = s.fd(a, 2);
            // liquid faces: not solid and next to a fluid cell
            std::vector<uint8_t> live(s.faceCount(a), 0);
            for (int z = 0; z < d2; ++z)
                for (int y = 0; y < d1; ++y)
                    for (int x = 0; x < d0; ++x) {
                        const size_t f = s.face(a, x, y, z);
                        if (s.faceSolid[a][f]) continue;
                        int c[3] = {x, y, z};
                        bool fl = false;
                        if (c[a] < s.n[a]) fl = fl || fluid[s.cell(c[0], c[1], c[2])];
                        c[a] -= 1;
                        if (c[a] >= 0) fl = fl || fluid[s.cell(c[0], c[1], c[2])];
                        live[f] = fl;
                    }
            const std::vector<float> u0 = s.u[a];
            std::vector<float> cur = s.u[a], nxt = s.u[a];
            for (int it = 0; it < 20; ++it) {
                parallelFor(0, d2, 1, [&](int64_t za, int64_t zb) {
                    for (int z = (int)za; z < (int)zb; ++z)
                        for (int y = 0; y < d1; ++y)
                            for (int x = 0; x < d0; ++x) {
                                const size_t f = ((size_t)z * d1 + y) * d0 + x;
                                if (!live[f]) continue;
                                float sum = 0;
                                const int xs[6][3] = {{x - 1, y, z}, {x + 1, y, z}, {x, y - 1, z}, {x, y + 1, z}, {x, y, z - 1}, {x, y, z + 1}};
                                for (const auto& q : xs) {
                                    if (q[0] < 0 || q[1] < 0 || q[2] < 0 || q[0] >= d0 || q[1] >= d1 || q[2] >= d2) { sum += cur[f]; continue; }
                                    sum += cur[((size_t)q[2] * d1 + q[1]) * d0 + q[0]];
                                }
                                nxt[f] = (u0[f] + alpha * sum) / (1 + 6 * alpha);
                            }
                });
                cur.swap(nxt);
            }
            s.u[a] = cur;
        }
    }

    // ---- liquid level set (cell centres) for the ghost-fluid free surface
    const float rp = 0.87f * h;
    std::vector<float> phi(nc, 3.0f * h);
    forSlabs(s, [&](int z0, int z1) {
        const int pb = s.cellStart[(size_t)z0 * layer], pe = s.cellStart[(size_t)z1 * layer];
        for (int i = pb; i < pe; ++i) {
            const Vec3 p = s.P[(size_t)i];
            const int cx = clampT((int)std::floor((p.x - s.bmin.x) / h), 0, nx - 1);
            const int cy = clampT((int)std::floor((p.y - s.bmin.y) / h), 0, ny - 1);
            const int cz = clampT((int)std::floor((p.z - s.bmin.z) / h), 0, nz - 1);
            for (int z = std::max(0, cz - 1); z <= std::min(nz - 1, cz + 1); ++z)
                for (int y = std::max(0, cy - 1); y <= std::min(ny - 1, cy + 1); ++y)
                    for (int x = std::max(0, cx - 1); x <= std::min(nx - 1, cx + 1); ++x) {
                        const size_t c = s.cell(x, y, z);
                        const float d = length(s.cellCentre(c) - p) - rp;
                        if (d < phi[c]) phi[c] = d;
                    }
        }
    });
    for (size_t c = 0; c < nc; ++c)
        if (fluid[c] && phi[c] >= 0) phi[c] = -0.01f * h; // a cell holding a particle is inside

    // ---- pressure: A p = b over fluid cells
    std::vector<int> fl;
    fl.reserve(nc / 4);
    for (size_t c = 0; c < nc; ++c)
        if (fluid[c]) fl.push_back((int)c);
    const size_t nfl = fl.size();
    std::vector<float> diag(nc, 0.0f), ax(nc, 0.0f), ay(nc, 0.0f), az(nc, 0.0f);
    std::vector<double> b(nc, 0.0), p(nc, 0.0);
    const size_t cstride[3] = {1, (size_t)nx, (size_t)nx * ny};
    bool dirichlet = false;
    for (int c : fl) {
        const int x = c % nx, y = (c / nx) % ny, z = c / (nx * ny);
        const int ci[3] = {x, y, z};
        double div = 0;
        float dg = 0;
        for (int a = 0; a < 3; ++a)
            for (int side = 0; side < 2; ++side) {
                int fi[3] = {x, y, z};
                fi[a] += side; // face index along a: minus face = ci[a], plus face = ci[a] + 1
                const size_t f = s.face(a, fi[0], fi[1], fi[2]);
                if (s.faceSolid[a][f]) continue;
                div += (side ? 1.0 : -1.0) * s.u[a][f];
                const int nb = ci[a] + (side ? 1 : -1);
                if (nb < 0 || nb >= s.n[a]) { dg += 1.0f; dirichlet = true; continue; } // open side: air outside
                const size_t cn = side ? (size_t)c + cstride[a] : (size_t)c - cstride[a];
                if (fluid[cn]) {
                    dg += 1.0f;
                    if (side) (a == 0 ? ax : a == 1 ? ay : az)[(size_t)c] = -1.0f;
                } else {
                    dg += 1.0f / thetaBetween(phi[(size_t)c], phi[cn]);
                    dirichlet = true;
                }
            }
        diag[(size_t)c] = dg;
        b[(size_t)c] = -h * div;
    }
    if (!dirichlet && nfl > 0) { // closed and full: remove the mean (compatible Neumann problem)
        double mean = 0;
        for (int c : fl) mean += b[(size_t)c];
        mean /= (double)nfl;
        for (int c : fl) b[(size_t)c] -= mean;
        for (int c : fl) diag[(size_t)c] += 1e-6f;
    }

    if (nfl > 0) {
        // MIC(0) preconditioner (Bridson, "Fluid Simulation for Computer Graphics").
        std::vector<double> precon(nc, 0.0);
        const double tau = 0.97, sigmaSafety = 0.25;
        for (int c : fl) {
            const size_t i = (size_t)c;
            const int x = c % nx, y = (c / nx) % ny, z = c / (nx * ny);
            double e = diag[i];
            if (x > 0 && fluid[i - 1]) {
                const double a = ax[i - 1] * precon[i - 1];
                e -= a * a + tau * ax[i - 1] * (ay[i - 1] + az[i - 1]) * precon[i - 1] * precon[i - 1];
            }
            if (y > 0 && fluid[i - cstride[1]]) {
                const size_t j = i - cstride[1];
                const double a = ay[j] * precon[j];
                e -= a * a + tau * ay[j] * (ax[j] + az[j]) * precon[j] * precon[j];
            }
            if (z > 0 && fluid[i - cstride[2]]) {
                const size_t j = i - cstride[2];
                const double a = az[j] * precon[j];
                e -= a * a + tau * az[j] * (ax[j] + ay[j]) * precon[j] * precon[j];
            }
            if (e < sigmaSafety * diag[i]) e = diag[i];
            precon[i] = e > 0 ? 1.0 / std::sqrt(e) : 0.0;
        }
        std::vector<double> r = b, zv(nc, 0.0), q(nc, 0.0), sdir(nc, 0.0);
        auto applyPrecon = [&](const std::vector<double>& rin, std::vector<double>& out) {
            for (int c : fl) { // forward: solve L q = r
                const size_t i = (size_t)c;
                const int x = c % nx, y = (c / nx) % ny, z = c / (nx * ny);
                double t = rin[i];
                if (x > 0 && fluid[i - 1]) t -= ax[i - 1] * precon[i - 1] * q[i - 1];
                if (y > 0 && fluid[i - cstride[1]]) t -= ay[i - cstride[1]] * precon[i - cstride[1]] * q[i - cstride[1]];
                if (z > 0 && fluid[i - cstride[2]]) t -= az[i - cstride[2]] * precon[i - cstride[2]] * q[i - cstride[2]];
                q[i] = t * precon[i];
            }
            for (size_t k = nfl; k-- > 0;) { // backward: solve L^T z = q
                const size_t i = (size_t)fl[k];
                const int x = (int)(i % nx), y = (int)((i / nx) % ny), z = (int)(i / ((size_t)nx * ny));
                double t = q[i];
                if (x + 1 < nx && fluid[i + 1]) t -= ax[i] * precon[i] * out[i + 1];
                if (y + 1 < ny && fluid[i + cstride[1]]) t -= ay[i] * precon[i] * out[i + cstride[1]];
                if (z + 1 < nz && fluid[i + cstride[2]]) t -= az[i] * precon[i] * out[i + cstride[2]];
                out[i] = t * precon[i];
            }
        };
        auto dotFl = [&](const std::vector<double>& x1, const std::vector<double>& x2) {
            return liquid::deterministicSum((int64_t)nfl, [&](int64_t k) { const size_t i = (size_t)fl[(size_t)k]; return x1[i] * x2[i]; });
        };
        auto maxAbs = [&](const std::vector<double>& x1) {
            double m = 0;
            for (int c : fl) m = std::max(m, std::abs(x1[(size_t)c]));
            return m;
        };
        auto applyA = [&](const std::vector<double>& x1, std::vector<double>& out) {
            parallelFor(0, (int64_t)nfl, 2048, [&](int64_t kb, int64_t ke) {
                for (int64_t k = kb; k < ke; ++k) {
                    const size_t i = (size_t)fl[(size_t)k];
                    const int x = (int)(i % nx), y = (int)((i / nx) % ny), z = (int)(i / ((size_t)nx * ny));
                    double t = diag[i] * x1[i];
                    if (x + 1 < nx) t += ax[i] * x1[i + 1];
                    if (x > 0) t += ax[i - 1] * x1[i - 1];
                    if (y + 1 < ny) t += ay[i] * x1[i + cstride[1]];
                    if (y > 0) t += ay[i - cstride[1]] * x1[i - cstride[1]];
                    if (z + 1 < nz) t += az[i] * x1[i + cstride[2]];
                    if (z > 0) t += az[i - cstride[2]] * x1[i - cstride[2]];
                    out[i] = t;
                }
            });
        };
        const double bmax = maxAbs(r);
        const double tol = std::max((double)sp.tolerance * bmax, 1e-12);
        if (bmax > tol) {
            applyPrecon(r, zv);
            sdir = zv;
            double sigma = dotFl(zv, r);
            for (int it = 0; it < sp.maxIterations; ++it) {
                if ((it & 15) == 15 && ctx.cancelled()) ctx.fail("cancelled");
                applyA(sdir, q);
                const double sq = dotFl(sdir, q);
                if (!(std::abs(sq) > 1e-300)) break;
                const double alpha = sigma / sq;
                for (int c : fl) {
                    p[(size_t)c] += alpha * sdir[(size_t)c];
                    r[(size_t)c] -= alpha * q[(size_t)c];
                }
                if (maxAbs(r) <= tol) break;
                applyPrecon(r, zv);
                const double sigmaNew = dotFl(zv, r);
                const double beta = sigmaNew / sigma;
                for (int c : fl) sdir[(size_t)c] = zv[(size_t)c] + beta * sdir[(size_t)c];
                sigma = sigmaNew;
                if (!std::isfinite(sigma)) break;
            }
        }
    }

    // ---- velocity update (faces next to fluid), then extrapolation into the air
    for (int a = 0; a < 3; ++a) {
        const int d0 = s.fd(a, 0), d1 = s.fd(a, 1), d2 = s.fd(a, 2);
        valid[a].assign(s.faceCount(a), 0);
        parallelFor(0, d2, 1, [&](int64_t za, int64_t zb) {
            for (int z = (int)za; z < (int)zb; ++z)
                for (int y = 0; y < d1; ++y)
                    for (int x = 0; x < d0; ++x) {
                        const size_t f = ((size_t)z * d1 + y) * d0 + x;
                        if (s.faceSolid[a][f]) continue;
                        int c1[3] = {x, y, z}, c0[3] = {x, y, z};
                        c0[a] -= 1;
                        const bool in0 = c0[a] >= 0, in1 = c1[a] < s.n[a];
                        const size_t i0 = in0 ? s.cell(c0[0], c0[1], c0[2]) : 0, i1 = in1 ? s.cell(c1[0], c1[1], c1[2]) : 0;
                        const bool f0 = in0 && fluid[i0], f1 = in1 && fluid[i1];
                        if (!f0 && !f1) continue;
                        double dp;
                        if (f0 && f1) dp = p[i1] - p[i0];
                        else if (f0) dp = -p[i0] / (in1 ? thetaBetween(phi[i0], phi[i1]) : 1.0f);
                        else dp = p[i1] / (in0 ? thetaBetween(phi[i1], phi[i0]) : 1.0f);
                        s.u[a][f] -= (float)(dp / h);
                        valid[a][f] = 1;
                    }
        });
        extrapolate(s, s.u[a], valid[a], a, kExtrapLayers);
    }

    // ---- grid -> particles, advection, collisions
    const float margin = 0.5f * s.pscale;
    std::vector<uint8_t> del(np, 0);
    parallelFor(0, (int64_t)np, 1024, [&](int64_t pb, int64_t pe) {
        for (int64_t k = pb; k < pe; ++k) {
            const size_t i = (size_t)k;
            Vec3 x = s.P[i];
            const Vec3 un = s.velocityAt(s.u, x), uo = s.velocityAt(uOld, x);
            Vec3 v = (s.V[i] + (un - uo)) * sp.flip + un * (1 - sp.flip);
            // RK2 (midpoint) through the divergence-free grid velocity
            const Vec3 mid = x + un * (0.5f * dt);
            x += s.velocityAt(s.u, mid) * dt;
            projectOutOfSolids(s, x, &v, sp.friction, margin);
            const float sp2 = length2(v);
            if (!(sp2 < kMaxSpeed * kMaxSpeed)) v = std::isfinite(sp2) ? v * (kMaxSpeed / std::sqrt(sp2)) : Vec3(0);
            bool out = !std::isfinite(x.x) || !std::isfinite(x.y) || !std::isfinite(x.z);
            for (int a = 0; a < 3 && !out; ++a) out = x[a] < s.bmin[a] || x[a] > s.bmax[a];
            del[i] = out;
            s.P[i] = x;
            s.V[i] = v;
            s.age[i] += dt;
        }
    });
    bool any = false;
    for (uint8_t d : del) any = any || d;
    if (any) removeParticles(s, del);
}

// ---------------------------------------------------------------- frame-level operations

void separateParticles(LiquidState& s, float strength) {
    if (strength <= 0 || s.P.empty()) return;
    sortParticles(s);
    const int nx = s.n[0], ny = s.n[1], nz = s.n[2];
    const float rs = s.spacing;
    const size_t np = s.P.size();
    std::vector<Vec3> np2(np);
    const float margin = 0.5f * s.pscale;
    parallelFor(0, (int64_t)np, 512, [&](int64_t pb, int64_t pe) {
        for (int64_t k = pb; k < pe; ++k) {
            const size_t i = (size_t)k;
            const Vec3 p = s.P[i];
            const int c = s.cellOf(p);
            const int cx = c % nx, cy = (c / nx) % ny, cz = c / (nx * ny);
            Vec3 disp(0);
            for (int z = std::max(0, cz - 1); z <= std::min(nz - 1, cz + 1); ++z)
                for (int y = std::max(0, cy - 1); y <= std::min(ny - 1, cy + 1); ++y)
                    for (int x = std::max(0, cx - 1); x <= std::min(nx - 1, cx + 1); ++x) {
                        const size_t cc = s.cell(x, y, z);
                        for (int j = s.cellStart[cc]; j < s.cellStart[cc + 1]; ++j) {
                            if ((size_t)j == i) continue;
                            Vec3 d = p - s.P[(size_t)j];
                            float l = length(d);
                            if (l >= rs) continue;
                            if (l < 1e-7f) { // coincident: deterministic direction from the ids
                                const uint32_t hsh = hashCombine((uint32_t)s.id[i], (uint32_t)s.id[(size_t)j]);
                                d = normalize(Vec3(hashToFloat(hsh) - 0.5f, hashToFloat(hashU32(hsh)) - 0.5f, hashToFloat(hashU32(hsh + 1)) - 0.5f));
                                if (s.id[i] < s.id[(size_t)j]) d = -d;
                                l = 1e-7f;
                            } else {
                                d /= l;
                            }
                            disp += d * (0.5f * strength * (rs - l));
                        }
                    }
            const float dl = length(disp);
            if (dl > 0.25f * rs) disp *= 0.25f * rs / dl;
            Vec3 q = p + disp;
            projectOutOfSolids(s, q, nullptr, 0, margin);
            np2[i] = q;
        }
    });
    s.P.swap(np2);
}

void reseed(LiquidState& s, int maxParticles, int frame) {
    sortParticles(s);
    const int nx = s.n[0], ny = s.n[1], nz = s.n[2];
    const int low = std::max(1, s.ppc / 4), high = 2 * s.ppc;
    std::vector<uint8_t> del(s.P.size(), 0);
    bool anyDel = false;
    std::vector<Vec3> addP, addV;
    std::vector<float> addAge;
    auto count = [&](size_t c) { return s.cellStart[c + 1] - s.cellStart[c]; };
    for (int z = 0; z < nz; ++z)
        for (int y = 0; y < ny; ++y)
            for (int x = 0; x < nx; ++x) {
                const size_t c = s.cell(x, y, z);
                const int cnt = count(c);
                if (cnt == 0 || s.solidCell[c]) continue;
                if (cnt > high) {
                    for (int j = s.cellStart[c] + high; j < s.cellStart[c + 1]; ++j) del[(size_t)j] = 1;
                    anyDel = true;
                    continue;
                }
                if (cnt >= low) continue;
                // Interior = all 26 neighbours hold liquid (or are solid / a closed wall): reseeding near the
                // surface would bump it.
                bool interior = true;
                for (int dz = -1; dz <= 1 && interior; ++dz)
                    for (int dy = -1; dy <= 1 && interior; ++dy)
                        for (int dx = -1; dx <= 1 && interior; ++dx) {
                            const int q[3] = {x + dx, y + dy, z + dz};
                            bool outside = false;
                            for (int a = 0; a < 3; ++a)
                                if (q[a] < 0 || q[a] >= s.n[a]) {
                                    outside = true;
                                    if (!s.wall[2 * a + (q[a] < 0 ? 0 : 1)]) interior = false;
                                }
                            if (outside) continue;
                            const size_t cn = s.cell(q[0], q[1], q[2]);
                            if (!s.solidCell[cn] && count(cn) == 0) interior = false;
                        }
                if (!interior) continue;
                float meanAge = 0;
                for (int j = s.cellStart[c]; j < s.cellStart[c + 1]; ++j) meanAge += s.age[(size_t)j];
                meanAge /= (float)cnt;
                for (int k = cnt; k < low; ++k) {
                    if ((int)(s.P.size() + addP.size()) >= maxParticles) break;
                    const uint32_t hs = hash4(x, y, z, frame * 64 + k, s.seed ^ 0x5eed5eedu);
                    const Vec3 j(hashToFloat(hs), hashToFloat(hashU32(hs ^ 0x68e31da4u)), hashToFloat(hashU32(hs ^ 0xb5297a4du)));
                    const Vec3 pos = s.bmin + (Vec3((float)x, (float)y, (float)z) + Vec3(0.1f) + j * 0.8f) * s.h;
                    if (s.solidPhi(pos) < 0.5f * s.pscale) continue;
                    addP.push_back(pos);
                    addV.push_back(s.velocityAt(s.u, pos));
                    addAge.push_back(meanAge);
                }
            }
    if (anyDel) removeParticles(s, del);
    for (size_t k = 0; k < addP.size(); ++k) addParticle(s, addP[k], addV[k], addAge[k]);
}

// Random point inside the source (deterministic in the emission counter); false if none was found.
bool sampleSource(const LiquidState& s, uint32_t index, Vec3& out, Vec3& vel) {
    const Source& src = s.source;
    if (src.kind == Shape::Points) {
        if (src.pts.empty()) return false;
        const size_t k = (size_t)(hashU32(index ^ s.seed * 0x9e3779b9u) % (uint32_t)src.pts.size());
        const Vec3 j(rand01(index, s.seed, 11) - 0.5f, rand01(index, s.seed, 12) - 0.5f, rand01(index, s.seed, 13) - 0.5f);
        out = src.pts[k] + j * s.spacing;
        vel = src.ptv[k];
        return s.solidPhi(out) > 0 && out.x > s.bmin.x && out.y > s.bmin.y && out.z > s.bmin.z && out.x < s.bmax.x && out.y < s.bmax.y && out.z < s.bmax.z;
    }
    BBox b = src.box;
    for (int a = 0; a < 3; ++a) {
        b.min[a] = std::max(b.min[a], s.bmin[a]);
        b.max[a] = std::min(b.max[a], s.bmax[a]);
    }
    if (!b.valid()) return false;
    for (uint32_t t = 0; t < 32; ++t) {
        const Vec3 r(rand01(index * 32 + t, s.seed, 21), rand01(index * 32 + t, s.seed, 22), rand01(index * 32 + t, s.seed, 23));
        const Vec3 p = b.min + (b.max - b.min) * r;
        if (src.inside(p) && s.solidPhi(p) > 0.5f * s.pscale) {
            out = p;
            vel = Vec3(0);
            return true;
        }
    }
    return false;
}

// Builds the emission source from the emitter input (frame `frame`) or the built-in shape.
void buildSource(CookContext& ctx, LiquidState& s, const EvalParams& p, double frame) {
    Source& src = s.source;
    src = Source();
    if (ctx.hasInput(0)) {
        GeometryPtr g = ctx.geoAt(0, frame);
        if (!g) return;
        if (g->triangleCount() > 0) {
            const liquid::TriMesh mesh = liquid::trianglesOf(*g);
            BBox b;
            for (const auto& t : mesh.t)
                for (int k = 0; k < 3; ++k) b.expand(mesh.v[(size_t)t[k]]);
            if (!b.valid()) return;
            Vec3 lo = vmax(b.min, s.bmin) - Vec3(s.h), hi = vmin(b.max, s.bmax) + Vec3(s.h);
            if (lo.x >= hi.x || lo.y >= hi.y || lo.z >= hi.z) { src.kind = Shape::MeshSdf; src.box = b; src.sdf = nullptr; return; }
            float voxel = 0.5f * s.h;
            const Vec3 ext = hi - lo;
            while ((double)std::ceil(ext.x / voxel) * std::ceil(ext.y / voxel) * std::ceil(ext.z / voxel) > 8e6) voxel *= 1.25f;
            src.sdf = liquid::cubicGridVoxel(lo, hi, voxel, 1);
            if (!liquid::meshToDistance(mesh, *src.sdf, liquid::DistanceMode::Signed, 4.0f * s.h, [&]() { return ctx.cancelled(); })) ctx.fail("cancelled");
            src.kind = Shape::MeshSdf;
            src.box = b;
        } else {
            src.kind = Shape::Points;
            const Attribute* va = g->points.find("v");
            if (va && (va->type != AttribType::Float || va->tupleSize < 3)) va = nullptr;
            for (size_t i = 0; i < g->pointCount(); ++i) {
                const Vec3 q = g->P(i);
                if (!std::isfinite(q.x) || !std::isfinite(q.y) || !std::isfinite(q.z)) continue;
                src.pts.push_back(q);
                src.ptv.push_back(va ? va->getVec3(i) : Vec3(0));
                src.box.expand(q);
            }
        }
        return;
    }
    const int shape = p.menu("source_shape");
    if (shape == 0) return;
    src.kind = shape == 1 ? Shape::Sphere : shape == 2 ? Shape::Box : Shape::Cylinder;
    src.c = p.v3("source_center");
    src.half = vmax(p.v3("source_size") * 0.5f, Vec3(1e-6f));
    for (int a = 0; a < 3; ++a)
        if (!std::isfinite(src.c[a]) || !std::isfinite(src.half[a])) { src.kind = Shape::None; return; }
    src.box.expand(src.c - src.half);
    src.box.expand(src.c + src.half);
}

void initialFill(CookContext& ctx, LiquidState& s, Vec3 v0, int maxParticles) {
    const Source& src = s.source;
    if (src.kind == Shape::None) return;
    if (src.kind == Shape::Points) {
        for (size_t k = 0; k < src.pts.size(); ++k) {
            const Vec3 q = src.pts[k];
            if (q.x <= s.bmin.x || q.y <= s.bmin.y || q.z <= s.bmin.z || q.x >= s.bmax.x || q.y >= s.bmax.y || q.z >= s.bmax.z) continue;
            if (s.solidPhi(q) <= 0) continue;
            if ((int)s.P.size() >= maxParticles)
                ctx.fail("the emitter has more points than max_particles (" + std::to_string(maxParticles) + "); raise max_particles or use fewer points");
            addParticle(s, q, v0 + src.ptv[k]);
        }
        return;
    }
    if (src.kind == Shape::MeshSdf && !src.sdf) return;
    const int m = (int)std::lround(std::cbrt((double)s.ppc));
    const bool strat = m * m * m == s.ppc;
    int c0[3], c1[3];
    for (int a = 0; a < 3; ++a) {
        c0[a] = clampT((int)std::floor((src.box.min[a] - s.bmin[a]) / s.h), 0, s.n[a] - 1);
        c1[a] = clampT((int)std::floor((src.box.max[a] - s.bmin[a]) / s.h), 0, s.n[a] - 1);
    }
    for (int z = c0[2]; z <= c1[2]; ++z) {
        if (ctx.cancelled()) ctx.fail("cancelled");
        for (int y = c0[1]; y <= c1[1]; ++y)
            for (int x = c0[0]; x <= c1[0]; ++x) {
                if (s.solidCell[s.cell(x, y, z)]) continue;
                for (int k = 0; k < s.ppc; ++k) {
                    const uint32_t hs = hash4(x, y, z, k, s.seed);
                    const Vec3 j(hashToFloat(hs), hashToFloat(hashU32(hs ^ 0x68e31da4u)), hashToFloat(hashU32(hs ^ 0xb5297a4du)));
                    Vec3 local;
                    if (strat) {
                        const int sx = k % m, sy = (k / m) % m, sz = k / (m * m);
                        local = (Vec3((float)sx, (float)sy, (float)sz) + Vec3(0.5f) + (j - Vec3(0.5f)) * 0.3f) / (float)m;
                    } else {
                        local = j;
                    }
                    const Vec3 pos = s.bmin + (Vec3((float)x, (float)y, (float)z) + local) * s.h;
                    if (!src.inside(pos) || s.solidPhi(pos) < 0.5f * s.pscale) continue;
                    if ((int)s.P.size() >= maxParticles)
                        ctx.fail("the initial fill needs more than max_particles (" + std::to_string(maxParticles) +
                                 ") particles; raise max_particles, or lower particles_per_cell or resolution");
                    addParticle(s, pos, v0);
                }
            }
    }
}

struct Config {
    int n[3];
    float h;
    Vec3 bmin, bmax;
};

Config domainConfig(CookContext& ctx) {
    const Vec3 size = ctx.v3("size"), centre = ctx.v3("center");
    for (int a = 0; a < 3; ++a) {
        if (!std::isfinite(size[a]) || size[a] <= 0)
            ctx.fail("size must be > 0 on every axis (got " + std::to_string(size.x) + ", " + std::to_string(size.y) + ", " + std::to_string(size.z) + "); set the domain size in metres");
        if (size[a] > 1e4f) ctx.fail("size is larger than 10 km on an axis; use metres (e.g. 2,2,2)");
        if (!std::isfinite(centre[a])) ctx.fail("center is not finite");
    }
    const int res = clampT(ctx.i("resolution"), 4, 256);
    const float longest = std::max(size.x, std::max(size.y, size.z));
    Config c;
    c.h = longest / (float)res;
    size_t cells = 1;
    for (int a = 0; a < 3; ++a) {
        c.n[a] = std::max(1, (int)std::lround(size[a] / c.h));
        cells *= (size_t)c.n[a];
    }
    if (cells > kMaxCells)
        ctx.fail("the domain has " + std::to_string(cells) + " cells (" + std::to_string(c.n[0]) + " x " + std::to_string(c.n[1]) + " x " + std::to_string(c.n[2]) +
                 ", limit " + std::to_string(kMaxCells) + "); lower resolution or make the domain less elongated");
    const Vec3 half(c.n[0] * c.h * 0.5f, c.n[1] * c.h * 0.5f, c.n[2] * c.h * 0.5f);
    c.bmin = centre - half;
    c.bmax = centre + half;
    return c;
}

void initState(CookContext& ctx, LiquidState& s, const Config& cfg, int startFrame) {
    const EvalParams p = ctx.paramsAt(startFrame);
    for (int a = 0; a < 3; ++a) s.n[a] = cfg.n[a];
    s.nc = (size_t)s.n[0] * s.n[1] * s.n[2];
    s.h = cfg.h;
    s.bmin = cfg.bmin;
    s.bmax = cfg.bmax;
    const char* wallNames[6] = {"wall_xmin", "wall_xmax", "wall_ymin", "wall_ymax", "wall_zmin", "wall_zmax"};
    for (int k = 0; k < 6; ++k) s.wall[k] = p.b(wallNames[k]);
    s.ground = p.b("ground");
    s.groundY = p.f("ground_y");
    if (!std::isfinite(s.groundY)) s.ground = false;
    s.ppc = clampT(p.i("particles_per_cell"), 1, 27);
    s.spacing = s.h / (float)std::cbrt((double)s.ppc);
    s.pscale = 0.5f * s.spacing;
    s.seed = (uint32_t)p.i("seed");
    const int maxParticles = clampT(p.i("max_particles"), 0, 5000000);

    // collider SDF (static, from the start frame), voxel h/2 over the domain
    if (ctx.hasInput(1)) {
        GeometryPtr cg = ctx.geoAt(1, startFrame);
        const liquid::TriMesh mesh = cg ? liquid::trianglesOf(*cg) : liquid::TriMesh();
        if (mesh.empty()) {
            s.notes.push_back("collider input has no triangles: it is ignored");
        } else {
            float voxel = 0.5f * s.h;
            const Vec3 ext = s.bmax - s.bmin + Vec3(4 * s.h);
            while ((double)std::ceil(ext.x / voxel) * std::ceil(ext.y / voxel) * std::ceil(ext.z / voxel) > 8e6) voxel *= 1.25f;
            s.collider = liquid::cubicGridVoxel(s.bmin - Vec3(2 * s.h), s.bmax + Vec3(2 * s.h), voxel, 1);
            if (!liquid::meshToDistance(mesh, *s.collider, liquid::DistanceMode::Signed, 0, [&]() { return ctx.cancelled(); })) ctx.fail("cancelled");
        }
    }
    s.solidCell.assign(s.nc, 0);
    for (size_t c = 0; c < s.nc; ++c) {
        const Vec3 q = s.cellCentre(c);
        float d = 1e30f;
        if (s.ground) d = std::min(d, q.y - s.groundY);
        if (s.collider) d = std::min(d, s.collider->sampleScalar(q));
        s.solidCell[c] = d < 0;
    }
    for (int a = 0; a < 3; ++a) {
        s.faceSolid[a].assign(s.faceCount(a), 0);
        s.u[a].assign(s.faceCount(a), 0.0f);
        for (int z = 0; z < s.fd(a, 2); ++z)
            for (int y = 0; y < s.fd(a, 1); ++y)
                for (int x = 0; x < s.fd(a, 0); ++x) {
                    int c[3] = {x, y, z};
                    const size_t f = s.face(a, x, y, z);
                    if (c[a] == 0) { s.faceSolid[a][f] = s.wall[2 * a]; continue; }
                    if (c[a] == s.n[a]) { s.faceSolid[a][f] = s.wall[2 * a + 1]; continue; }
                    const size_t c1 = s.cell(c[0], c[1], c[2]);
                    c[a] -= 1;
                    const size_t c0 = s.cell(c[0], c[1], c[2]);
                    s.faceSolid[a][f] = s.solidCell[c0] || s.solidCell[c1];
                }
    }

    buildSource(ctx, s, p, startFrame);
    s.sourceAnimated = ctx.hasInput(0) && ctx.inputTimeDependent(0);
    const bool hasSource = s.source.kind != Shape::None;
    if (!hasSource) s.notes.push_back(ctx.hasInput(0) ? "emitter is empty: no particles are created" : "source_shape is none and no emitter is connected: no particles are created");
    bool overlaps = false;
    if (hasSource && s.source.box.valid()) {
        overlaps = true;
        for (int a = 0; a < 3; ++a) overlaps = overlaps && s.source.box.max[a] > s.bmin[a] && s.source.box.min[a] < s.bmax[a];
        if (!overlaps) s.notes.push_back("the source lies outside the simulation domain: no particles are created (move source_center / the emitter into the domain, or move the domain)");
    } else if (hasSource && s.source.kind == Shape::Points) {
        s.notes.push_back("emitter has no points: no particles are created");
    }
    if (p.b("initial_fill") && overlaps) initialFill(ctx, s, p.v3("initial_velocity"), maxParticles);
    if (hasSource && overlaps && p.b("initial_fill") && s.P.empty() && p.f("emit_rate") <= 0)
        s.notes.push_back("the source did not produce any particle (it may be inside a solid or thinner than a cell)");
    sortParticles(s);
}

void stepFrame(CookContext& ctx, LiquidState& s, int frame) {
    const EvalParams p = ctx.paramsAt(frame);
    const double fps = ctx.fps() > 0 ? ctx.fps() : 30.0;
    const float dtFrame = (float)(clampT(p.f("time_scale"), 0.0f, 10.0f) / fps);
    if (dtFrame <= 0) return;
    StepParams sp;
    sp.gravity = p.v3("gravity");
    for (int a = 0; a < 3; ++a)
        if (!std::isfinite(sp.gravity[a])) sp.gravity[a] = 0;
    sp.flip = saturate(p.f("flip_ratio"));
    sp.viscosity = clampT(p.f("viscosity"), 0.0f, 10.0f);
    sp.friction = saturate(p.f("friction"));
    sp.tolerance = clampT(p.f("pressure_tolerance"), 1e-8f, 0.1f);
    sp.maxIterations = clampT(p.i("pressure_iterations"), 1, 5000);
    const int minSub = clampT(p.i("substeps"), 1, kMaxSubsteps);
    const float cfl = clampT(p.f("cfl"), 0.1f, 10.0f);
    const int maxParticles = clampT(p.i("max_particles"), 0, 5000000);
    const float emitRate = std::max(0.0f, p.f("emit_rate"));
    const bool emitting = emitRate > 0 && frame >= p.f("emit_start") && frame <= p.f("emit_end") && s.source.kind != Shape::None;
    const Vec3 emitVel = p.v3("emit_velocity");
    if (emitting && s.sourceAnimated) buildSource(ctx, s, p, frame);
    const double particleVolume = (double)s.h * s.h * s.h / s.ppc;

    float remaining = dtFrame;
    int sub = 0;
    while (remaining > 1e-7f * dtFrame && sub < kMaxSubsteps) {
        if (ctx.cancelled()) ctx.fail("cancelled");
        float vmax = 0;
        for (const Vec3& v : s.V) vmax = std::max(vmax, length2(v));
        vmax = std::sqrt(vmax) + length(sp.gravity) * dtFrame / (float)minSub;
        float dt = std::min(dtFrame / (float)minSub, remaining);
        if (vmax > 0) dt = std::min(dt, cfl * s.h / vmax);
        dt = std::max(dt, dtFrame / (float)kMaxSubsteps);
        if (sub == kMaxSubsteps - 1 || dt > remaining) dt = remaining;
        if (emitting) {
            s.emitCarry += emitRate * dt / particleVolume;
            const int k = (int)std::floor(s.emitCarry);
            s.emitCarry -= k;
            for (int j = 0; j < k; ++j) {
                if ((int)s.P.size() >= maxParticles) { s.capHit = true; break; }
                Vec3 pos, pv;
                if (sampleSource(s, s.emitCounter++, pos, pv)) addParticle(s, pos, emitVel + pv);
            }
        }
        substep(ctx, s, dt, sp);
        remaining -= dt;
        ++sub;
    }
    separateParticles(s, clampT(p.f("separation"), 0.0f, 1.0f));
    if (p.b("reseed")) reseed(s, maxParticles, frame);
    sortParticles(s);
    s.simTime += dtFrame;
}

void cookLiquid(CookContext& ctx) {
    const Config cfg = domainConfig(ctx);
    const int startFrame = (int)std::lround(clampT(ctx.f("start_frame"), -1e6f, 1e6f));
    const LiquidState& s = simulate<LiquidState>(
        ctx, startFrame, [&](LiquidState& st) { initState(ctx, st, cfg, startFrame); }, [&](LiquidState& st, int frame) { stepFrame(ctx, st, frame); });
    for (const std::string& n : s.notes) ctx.warn(n);
    if (s.capHit) ctx.warn("max_particles (" + std::to_string(ctx.i("max_particles")) + ") reached: emission stopped; raise max_particles or lower emit_rate");

    // particles
    auto g = std::make_shared<Geometry>();
    const size_t np = s.P.size();
    g->addPoints(np);
    Attribute& v = g->points.addFloat("v", 3);
    Attribute& id = g->points.addInt("id");
    Attribute& age = g->points.addFloat("age");
    Attribute& ps = g->points.addFloat("pscale", 1, s.pscale);
    for (size_t i = 0; i < np; ++i) {
        g->setP(i, s.P[i]);
        v.setVec3(i, s.V[i]);
        id.i[i] = s.id[i];
        age.f[i] = s.age[i];
        ps.f[i] = s.pscale;
    }
    g->detail.addFloat("liquid_cell_size", 1, s.h).f[0] = s.h;
    ctx.setOutput(0, g);

    // velocity (cell centres)
    auto vel = std::make_shared<Volume>(s.n[0], s.n[1], s.n[2], 3, s.bmin, s.bmax);
    vel->name = "vel";
    parallelFor(0, s.n[2], 1, [&](int64_t z0, int64_t z1) {
        for (int z = (int)z0; z < (int)z1; ++z)
            for (int y = 0; y < s.n[1]; ++y)
                for (int x = 0; x < s.n[0]; ++x) {
                    const Vec3 c((0.5f * (s.u[0][s.face(0, x, y, z)] + s.u[0][s.face(0, x + 1, y, z)])),
                                 (0.5f * (s.u[1][s.face(1, x, y, z)] + s.u[1][s.face(1, x, y + 1, z)])),
                                 (0.5f * (s.u[2][s.face(2, x, y, z)] + s.u[2][s.face(2, x, y, z + 1)])));
                    vel->setVector(x, y, z, c);
                }
    });
    ctx.setOutput(1, vel);

    // surface: union of spheres (radius = particle spacing), deepened inside by a BFS distance
    auto surf = std::make_shared<Volume>(s.n[0], s.n[1], s.n[2], 1, s.bmin, s.bmax);
    const int nx = s.n[0], ny = s.n[1], nz = s.n[2];
    const float rsurf = s.spacing, far = 3.0f * s.h;
    std::vector<float>& phi = surf->data;
    std::fill(phi.begin(), phi.end(), far);
    if (np > 0 && (int)s.cellStart.size() == (int)s.nc + 1) {
        parallelFor(0, nz, 1, [&](int64_t z0, int64_t z1) {
            for (int z = (int)z0; z < (int)z1; ++z)
                for (int y = 0; y < ny; ++y)
                    for (int x = 0; x < nx; ++x) {
                        const Vec3 cc = s.cellCentre(s.cell(x, y, z));
                        float best = far;
                        for (int zz = std::max(0, z - 1); zz <= std::min(nz - 1, z + 1); ++zz)
                            for (int yy = std::max(0, y - 1); yy <= std::min(ny - 1, y + 1); ++yy)
                                for (int xx = std::max(0, x - 1); xx <= std::min(nx - 1, x + 1); ++xx) {
                                    const size_t c = s.cell(xx, yy, zz);
                                    for (int j = s.cellStart[c]; j < s.cellStart[c + 1]; ++j) best = std::min(best, length(cc - s.P[(size_t)j]) - rsurf);
                                }
                        phi[s.cell(x, y, z)] = best;
                    }
        });
        // inside: distance (in cells) to the nearest outside cell, 6-connected layers
        std::vector<int> layer(s.nc, 0);
        std::vector<size_t> front;
        for (size_t c = 0; c < s.nc; ++c)
            if (phi[c] >= 0) front.push_back(c);
        int L = 0;
        std::vector<uint8_t> seen(s.nc, 0);
        for (size_t c : front) seen[c] = 1;
        while (!front.empty() && L < 32) {
            ++L;
            std::vector<size_t> nextFront;
            for (size_t c : front) {
                const int x = (int)(c % nx), y = (int)((c / nx) % ny), z = (int)(c / ((size_t)nx * ny));
                const int nb[6][3] = {{x - 1, y, z}, {x + 1, y, z}, {x, y - 1, z}, {x, y + 1, z}, {x, y, z - 1}, {x, y, z + 1}};
                for (const auto& q : nb) {
                    if (q[0] < 0 || q[1] < 0 || q[2] < 0 || q[0] >= nx || q[1] >= ny || q[2] >= nz) continue;
                    const size_t cn = s.cell(q[0], q[1], q[2]);
                    if (seen[cn]) continue;
                    seen[cn] = 1;
                    layer[cn] = L;
                    nextFront.push_back(cn);
                }
            }
            front.swap(nextFront);
        }
        for (size_t c = 0; c < s.nc; ++c)
            if (phi[c] < 0 && layer[c] >= 2) phi[c] = std::min(phi[c], -(float)(layer[c] - 1) * s.h);
    }
    if (ctx.menuIs("surface_volume", "density")) {
        for (float& d : phi) d = saturate(0.5f - d / s.h);
        surf->name = "density";
    } else {
        surf->name = "surface";
    }
    ctx.setOutput(2, surf);
}

NodeTypeDef makeLiquid() {
    NodeTypeDef d;
    d.name = "sim.liquid";
    d.label = "Liquid (FLIP)";
    d.category = "Simulation";
    d.description =
        "3D FLIP liquid simulation: particles on a staggered grid with a ghost-fluid free surface, pressure projection "
        "(MIC(0)-preconditioned conjugate gradients), collisions with the domain walls (each side open or closed), a ground "
        "plane and a collider mesh (signed distance field), CFL substeps and particle reseeding. Sources: a closed emitter "
        "mesh (filled), emitter points or a built-in shape, plus continuous emission for pours and jets. Outputs particles "
        "(P v pscale id age), the velocity grid and a liquid surface volume; mesh with geo.particlesurface, bake with out.vat (fluid).";
    d.inputs = {geoIn("emitter", true), geoIn("collider", true)};
    d.inputs[0].help = "Closed mesh filled with liquid, or points used as particles (their v adds to the initial velocity). Replaces source_shape.";
    d.inputs[1].help = "Static collider mesh (closed triangle mesh, read at start_frame) converted to a signed distance field.";
    d.outputs = {geoOut("particles"), volumeOut("velocity"), volumeOut("surface")};
    d.params = {
        P::Int("resolution", 64).hardRange(4, 256).tip("Cells along the longest domain axis (cubic cells; at most 4 million cells in total)."),
        P::Vec3("size", 2, 2, 2).range(0.1, 20).tip("Domain size in metres."),
        P::Vec3("center", 0, 1, 0).range(-10, 10).tip("Domain centre in metres."),
        P::Bool("wall_xmin", true).tip("Closed wall at the -X side of the domain (off = open: liquid leaves and is deleted)."),
        P::Bool("wall_xmax", true).tip("Closed wall at the +X side of the domain."),
        P::Bool("wall_ymin", true).tip("Closed floor at the bottom of the domain."),
        P::Bool("wall_ymax", false).tip("Closed ceiling at the top of the domain (default open)."),
        P::Bool("wall_zmin", true).tip("Closed wall at the -Z side of the domain."),
        P::Bool("wall_zmax", true).tip("Closed wall at the +Z side of the domain."),
        P::Bool("ground", false).tip("Add a solid ground plane at ground_y (everything below is solid)."),
        P::Float("ground_y", 0).range(-5, 5).tip("Height of the ground plane (metres)."),
        P::Menu("source_shape", {"none", "sphere", "box", "cylinder"}, 1).tip("Built-in source when no emitter is connected (ellipsoid, box or Y-axis cylinder filling source_size)."),
        P::Vec3("source_center", 0, 1.2, 0).range(-10, 10).tip("Centre of the built-in source (metres)."),
        P::Vec3("source_size", 0.6, 0.6, 0.6).range(0, 10).tip("Outer size of the built-in source (metres)."),
        P::Bool("initial_fill", true).tip("Fill the source with liquid at start_frame."),
        P::Vec3("initial_velocity", 0, 0, 0).range(-20, 20).tip("Velocity of the initial liquid (m/s)."),
        P::Float("emit_rate", 0).range(0, 2).minHard(0).tip("Continuous emission from the source in cubic metres per second (0 = off). Pours and jets."),
        P::Float("emit_start", 0).range(0, 240).tip("First frame of continuous emission."),
        P::Float("emit_end", 30).range(0, 240).tip("Last frame of continuous emission."),
        P::Vec3("emit_velocity", 0, 0, 0).range(-20, 20).tip("Velocity of newly emitted liquid (m/s)."),
        P::Int("particles_per_cell", 8).hardRange(1, 27).tip("Particles seeded per cell (8 = 2x2x2). More = smoother surface, slower."),
        P::Int("max_particles", 2000000).hardRange(0, 5000000).tip("Particle budget: the initial fill fails above it, continuous emission stops with a warning."),
        P::Int("seed", 0).range(0, 1000).tip("Random seed for particle jitter and emission."),
        P::Vec3("gravity", 0, -9.81, 0).range(-20, 20).tip("Gravity acceleration (m/s^2)."),
        P::Float("flip_ratio", 0.95).hardRange(0, 1).tip("FLIP / PIC blend: 1 = pure FLIP (lively, noisy), 0 = PIC (smooth, viscous looking)."),
        P::Float("viscosity", 0).range(0, 1).minHard(0).tip("Kinematic viscosity (m^2/s), solved implicitly; 0 = water-like, 0.1+ = honey-like."),
        P::Float("friction", 0.1).hardRange(0, 1).tip("Tangential velocity removed at solid contacts per substep: 0 = slippery, 1 = sticky."),
        P::Float("separation", 0.5).hardRange(0, 1).tip("Position correction pushing too-close particles apart once per frame (prevents clumping and volume loss)."),
        P::Bool("reseed", true).tip("Refill interior cells that have too few particles and thin out crowded cells once per frame."),
        P::Float("start_frame", 0).range(0, 100).tip("Frame at which the simulation starts (initial state at and before this frame)."),
        P::Int("substeps", 1).hardRange(1, 32).tip("Minimum solver steps per frame; more are added by the CFL condition."),
        P::Float("cfl", 1.5).hardRange(0.1, 10).tip("Largest distance (in cells) a particle may move per substep; smaller = more substeps, more accurate."),
        P::Float("time_scale", 1).hardRange(0, 10).tip("Simulated seconds per real second (slow motion < 1)."),
        P::Float("pressure_tolerance", 0.0001).hardRange(1e-8, 0.1).tip("Relative residual at which the pressure solver stops."),
        P::Int("pressure_iterations", 300).hardRange(1, 5000).tip("Maximum conjugate-gradient iterations per pressure solve."),
        P::Menu("surface_volume", {"sdf", "density"}, 0).tip("Surface output: signed distance (negative inside, metres) or 0-1 density."),
    };
    d.time = TimeBehavior::Dependent;
    d.cook = cookLiquid;
    return d;
}
VFX_REGISTER_NODE(makeLiquid);

} // namespace
} // namespace vfx

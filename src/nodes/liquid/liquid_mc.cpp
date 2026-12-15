// Marching cubes with face-consistent contour tracing, and Taubin mesh smoothing.
// Spec: docs/spec/20-liquids.md §3 (geo.isosurface).
//
// Every cube face draws its iso-contour segments from the face's own four samples (ambiguous faces use
// the asymptotic decider), so the two cubes sharing a face always agree: the segments of one cube form
// closed loops on its surface, each loop becomes a triangle fan, and the result is a watertight,
// consistently oriented 2-manifold (vertices are shared per lattice edge).
#include "nodes/liquid/liquid_common.h"

#include "core/parallel.h"

#include <algorithm>
#include <cmath>
#include <unordered_map>

namespace vfx::liquid {
namespace {

struct FaceDef {
    int corner[4]; // CCW seen from outside the cube
};
struct CubeTables {
    FaceDef face[6];
    int edgeOf[8][8]; // local edge index (0..11) between two corners, -1 if not an edge
    int edgeAxis[12], edgeBase[12];
    int edgeFaces[12] = {}; // bit f set when the edge lies on face f
    CubeTables() {
        for (auto& r : edgeOf)
            for (int& e : r) e = -1;
        int count = 0;
        for (int a = 0; a < 3; ++a)
            for (int c = 0; c < 8; ++c) {
                if (c & (1 << a)) continue;
                const int d = c | (1 << a);
                edgeOf[c][d] = edgeOf[d][c] = count;
                edgeAxis[count] = a;
                edgeBase[count] = c;
                ++count;
            }
        int f = 0;
        for (int a = 0; a < 3; ++a) {
            const int b = (a + 1) % 3, c = (a + 2) % 3;
            for (int side = 0; side < 2; ++side) {
                // (b, c) square CCW about +a: (0,0) (1,0) (1,1) (0,1); reversed for the -a side.
                const int sq[4][2] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
                for (int m = 0; m < 4; ++m) {
                    const int k = side == 1 ? m : (4 - m) % 4;
                    face[f].corner[m] = (side << a) | (sq[k][0] << b) | (sq[k][1] << c);
                }
                ++f;
            }
        }
        for (int e = 0; e < 12; ++e)
            for (int f2 = 0; f2 < 6; ++f2) {
                int hits = 0;
                for (int m = 0; m < 4; ++m) {
                    const int c = face[f2].corner[m];
                    if (c == edgeBase[e] || c == (edgeBase[e] | (1 << edgeAxis[e]))) ++hits;
                }
                if (hits == 2) edgeFaces[e] |= 1 << f2;
            }
    }
};
const CubeTables& tables() {
    static const CubeTables t;
    return t;
}

} // namespace

bool isosurface(const Volume& vol, const IsoOptions& opt, Geometry& out, const std::function<bool()>& cancelled) {
    out = Geometry();
    if (vol.empty()) return true;
    const int n[3] = {vol.nx, vol.ny, vol.nz};
    const int pad = opt.closeBoundary ? 1 : 0;
    const int L[3] = {n[0] + 2, n[1] + 2, n[2] + 2}; // padded lattice (always allocated with a 1-node border)
    const Vec3 cs = vol.cellSize();
    const int comps = vol.components;
    auto value = [&](int x, int y, int z) { return vol.data[vol.index(x, y, z)]; };
    auto inRange = [&](int x, int y, int z) { return x >= 0 && y >= 0 && z >= 0 && x < n[0] && y < n[1] && z < n[2]; };
    auto isInside = [&](float v) { return opt.insideAbove ? v > opt.iso : v < opt.iso; };
    auto node = [&](int x, int y, int z) { return ((size_t)(z + 1) * L[1] + (size_t)(y + 1)) * L[0] + (size_t)(x + 1); };
    (void)comps;

    // Inside flags of the padded lattice (border nodes are outside).
    std::vector<uint8_t> ins((size_t)L[0] * L[1] * L[2], 0);
    parallelFor(0, n[2], 1, [&](int64_t z0, int64_t z1) {
        for (int z = (int)z0; z < (int)z1; ++z)
            for (int y = 0; y < n[1]; ++y)
                for (int x = 0; x < n[0]; ++x) {
                    const float v = value(x, y, z);
                    ins[node(x, y, z)] = std::isfinite(v) && isInside(v) ? 1 : 0;
                }
    });

    const CubeTables& T = tables();
    const int lo = -pad;
    const int hi[3] = {n[0] - 2 + pad, n[1] - 2 + pad, n[2] - 2 + pad}; // last cube origin per axis
    if (hi[0] < lo || hi[1] < lo || hi[2] < lo) return true;
    const int layers = hi[2] - lo + 1;

    // Per cube layer: loops as global lattice-edge ids (node(base) * 3 + axis), -1 terminates a loop.
    std::vector<std::vector<int64_t>> loops((size_t)layers);
    bool stopped = false;
    parallelFor(0, layers, 1, [&](int64_t l0, int64_t l1) {
        for (int64_t l = l0; l < l1; ++l) {
            if (cancelled && cancelled()) { stopped = true; return; }
            const int z = lo + (int)l;
            std::vector<int64_t>& outLoops = loops[(size_t)l];
            for (int y = lo; y <= hi[1]; ++y)
                for (int x = lo; x <= hi[0]; ++x) {
                    uint8_t c[8];
                    int count = 0;
                    for (int k = 0; k < 8; ++k) {
                        c[k] = ins[node(x + (k & 1), y + ((k >> 1) & 1), z + ((k >> 2) & 1))];
                        count += c[k];
                    }
                    if (count == 0 || count == 8) continue;
                    int next[12];
                    for (int& e : next) e = -1;
                    for (int f = 0; f < 6; ++f) {
                        const int* q = T.face[f].corner;
                        const uint8_t s[4] = {c[q[0]], c[q[1]], c[q[2]], c[q[3]]};
                        int e[4];
                        for (int m = 0; m < 4; ++m) e[m] = T.edgeOf[q[m]][q[(m + 1) % 4]];
                        const int crossings = (s[0] != s[1]) + (s[1] != s[2]) + (s[2] != s[3]) + (s[3] != s[0]);
                        if (crossings == 0) continue;
                        if (crossings == 2) {
                            int entry = -1, exit = -1;
                            for (int m = 0; m < 4; ++m) {
                                const int m1 = (m + 1) % 4;
                                if (!s[m] && s[m1]) entry = e[m];
                                if (s[m] && !s[m1]) exit = e[m];
                            }
                            next[entry] = exit;
                            continue;
                        }
                        // Ambiguous face: does the inside connect across the face (asymptotic decider)?
                        float v[4];
                        for (int m = 0; m < 4; ++m) {
                            const int k = q[m];
                            v[m] = value(x + (k & 1), y + ((k >> 1) & 1), z + ((k >> 2) & 1)); // all in range (pads never alternate)
                        }
                        // Written per diagonal pair so that the neighbouring cube (which lists the corners
                        // in another order) computes exactly the same value.
                        const float den = (v[0] + v[2]) - (v[1] + v[3]);
                        const float saddle = std::abs(den) > 1e-30f ? (v[0] * v[2] - v[1] * v[3]) / den : 0.25f * ((v[0] + v[2]) + (v[1] + v[3]));
                        const bool connected = isInside(saddle);
                        for (int m = 0; m < 4; ++m) {
                            const int prev = (m + 3) % 4;
                            if (connected ? !s[m] : s[m]) {
                                // cut off corner m: crossing edges e[prev] (before m) and e[m] (after m)
                                if (s[m]) next[e[prev]] = e[m];  // inside corner: entry e[prev] -> exit e[m]
                                else next[e[m]] = e[prev];       // outside corner: entry e[m] -> exit e[prev]
                            }
                        }
                    }
                    bool used[12] = {};
                    for (int s0 = 0; s0 < 12; ++s0) {
                        if (next[s0] < 0 || used[s0]) continue;
                        int e = s0, m = 0;
                        int local[12];
                        do {
                            used[e] = true;
                            local[m++] = e;
                            e = next[e];
                        } while (e >= 0 && e != s0 && !used[e] && m < 12);
                        // Fan apex whose diagonals never lie on a cube face (such a diagonal could also
                        // appear in the neighbouring cube and make the edge non-manifold); else a centre vertex.
                        int apex = -1;
                        for (int k = 0; k < m && apex < 0; ++k) {
                            bool ok = true;
                            for (int j = 2; j + 1 < m && ok; ++j) ok = (T.edgeFaces[local[k]] & T.edgeFaces[local[(k + j) % m]]) == 0;
                            if (ok) apex = k;
                        }
                        outLoops.push_back(-2 - (apex < 0 ? 0 : apex + 1)); // loop header: -2 = centre vertex, -3 - k = apex k
                        for (int k = 0; k < m; ++k) {
                            const int a = T.edgeAxis[local[k]], b = T.edgeBase[local[k]];
                            outLoops.push_back((int64_t)node(x + (b & 1), y + ((b >> 1) & 1), z + ((b >> 2) & 1)) * 3 + a);
                        }
                        outLoops.push_back(-1);
                    }
                }
        }
    });
    if (stopped) return false;

    // Shared vertices (first use order -> deterministic) and fan triangles.
    std::unordered_map<int64_t, int> vertexOf;
    std::vector<int> loop;
    auto lattice = [&](int64_t nodeId, int& x, int& y, int& z) {
        x = (int)(nodeId % L[0]) - 1;
        y = (int)((nodeId / L[0]) % L[1]) - 1;
        z = (int)(nodeId / ((int64_t)L[0] * L[1])) - 1;
    };
    auto latticePos = [&](int x, int y, int z) {
        return Vec3(vol.bmin.x + (x + 0.5f) * cs.x, vol.bmin.y + (y + 0.5f) * cs.y, vol.bmin.z + (z + 0.5f) * cs.z);
    };
    auto vertex = [&](int64_t eid) {
        auto it = vertexOf.find(eid);
        if (it != vertexOf.end()) return it->second;
        const int a = (int)(eid % 3);
        int x, y, z;
        lattice(eid / 3, x, y, z);
        int x1 = x, y1 = y, z1 = z;
        (a == 0 ? x1 : a == 1 ? y1 : z1) += 1;
        float t = 0.5f;
        if (inRange(x, y, z) && inRange(x1, y1, z1)) {
            const float va = value(x, y, z), vb = value(x1, y1, z1);
            t = std::abs(vb - va) > 1e-30f ? clampT((opt.iso - va) / (vb - va), 0.0f, 1.0f) : 0.5f;
            if (!std::isfinite(t)) t = 0.5f;
        }
        const int idx = out.addPoint(lerp(latticePos(x, y, z), latticePos(x1, y1, z1), t));
        vertexOf.emplace(eid, idx);
        return idx;
    };
    int64_t header = -2;
    for (const auto& layer : loops) {
        for (int64_t id : layer) {
            if (id >= 0) { loop.push_back(vertex(id)); continue; }
            if (id <= -2) { header = id; continue; }
            const size_t m = loop.size();
            if (m >= 3) {
                if (header <= -3 || m == 3) {
                    const size_t a = header <= -3 ? (size_t)(-3 - header) : 0;
                    for (size_t k = 1; k + 1 < m; ++k) out.addTriangle(loop[a], loop[(a + k) % m], loop[(a + k + 1) % m]);
                } else {
                    Vec3 c(0);
                    for (int v : loop) c += out.P((size_t)v);
                    const int ci = out.addPoint(c / (float)m);
                    for (size_t k = 0; k < m; ++k) out.addTriangle(ci, loop[k], loop[(k + 1) % m]);
                }
            }
            loop.clear();
        }
    }

    if (opt.normals == 1) {
        out.computePointNormals();
    } else if (opt.normals == 0 && out.pointCount() > 0) {
        out.computePointNormals(); // fallback where the gradient vanishes
        Attribute& N = *out.points.find("N");
        const float sgn = opt.insideAbove ? -1.0f : 1.0f;
        parallelFor(0, (int64_t)out.pointCount(), 1024, [&](int64_t b, int64_t e) {
            for (int64_t i = b; i < e; ++i) {
                const Vec3 p = out.P((size_t)i);
                Vec3 g;
                for (int a = 0; a < 3; ++a) {
                    Vec3 d(0);
                    d[a] = cs[a] * 0.5f;
                    g[a] = (vol.sampleScalar(p + d) - vol.sampleScalar(p - d)) / cs[a];
                }
                const Vec3 nrm = normalize(g * sgn);
                if (length2(nrm) > 0.5f && std::isfinite(nrm.x) && dot(nrm, N.getVec3((size_t)i)) > -0.2f) N.setVec3((size_t)i, nrm);
            }
        });
    }
    return true;
}

void taubinSmooth(Geometry& g, int iterations, float lambda, float mu) {
    const size_t np = g.pointCount();
    if (iterations <= 0 || np == 0) return;
    std::vector<int32_t> tv;
    g.triangleVertices(tv);
    std::vector<std::pair<int, int>> edges;
    edges.reserve(tv.size() * 2);
    for (size_t k = 0; k + 2 < tv.size(); k += 3)
        for (int e = 0; e < 3; ++e) {
            const int a = g.vertexPoint[(size_t)tv[k + e]], b = g.vertexPoint[(size_t)tv[k + (e + 1) % 3]];
            if (a == b) continue;
            edges.push_back({a, b});
            edges.push_back({b, a});
        }
    std::sort(edges.begin(), edges.end());
    edges.erase(std::unique(edges.begin(), edges.end()), edges.end());
    std::vector<int> start(np + 1, 0);
    for (const auto& e : edges) start[(size_t)e.first + 1]++;
    for (size_t i = 0; i < np; ++i) start[i + 1] += start[i];
    std::vector<Vec3> p(np), q(np);
    for (size_t i = 0; i < np; ++i) p[i] = g.P(i);
    auto pass = [&](float w) {
        parallelFor(0, (int64_t)np, 2048, [&](int64_t b, int64_t e) {
            for (int64_t i = b; i < e; ++i) {
                const int s = start[(size_t)i], t = start[(size_t)i + 1];
                if (t == s) { q[(size_t)i] = p[(size_t)i]; continue; }
                Vec3 avg(0);
                for (int k = s; k < t; ++k) avg += p[(size_t)edges[(size_t)k].second];
                avg /= (float)(t - s);
                q[(size_t)i] = p[(size_t)i] + (avg - p[(size_t)i]) * w;
            }
        });
        std::swap(p, q);
    };
    for (int it = 0; it < iterations; ++it) {
        pass(lambda);
        pass(mu);
    }
    for (size_t i = 0; i < np; ++i) g.setP(i, p[i]);
}

} // namespace vfx::liquid

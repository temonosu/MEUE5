// geo.voronoifracture — split the input's bounding box into closed convex Voronoi cells. Spec: docs/spec/06-nodes-geometry.md
#include "core/hash.h"
#include "core/parallel.h"
#include "nodes/geomod/geomod_util.h"

#include <algorithm>
#include <cmath>
#include <numeric>

namespace vfx {
namespace {

struct Face {
    std::vector<Vec3> pts; // CCW seen from outside
    Vec3 n;                // outward unit normal
    int inside = 0;        // 1 = interior cut face, 0 = bounding-box surface
};
using Cell = std::vector<Face>;

Vec3 abs3(Vec3 v) { return {std::abs(v.x), std::abs(v.y), std::abs(v.z)}; }

Cell boxCell(const BBox& b) {
    const Vec3 c = b.center(), h = b.size() * 0.5f;
    // Outward normal and tangents u, v with u x v = n.
    const Vec3 X(1, 0, 0), Y(0, 1, 0), Z(0, 0, 1);
    const Vec3 frames[6][3] = {{X, Y, Z}, {-X, Z, Y}, {Y, Z, X}, {-Y, X, Z}, {Z, X, Y}, {-Z, Y, X}};
    Cell cell;
    for (const auto& f : frames) {
        const Vec3 n = f[0], u = f[1] * dot(abs3(f[1]), h), v = f[2] * dot(abs3(f[2]), h);
        const Vec3 fc = c + n * dot(abs3(n), h);
        cell.push_back({{fc - u - v, fc + u - v, fc + u + v, fc - u + v}, n, 0});
    }
    return cell;
}

// Keep the part of the cell with dot(p, n) <= d; the new cap face gets outward normal n.
void clipCell(Cell& cell, Vec3 n, float d, float eps) {
    bool anyOut = false, anyIn = false;
    for (const Face& f : cell)
        for (const Vec3& p : f.pts) {
            const float s = dot(p, n) - d;
            anyOut |= s > eps;
            anyIn |= s <= eps;
        }
    if (!anyOut) return;
    if (!anyIn) { cell.clear(); return; }
    Cell out;
    std::vector<Vec3> cap;
    for (const Face& f : cell) {
        Face nf{{}, f.n, f.inside};
        const size_t c = f.pts.size();
        for (size_t k = 0; k < c; ++k) {
            const Vec3 a = f.pts[k], b = f.pts[(k + 1) % c];
            const float sa = dot(a, n) - d, sb = dot(b, n) - d;
            const bool ia = sa <= eps, ib = sb <= eps;
            if (ia) {
                nf.pts.push_back(a);
                if (std::abs(sa) <= eps) cap.push_back(a);
            }
            if (ia != ib) {
                const Vec3 q = a + (b - a) * (sa / (sa - sb));
                nf.pts.push_back(q);
                cap.push_back(q);
            }
        }
        // Drop repeated corners.
        std::vector<Vec3> clean;
        for (const Vec3& p : nf.pts)
            if (clean.empty() || length2(p - clean.back()) > eps * eps) clean.push_back(p);
        while (clean.size() > 1 && length2(clean.front() - clean.back()) <= eps * eps) clean.pop_back();
        nf.pts = std::move(clean);
        if (nf.pts.size() >= 3) out.push_back(std::move(nf));
    }
    // Cap polygon: unique cut points sorted by angle around their centroid (CCW around n).
    std::vector<Vec3> uniq;
    for (const Vec3& p : cap)
        if (std::none_of(uniq.begin(), uniq.end(), [&](const Vec3& q) { return length2(p - q) <= eps * eps; })) uniq.push_back(p);
    if (uniq.size() >= 3) {
        Vec3 c(0);
        for (const Vec3& p : uniq) c += p;
        c /= (float)uniq.size();
        Vec3 x, y, z;
        orthoFrame(n, Vec3(0, 1, 0), x, y, z);
        if (dot(cross(x, y), n) < 0) y = -y;
        std::sort(uniq.begin(), uniq.end(), [&](const Vec3& a, const Vec3& b) {
            return std::atan2(dot(a - c, y), dot(a - c, x)) < std::atan2(dot(b - c, y), dot(b - c, x));
        });
        out.push_back({uniq, n, 1});
    }
    cell = std::move(out);
}

void cookVoronoi(CookContext& ctx) {
    GeometryPtr in = ctx.geo(0);
    GeometryPtr sitesIn = ctx.geo(1); // optional
    auto g = std::make_shared<Geometry>();
    BBox bb = in->bounds();
    if (!bb.valid()) { ctx.setOutput(g); return; }
    // Flat inputs (glass panes, walls built from a grid) get at least min_thickness on every axis.
    const float minT = std::max(ctx.f("min_thickness"), 1e-4f * std::max(1e-3f, length(bb.size())));
    for (int k = 0; k < 3; ++k)
        if (bb.size()[k] < minT) { const float m = (bb.min[k] + bb.max[k]) * 0.5f; bb.min[k] = m - minT * 0.5f; bb.max[k] = m + minT * 0.5f; }
    const Vec3 size = bb.size();
    const float diag = length(size), eps = 1e-6f * diag;
    const float gap = std::max(0.0f, ctx.f("gap"));
    const uint32_t seed = (uint32_t)ctx.i("seed");

    std::vector<Vec3> sites;
    if (sitesIn) {
        for (size_t i = 0; i < sitesIn->pointCount(); ++i) {
            const Vec3 p = sitesIn->P(i);
            if (std::any_of(sites.begin(), sites.end(), [&](const Vec3& q) { return length2(p - q) <= eps * eps; })) {
                ctx.warn("duplicate fracture points were ignored");
                continue;
            }
            sites.push_back(p);
        }
        if (sites.size() > 5000) ctx.fail("too many fracture points (" + std::to_string(sites.size()) + "); the limit is 5000");
    } else {
        const int count = clampT(ctx.i("count"), 1, 5000);
        for (int i = 0; i < count; ++i)
            sites.push_back(bb.min + Vec3(rand01((uint32_t)i, seed, 0), rand01((uint32_t)i, seed, 1), rand01((uint32_t)i, seed, 2)) * size);
    }
    const size_t ns = sites.size();
    std::vector<Cell> cells(ns);
    parallelFor(0, (int64_t)ns, 1, [&](int64_t b, int64_t e) {
        std::vector<int> order(ns);
        for (int64_t i = b; i < e; ++i) {
            const Vec3 si = sites[(size_t)i];
            Cell cell = boxCell(bb);
            std::iota(order.begin(), order.end(), 0);
            std::sort(order.begin(), order.end(), [&](int x, int y) {
                const float dx = length2(sites[(size_t)x] - si), dy = length2(sites[(size_t)y] - si);
                return dx != dy ? dx < dy : x < y;
            });
            auto radius = [&] {
                float r = 0;
                for (const Face& f : cell)
                    for (const Vec3& p : f.pts) r = std::max(r, length(p - si));
                return r;
            };
            float maxR = radius();
            for (int j : order) {
                if (j == (int)i) continue;
                const float dij = length(sites[(size_t)j] - si);
                if (dij * 0.5f - gap * 0.5f > maxR) break; // farther bisectors cannot touch the cell
                if (dij <= eps) continue;
                const Vec3 n = (sites[(size_t)j] - si) / dij;
                const float d = dot((sites[(size_t)j] + si) * 0.5f, n) - gap * 0.5f;
                clipCell(cell, n, d, eps);
                if (cell.empty()) break;
                maxR = radius();
            }
            cells[(size_t)i] = std::move(cell);
        }
    });
    if (ctx.cancelled()) ctx.fail("cancelled");

    Attribute& pPiece = g->points.addInt("piece", 0);
    Attribute& rPiece = g->prims.addInt("piece", 0);
    Attribute& rInside = g->prims.addInt("inside", 0);
    Attribute& vN = g->vertices.addFloat("N", 3);
    Attribute& vUV = g->vertices.addFloat("uv", 2);
    std::vector<Vec3> cellPts;
    std::vector<int> idx;
    const float tol = std::max(eps * 10, 1e-7f);
    for (size_t i = 0; i < ns; ++i) {
        const Cell& cell = cells[i];
        if (cell.empty()) continue;
        const int base = (int)g->pointCount();
        cellPts.clear();
        for (const Face& f : cell) {
            idx.clear();
            for (const Vec3& p : f.pts) {
                int found = -1;
                for (size_t k = 0; k < cellPts.size() && found < 0; ++k)
                    if (length2(cellPts[k] - p) <= tol * tol) found = (int)k;
                if (found < 0) {
                    found = (int)cellPts.size();
                    cellPts.push_back(p);
                    g->addPoint(p);
                    pPiece.i[g->pointCount() - 1] = (int)i;
                }
                if (idx.empty() || idx.back() != base + found) idx.push_back(base + found);
            }
            while (idx.size() > 1 && idx.front() == idx.back()) idx.pop_back();
            if (idx.size() < 3) continue;
            const int r = g->addPrim(idx, true);
            rPiece.i[(size_t)r] = (int)i;
            rInside.i[(size_t)r] = f.inside;
            // UVs: surface faces are projected onto the bounding box; cut faces span 0-1 in the face plane.
            const int v0 = g->primVertexStart((size_t)r);
            Vec3 x, y, z;
            orthoFrame(f.n, Vec3(0, 1, 0), x, y, z);
            Vec2 lo(1e30f), hi(-1e30f);
            for (int k : idx) { const Vec3 p = g->P((size_t)k); lo = Vec2(std::min(lo.x, dot(p, x)), std::min(lo.y, dot(p, y))); hi = Vec2(std::max(hi.x, dot(p, x)), std::max(hi.y, dot(p, y))); }
            const Vec3 an(std::abs(f.n.x), std::abs(f.n.y), std::abs(f.n.z));
            const int axis = an.x >= an.y && an.x >= an.z ? 0 : (an.y >= an.z ? 1 : 2);
            for (size_t k = 0; k < idx.size(); ++k) {
                const Vec3 p = g->P((size_t)idx[k]);
                const Vec3 t = (p - bb.min) / size;
                Vec2 uv;
                if (f.inside) {
                    const Vec2 e = hi - lo;
                    uv = Vec2(e.x > 0 ? (dot(p, x) - lo.x) / e.x : 0, e.y > 0 ? 1 - (dot(p, y) - lo.y) / e.y : 0);
                } else if (axis == 0) {
                    uv = Vec2(t.z, 1 - t.y);
                } else if (axis == 1) {
                    uv = Vec2(t.x, t.z);
                } else {
                    uv = Vec2(t.x, 1 - t.y);
                }
                vUV.setVec2((size_t)v0 + k, Vec2(saturate(uv.x), saturate(uv.y)));
                vN.setVec3((size_t)v0 + k, f.n);
            }
        }
    }
    ctx.setOutput(g);
}

NodeTypeDef makeVoronoi() {
    NodeTypeDef d;
    d.name = "geo.voronoifracture";
    d.label = "Voronoi Fracture";
    d.category = "Geometry/Fracture";
    d.description = "Fracture the input's bounding box into closed convex Voronoi cells (walls, floors, glass panes, crystals). "
                    "Optional second input supplies the cell sites. Writes int piece (prim+point), prim int inside, vertex uv and N.";
    d.inputs = {geoIn("geometry"), geoIn("points", true)};
    d.outputs = {geoOut()};
    d.params = {
        P::Int("count", 12).hardRange(1, 5000).tip("Number of random cell sites inside the bounding box (ignored when points are connected)."),
        P::Int("seed", 0).range(0, 100).tip("Random seed for the site positions."),
        P::Float("gap", 0).minHard(0).range(0, 0.1).tip("Distance between neighbouring pieces in metres (each side shrinks by half)."),
        P::Float("min_thickness", 0.02).minHard(0).range(0, 0.5).tip("Minimum bounding-box extent per axis, so flat inputs still give solid pieces."),
    };
    d.cook = cookVoronoi;
    return d;
}
VFX_REGISTER_NODE(makeVoronoi);

} // namespace
} // namespace vfx

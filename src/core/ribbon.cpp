// Ribbon expansion and polyline helpers. Spec: docs/spec/23-ribbons.md §3 (REQ-RIB-002).
#include "core/ribbon.h"

#include <algorithm>
#include <cmath>

namespace vfx {
namespace {

inline bool finite3(Vec3 p) { return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z); }

const Attribute* pointFloat(const Geometry& g, const char* name, int minTuple = 1) {
    const Attribute* a = g.points.find(name);
    return a && a->type == AttribType::Float && !a->f.empty() && a->tupleSize >= minTuple ? a : nullptr;
}

// Uniform scale of a transform: cube root of |det| of its 3 x 3 part (same rule as sprites).
float uniformScale(const Mat4& M) {
    const Vec3 ax = M.transformDir(Vec3(1, 0, 0)), ay = M.transformDir(Vec3(0, 1, 0)), az = M.transformDir(Vec3(0, 0, 1));
    const float det = std::abs(dot(ax, cross(ay, az)));
    return std::isfinite(det) ? std::cbrt(det) : 1.0f;
}

struct Gathered {
    Vec3 p;
    float w, u, twist;
    bool hasU;
    Vec4 col;
    Vec3 n, side;
};

struct ItemAttrs {
    const Attribute *width = nullptr, *u = nullptr, *Cd = nullptr, *Alpha = nullptr, *N = nullptr, *side = nullptr, *twist = nullptr;
    explicit ItemAttrs(const Geometry& g)
        : width(pointFloat(g, "width")), u(pointFloat(g, "ribbonu")), Cd(pointFloat(g, "Cd")), Alpha(pointFloat(g, "Alpha")),
          N(pointFloat(g, "N", 3)), side(pointFloat(g, "side", 3)), twist(pointFloat(g, "twist")) {}
};

// Step 1 of §3.1: the kept points of primitive `prim` (transform applied, duplicates merged).
void gatherPrim(const SceneItem& it, const ItemAttrs& A, size_t prim, float wScale, bool merge, std::vector<Gathered>& pts) {
    const Geometry& g = *it.geometry;
    const Mat4& M = it.transform;
    pts.clear();
    const int nv = g.primVertexCount(prim);
    const bool closed = g.primClosed[prim] != 0;
    const int total = closed && nv > 0 ? nv + 1 : nv;
    for (int k = 0; k < total; ++k) {
        const size_t i = (size_t)g.primPoint(prim, k % nv);
        Gathered q;
        q.p = M.transformPoint(g.P(i));
        if (!finite3(q.p)) continue;
        if (merge && !pts.empty() && length(q.p - pts.back().p) < 1e-6f) continue;
        float w = (A.width ? A.width->getFloat(i) : kDefaultRibbonWidth) * wScale;
        if (!std::isfinite(w) || w < 0) w = 0;
        q.w = w;
        q.hasU = A.u != nullptr;
        q.u = A.u ? A.u->getFloat(i) : 0.0f;
        if (!std::isfinite(q.u)) q.u = 0;
        q.twist = A.twist ? A.twist->getFloat(i) : 0.0f;
        if (!std::isfinite(q.twist)) q.twist = 0;
        q.col = Vec4(1, 1, 1, 1);
        if (A.Cd) q.col = Vec4(A.Cd->tupleSize == 1 ? Vec3(A.Cd->getFloat(i)) : A.Cd->getVec3(i), 1.0f);
        if (A.Alpha) q.col.w = A.Alpha->getFloat(i);
        q.n = A.N ? A.N->getVec3(i) : Vec3(0, 1, 0);
        q.side = A.side ? A.side->getVec3(i) : Vec3(0, 0, 0);
        pts.push_back(q);
    }
}

} // namespace

void buildRibbonStrips(const SceneItem& it, const RibbonView& view, std::vector<RibbonStrip>& out, bool mergeDuplicates) {
    out.clear();
    if (!it.geometry) return;
    const Geometry& g = *it.geometry;
    const Mat4& M = it.transform;
    const ItemAttrs A(g);
    const float sizeScale = std::isfinite(it.sizeScale) ? it.sizeScale : 1.0f;
    const float wScale = sizeScale * uniformScale(M);
    std::vector<Gathered> pts;
    std::vector<Vec3> T, R;
    std::vector<uint8_t> valid;
    for (size_t prim = 0; prim < g.primCount(); ++prim) {
        gatherPrim(it, A, prim, wScale, mergeDuplicates, pts);
        const size_t n = pts.size();
        if (n < 2) continue;
        // 2. Tangents.
        T.assign(n, Vec3(0));
        for (size_t i = 0; i < n; ++i) {
            const Vec3 dPrev = i > 0 ? normalize(pts[i].p - pts[i - 1].p) : Vec3(0);
            const Vec3 dNext = i + 1 < n ? normalize(pts[i + 1].p - pts[i].p) : Vec3(0);
            if (i == 0) T[i] = dNext;
            else if (i + 1 == n) T[i] = dPrev;
            else {
                const Vec3 s = dPrev + dNext;
                T[i] = length(s) < 1e-4f ? dNext : normalize(s);
            }
        }
        // 3. Side vectors R (degenerate ones are filled from their neighbours below).
        R.assign(n, Vec3(0));
        valid.assign(n, 0);
        for (size_t i = 0; i < n; ++i) {
            Vec3 r(0);
            if (it.ribbonFacing == RibbonFacing::Side) {
                const Vec3 s = M.transformDir(pts[i].side);
                const float l = length(s);
                if (finite3(s) && l > 1e-6f) r = -(s / l);
            } else {
                Vec3 F;
                if (it.ribbonFacing == RibbonFacing::Normal) F = normalize(M.transformDir(pts[i].n));
                else F = view.ortho ? -view.fwd : normalize(view.pos - pts[i].p);
                const Vec3 c = cross(T[i], F);
                const float l = length(c);
                if (finite3(c) && l >= 1e-6f) r = c / l;
            }
            if (length2(r) > 0.25f) {
                R[i] = r;
                valid[i] = 1;
            }
        }
        size_t firstValid = n;
        for (size_t i = 0; i < n; ++i)
            if (valid[i]) { firstValid = i; break; }
        if (firstValid == n) {
            Vec3 c = cross(T[0], Vec3(0, 1, 0));
            if (length(c) < 1e-6f) c = cross(T[0], Vec3(1, 0, 0));
            const Vec3 r = normalize(c);
            for (size_t i = 0; i < n; ++i) R[i] = r;
        } else {
            for (size_t i = 0; i < firstValid; ++i) R[i] = R[firstValid];
            for (size_t i = firstValid + 1; i < n; ++i)
                if (!valid[i]) R[i] = R[i - 1];
        }
        // 4.-6. Normal, twist, corners.
        RibbonStrip strip;
        strip.a.resize(n);
        strip.b.resize(n);
        for (size_t i = 0; i < n; ++i) {
            const Gathered& q = pts[i];
            Vec3 r = R[i];
            Vec3 nrm = normalize(cross(r, T[i]));
            if (it.ribbonFacing != RibbonFacing::Side && q.twist != 0.0f) {
                const float th = q.twist * kDegToRad;
                const float c = std::cos(th), s = std::sin(th);
                const Vec3 r2 = r * c + nrm * s;
                nrm = nrm * c - r * s;
                r = r2;
            }
            const float u = q.hasU ? q.u : (float)i / (float)(n - 1);
            const Vec3 half = r * (0.5f * q.w);
            strip.a[i] = RibbonVertex{q.p - half, nrm, Vec2(u, 0.0f), q.col};
            strip.b[i] = RibbonVertex{q.p + half, nrm, Vec2(u, 1.0f), q.col};
        }
        out.push_back(std::move(strip));
    }
}

void buildRibbonQuads(const SceneItem& it, const RibbonView& view, std::vector<RibbonQuad>& out) {
    out.clear();
    std::vector<RibbonStrip> strips;
    buildRibbonStrips(it, view, strips);
    size_t total = 0;
    for (const RibbonStrip& s : strips) total += s.a.empty() ? 0 : s.a.size() - 1;
    out.reserve(total);
    for (const RibbonStrip& s : strips) {
        for (size_t k = 0; k + 1 < s.a.size(); ++k) {
            const bool zero0 = length2(s.b[k].p - s.a[k].p) == 0.0f, zero1 = length2(s.b[k + 1].p - s.a[k + 1].p) == 0.0f;
            if (zero0 && zero1) continue;
            RibbonQuad q;
            q.v[0] = s.a[k];
            q.v[1] = s.b[k];
            q.v[2] = s.b[k + 1];
            q.v[3] = s.a[k + 1];
            const Vec3 c = (q.v[0].p + q.v[1].p + q.v[2].p + q.v[3].p) * 0.25f;
            q.depth = dot(c - view.pos, view.fwd);
            out.push_back(q);
        }
    }
}

BBox ribbonBounds(const SceneItem& it) {
    BBox box;
    if (!it.geometry) return box;
    const Geometry& g = *it.geometry;
    const Attribute* width = pointFloat(g, "width");
    const float sizeScale = std::isfinite(it.sizeScale) ? it.sizeScale : 1.0f;
    const float wScale = sizeScale * uniformScale(it.transform);
    std::vector<uint8_t> used(g.pointCount(), 0);
    for (size_t prim = 0; prim < g.primCount(); ++prim)
        for (int k = 0; k < g.primVertexCount(prim); ++k) used[(size_t)g.primPoint(prim, k)] = 1;
    for (size_t i = 0; i < g.pointCount(); ++i) {
        if (!used[i]) continue;
        const Vec3 p = it.transform.transformPoint(g.P(i));
        if (!finite3(p)) continue;
        float r = 0.5f * (width ? width->getFloat(i) : kDefaultRibbonWidth) * wScale;
        if (!std::isfinite(r) || r < 0) r = 0;
        box.expand(p - Vec3(r));
        box.expand(p + Vec3(r));
    }
    return box;
}

// ------------------------------------------------------------------------------------------ polyline helpers

RibbonPathPoint lerpPathPoint(const RibbonPathPoint& a, const RibbonPathPoint& b, float t) {
    RibbonPathPoint r;
    r.p = lerp(a.p, b.p, t);
    r.age = lerp(a.age, b.age, t);
    r.width = lerp(a.width, b.width, t);
    r.alpha = lerp(a.alpha, b.alpha, t);
    r.nage = (a.nage < 0 || b.nage < 0) ? -1.0f : lerp(a.nage, b.nage, t);
    r.cd = lerp(a.cd, b.cd, t);
    r.n = lerp(a.n, b.n, t);
    r.side = lerp(a.side, b.side, t);
    return r;
}

std::vector<float> pathArcLengths(const RibbonPath& path) {
    std::vector<float> s(path.size(), 0.0f);
    for (size_t i = 1; i < path.size(); ++i) s[i] = s[i - 1] + length(path[i].p - path[i - 1].p);
    return s;
}

void mergeClosePoints(RibbonPath& path, float minSegment) {
    if (path.size() < 2) return;
    RibbonPath out;
    out.reserve(path.size());
    for (const RibbonPathPoint& q : path)
        if (out.empty() || !(length(q.p - out.back().p) < minSegment)) out.push_back(q);
    path.swap(out);
}

void trimToLength(RibbonPath& path, float maxLength) {
    if (!(maxLength > 0) || path.size() < 2) return;
    float s = 0;
    for (size_t i = 1; i < path.size(); ++i) {
        const float seg = length(path[i].p - path[i - 1].p);
        if (s + seg >= maxLength) {
            const float t = seg > 0 ? (maxLength - s) / seg : 0.0f;
            path[i] = lerpPathPoint(path[i - 1], path[i], std::clamp(t, 0.0f, 1.0f));
            path.resize(i + 1);
            return;
        }
        s += seg;
    }
}

void catmullRomSubdivide(RibbonPath& path, int subdivisions) {
    const size_t n = path.size();
    if (subdivisions <= 0 || n < 2) return;
    const int s = subdivisions;
    RibbonPath out;
    out.reserve((n - 1) * (size_t)(s + 1) + 1);
    for (size_t i = 0; i + 1 < n; ++i) {
        const Vec3 p0 = path[i > 0 ? i - 1 : i].p, p1 = path[i].p, p2 = path[i + 1].p, p3 = path[i + 2 < n ? i + 2 : i + 1].p;
        for (int k = 0; k <= s; ++k) {
            const float t = (float)k / (float)(s + 1);
            RibbonPathPoint q = lerpPathPoint(path[i], path[i + 1], t);
            if (k > 0) {
                const float t2 = t * t, t3 = t2 * t;
                q.p = ((p1 * 2.0f) + (p2 - p0) * t + (p0 * 2.0f - p1 * 5.0f + p2 * 4.0f - p3) * t2 + (p1 * 3.0f - p0 - p2 * 3.0f + p3) * t3) * 0.5f;
            }
            out.push_back(q);
        }
    }
    out.push_back(path.back());
    path.swap(out);
}

void resampleByArcLength(RibbonPath& path, int count) {
    if (count <= 0 || path.empty()) return;
    const std::vector<float> s = pathArcLengths(path);
    const float L = s.back();
    RibbonPath out;
    out.reserve((size_t)count);
    if (path.size() < 2 || !(L > 0)) {
        for (int k = 0; k < count; ++k) out.push_back(path[0]);
        path.swap(out);
        return;
    }
    size_t seg = 0;
    for (int k = 0; k < count; ++k) {
        const float target = count > 1 ? L * (float)k / (float)(count - 1) : 0.0f;
        while (seg + 2 < path.size() && s[seg + 1] < target) ++seg;
        const float len = s[seg + 1] - s[seg];
        const float t = len > 0 ? std::clamp((target - s[seg]) / len, 0.0f, 1.0f) : 0.0f;
        out.push_back(k == count - 1 ? path.back() : lerpPathPoint(path[seg], path[seg + 1], t));
    }
    path.swap(out);
}

} // namespace vfx

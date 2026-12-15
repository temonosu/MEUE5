// Shared helpers for the deform / topology nodes (src/nodes/geomod). Spec: docs/spec/06-nodes-geometry.md §A2
#pragma once
#include "core/node.h"

#include <span>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace vfx::geomod {

// Whitespace/comma separated attribute names ("Cd Alpha").
inline std::vector<std::string> splitNames(const std::string& s) {
    std::string t = s;
    for (char& c : t)
        if (c == ',') c = ' ';
    std::istringstream in(t);
    std::vector<std::string> out;
    for (std::string w; in >> w;) out.push_back(w);
    return out;
}

inline Vec3 axisVec(int a) { Vec3 v(0); v[a] = 1; return v; }

// Per-point effect multiplier from the float point attribute `name` (1 everywhere when empty).
inline std::vector<float> pointMask(CookContext& ctx, const Geometry& g, const std::string& name) {
    std::vector<float> m(g.pointCount(), 1.0f);
    if (name.empty()) return m;
    const Attribute* a = g.points.find(name);
    if (!a) { ctx.warn("mask attribute '" + name + "' not found on points; using 1"); return m; }
    for (size_t i = 0; i < m.size(); ++i) m[i] = a->type == AttribType::Float ? a->getFloat(i) : a->type == AttribType::Int ? (float)a->i[i] : 1.0f;
    return m;
}

// Newell normal of a polygon (length = 2 x area).
inline Vec3 polyNormalRaw(const Geometry& g, size_t prim) {
    const int s = g.primVertexStart(prim), c = g.primVertexCount(prim);
    Vec3 n(0);
    for (int k = 0; k < c; ++k) {
        Vec3 a = g.P(g.vertexPoint[s + k]), b = g.P(g.vertexPoint[s + (k + 1) % c]);
        n.x += (a.y - b.y) * (a.z + b.z);
        n.y += (a.z - b.z) * (a.x + b.x);
        n.z += (a.x - b.x) * (a.y + b.y);
    }
    return n;
}
inline Vec3 polyCentroid(const Geometry& g, size_t prim) {
    const int s = g.primVertexStart(prim), c = g.primVertexCount(prim);
    Vec3 p(0);
    for (int k = 0; k < c; ++k) p += g.P(g.vertexPoint[s + k]);
    return c ? p / (float)c : p;
}
inline bool isPolygon(const Geometry& g, size_t prim) { return g.primClosed[prim] && g.primVertexCount(prim) >= 3; }

// Re-normalise the point and vertex "N" attributes (after blending).
inline void normalizeNormals(Geometry& g) {
    for (AttribOwner o : {AttribOwner::Point, AttribOwner::Vertex})
        if (Attribute* n = g.attribs(o).find("N"); n && n->type == AttribType::Float && n->tupleSize == 3)
            for (size_t i = 0; i < n->size(); ++i) n->setVec3(i, normalize(n->getVec3(i)));
}

// Point normals for displacement: the point "N" if present, else computed (area weighted) on a copy.
inline std::vector<Vec3> pointNormals(const Geometry& g) {
    std::vector<Vec3> out(g.pointCount());
    const Attribute* n = g.points.find("N");
    if (n && n->type == AttribType::Float && n->tupleSize == 3) {
        for (size_t i = 0; i < out.size(); ++i) out[i] = normalize(n->getVec3(i));
        return out;
    }
    Geometry tmp;
    tmp.points.resize(g.pointCount());
    tmp.Pattr() = g.Pattr();
    tmp.vertexPoint = g.vertexPoint;
    tmp.primStart = g.primStart;
    tmp.primClosed = g.primClosed;
    tmp.vertices.resize(g.vertexCount());
    tmp.prims.resize(g.primCount());
    tmp.computePointNormals();
    const Attribute* tn = tmp.points.find("N");
    for (size_t i = 0; i < out.size(); ++i) out[i] = tn->getVec3(i);
    return out;
}

// Rotate direction attributes (point N/v/up, vertex N) by a per-point rotation (unit axis, radians).
inline void rotateDirections(Geometry& g, const std::vector<Vec3>& axis, const std::vector<float>& angle) {
    for (const char* name : {"N", "v", "up"})
        if (Attribute* a = g.points.find(name); a && a->type == AttribType::Float && a->tupleSize == 3)
            for (size_t i = 0; i < g.pointCount(); ++i)
                if (angle[i] != 0) a->setVec3(i, rotateAround(a->getVec3(i), axis[i], angle[i]));
    if (Attribute* a = g.vertices.find("N"); a && a->type == AttribType::Float && a->tupleSize == 3)
        for (size_t v = 0; v < g.vertexCount(); ++v) {
            const int p = g.vertexPoint[v];
            if (angle[p] != 0) a->setVec3(v, rotateAround(a->getVec3(v), axis[p], angle[p]));
        }
}

// Builds a new geometry from a source, carrying every attribute through (copied or interpolated).
struct GeoBuilder {
    const Geometry& src;
    std::shared_ptr<Geometry> out = std::make_shared<Geometry>();
    std::vector<std::pair<Attribute*, const Attribute*>> pa, va, ra;

    // copyPoints = start with all source points (same indices).
    explicit GeoBuilder(const Geometry& s, bool copyPoints = false) : src(s) {
        if (copyPoints) out->points = s.points;
        else out->points.matchAttributes(s.points);
        out->vertices.matchAttributes(s.vertices);
        out->prims.matchAttributes(s.prims);
        out->detail = s.detail;
        pair(out->points, s.points, pa);
        pair(out->vertices, s.vertices, va);
        pair(out->prims, s.prims, ra);
    }
    static void pair(AttributeSet& d, const AttributeSet& s, std::vector<std::pair<Attribute*, const Attribute*>>& v) {
        for (Attribute& a : d.all())
            if (const Attribute* b = s.find(a.name)) v.push_back({&a, b});
    }
    int addPoint(int srcPoint) {
        const int p = out->addPoints(1);
        for (auto& [d, s] : pa) d->copyFrom(*s, (size_t)srcPoint, (size_t)p);
        return p;
    }
    int addPoint(std::span<const int> idx, std::span<const float> w) {
        const int p = out->addPoints(1);
        for (auto& [d, s] : pa) d->blendFrom(*s, idx, w, (size_t)p);
        return p;
    }
    // Adds a primitive copying the prim attributes of srcPrim (if >= 0); returns its first vertex index.
    int addPrim(std::span<const int> pts, bool closed, int srcPrim) {
        const int r = out->addPrim(pts, closed);
        if (srcPrim >= 0)
            for (auto& [d, s] : ra) d->copyFrom(*s, (size_t)srcPrim, (size_t)r);
        return out->primVertexStart((size_t)r);
    }
    void setVertex(int dst, int srcVertex) {
        for (auto& [d, s] : va) d->copyFrom(*s, (size_t)srcVertex, (size_t)dst);
    }
    void setVertex(int dst, std::span<const int> idx, std::span<const float> w) {
        for (auto& [d, s] : va) d->blendFrom(*s, idx, w, (size_t)dst);
    }
};

// Undirected edge key.
inline uint64_t edgeKey(int a, int b) {
    if (a > b) std::swap(a, b);
    return ((uint64_t)(uint32_t)a << 32) | (uint32_t)b;
}

} // namespace vfx::geomod

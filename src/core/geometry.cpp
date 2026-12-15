#include "core/geometry.h"

#include <cstring>
#include <numeric>

namespace vfx {

const char* attribOwnerName(AttribOwner o) {
    switch (o) {
        case AttribOwner::Point: return "point";
        case AttribOwner::Vertex: return "vertex";
        case AttribOwner::Primitive: return "primitive";
        default: return "detail";
    }
}

bool parseAttribOwner(std::string_view s, AttribOwner& out) {
    if (s == "point" || s == "points") { out = AttribOwner::Point; return true; }
    if (s == "vertex" || s == "vertices") { out = AttribOwner::Vertex; return true; }
    if (s == "primitive" || s == "prim" || s == "prims" || s == "primitives") { out = AttribOwner::Primitive; return true; }
    if (s == "detail" || s == "global") { out = AttribOwner::Detail; return true; }
    return false;
}

// ---------------------------------------------------------------- Attribute

size_t Attribute::size() const {
    switch (type) {
        case AttribType::Float: return tupleSize > 0 ? f.size() / tupleSize : 0;
        case AttribType::Int: return i.size();
        default: return s.size();
    }
}

void Attribute::resize(size_t n) {
    switch (type) {
        case AttribType::Float: {
            size_t old = f.size() / tupleSize;
            f.resize(n * tupleSize);
            for (size_t k = old; k < n; ++k)
                for (int c = 0; c < tupleSize; ++c) f[k * tupleSize + c] = defF[c];
            break;
        }
        case AttribType::Int: i.resize(n, defI); break;
        case AttribType::String: s.resize(n); break;
    }
}

void Attribute::copyFrom(const Attribute& from, size_t src, size_t dst) {
    if (type != from.type) return;
    switch (type) {
        case AttribType::Float: {
            int n = std::min(tupleSize, from.tupleSize);
            for (int c = 0; c < n; ++c) f[dst * tupleSize + c] = from.f[src * from.tupleSize + c];
            break;
        }
        case AttribType::Int: i[dst] = from.i[src]; break;
        case AttribType::String: s[dst] = from.s[src]; break;
    }
}

void Attribute::blendFrom(const Attribute& from, std::span<const int> idx, std::span<const float> w, size_t dst) {
    if (type != from.type || idx.empty()) return;
    if (type == AttribType::Float) {
        int n = std::min(tupleSize, from.tupleSize);
        for (int c = 0; c < n; ++c) {
            float acc = 0;
            for (size_t k = 0; k < idx.size(); ++k) acc += w[k] * from.f[(size_t)idx[k] * from.tupleSize + c];
            f[dst * tupleSize + c] = acc;
        }
    } else {
        size_t best = 0;
        for (size_t k = 1; k < idx.size(); ++k)
            if (w[k] > w[best]) best = k;
        copyFrom(from, (size_t)idx[best], dst);
    }
}

// ---------------------------------------------------------------- AttributeSet

void AttributeSet::resize(size_t n) {
    count_ = n;
    for (auto& a : attrs_) a.resize(n);
}

Attribute* AttributeSet::find(std::string_view name) {
    for (auto& a : attrs_)
        if (a.name == name) return &a;
    return nullptr;
}
const Attribute* AttributeSet::find(std::string_view name) const {
    for (auto& a : attrs_)
        if (a.name == name) return &a;
    return nullptr;
}

Attribute& AttributeSet::add(std::string_view name, AttribType type, int tupleSize, const float* defaults) {
    if (type != AttribType::Float) tupleSize = 1;
    tupleSize = clampT(tupleSize, 1, 4);
    if (Attribute* ex = find(name)) {
        if (ex->type == type && ex->tupleSize == tupleSize) return *ex;
        // Replace in place, converting float data where possible.
        Attribute repl;
        repl.name = std::string(name);
        repl.type = type;
        repl.tupleSize = tupleSize;
        if (defaults && type == AttribType::Float)
            for (int c = 0; c < tupleSize; ++c) repl.defF[c] = defaults[c];
        if (defaults && type == AttribType::Int) repl.defI = (int32_t)defaults[0];
        repl.resize(count_);
        if (type == AttribType::Float && ex->type == AttribType::Float) {
            int n = std::min(tupleSize, ex->tupleSize);
            for (size_t k = 0; k < count_; ++k)
                for (int c = 0; c < n; ++c) repl.f[k * tupleSize + c] = ex->f[k * ex->tupleSize + c];
        } else if (type == AttribType::Float && ex->type == AttribType::Int) {
            for (size_t k = 0; k < count_; ++k) repl.f[k * tupleSize] = (float)ex->i[k];
        } else if (type == AttribType::Int && ex->type == AttribType::Float) {
            for (size_t k = 0; k < count_; ++k) repl.i[k] = (int32_t)ex->f[k * ex->tupleSize];
        }
        *ex = std::move(repl);
        return *ex;
    }
    Attribute a;
    a.name = std::string(name);
    a.type = type;
    a.tupleSize = tupleSize;
    if (defaults && type == AttribType::Float)
        for (int c = 0; c < tupleSize; ++c) a.defF[c] = defaults[c];
    if (defaults && type == AttribType::Int) a.defI = (int32_t)defaults[0];
    a.resize(count_);
    attrs_.push_back(std::move(a));
    return attrs_.back();
}

Attribute& AttributeSet::addFloat(std::string_view name, int tupleSize, float def) {
    float d[4] = {def, def, def, def};
    return add(name, AttribType::Float, tupleSize, d);
}
Attribute& AttributeSet::addInt(std::string_view name, int def) {
    float d[4] = {(float)def, 0, 0, 0};
    return add(name, AttribType::Int, 1, d);
}
Attribute& AttributeSet::addString(std::string_view name) { return add(name, AttribType::String, 1, nullptr); }

bool AttributeSet::remove(std::string_view name) {
    for (size_t k = 0; k < attrs_.size(); ++k)
        if (attrs_[k].name == name) {
            attrs_.erase(attrs_.begin() + (long)k);
            return true;
        }
    return false;
}

void AttributeSet::matchAttributes(const AttributeSet& other) {
    for (const auto& a : other.attrs_) {
        if (find(a.name)) continue;
        Attribute& n = add(a.name, a.type, a.tupleSize, a.defF);
        n.defI = a.defI;
        if (a.type == AttribType::Int) std::fill(n.i.begin(), n.i.end(), a.defI);
    }
}

void AttributeSet::copyElement(const AttributeSet& other, size_t src, size_t dst) {
    for (auto& a : attrs_) {
        const Attribute* o = other.find(a.name);
        if (o) a.copyFrom(*o, src, dst);
    }
}

void AttributeSet::compact(std::span<const uint8_t> keep) {
    size_t n = 0;
    for (size_t k = 0; k < count_; ++k)
        if (keep[k]) ++n;
    for (auto& a : attrs_) {
        size_t w = 0;
        switch (a.type) {
            case AttribType::Float:
                for (size_t k = 0; k < count_; ++k)
                    if (keep[k]) {
                        if (w != k) std::memmove(&a.f[w * a.tupleSize], &a.f[k * a.tupleSize], sizeof(float) * a.tupleSize);
                        ++w;
                    }
                a.f.resize(n * a.tupleSize);
                break;
            case AttribType::Int:
                for (size_t k = 0; k < count_; ++k)
                    if (keep[k]) a.i[w++] = a.i[k];
                a.i.resize(n);
                break;
            case AttribType::String:
                for (size_t k = 0; k < count_; ++k)
                    if (keep[k]) {
                        if (w != k) a.s[w] = std::move(a.s[k]);
                        ++w;
                    }
                a.s.resize(n);
                break;
        }
    }
    count_ = n;
}

size_t AttributeSet::memoryUsage() const {
    size_t m = 0;
    for (const auto& a : attrs_) {
        m += a.f.capacity() * sizeof(float) + a.i.capacity() * sizeof(int32_t);
        for (const auto& s : a.s) m += s.capacity() + sizeof(std::string);
    }
    return m;
}

// ---------------------------------------------------------------- Geometry

Geometry::Geometry() {
    points.addFloat("P", 3, 0.0f);
    detail.resize(1);
    primStart.push_back(0);
}

size_t Geometry::memoryUsage() const {
    return sizeof(*this) + points.memoryUsage() + vertices.memoryUsage() + prims.memoryUsage() + detail.memoryUsage() +
           vertexPoint.capacity() * sizeof(int32_t) + primStart.capacity() * sizeof(int32_t) + primClosed.capacity();
}

AttributeSet& Geometry::attribs(AttribOwner o) {
    switch (o) {
        case AttribOwner::Point: return points;
        case AttribOwner::Vertex: return vertices;
        case AttribOwner::Primitive: return prims;
        default: return detail;
    }
}
const AttributeSet& Geometry::attribs(AttribOwner o) const { return const_cast<Geometry*>(this)->attribs(o); }

int Geometry::addPoint(Vec3 p) {
    size_t i = points.size();
    points.resize(i + 1);
    setP(i, p);
    return (int)i;
}

int Geometry::addPoints(size_t n) {
    size_t i = points.size();
    points.resize(i + n);
    return (int)i;
}

int Geometry::addPrim(std::span<const int> idx, bool closed) {
    int prim = (int)primClosed.size();
    for (int p : idx) vertexPoint.push_back(p);
    primStart.push_back((int32_t)vertexPoint.size());
    primClosed.push_back(closed ? 1 : 0);
    vertices.resize(vertexPoint.size());
    prims.resize(primClosed.size());
    return prim;
}

BBox Geometry::bounds() const {
    BBox b;
    for (size_t i = 0; i < pointCount(); ++i) b.expand(P(i));
    return b;
}

void Geometry::transform(const Mat4& m) {
    for (size_t i = 0; i < pointCount(); ++i) setP(i, m.transformPoint(P(i)));
    Mat4 nm = m.normalMatrix();
    for (AttribOwner o : {AttribOwner::Point, AttribOwner::Vertex}) {
        AttributeSet& set = attribs(o);
        if (Attribute* n = set.find("N"); n && n->type == AttribType::Float && n->tupleSize == 3)
            for (size_t i = 0; i < set.size(); ++i) n->setVec3(i, normalize(nm.transformDir(n->getVec3(i))));
        for (const char* name : {"v", "up"})
            if (Attribute* a = set.find(name); a && a->type == AttribType::Float && a->tupleSize == 3)
                for (size_t i = 0; i < set.size(); ++i) a->setVec3(i, m.transformDir(a->getVec3(i)));
    }
}

void Geometry::merge(const Geometry& o) {
    size_t p0 = pointCount(), v0 = vertexCount(), r0 = primCount();
    points.matchAttributes(o.points);
    vertices.matchAttributes(o.vertices);
    prims.matchAttributes(o.prims);
    detail.matchAttributes(o.detail);
    points.resize(p0 + o.pointCount());
    for (size_t i = 0; i < o.pointCount(); ++i) points.copyElement(o.points, i, p0 + i);
    // No exact reserve here: it would defeat the vector's geometric growth and make repeated merges quadratic.
    for (int32_t vp : o.vertexPoint) vertexPoint.push_back(vp + (int32_t)p0);
    vertices.resize(vertexPoint.size());
    for (size_t i = 0; i < o.vertexCount(); ++i) vertices.copyElement(o.vertices, i, v0 + i);
    for (size_t r = 0; r < o.primCount(); ++r) {
        primStart.push_back(o.primStart[r + 1] + (int32_t)v0);
        primClosed.push_back(o.primClosed[r]);
    }
    prims.resize(primClosed.size());
    for (size_t i = 0; i < o.primCount(); ++i) prims.copyElement(o.prims, i, r0 + i);
}

void Geometry::computePointNormals() {
    Attribute& n = points.addFloat("N", 3, 0.0f);
    std::fill(n.f.begin(), n.f.end(), 0.0f);
    for (size_t r = 0; r < primCount(); ++r) {
        if (!primClosed[r]) continue;
        int s = primStart[r], c = primVertexCount(r);
        if (c < 3) continue;
        // Newell's method: robust for non-planar polygons; magnitude ~ 2x area.
        Vec3 nn(0);
        for (int k = 0; k < c; ++k) {
            Vec3 a = P(vertexPoint[s + k]), b = P(vertexPoint[s + (k + 1) % c]);
            nn.x += (a.y - b.y) * (a.z + b.z);
            nn.y += (a.z - b.z) * (a.x + b.x);
            nn.z += (a.x - b.x) * (a.y + b.y);
        }
        for (int k = 0; k < c; ++k) {
            int pi = vertexPoint[s + k];
            n.setVec3(pi, n.getVec3(pi) + nn);
        }
    }
    for (size_t i = 0; i < pointCount(); ++i) {
        Vec3 v = n.getVec3(i);
        float l = length(v);
        n.setVec3(i, l > 1e-20f ? v / l : Vec3(0, 1, 0));
    }
}

void Geometry::deletePrims(std::span<const uint8_t> del, bool removeUnused) {
    size_t np = primCount();
    std::vector<uint8_t> keepPrim(np), keepVert(vertexCount(), 0);
    std::vector<int32_t> newStart{0};
    std::vector<uint8_t> newClosed;
    std::vector<int32_t> newVP;
    // 1 = referenced by a deleted prim, 2 = still referenced by a kept prim.
    std::vector<uint8_t> pointUse(removeUnused ? pointCount() : 0, 0);
    for (size_t r = 0; r < np; ++r) {
        keepPrim[r] = del[r] ? 0 : 1;
        if (!keepPrim[r]) {
            if (removeUnused)
                for (int v = primStart[r]; v < primStart[r + 1]; ++v) pointUse[(size_t)vertexPoint[v]] |= 1;
            continue;
        }
        for (int v = primStart[r]; v < primStart[r + 1]; ++v) {
            keepVert[v] = 1;
            newVP.push_back(vertexPoint[v]);
            if (removeUnused) pointUse[(size_t)vertexPoint[v]] |= 2;
        }
        newStart.push_back((int32_t)newVP.size());
        newClosed.push_back(primClosed[r]);
    }
    vertices.compact(keepVert);
    prims.compact(keepPrim);
    vertexPoint = std::move(newVP);
    primStart = std::move(newStart);
    primClosed = std::move(newClosed);
    if (!removeUnused) return;
    bool any = false;
    std::vector<uint8_t> keepPoint(pointCount(), 1);
    for (size_t i = 0; i < keepPoint.size(); ++i)
        if (pointUse[i] == 1) { keepPoint[i] = 0; any = true; }
    if (!any) return;
    std::vector<int32_t> remap(pointCount(), -1);
    int32_t w = 0;
    for (size_t i = 0; i < keepPoint.size(); ++i)
        if (keepPoint[i]) remap[i] = w++;
    for (auto& vp : vertexPoint) vp = remap[(size_t)vp];
    points.compact(keepPoint);
}

void Geometry::deletePoints(std::span<const uint8_t> del) {
    size_t n = pointCount();
    std::vector<int32_t> remap(n, -1);
    std::vector<uint8_t> keep(n);
    int32_t w = 0;
    for (size_t i = 0; i < n; ++i) {
        keep[i] = del[i] ? 0 : 1;
        if (keep[i]) remap[i] = w++;
    }
    // Remove prims touching deleted points.
    std::vector<uint8_t> delPrim(primCount(), 0);
    for (size_t r = 0; r < primCount(); ++r)
        for (int v = primStart[r]; v < primStart[r + 1]; ++v)
            if (remap[vertexPoint[v]] < 0) { delPrim[r] = 1; break; }
    deletePrims(delPrim, false);
    for (auto& vp : vertexPoint) vp = remap[vp];
    points.compact(keep);
}

void Geometry::removeUnusedPoints() {
    if (primCount() == 0) return; // point clouds keep their points
    std::vector<uint8_t> used(pointCount(), 0);
    for (int32_t vp : vertexPoint) used[vp] = 1;
    bool any = false;
    for (uint8_t u : used)
        if (!u) { any = true; break; }
    if (!any) return;
    std::vector<int32_t> remap(pointCount(), -1);
    int32_t w = 0;
    for (size_t i = 0; i < pointCount(); ++i)
        if (used[i]) remap[i] = w++;
    for (auto& vp : vertexPoint) vp = remap[vp];
    points.compact(used);
}

void Geometry::triangulate() {
    bool need = false;
    for (size_t r = 0; r < primCount(); ++r)
        if (primClosed[r] && primVertexCount(r) > 3) { need = true; break; }
    if (!need) return;
    Geometry out;
    out.points = points;
    out.detail = detail;
    out.vertices.matchAttributes(vertices);
    out.prims.matchAttributes(prims);
    std::vector<int32_t> srcVert, srcPrim;
    std::vector<int> corners;
    for (size_t r = 0; r < primCount(); ++r) {
        int s = primStart[r], c = primVertexCount(r);
        if (!primClosed[r] || c <= 3) {
            for (int k = 0; k < c; ++k) { out.vertexPoint.push_back(vertexPoint[s + k]); srcVert.push_back(s + k); }
            out.primStart.push_back((int32_t)out.vertexPoint.size());
            out.primClosed.push_back(primClosed[r]);
            srcPrim.push_back((int32_t)r);
            continue;
        }
        polygonTriangles(r, corners);
        for (size_t t = 0; t + 2 < corners.size(); t += 3) {
            for (size_t q = 0; q < 3; ++q) { out.vertexPoint.push_back(vertexPoint[s + corners[t + q]]); srcVert.push_back(s + corners[t + q]); }
            out.primStart.push_back((int32_t)out.vertexPoint.size());
            out.primClosed.push_back(1);
            srcPrim.push_back((int32_t)r);
        }
    }
    out.vertices.resize(out.vertexPoint.size());
    for (size_t v = 0; v < srcVert.size(); ++v) out.vertices.copyElement(vertices, (size_t)srcVert[v], v);
    out.prims.resize(out.primClosed.size());
    for (size_t r = 0; r < srcPrim.size(); ++r) out.prims.copyElement(prims, (size_t)srcPrim[r], r);
    *this = std::move(out);
}

void Geometry::reverseWinding() {
    for (size_t r = 0; r < primCount(); ++r) {
        if (!primClosed[r]) continue;
        int s = primStart[r], c = primVertexCount(r);
        // Keep the first corner, reverse the rest (Houdini's Reverse behaviour) incl. vertex attributes.
        for (int a = 1, b = c - 1; a < b; ++a, --b) {
            std::swap(vertexPoint[s + a], vertexPoint[s + b]);
            for (auto& at : vertices.all()) {
                switch (at.type) {
                    case AttribType::Float:
                        for (int k = 0; k < at.tupleSize; ++k)
                            std::swap(at.f[(size_t)(s + a) * at.tupleSize + k], at.f[(size_t)(s + b) * at.tupleSize + k]);
                        break;
                    case AttribType::Int: std::swap(at.i[s + a], at.i[s + b]); break;
                    case AttribType::String: std::swap(at.s[s + a], at.s[s + b]); break;
                }
            }
        }
    }
    for (AttribOwner o : {AttribOwner::Point, AttribOwner::Vertex})
        if (Attribute* n = attribs(o).find("N"); n && n->type == AttribType::Float)
            for (float& v : n->f) v = -v;
}

void Geometry::polygonTriangles(size_t r, std::vector<int>& tris) const {
    tris.clear();
    if (!primClosed[r]) return;
    const int s = primStart[r], c = primVertexCount(r);
    if (c < 3) return;
    auto fanFrom = [&](int origin) {
        for (int k = 1; k + 1 < c; ++k) {
            tris.push_back(origin);
            tris.push_back((origin + k) % c);
            tris.push_back((origin + k + 1) % c);
        }
    };
    if (c == 3) { fanFrom(0); return; }
    // Newell normal, then project onto the plane's dominant axis pair (keeping the winding).
    double nx = 0, ny = 0, nz = 0;
    for (int k = 0; k < c; ++k) {
        const Vec3 a = P((size_t)vertexPoint[s + k]), b = P((size_t)vertexPoint[s + (k + 1) % c]);
        nx += ((double)a.y - b.y) * ((double)a.z + b.z);
        ny += ((double)a.z - b.z) * ((double)a.x + b.x);
        nz += ((double)a.x - b.x) * ((double)a.y + b.y);
    }
    const double ax = std::fabs(nx), ay = std::fabs(ny), az = std::fabs(nz);
    if (!(ax + ay + az > 1e-30)) { fanFrom(0); return; } // zero-area polygon
    const int drop = (az >= ax && az >= ay) ? 2 : (ay >= ax ? 1 : 0);
    const double sign = (drop == 2 ? nz : drop == 1 ? ny : nx) < 0 ? -1.0 : 1.0;
    double qx[4], qy[4];
    std::vector<double> bx, by;
    double *px = qx, *py = qy;
    if (c > 4) { bx.resize((size_t)c); by.resize((size_t)c); px = bx.data(); py = by.data(); }
    for (int k = 0; k < c; ++k) {
        const Vec3 p = P((size_t)vertexPoint[s + k]);
        const double u = drop == 2 ? p.x : drop == 1 ? p.z : p.y;
        const double v = drop == 2 ? p.y : drop == 1 ? p.x : p.z;
        px[k] = sign * u;
        py[k] = v;
    }
    auto cross = [&](int a, int b, int d) { return (px[b] - px[a]) * (py[d] - py[a]) - (py[b] - py[a]) * (px[d] - px[a]); };
    int reflex = 0, reflexAt = -1;
    for (int k = 0; k < c; ++k)
        if (cross((k + c - 1) % c, k, (k + 1) % c) < 0) { ++reflex; reflexAt = k; }
    if (reflex == 0) { fanFrom(0); return; }
    if (c == 4 && reflex == 1) { fanFrom(reflexAt); return; } // a concave quad splits at its reflex corner
    // Ear clipping.
    std::vector<int> idx((size_t)c);
    for (int k = 0; k < c; ++k) idx[(size_t)k] = k;
    int guard = 0;
    while (idx.size() > 3 && guard++ < c * c + 8) {
        bool clipped = false;
        const int m = (int)idx.size();
        for (int k = 0; k < m; ++k) {
            const int a = idx[(size_t)((k + m - 1) % m)], b = idx[(size_t)k], d = idx[(size_t)((k + 1) % m)];
            if (cross(a, b, d) <= 1e-18) continue; // reflex or degenerate corner
            bool inside = false;
            for (int q : idx) {
                if (q == a || q == b || q == d) continue;
                if (cross(a, b, q) >= 0 && cross(b, d, q) >= 0 && cross(d, a, q) >= 0) { inside = true; break; }
            }
            if (inside) continue;
            tris.insert(tris.end(), {a, b, d});
            idx.erase(idx.begin() + k);
            clipped = true;
            break;
        }
        if (!clipped) break;
    }
    // The last triangle, or a fan over whatever a degenerate / self-intersecting polygon left over.
    for (size_t k = 1; k + 1 < idx.size(); ++k) tris.insert(tris.end(), {idx[0], idx[k], idx[k + 1]});
}

void Geometry::triangleVertices(std::vector<int32_t>& out) const {
    out.clear();
    std::vector<int> corners;
    for (size_t r = 0; r < primCount(); ++r) {
        if (!primClosed[r]) continue;
        const int s = primStart[r], c = primVertexCount(r);
        if (c == 3) {
            out.insert(out.end(), {s, s + 1, s + 2});
            continue;
        }
        polygonTriangles(r, corners);
        for (int k : corners) out.push_back(s + k);
    }
}

size_t Geometry::triangleCount() const {
    size_t n = 0;
    for (size_t r = 0; r < primCount(); ++r)
        if (primClosed[r] && primVertexCount(r) >= 3) n += (size_t)primVertexCount(r) - 2;
    return n;
}

size_t Geometry::polylineCount() const {
    size_t n = 0;
    for (uint8_t c : primClosed)
        if (!c) ++n;
    return n;
}

const Attribute* Geometry::findPointOrVertex(std::string_view name, AttribOwner* ownerOut, bool preferVertex) const {
    const Attribute* v = vertices.find(name);
    const Attribute* p = points.find(name);
    const Attribute* first = preferVertex ? v : p;
    const Attribute* second = preferVertex ? p : v;
    if (first) {
        if (ownerOut) *ownerOut = preferVertex ? AttribOwner::Vertex : AttribOwner::Point;
        return first;
    }
    if (second) {
        if (ownerOut) *ownerOut = preferVertex ? AttribOwner::Point : AttribOwner::Vertex;
        return second;
    }
    return nullptr;
}

std::string Geometry::validate() const {
    if (points.all().empty() || points.all()[0].name != "P" || points.all()[0].tupleSize != 3) return "missing P attribute";
    if (primStart.size() != primClosed.size() + 1) return "primStart size mismatch";
    if (primStart.front() != 0) return "primStart[0] != 0";
    if ((size_t)primStart.back() != vertexPoint.size()) return "primStart.back() != vertex count";
    for (size_t r = 0; r + 1 < primStart.size(); ++r)
        if (primStart[r + 1] < primStart[r]) return "primStart not monotonic";
    if (vertices.size() != vertexPoint.size()) return "vertex attribute count mismatch";
    if (prims.size() != primClosed.size()) return "prim attribute count mismatch";
    if (detail.size() != 1) return "detail must have exactly one element";
    for (int32_t vp : vertexPoint)
        if (vp < 0 || (size_t)vp >= points.size()) return "vertex references invalid point";
    for (AttribOwner o : {AttribOwner::Point, AttribOwner::Vertex, AttribOwner::Primitive, AttribOwner::Detail}) {
        const AttributeSet& set = attribs(o);
        for (const auto& a : set.all())
            if (a.size() != set.size()) return "attribute '" + a.name + "' has wrong element count";
    }
    return {};
}

} // namespace vfx

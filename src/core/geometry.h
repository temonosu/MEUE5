// Houdini-style geometry: points / vertices / primitives / detail, each with named attributes.
// See docs/spec/03-data-model.md.
#pragma once
#include "core/data.h"
#include "core/math.h"

#include <deque>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace vfx {

enum class AttribOwner : uint8_t { Point = 0, Vertex, Primitive, Detail };
enum class AttribType : uint8_t { Float = 0, Int, String };

const char* attribOwnerName(AttribOwner o);
bool parseAttribOwner(std::string_view s, AttribOwner& out);

// One named attribute array. Float attributes have tupleSize 1..4 (float, vec2, vec3, vec4).
// Int and String attributes always have tupleSize 1.
struct Attribute {
    std::string name;
    AttribType type = AttribType::Float;
    int tupleSize = 1;
    std::vector<float> f;
    std::vector<int32_t> i;
    std::vector<std::string> s;
    float defF[4] = {0, 0, 0, 0};
    int32_t defI = 0;

    size_t size() const;
    void resize(size_t n);

    float getFloat(size_t idx, int comp = 0) const { return f[idx * tupleSize + comp]; }
    void setFloat(size_t idx, float v, int comp = 0) { f[idx * tupleSize + comp] = v; }
    Vec2 getVec2(size_t idx) const { const float* p = &f[idx * tupleSize]; return {p[0], tupleSize > 1 ? p[1] : 0.0f}; }
    Vec3 getVec3(size_t idx) const {
        const float* p = &f[idx * tupleSize];
        return {p[0], tupleSize > 1 ? p[1] : 0.0f, tupleSize > 2 ? p[2] : 0.0f};
    }
    Vec4 getVec4(size_t idx) const {
        const float* p = &f[idx * tupleSize];
        return {p[0], tupleSize > 1 ? p[1] : 0.0f, tupleSize > 2 ? p[2] : 0.0f, tupleSize > 3 ? p[3] : 0.0f};
    }
    void setVec2(size_t idx, Vec2 v) { float* p = &f[idx * tupleSize]; p[0] = v.x; if (tupleSize > 1) p[1] = v.y; }
    void setVec3(size_t idx, Vec3 v) {
        float* p = &f[idx * tupleSize];
        p[0] = v.x;
        if (tupleSize > 1) p[1] = v.y;
        if (tupleSize > 2) p[2] = v.z;
    }
    void setVec4(size_t idx, Vec4 v) {
        float* p = &f[idx * tupleSize];
        for (int c = 0; c < tupleSize && c < 4; ++c) p[c] = v[c];
    }
    // Copy element `src` of `from` (same type/tuple) into element `dst` of this.
    void copyFrom(const Attribute& from, size_t src, size_t dst);
    // Linear blend of float attributes: this[dst] = sum(w_k * from[idx_k]). Non-float copies the largest weight.
    void blendFrom(const Attribute& from, std::span<const int> idx, std::span<const float> w, size_t dst);
};

// A set of attributes that all have the same element count.
class AttributeSet {
public:
    size_t size() const { return count_; }
    void resize(size_t n);
    void clear() { attrs_.clear(); count_ = 0; }

    Attribute* find(std::string_view name);
    const Attribute* find(std::string_view name) const;
    bool has(std::string_view name) const { return find(name) != nullptr; }
    // Adds (or returns the existing, if type/tuple match; otherwise replaces) attribute.
    // The returned reference stays valid until the attribute is removed or the set is destroyed.
    Attribute& add(std::string_view name, AttribType type, int tupleSize, const float* defaults = nullptr);
    Attribute& addFloat(std::string_view name, int tupleSize = 1, float def = 0.0f);
    Attribute& addInt(std::string_view name, int def = 0);
    Attribute& addString(std::string_view name);
    bool remove(std::string_view name);

    // Attributes in creation order. A deque keeps element addresses stable: an `Attribute&` returned
    // by add*() / find() stays valid when further attributes are added (only remove() invalidates).
    std::deque<Attribute>& all() { return attrs_; }
    const std::deque<Attribute>& all() const { return attrs_; }

    // Make this set able to receive every attribute of `other` (creates missing ones with matching type).
    void matchAttributes(const AttributeSet& other);
    // Copy element src of `other` into element dst of this for every attribute name present in both.
    void copyElement(const AttributeSet& other, size_t src, size_t dst);
    // Keep only elements where keep[i] != 0 (stable).
    void compact(std::span<const uint8_t> keep);
    size_t memoryUsage() const;

private:
    std::deque<Attribute> attrs_;
    size_t count_ = 0;
};

// Geometry container.
//  - points:   shared positions ("P" vec3 always exists) and per-point attributes
//  - vertices: per-primitive corners; each references one point (vertexPoint)
//  - prims:    polygons (closed) or polylines (open); CSR layout via primStart (size primCount()+1)
//  - detail:   exactly one element of whole-geometry attributes
// Well-known attribute names follow Houdini: P, N, uv, Cd, Alpha, pscale, v, age, life, id, up, orient.
class Geometry final : public Data {
public:
    Geometry();
    DataType type() const override { return DataType::Geometry; }
    size_t memoryUsage() const override;

    AttributeSet points, vertices, prims, detail;
    std::vector<int32_t> vertexPoint; // vertex -> point index
    std::vector<int32_t> primStart;   // prim -> first vertex; primStart.back() == vertexCount()
    std::vector<uint8_t> primClosed;  // 1 = closed polygon, 0 = open polyline

    size_t pointCount() const { return points.size(); }
    size_t vertexCount() const { return vertexPoint.size(); }
    size_t primCount() const { return primClosed.size(); }

    AttributeSet& attribs(AttribOwner o);
    const AttributeSet& attribs(AttribOwner o) const;

    // --- points
    int addPoint(Vec3 p);
    int addPoints(size_t n); // returns index of the first new point
    Vec3 P(size_t i) const { return {pdata_()[i * 3], pdata_()[i * 3 + 1], pdata_()[i * 3 + 2]}; }
    void setP(size_t i, Vec3 p) { float* d = pdataMut_(); d[i * 3] = p.x; d[i * 3 + 1] = p.y; d[i * 3 + 2] = p.z; }
    Attribute& Pattr() { return points.all()[0]; }
    const Attribute& Pattr() const { return points.all()[0]; }

    // --- prims
    // Adds a primitive whose corners reference the given point indices; returns prim index.
    int addPrim(std::span<const int> pointIndices, bool closed = true);
    int addTriangle(int a, int b, int c) { int v[3] = {a, b, c}; return addPrim(v, true); }
    int addQuad(int a, int b, int c, int d) { int v[4] = {a, b, c, d}; return addPrim(v, true); }
    int primVertexStart(size_t prim) const { return primStart[prim]; }
    int primVertexCount(size_t prim) const { return primStart[prim + 1] - primStart[prim]; }
    int primPoint(size_t prim, int corner) const { return vertexPoint[primStart[prim] + corner]; }

    // --- whole-geometry operations
    BBox bounds() const;
    void transform(const Mat4& m); // transforms P, and N/v/up as directions (N with normal matrix)
    // Append `other` (attributes are unioned; missing values take defaults).
    void merge(const Geometry& other);
    // Area-weighted point normals from polygons, stored in point attribute "N".
    void computePointNormals();
    // Remove points/prims by mask (1 = delete). Prims referencing deleted points are removed too.
    void deletePoints(std::span<const uint8_t> del);
    // With removeUnusedPoints, points that only the deleted prims referenced are removed as well
    // (points that no prim ever referenced are kept).
    void deletePrims(std::span<const uint8_t> del, bool removeUnusedPoints = true);
    // Remove points no prim references. A geometry without prims (a point cloud) is left alone.
    void removeUnusedPoints();
    // Split every polygon with more than 3 corners into triangles (polylines are kept).
    void triangulate();
    // Triangulation of polygon `prim` as local corner indices (3 per triangle, corner k = vertex
    // primVertexStart(prim) + k). Convex polygons become a fan from corner 0; concave ones are ear
    // clipped. Always yields corners - 2 triangles; nothing for polylines.
    void polygonTriangles(size_t prim, std::vector<int>& outCorners) const;
    // Reverse winding of all polygons.
    void reverseWinding();

    // Triangle list (see polygonTriangles) as vertex indices (3 per triangle). Polylines are skipped.
    void triangleVertices(std::vector<int32_t>& outVertexIndices) const;
    size_t triangleCount() const;
    size_t polylineCount() const;

    // Find an attribute by name on point then vertex (or the reverse when preferVertex).
    const Attribute* findPointOrVertex(std::string_view name, AttribOwner* ownerOut = nullptr, bool preferVertex = true) const;

    // Checks structural invariants; returns empty string when valid, else a description.
    std::string validate() const;

private:
    // "P" is always the first point attribute (created by the constructor, never removed).
    const float* pdata_() const { return points.all()[0].f.data(); }
    float* pdataMut_() { return points.all()[0].f.data(); }
};

using GeometryPtr = std::shared_ptr<const Geometry>;
// Deep copy for nodes that modify their input (inputs are immutable).
inline std::shared_ptr<Geometry> cloneGeo(const GeometryPtr& g) { return g ? std::make_shared<Geometry>(*g) : std::make_shared<Geometry>(); }

} // namespace vfx

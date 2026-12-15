// Shared helpers for the tests of src/nodes/geo.
#pragma once
#include "test_util.h"

#include <vector>

namespace geotest {

using namespace vfxtest;

inline const Attribute& attr(const Geometry& g, const char* name, AttribOwner o = AttribOwner::Point) {
    const Attribute* a = g.attribs(o).find(name);
    REQUIRE_MESSAGE(a != nullptr, "missing attribute " << name);
    return *a;
}

// Total area of all polygons (fan triangulation).
inline double totalArea(const Geometry& g) {
    std::vector<int32_t> tv;
    g.triangleVertices(tv);
    double a = 0;
    for (size_t k = 0; k + 2 < tv.size(); k += 3) {
        Vec3 p0 = g.P(g.vertexPoint[tv[k]]), p1 = g.P(g.vertexPoint[tv[k + 1]]), p2 = g.P(g.vertexPoint[tv[k + 2]]);
        a += 0.5 * length(cross(p1 - p0, p2 - p0));
    }
    return a;
}

// Length of a primitive as a polyline (closed prims include the closing edge).
inline double primLength(const Geometry& g, size_t prim) {
    double L = 0;
    const int c = g.primVertexCount(prim);
    const int edges = g.primClosed[prim] ? c : c - 1;
    for (int k = 0; k < edges; ++k) L += distance(g.P(g.primPoint(prim, k)), g.P(g.primPoint(prim, (k + 1) % c)));
    return L;
}

// Recompute point normals from the winding and return them (the input is not modified).
inline std::vector<Vec3> windingNormals(const GeometryPtr& g) {
    auto c = cloneGeo(g);
    c->computePointNormals();
    const Attribute& n = *c->points.find("N");
    std::vector<Vec3> r(c->pointCount());
    for (size_t i = 0; i < r.size(); ++i) r[i] = n.getVec3(i);
    return r;
}

// Number of points whose winding normal points toward `outward(i)` (dot > 0).
template <class F> int countOutward(const GeometryPtr& g, F outward) {
    const std::vector<Vec3> n = windingNormals(g);
    int ok = 0;
    for (size_t i = 0; i < n.size(); ++i) ok += dot(n[i], outward(i)) > 0 ? 1 : 0;
    return ok;
}

inline json ramp01(float a, float b) {
    return json{{"interp", "linear"}, {"keys", json::array({json{{"pos", 0}, {"value", a}}, json{{"pos", 1}, {"value", b}}})}};
}

} // namespace geotest

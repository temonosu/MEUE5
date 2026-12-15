// Helpers shared by the liquid tests (tests/liquid). Spec: docs/spec/20-liquids.md
#pragma once
#include "test_util.h"

#include <map>
#include <utility>

namespace liquidtest {

using namespace vfx;

struct MeshCheck {
    bool watertight = true;  // every directed edge has exactly one opposite partner
    size_t badEdges = 0;
    double area = 0;
    double volume = 0;        // signed (positive for outward winding)
    size_t triangles = 0;
};

inline MeshCheck checkMesh(const Geometry& g) {
    MeshCheck m;
    std::vector<int32_t> tv;
    g.triangleVertices(tv);
    std::map<std::pair<int, int>, int> directed;
    for (size_t k = 0; k + 2 < tv.size(); k += 3) {
        const int a = g.vertexPoint[(size_t)tv[k]], b = g.vertexPoint[(size_t)tv[k + 1]], c = g.vertexPoint[(size_t)tv[k + 2]];
        const Vec3 pa = g.P((size_t)a), pb = g.P((size_t)b), pc = g.P((size_t)c);
        m.area += 0.5 * length(cross(pb - pa, pc - pa));
        m.volume += dot(pa, cross(pb, pc)) / 6.0;
        ++m.triangles;
        directed[{a, b}]++;
        directed[{b, c}]++;
        directed[{c, a}]++;
    }
    for (const auto& [e, n] : directed) {
        auto it = directed.find({e.second, e.first});
        if (n != 1 || it == directed.end() || it->second != 1) { m.watertight = false; ++m.badEdges; }
    }
    return m;
}

// Mean angle agreement of point N with the area-weighted face normals (1 = identical directions).
inline double normalAgreement(const Geometry& g) {
    const Attribute* N = g.points.find("N");
    if (!N) return 0;
    Geometry tmp(g);
    tmp.points.remove("N");
    tmp.computePointNormals();
    const Attribute* F = tmp.points.find("N");
    double s = 0;
    for (size_t i = 0; i < g.pointCount(); ++i) s += dot(N->getVec3(i), F->getVec3(i));
    return g.pointCount() ? s / (double)g.pointCount() : 0;
}

} // namespace liquidtest

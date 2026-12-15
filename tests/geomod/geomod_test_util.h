// Helpers and test-only input shapes for the geomod tests (test.box / test.sphere / test.lshape).
#pragma once
#include "test_util.h"

#include <map>
#include <set>
#include <vector>

namespace geomodtest {

using namespace vfx;

inline Vec3 newell(const Geometry& g, size_t r) {
    Vec3 n(0);
    const int s = g.primVertexStart(r), c = g.primVertexCount(r);
    for (int k = 0; k < c; ++k) {
        Vec3 a = g.P(g.vertexPoint[s + k]), b = g.P(g.vertexPoint[s + (k + 1) % c]);
        n += cross(a, b);
    }
    return n * 0.5f; // vector area
}
inline Vec3 centroid(const Geometry& g, size_t r) {
    Vec3 c(0);
    for (int k = 0; k < g.primVertexCount(r); ++k) c += g.P(g.primPoint(r, k));
    return c / (float)g.primVertexCount(r);
}
inline double totalArea(const Geometry& g) {
    double a = 0;
    for (size_t r = 0; r < g.primCount(); ++r)
        if (g.primClosed[r]) a += length(newell(g, r));
    return a;
}
// Signed volume enclosed by the polygons (positive when they face outward).
inline double volume(const Geometry& g, int piece = -1) {
    const Attribute* pa = g.prims.find("piece");
    double v = 0;
    for (size_t r = 0; r < g.primCount(); ++r) {
        if (piece >= 0 && pa && pa->i[r] != piece) continue;
        const int c = g.primVertexCount(r);
        const Vec3 p0 = g.P(g.primPoint(r, 0));
        for (int k = 1; k + 1 < c; ++k) v += dot(p0, cross(g.P(g.primPoint(r, k)), g.P(g.primPoint(r, k + 1)))) / 6.0;
    }
    return v;
}
// Every directed edge has an opposite twin: a closed, consistently oriented surface.
inline bool closedSurface(const Geometry& g, int piece = -1) {
    const Attribute* pa = g.prims.find("piece");
    std::map<std::pair<int, int>, int> e;
    for (size_t r = 0; r < g.primCount(); ++r) {
        if (piece >= 0 && pa && pa->i[r] != piece) continue;
        const int c = g.primVertexCount(r);
        for (int k = 0; k < c; ++k) e[{g.primPoint(r, k), g.primPoint(r, (k + 1) % c)}]++;
    }
    for (const auto& [k, n] : e)
        if (n != 1 || !e.count({k.second, k.first})) return false;
    return !e.empty();
}

inline void fixOutward(Geometry& g, Vec3 inside) {
    for (size_t r = 0; r < g.primCount(); ++r)
        if (dot(newell(g, r), centroid(g, r) - inside) < 0) {
            const int s = g.primVertexStart(r), c = g.primVertexCount(r);
            std::reverse(g.vertexPoint.begin() + s + 1, g.vertexPoint.begin() + s + c);
        }
}

struct RegisterShapes {
    RegisterShapes() {
        NodeRegistry& reg = NodeRegistry::instance();
        if (reg.find("test.box")) return;
        {
            NodeTypeDef d;
            d.name = "test.box";
            d.outputs = {geoOut()};
            d.params = {P::Vec3("size", 1, 1, 1), P::Vec3("center", 0, 0, 0)};
            d.cook = [](CookContext& ctx) {
                auto g = std::make_shared<Geometry>();
                const Vec3 s = ctx.v3("size"), c = ctx.v3("center");
                for (int i = 0; i < 8; ++i) g->addPoint(c + Vec3((i & 1) ? 0.5f : -0.5f, (i & 2) ? 0.5f : -0.5f, (i & 4) ? 0.5f : -0.5f) * s);
                const int f[6][4] = {{0, 1, 3, 2}, {4, 5, 7, 6}, {0, 1, 5, 4}, {2, 3, 7, 6}, {0, 2, 6, 4}, {1, 3, 7, 5}};
                for (const auto& q : f) g->addQuad(q[0], q[1], q[2], q[3]);
                fixOutward(*g, c);
                g->computePointNormals();
                ctx.setOutput(g);
            };
            reg.add(d);
        }
        {
            NodeTypeDef d;
            d.name = "test.sphere";
            d.outputs = {geoOut()};
            d.params = {P::Float("radius", 1), P::Int("rows", 12), P::Int("columns", 24)};
            d.cook = [](CookContext& ctx) {
                auto g = std::make_shared<Geometry>();
                const float r = ctx.f("radius");
                const int rows = ctx.i("rows"), cols = ctx.i("columns");
                const int top = g->addPoint(Vec3(0, r, 0));
                for (int j = 1; j < rows; ++j)
                    for (int i = 0; i < cols; ++i) {
                        const float th = kPi * j / rows, ph = kTwoPi * i / cols;
                        g->addPoint(Vec3(std::sin(th) * std::cos(ph), std::cos(th), std::sin(th) * std::sin(ph)) * r);
                    }
                const int bot = g->addPoint(Vec3(0, -r, 0));
                auto ring = [&](int j, int i) { return 1 + (j - 1) * cols + (i % cols); };
                for (int i = 0; i < cols; ++i) {
                    g->addTriangle(top, ring(1, i), ring(1, i + 1));
                    g->addTriangle(bot, ring(rows - 1, i), ring(rows - 1, i + 1));
                    for (int j = 1; j + 1 < rows; ++j) g->addQuad(ring(j, i), ring(j + 1, i), ring(j + 1, i + 1), ring(j, i + 1));
                }
                fixOutward(*g, Vec3(0));
                Attribute& N = g->points.addFloat("N", 3);
                for (size_t p = 0; p < g->pointCount(); ++p) N.setVec3(p, normalize(g->P(p)));
                ctx.setOutput(g);
            };
            reg.add(d);
        }
        {
            NodeTypeDef d;
            d.name = "test.lshape"; // concave L in the XZ plane; corner 0 cannot see corner 2 (fan fails)
            d.outputs = {geoOut()};
            d.cook = [](CookContext& ctx) {
                auto g = std::make_shared<Geometry>();
                const float xz[6][2] = {{2, 1}, {1, 1}, {1, 2}, {0, 2}, {0, 0}, {2, 0}};
                std::vector<int> idx;
                for (const auto& q : xz) idx.push_back(g->addPoint(Vec3(q[0], 0, q[1])));
                g->addPrim(idx, true);
                ctx.setOutput(g);
            };
            reg.add(d);
        }
    }
};
inline RegisterShapes registerShapes;

} // namespace geomodtest

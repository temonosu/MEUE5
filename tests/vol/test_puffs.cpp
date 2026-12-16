// Tests of vol.puffs (toon puffs). Spec: docs/spec/25-toon.md §5 (REQ-TOON-030..033)
#include "test_util.h"

#include <cmath>
#include <cstring>

using namespace vfxtest;

namespace {

// toontest.points: two points with pscale (for the points input).
struct RegisterPuffTestNodes {
    RegisterPuffTestNodes() {
        NodeTypeDef d;
        d.name = "toontest.points";
        d.label = "Toon Test Points";
        d.category = "Test";
        d.description = "Two points with pscale for the vol.puffs tests.";
        d.outputs = {geoOut()};
        d.cook = [](CookContext& ctx) {
            auto g = std::make_shared<Geometry>();
            g->addPoints(2);
            g->setP(0, Vec3(-0.4f, 1.0f, 0.1f));
            g->setP(1, Vec3(0.35f, 1.2f, -0.2f));
            Attribute& ps = g->points.addFloat("pscale", 1, 0.0f);
            ps.setFloat(0, 0.3f);
            ps.setFloat(1, 0.22f);
            ctx.setOutput(g);
        };
        NodeRegistry::instance().add(d);
    }
} registerPuffTestNodes;

size_t occupied(const Volume& v) {
    size_t n = 0;
    for (float f : v.data) n += f > 0 ? 1 : 0;
    return n;
}
bool sameBits(const Volume& a, const Volume& b) {
    return a.data.size() == b.data.size() && std::memcmp(a.data.data(), b.data.data(), a.data.size() * sizeof(float)) == 0;
}
bool warned(TestGraph& t, const Node& n, const char* what) {
    const NodeStatus* st = t.eval.status(n.id);
    if (!st) return false;
    for (const std::string& w : st->warnings)
        if (w.find(what) != std::string::npos) return true;
    return false;
}

} // namespace

TEST_CASE("REQ-TOON-030: vol.puffs burst: binary density, growth, erosion, union of spheres, seeds, clipping") {
    checkNodeMetadata("vol.puffs");
    TestGraph t;
    Node& p = t.add("vol.puffs", {{"resolution", 40}, {"start_frame", 0}, {"duration", 20}, {"stagger", 0}, {"edge_softness", 0}});
    // Binary density with edge_softness 0.
    const auto mid = t.volume(p, 8);
    for (float f : mid->data) CHECK((f == 0.0f || f == 1.0f));
    CHECK(occupied(*mid) > 100);
    // Growth over [0, grow_time] (0.3 of 20 frames), erosion after erode_start (0.55), empty at the end.
    const size_t g1 = occupied(*t.volume(p, 1)), g3 = occupied(*t.volume(p, 3)), g5 = occupied(*t.volume(p, 5));
    CHECK(g1 < g3);
    CHECK(g3 < g5);
    const size_t e1 = occupied(*t.volume(p, 14)), e2 = occupied(*t.volume(p, 16)), e3 = occupied(*t.volume(p, 18));
    CHECK(e1 > e2);
    CHECK(e2 > e3);
    CHECK(occupied(*t.volume(p, 20)) == 0);
    CHECK(occupied(*t.volume(p, 25)) == 0);

    // billow 0, blend 0, no erosion, fixed size: exactly the union of the input spheres.
    Node& pts = t.add("toontest.points");
    Node& u = t.add("vol.puffs", {{"resolution", 48}, {"size", json::array({2, 2, 2})}, {"center", json::array({0, 1, 0})}, {"start_frame", 0},
                                  {"billow", 0}, {"blend", 0}, {"erode_start", 1}, {"edge_softness", 0}, {"radius_random", 0},
                                  {"start_scale", 1}, {"end_scale", 1}, {"expand", 0}, {"rise", 0}, {"density", 2}});
    t.link(pts, u);
    const auto uv = t.volume(u, 7);
    int checked = 0;
    for (int z = 0; z < uv->nz; ++z)
        for (int y = 0; y < uv->ny; ++y)
            for (int x = 0; x < uv->nx; ++x) {
                const Vec3 c = uv->cellCenter(x, y, z);
                const float d = std::min(length(c - Vec3(-0.4f, 1.0f, 0.1f)) - 0.3f, length(c - Vec3(0.35f, 1.2f, -0.2f)) - 0.22f);
                if (std::abs(d) < 1e-4f) continue;
                CHECK(uv->scalar(x, y, z) == (d < 0 ? 2.0f : 0.0f));
                ++checked;
            }
    CHECK(checked > 100000);

    // Seeds.
    Node& s0 = t.add("vol.puffs", {{"resolution", 32}, {"start_frame", 0}, {"seed", 3}});
    Node& s1 = t.add("vol.puffs", {{"resolution", 32}, {"start_frame", 0}, {"seed", 3}});
    Node& s2 = t.add("vol.puffs", {{"resolution", 32}, {"start_frame", 0}, {"seed", 4}});
    CHECK(sameBits(*t.volume(s0, 9), *t.volume(s1, 9)));
    CHECK(!sameBits(*t.volume(s0, 9), *t.volume(s2, 9)));
    CHECK(!warned(t, s0, "clipped"));
    // Clipping warning when the box is too small.
    Node& small = t.add("vol.puffs", {{"resolution", 24}, {"start_frame", 0}, {"size", json::array({0.8, 0.8, 0.8})}});
    t.volume(small, 10);
    CHECK(warned(t, small, "clipped"));
}

TEST_CASE("REQ-TOON-031: vol.puffs stream loops exactly") {
    TestGraph t;
    Node& p = t.add("vol.puffs", {{"mode", "stream"}, {"resolution", 32}, {"start_frame", 0}, {"duration", 24}, {"count", 12}});
    const auto a = t.volume(p, 0), b = t.volume(p, 24), c = t.volume(p, 12), d = t.volume(p, 48);
    CHECK(sameBits(*a, *b));
    CHECK(sameBits(*a, *d));
    CHECK(!sameBits(*a, *c));
    for (int f : {3, 7, 15, 21}) CHECK(occupied(*t.volume(p, f)) > 50); // puffs of every phase: never empty
    // Same with a start frame and the heat output.
    Node& q = t.add("vol.puffs", {{"mode", "stream"}, {"resolution", 24}, {"start_frame", 5}, {"duration", 16}, {"heat", 1}});
    CHECK(sameBits(*t.volume(q, 9, 1), *t.volume(q, 25, 1)));
    CHECK(sameBits(*t.volume(q, 9, 0), *t.volume(q, 25, 0)));
}

TEST_CASE("REQ-TOON-032: vol.puffs heat output") {
    TestGraph t;
    Node& p = t.add("vol.puffs", {{"resolution", 40}, {"start_frame", 0}, {"duration", 20}, {"stagger", 0}, {"heat", 1}, {"heat_depth", 0.2},
                                  {"erode_start", 1}, {"count", 1}, {"spread", json::array({0, 0, 0})}, {"expand", 0}, {"rise", 0}, {"radius_random", 0}});
    const auto den = t.volume(p, 4, 0), heat = t.volume(p, 4, 1);
    REQUIRE(den->data.size() == heat->data.size());
    float core = 0, edge = 1e9f;
    for (size_t i = 0; i < den->data.size(); ++i) {
        if (den->data[i] == 0) CHECK(heat->data[i] == 0.0f);
    }
    // Core (the blob centre, origin 0,0.7,0) is hotter than a voxel near the surface.
    auto at = [&](Vec3 w) {
        const Vec3 cs = heat->cellSize();
        const int x = (int)((w.x - heat->bmin.x) / cs.x), y = (int)((w.y - heat->bmin.y) / cs.y), z = (int)((w.z - heat->bmin.z) / cs.z);
        return heat->scalar(x, y, z);
    };
    core = at(Vec3(0, 0.7f, 0));
    for (size_t i = 0; i < den->data.size(); ++i)
        if (den->data[i] > 0 && heat->data[i] > 0) edge = std::min(edge, heat->data[i]);
    CHECK(core > 0.5f);
    CHECK(edge < core * 0.5f);
    auto mean = [](const Volume& v) {
        double s = 0;
        for (float f : v.data) s += f;
        return s / (double)v.data.size();
    };
    CHECK(mean(*t.volume(p, 16, 1)) < mean(*t.volume(p, 4, 1)));
    t.set(p, "heat", 0);
    for (float f : t.volume(p, 4, 1)->data) CHECK(f == 0.0f);
}

TEST_CASE("REQ-TOON-033: vol.puffs points input makes one puff per point") {
    TestGraph t;
    Node& pts = t.add("toontest.points");
    Node& p = t.add("vol.puffs", {{"resolution", 48}, {"size", json::array({2, 2, 2})}, {"center", json::array({0, 1, 0})}, {"start_frame", 0},
                                  {"radius_random", 0}, {"start_scale", 1}, {"end_scale", 1}, {"expand", 0}, {"rise", 0}, {"erode_start", 1}});
    t.link(pts, p);
    const auto v = t.volume(p, 3);
    auto at = [&](Vec3 w) { return v->sampleScalar(w); };
    CHECK(at(Vec3(-0.4f, 1.0f, 0.1f)) > 0.5f);
    CHECK(at(Vec3(0.35f, 1.2f, -0.2f)) > 0.5f);
    CHECK(at(Vec3(0.8f, 0.2f, 0.8f)) == 0.0f);
    CHECK(at(Vec3(-0.8f, 1.8f, -0.8f)) == 0.0f);
    // The smaller pscale gives the smaller puff.
    size_t nearA = 0, nearB = 0;
    for (int z = 0; z < v->nz; ++z)
        for (int y = 0; y < v->ny; ++y)
            for (int x = 0; x < v->nx; ++x) {
                if (v->scalar(x, y, z) <= 0.5f) continue;
                const Vec3 c = v->cellCenter(x, y, z);
                if (length(c - Vec3(-0.4f, 1.0f, 0.1f)) < length(c - Vec3(0.35f, 1.2f, -0.2f))) ++nearA;
                else ++nearB;
            }
    CHECK(nearA > nearB);
}

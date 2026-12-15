// Rigid-body module tests. Spec: docs/spec/17-rigid-bodies.md
#include "test_util.h"

#include "core/image_io.h"
#include "export/export.h"

#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <set>

using namespace vfxtest;
namespace fs = std::filesystem;

namespace {

// ---------------------------------------------------------------- test-only geometry source

// test.rbdgeo: outputs the geometry stored under its `key` (each test uses its own keys so the
// simulation signature changes with the content).
std::map<std::string, GeometryPtr>& store() {
    static std::map<std::string, GeometryPtr> m;
    return m;
}

struct RegisterPhysTestNodes {
    RegisterPhysTestNodes() {
        NodeTypeDef d;
        d.name = "test.rbdgeo";
        d.outputs = {geoOut()};
        d.params = {P::String("key", "")};
        d.cook = [](CookContext& ctx) {
            auto it = store().find(ctx.s("key"));
            ctx.setOutput(it != store().end() ? it->second : std::make_shared<Geometry>());
        };
        NodeRegistry::instance().add(d);
    }
} registerPhysTestNodes;

// Closed box with 8 shared corner points and 6 outward quads (CCW seen from outside).
void addBox(Geometry& g, Vec3 c, Vec3 size, int piece = -1) {
    const Vec3 h = size * 0.5f;
    const int b = (int)g.pointCount();
    for (int k = 0; k < 8; ++k) g.addPoint(c + Vec3((k & 1) ? h.x : -h.x, (k & 2) ? h.y : -h.y, (k & 4) ? h.z : -h.z));
    const int f[6][4] = {{0, 2, 3, 1}, {4, 5, 7, 6}, {0, 1, 5, 4}, {2, 6, 7, 3}, {0, 4, 6, 2}, {1, 3, 7, 5}};
    Attribute* pr = piece >= 0 ? &g.prims.addInt("piece", 0) : nullptr;
    for (const auto& q : f) {
        const int r = g.addQuad(b + q[0], b + q[1], b + q[2], b + q[3]);
        if (pr) pr->i[(size_t)r] = piece;
    }
}

GeometryPtr boxes(std::initializer_list<std::pair<Vec3, Vec3>> list, bool pieceAttr = true) {
    auto g = std::make_shared<Geometry>();
    int k = 0;
    for (const auto& [c, s] : list) addBox(*g, c, s, pieceAttr ? k++ : -1);
    return g;
}

Node& source(TestGraph& t, const std::string& key, GeometryPtr g) {
    store()[key] = std::move(g);
    return t.add("test.rbdgeo", {{"key", key}});
}

json v3(float x, float y, float z) { return json::array({x, y, z}); }

// Per-piece points (output 1).
[[maybe_unused]] GeometryPtr piecePts(TestGraph& t, const Node& sim, double frame) { return t.geo(sim, frame, 1); }
[[maybe_unused]] Vec3 com(TestGraph& t, const Node& sim, double frame, size_t piece = 0) { return piecePts(t, sim, frame)->P(piece); }
[[maybe_unused]] int activeOf(const Geometry& g, size_t k) { return g.points.find("active")->i[k]; }
[[maybe_unused]] Vec3 velOf(const Geometry& g, size_t k) { return g.points.find("v")->getVec3(k); }
[[maybe_unused]] Vec4 orientOf(const Geometry& g, size_t k) { return g.points.find("orient")->getVec4(k); }

[[maybe_unused]] Vec3 rotateQ(Vec4 q, Vec3 v) {
    const Vec3 u(q.x, q.y, q.z);
    const Vec3 tt = cross(u, v) * 2.0f;
    return v + tt * q.w + cross(u, tt);
}

[[maybe_unused]] float minY(const Geometry& g) {
    float y = 1e30f;
    for (size_t i = 0; i < g.pointCount(); ++i) y = std::min(y, g.P(i).y);
    return y;
}

bool sameP(const Geometry& a, const Geometry& b) {
    if (a.pointCount() != b.pointCount()) return false;
    return a.Pattr().f == b.Pattr().f;
}

std::string warnings(TestGraph& t, const Node& n) {
    std::string w;
    if (const NodeStatus* s = t.eval.status(n.id))
        for (const auto& m : s->warnings) w += m + "\n";
    return w;
}

[[maybe_unused]] std::string freshDir(const std::string& name) {
    const fs::path p = fs::temp_directory_path() / "vfxtool_phys_tests" / name;
    fs::remove_all(p);
    fs::create_directories(p);
    return p.string();
}

// No-gravity, no-ground world for kinematics tests.
[[maybe_unused]] void vacuum(TestGraph& t, Node& sim) {
    t.set(sim, "gravity", v3(0, 0, 0));
    t.set(sim, "ground", false);
    t.set(sim, "linear_damping", 0);
    t.set(sim, "angular_damping", 0);
}

} // namespace

#if VFX_HAVE_JOLT
// ---------------------------------------------------------------- REQ-RBD-001

TEST_CASE("REQ-RBD-001: sim.rigidbody identifies pieces and keeps the input attributes") {
    TestGraph t;
    // (a) prim piece from geo.voronoifracture
    Node& box = t.add("geo.box", {{"size", v3(1, 1, 1)}, {"center", v3(0, 2, 0)}});
    Node& frac = t.add("geo.voronoifracture", {{"count", 8}, {"seed", 3}});
    t.link(box, frac);
    Node& sim = t.add("sim.rigidbody");
    t.link(frac, sim);
    CHECK(piecePts(t, sim, 0)->pointCount() == 8);
    auto in = t.geo(frac);
    auto out0 = t.geo(sim, 0);
    CHECK(sameP(*in, *out0)); // start frame = input exactly
    for (const char* a : {"piece", "inside"}) CHECK(out0->prims.has(a));
    CHECK(out0->vertices.has("uv"));
    CHECK(out0->vertices.has("N"));
    CHECK(out0->points.has("piece"));

    // (b) point piece only, (c) connected components
    auto pointPiece = boxes({{Vec3(0, 1, 0), Vec3(0.5f)}, {Vec3(2, 1, 0), Vec3(0.5f)}}, false);
    {
        auto g = std::const_pointer_cast<Geometry>(pointPiece);
        Attribute& pp = g->points.addInt("piece");
        for (size_t i = 0; i < g->pointCount(); ++i) pp.i[i] = i < 8 ? 7 : 9;
    }
    Node& srcB = source(t, "rbd001_point", pointPiece);
    Node& simB = t.add("sim.rigidbody");
    t.link(srcB, simB);
    auto ptsB = piecePts(t, simB, 0);
    REQUIRE(ptsB->pointCount() == 2);
    CHECK(ptsB->points.find("piece")->i[0] == 7);
    CHECK(ptsB->points.find("piece")->i[1] == 9);

    auto comp = boxes({{Vec3(0, 1, 0), Vec3(0.5f)}, {Vec3(2, 1, 0), Vec3(0.5f)}, {Vec3(4, 1, 0), Vec3(0.5f)}}, false);
    {
        auto g = std::const_pointer_cast<Geometry>(comp);
        g->points.addFloat("foo", 1, 3.5f);
        g->detail.addFloat("bar", 1, 2.0f);
        Attribute& n = g->points.addFloat("N", 3);
        for (size_t i = 0; i < g->pointCount(); ++i) n.setVec3(i, Vec3(0, 1, 0));
    }
    Node& srcC = source(t, "rbd001_comp", comp);
    Node& simC = t.add("sim.rigidbody", {{"initial_angular_velocity", v3(0, 0, 2)}, {"initial_velocity", v3(0.5f, 0, 0)}});
    vacuum(t, simC);
    t.link(srcC, simC);
    auto ptsC = piecePts(t, simC, 20);
    REQUIRE(ptsC->pointCount() == 3);
    auto outC = t.geo(simC, 20);
    CHECK(outC->pointCount() == comp->pointCount());
    CHECK(outC->points.has("foo"));
    CHECK(outC->detail.has("bar"));
    REQUIRE(outC->prims.find("piece"));
    CHECK(outC->prims.find("piece")->i[6] == 1);
    // N follows the rotation, v = v + w x r, edge lengths kept.
    const Vec4 q = orientOf(*ptsC, 0);
    CHECK(std::abs(q.w) < 0.99f); // rotated
    const Attribute* n = outC->points.find("N");
    const Attribute* vv = outC->points.find("v");
    for (size_t i = 0; i < 8; ++i) {
        CHECK(length(n->getVec3(i) - rotateQ(q, Vec3(0, 1, 0))) < 1e-4f);
        const Vec3 expect = velOf(*ptsC, 0) + cross(ptsC->points.find("w")->getVec3(0), outC->P(i) - ptsC->P(0));
        CHECK(length(vv->getVec3(i) - expect) < 1e-3f);
    }
    for (size_t r = 0; r < outC->primCount(); ++r)
        for (int k = 0; k < 4; ++k) {
            const int a = outC->primPoint(r, k), b = outC->primPoint(r, (k + 1) % 4);
            CHECK(std::abs(length(outC->P(a) - outC->P(b)) - length(comp->P(a) - comp->P(b))) < 1e-4f);
        }

    // Points shared by two pieces are duplicated; the count stays constant over time.
    auto shared = std::make_shared<Geometry>();
    for (int k = 0; k < 4; ++k) shared->addPoint(Vec3((float)(k & 1), 1.0f + (float)(k >> 1), 0));
    shared->addPoint(Vec3(0.5f, 1.5f, 0.5f));
    shared->addTriangle(0, 1, 4);
    shared->addTriangle(1, 3, 4); // shares 1 and 4 with piece 0 below
    Attribute& pr = shared->prims.addInt("piece");
    pr.i[0] = 0;
    pr.i[1] = 1;
    Node& srcS = source(t, "rbd001_shared", shared);
    Node& simS = t.add("sim.rigidbody");
    t.link(srcS, simS);
    const size_t c0 = t.geo(simS, 0)->pointCount();
    CHECK(c0 == 7);
    CHECK(t.geo(simS, 15)->pointCount() == c0);
}

// ---------------------------------------------------------------- REQ-RBD-002 / 003

TEST_CASE("REQ-RBD-002: convex hull, box and sphere shapes rest at their size; flat pieces fall back to boxes") {
    for (const char* shape : {"convex_hull", "box", "sphere"}) {
        CAPTURE(shape);
        TestGraph t;
        Node& src = source(t, std::string("rbd002_") + shape, boxes({{Vec3(0, 2.5f, 0), Vec3(1)}}));
        Node& sim = t.add("sim.rigidbody", {{"shape", shape}});
        t.link(src, sim);
        const Vec3 c = com(t, sim, 90);
        CHECK(std::abs(c.y - 0.5f) < 0.02f);
        CHECK(std::abs(c.x) < 0.05f);
    }
    {
        // A smooth sphere mesh (thousands of hull points, more than Jolt keeps): one piece, rests on its radius.
        TestGraph t;
        Node& sph = t.add("geo.sphere", {{"radius", 0.3}, {"rows", 48}, {"columns", 96}, {"center", v3(0, 1, 0)}});
        Node& sim = t.add("sim.rigidbody");
        t.link(sph, sim);
        auto pts = piecePts(t, sim, 90);
        REQUIRE(pts->pointCount() == 1);
        CHECK(std::abs(pts->P(0).y - 0.3f) < 0.02f);
        CHECK(warnings(t, sim).empty());
    }
    TestGraph t;
    auto tri = std::make_shared<Geometry>();
    tri->addPoint(Vec3(0, 1, 0));
    tri->addPoint(Vec3(0.3f, 1, 0));
    tri->addPoint(Vec3(0, 1, 0.3f));
    tri->addTriangle(0, 2, 1);
    Node& src = source(t, "rbd002_tri", tri);
    Node& sim = t.add("sim.rigidbody", {{"min_size", 0.02}});
    t.link(src, sim);
    auto out = t.geo(sim, 60);
    CHECK(warnings(t, sim).find("min_size") != std::string::npos);
    CHECK(minY(*out) > -0.03f);
    CHECK(minY(*out) < 0.05f);
}

TEST_CASE("REQ-RBD-003: a dropped box comes to rest on the ground and sleeps") {
    for (bool sleep : {true, false}) {
        CAPTURE(sleep);
        TestGraph t;
        Node& src = source(t, std::string("rbd003_") + (sleep ? "s" : "n"), boxes({{Vec3(0, 2.5f, 0), Vec3(1)}}));
        Node& sim = t.add("sim.rigidbody", {{"sleep", sleep}, {"ground_y", 0.0}});
        t.link(src, sim);
        auto out = t.geo(sim, 90);
        CHECK(std::abs(minY(*out)) < 0.01f);
        auto pts = piecePts(t, sim, 90);
        CHECK(length(velOf(*pts, 0)) < 0.05f);
        if (sleep) CHECK(activeOf(*pts, 0) == 2);
        else CHECK(activeOf(*pts, 0) == 1);
    }
    // Ground height is respected.
    TestGraph t;
    Node& src = source(t, "rbd003_gy", boxes({{Vec3(0, 2.5f, 0), Vec3(1)}}));
    Node& sim = t.add("sim.rigidbody", {{"ground_y", 0.75}});
    t.link(src, sim);
    CHECK(std::abs(minY(*t.geo(sim, 90)) - 0.75f) < 0.01f);
}

// ---------------------------------------------------------------- REQ-RBD-004 / 005 / 006 / 007

TEST_CASE("REQ-RBD-004: a stack of five boxes stays stacked") {
    TestGraph t;
    auto g = std::make_shared<Geometry>();
    for (int k = 0; k < 5; ++k) addBox(*g, Vec3(0, 0.25f + 0.501f * k, 0), Vec3(0.5f), k);
    Node& src = source(t, "rbd004", g);
    Node& sim = t.add("sim.rigidbody", {{"substeps", 4}});
    t.link(src, sim);
    auto pts = piecePts(t, sim, 120);
    for (size_t k = 0; k < 5; ++k) {
        CAPTURE(k);
        const Vec3 c = pts->P(k);
        CHECK(std::hypot(c.x, c.z) < 0.02f);
        CHECK(std::abs(c.y - (0.25f + 0.5f * (float)k)) < 0.01f);
    }
}

TEST_CASE("REQ-RBD-005: colliding bodies do not pass through each other") {
    TestGraph t;
    auto g = boxes({{Vec3(-1.5f, 1, 0), Vec3(1)}, {Vec3(1.5f, 1, 0), Vec3(1)}});
    {
        auto m = std::const_pointer_cast<Geometry>(g);
        Attribute& v = m->points.addFloat("v", 3);
        for (size_t i = 0; i < m->pointCount(); ++i) v.setVec3(i, Vec3(i < 8 ? 4.0f : -4.0f, 0, 0));
    }
    Node& src = source(t, "rbd005", g);
    Node& sim = t.add("sim.rigidbody");
    vacuum(t, sim);
    t.link(src, sim);
    float worst = 0;
    for (int f = 0; f <= 40; ++f) {
        auto out = t.geo(sim, f);
        float maxA = -1e30f, minB = 1e30f;
        for (size_t i = 0; i < 8; ++i) maxA = std::max(maxA, out->P(i).x);
        for (size_t i = 8; i < 16; ++i) minB = std::min(minB, out->P(i).x);
        worst = std::max(worst, maxA - minB);
    }
    CHECK(worst < 0.03f);
    auto pts = piecePts(t, sim, 40);
    CHECK(pts->P(1).x - pts->P(0).x > 0.97f);           // never passed each other
    CHECK(velOf(*pts, 1).x - velOf(*pts, 0).x >= -1e-3f); // separating or at rest
}

TEST_CASE("REQ-RBD-006: total energy never grows") {
    TestGraph t;
    auto g = std::make_shared<Geometry>();
    for (int k = 0; k < 6; ++k) addBox(*g, Vec3(-1.5f + 0.6f * k, 1.0f + 0.4f * k, 0.1f * k), Vec3(0.4f, 0.3f, 0.5f), k);
    Node& src = source(t, "rbd006", g);
    Node& sim = t.add("sim.rigidbody", {{"shape", "box"}, {"restitution", 0.5}, {"initial_angular_velocity", v3(1, 2, 0.5f)}, {"linear_damping", 0}, {"angular_damping", 0}});
    t.link(src, sim);
    auto energy = [&](int f) {
        auto pts = piecePts(t, sim, f);
        double e = 0;
        for (size_t k = 0; k < pts->pointCount(); ++k) {
            const float m = pts->points.find("mass")->f[k];
            const Vec3 sz = pts->points.find("size")->getVec3(k);
            const Vec4 q = orientOf(*pts, k);
            const Vec3 wb = rotateQ(Vec4(-q.x, -q.y, -q.z, q.w), pts->points.find("w")->getVec3(k)); // body frame
            const Vec3 I(m / 12 * (sz.y * sz.y + sz.z * sz.z), m / 12 * (sz.x * sz.x + sz.z * sz.z), m / 12 * (sz.x * sz.x + sz.y * sz.y));
            e += 0.5 * m * length2(velOf(*pts, k)) + 0.5 * (I.x * wb.x * wb.x + I.y * wb.y * wb.y + I.z * wb.z * wb.z) + m * 9.8 * pts->P(k).y;
        }
        return e;
    };
    const double e0 = energy(0);
    REQUIRE(e0 > 0);
    double emax = 0;
    for (int f = 1; f <= 90; ++f) emax = std::max(emax, energy(f));
    CHECK(emax <= e0 * 1.02);
    CHECK(energy(90) < e0); // inelastic contacts dissipate
}

TEST_CASE("REQ-RBD-007: restitution and friction have monotonic effects") {
    std::vector<float> bounce;
    for (float r : {0.0f, 0.4f, 0.8f}) {
        TestGraph t;
        Node& src = source(t, "rbd007_r" + std::to_string(r), boxes({{Vec3(0, 2.25f, 0), Vec3(0.5f)}}));
        Node& sim = t.add("sim.rigidbody", {{"shape", "sphere"}, {"restitution", r}, {"substeps", 4}, {"sleep", false}});
        t.link(src, sim);
        // Highest point after the first ground contact.
        bool hit = false;
        float best = 0, prev = 1e9f;
        for (int f = 1; f <= 60; ++f) {
            const float y = com(t, sim, f).y;
            if (!hit && y > prev + 1e-4f) hit = true;
            if (hit) best = std::max(best, y);
            prev = y;
        }
        bounce.push_back(best);
    }
    CHECK(bounce[0] < 0.30f);
    CHECK(bounce[1] > bounce[0] + 0.05f);
    CHECK(bounce[2] > bounce[1] + 0.05f);

    std::vector<float> slide;
    for (float fr : {0.1f, 0.5f, 1.0f}) {
        TestGraph t;
        Node& src = source(t, "rbd007_f" + std::to_string(fr), boxes({{Vec3(0, 0.26f, 0), Vec3(0.5f)}}));
        Node& sim = t.add("sim.rigidbody", {{"friction", fr}, {"initial_velocity", v3(4, 0, 0)}, {"restitution", 0}});
        t.link(src, sim);
        slide.push_back(com(t, sim, 120).x);
    }
    CHECK(slide[0] > slide[1] + 0.2f);
    CHECK(slide[1] > slide[2] + 0.1f);
}

// ---------------------------------------------------------------- REQ-RBD-008

TEST_CASE("REQ-RBD-008: initial velocities, point v / w, gravity, damping and time scale") {
    const auto g = boxes({{Vec3(0, 5, 0), Vec3(0.5f)}});
    {
        TestGraph t;
        Node& src = source(t, "rbd008_v", g);
        Node& sim = t.add("sim.rigidbody", {{"initial_velocity", v3(1, 0, 0)}});
        vacuum(t, sim);
        t.link(src, sim);
        CHECK(std::abs(com(t, sim, 30).x - 1.0f) < 0.01f);
        t.set(sim, "time_scale", 0.5);
        CHECK(std::abs(com(t, sim, 30).x - 0.5f) < 0.005f);
    }
    {
        TestGraph t;
        Node& src = source(t, "rbd008_g", g);
        Node& sim = t.add("sim.rigidbody", {{"ground", false}, {"linear_damping", 0}, {"substeps", 4}});
        t.link(src, sim);
        const float drop = 5.0f - com(t, sim, 30).y;
        CHECK(std::abs(drop - 4.9f) < 0.049f);
    }
    {
        auto gv = std::make_shared<Geometry>(*g);
        gv->points.addFloat("v", 3);
        Attribute& w = gv->points.addFloat("w", 3);
        for (size_t i = 0; i < gv->pointCount(); ++i) {
            gv->points.find("v")->setVec3(i, Vec3(0, 0, 2));
            w.setVec3(i, Vec3(0, 3, 0));
        }
        TestGraph t;
        Node& src = source(t, "rbd008_attr", gv);
        Node& sim = t.add("sim.rigidbody");
        vacuum(t, sim);
        t.link(src, sim);
        auto pts = piecePts(t, sim, 15);
        CHECK(std::abs(pts->P(0).z - 1.0f) < 0.01f);
        const Vec4 q = orientOf(*pts, 0);
        CHECK(std::abs(2 * std::acos(std::min(1.0f, std::abs(q.w))) - 1.5f) < 0.02f); // 3 rad/s x 0.5 s about Y
        t.set(sim, "use_point_velocity", false);
        CHECK(std::abs(com(t, sim, 15).z) < 1e-4f);
    }
    {
        TestGraph t;
        Node& src = source(t, "rbd008_damp", g);
        Node& sim = t.add("sim.rigidbody", {{"initial_velocity", v3(1, 0, 0)}});
        vacuum(t, sim);
        t.set(sim, "linear_damping", 1.0);
        t.link(src, sim);
        CHECK(std::abs(velOf(*piecePts(t, sim, 30), 0).x - std::exp(-1.0f)) < 0.02f);
    }
}

// ---------------------------------------------------------------- REQ-RBD-009 / 010

TEST_CASE("REQ-RBD-009: the impulse pushes pieces inside its radius outwards") {
    TestGraph t;
    Node& src = source(t, "rbd009", boxes({{Vec3(0.5f, 1, 0), Vec3(0.4f)}, {Vec3(1.5f, 1, 0), Vec3(0.4f)}, {Vec3(4, 1, 0), Vec3(0.4f)}}));
    Node& sim = t.add("sim.rigidbody", {{"activation", "at_frame"}, {"activate_frame", 1000}, {"impulse", true}, {"impulse_frame", 5},
                                        {"impulse_center", v3(0, 1, 0)}, {"impulse_radius", 3}, {"impulse_strength", 4}});
    vacuum(t, sim);
    t.link(src, sim);
    auto in = store()["rbd009"];
    CHECK(sameP(*t.geo(sim, 5), *in));
    auto pts = piecePts(t, sim, 10);
    CHECK(velOf(*pts, 0).x > velOf(*pts, 1).x);
    CHECK(velOf(*pts, 1).x > 0.5f);
    CHECK(pts->P(0).x > 0.5f + 0.1f);
    CHECK(activeOf(*pts, 2) == 0);
    auto out = t.geo(sim, 10);
    for (size_t i = 16; i < 24; ++i) CHECK(length(out->P(i) - in->P(i)) == 0.0f); // outside the radius: untouched
}

TEST_CASE("REQ-RBD-010: activation modes keep inactive pieces perfectly still") {
    SUBCASE("at_frame") {
        TestGraph t;
        Node& src = source(t, "rbd010_f", boxes({{Vec3(0, 2, 0), Vec3(0.5f)}}));
        Node& sim = t.add("sim.rigidbody", {{"activation", "at_frame"}, {"activate_frame", 10}});
        t.link(src, sim);
        CHECK(sameP(*t.geo(sim, 10), *store()["rbd010_f"]));
        CHECK(activeOf(*piecePts(t, sim, 10), 0) == 0);
        CHECK(com(t, sim, 15).y < 1.95f);
    }
    SUBCASE("on_hit") {
        auto g = boxes({{Vec3(-2, 1, 0), Vec3(0.4f)}, {Vec3(0, 1, 0), Vec3(0.4f)}, {Vec3(0, 1, 3), Vec3(0.4f)}});
        {
            auto m = std::const_pointer_cast<Geometry>(g);
            Attribute& a = m->points.addInt("active");
            Attribute& v = m->points.addFloat("v", 3);
            for (size_t i = 0; i < 8; ++i) { a.i[i] = 1; v.setVec3(i, Vec3(10, 0, 0)); }
        }
        TestGraph t;
        Node& src = source(t, "rbd010_h", g);
        Node& sim = t.add("sim.rigidbody", {{"activation", "on_hit"}});
        t.link(src, sim);
        // With gravity on, inactive pieces still hover where they are.
        auto pts = piecePts(t, sim, 30);
        CHECK(activeOf(*pts, 1) != 0);
        CHECK(pts->P(1).x > 0.1f);
        CHECK(activeOf(*pts, 2) == 0);
        auto out = t.geo(sim, 30);
        for (size_t i = 16; i < 24; ++i) CHECK(length(out->P(i) - g->P(i)) == 0.0f);
    }
    SUBCASE("radius") {
        auto g = std::make_shared<Geometry>();
        for (int k = 0; k < 8; ++k) addBox(*g, Vec3((float)k, 2, 0), Vec3(0.4f), k);
        TestGraph t;
        Node& src = source(t, "rbd010_r", g);
        Node& sim = t.add("sim.rigidbody", {{"activation", "radius"}, {"activate_center", v3(0, 2, 0)}, {"activate_radius", 0.5}, {"activate_growth", 6}});
        t.link(src, sim);
        auto count = [&](int f) {
            auto p = piecePts(t, sim, f);
            int c = 0;
            for (size_t k = 0; k < p->pointCount(); ++k) c += activeOf(*p, k) != 0;
            return c;
        };
        const int c2 = count(2), c10 = count(10), c40 = count(40);
        CHECK(c2 >= 1);
        CHECK(c10 > c2);
        CHECK(c40 == 8);
        auto out = t.geo(sim, 2);
        for (size_t i = 56; i < 64; ++i) CHECK(length(out->P(i) - g->P(i)) == 0.0f); // the farthest piece is still at rest
    }
}

// ---------------------------------------------------------------- REQ-RBD-011

namespace {
GeometryPtr wall() {
    auto g = std::make_shared<Geometry>();
    int k = 0;
    for (int y = 0; y < 4; ++y)
        for (int x = 0; x < 4; ++x) addBox(*g, Vec3(-0.375f + 0.25f * x, 0.125f + 0.25f * y, 0), Vec3(0.25f), k++);
    return g;
}
} // namespace

TEST_CASE("REQ-RBD-011: glue holds below its strength and breaks above it") {
    std::vector<int> intact;
    for (double strength : {1e9, 2000.0, 1000.0, 300.0, 30.0}) {
        CAPTURE(strength);
        TestGraph t;
        Node& src = source(t, "rbd011", wall());
        Node& sim = t.add("sim.rigidbody", {{"glue", true}, {"glue_strength", strength}, {"impulse", true}, {"impulse_frame", 2},
                                            {"impulse_center", v3(0, 0.5f, -0.5f)}, {"impulse_radius", 0.8}, {"impulse_strength", 6}});
        t.link(src, sim);
        CHECK(t.geo(sim, 0, 2)->primCount() == 24); // 4x4 grid: 24 face neighbours
        auto bonds = t.geo(sim, 30, 2);
        intact.push_back((int)bonds->primCount());
        if (strength > 1e8) {
            // One rigid block: centre distances are kept.
            auto p0 = piecePts(t, sim, 0), p1 = piecePts(t, sim, 30);
            CHECK(length(p1->P(0) - p0->P(0)) > 0.05f); // it did move
            for (size_t a = 0; a < 16; ++a)
                CHECK(std::abs(length(p1->P(a) - p1->P(15)) - length(p0->P(a) - p0->P(15))) < 0.01f);
        }
    }
    std::string list;
    for (int i : intact) list += std::to_string(i) + " ";
    MESSAGE("intact bonds after 1 s for glue_strength 1e9 2000 1000 300 30: " << list);
    CHECK(intact[0] == 24);
    bool partial = false;
    for (size_t k = 1; k < intact.size(); ++k) {
        CHECK(intact[k] <= intact[k - 1]); // weaker glue never keeps more bonds
        partial |= intact[k] > 0 && intact[k] < 24;
    }
    CHECK(partial); // there is a range where the wall cracks only partly
    CHECK(intact.back() == 0);
}

TEST_CASE("REQ-RBD-011/014: glue on heavily overlapping pieces has a bounded bond count and cooks quickly") {
    // Before the fix every overlapping pair was bonded: 100 stacked copies of a box (600 pieces) made
    // 149700 fixed constraints (11 s for 2 frames), 200 copies 599400 (153 s).
    for (int copies : {100, 200}) {
        CAPTURE(copies);
        TestGraph t;
        Node& box = t.add("geo.box", {{"center", v3(0, 1, 0)}});
        Node& arr = t.add("geo.array", {{"count", copies}, {"translate", v3(0, 0, 0)}});
        t.link(box, arr);
        Node& sim = t.add("sim.rigidbody", {{"glue", true}});
        t.link(arr, sim);
        const auto t0 = std::chrono::steady_clock::now();
        auto bonds = t.geo(sim, 2, 2);
        const double sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        const size_t pieces = t.geo(sim, 2, 1)->pointCount();
        MESSAGE(copies << " stacked copies: " << pieces << " pieces, " << bonds->primCount() << " bonds, " << sec << " s");
        CHECK(pieces == (size_t)copies * 6);
        CHECK(bonds->primCount() <= pieces * 32 / 2);
        CHECK(sec < 10);
        bool warned = false;
        for (const std::string& w : t.eval.status(sim.id)->warnings) warned = warned || w.find("glue") != std::string::npos;
        CHECK(warned);
    }
    // The bond-creation loop polls the cancel flag.
    TestGraph t;
    Node& box = t.add("geo.box", {{"center", v3(0, 1, 0)}});
    Node& arr = t.add("geo.array", {{"count", 100}, {"translate", v3(0, 0, 0)}});
    t.link(box, arr);
    Node& sim = t.add("sim.rigidbody", {{"glue", true}});
    t.link(arr, sim);
    int polls = 0;
    t.eval.cancelCheck = [&] { return ++polls > 50; };
    CHECK(t.cookError(sim, 2).find("cancelled") != std::string::npos);
    t.eval.cancelCheck = nullptr;
}

// ---------------------------------------------------------------- REQ-RBD-012

TEST_CASE("REQ-RBD-012: pieces collide with a static collider mesh") {
    // 30 degree ramp around the z axis, falling towards -x.
    const float a = 30.0f * kDegToRad;
    const Vec3 down(-std::cos(a), -std::sin(a), 0), nrm(-std::sin(a), std::cos(a), 0);
    auto ramp = std::make_shared<Geometry>();
    for (int k = 0; k < 4; ++k) ramp->addPoint(down * ((k & 1) ? 4.0f : -4.0f) + Vec3(0, 3, (k & 2) ? 2.0f : -2.0f));
    ramp->addQuad(0, 2, 3, 1);
    std::vector<float> moved;
    for (float fr : {0.05f, 1.0f}) {
        TestGraph t;
        const Vec3 c = Vec3(0, 3, 0) + nrm * 0.201f;
        // The box lies flat on the ramp: built axis-aligned, then tilted by the ramp angle about z.
        auto tilted = std::make_shared<Geometry>(*boxes({{c, Vec3(0.4f)}}));
        for (size_t i = 0; i < tilted->pointCount(); ++i) tilted->setP(i, c + rotateAround(tilted->P(i) - c, Vec3(0, 0, 1), a));
        Node& src = source(t, "rbd012_" + std::to_string(fr), tilted);
        Node& col = source(t, "rbd012_ramp", ramp);
        Node& sim = t.add("sim.rigidbody", {{"ground", false}, {"friction", fr}, {"restitution", 0}});
        t.link(src, sim, 0);
        t.link(col, sim, 1);
        float worst = 0;
        for (int f = 0; f <= 30; f += 3) {
            auto out = t.geo(sim, f);
            for (size_t i = 0; i < out->pointCount(); ++i) worst = std::min(worst, dot(out->P(i) - Vec3(0, 3, 0), nrm));
        }
        CHECK(worst > -0.03f); // never through the ramp
        moved.push_back(length(com(t, sim, 30) - com(t, sim, 0)));
    }
    CHECK(moved[0] > 1.0f);  // slides down
    CHECK(moved[1] < 0.05f); // tan(30) < 1: friction holds it
}

// ---------------------------------------------------------------- REQ-RBD-013

TEST_CASE("REQ-RBD-013: deterministic, frame jumps equal sequential runs, scrubbing back re-simulates") {
    auto build = [](TestGraph& t) -> Node& {
        Node& box = t.add("geo.box", {{"size", v3(1, 1.5f, 0.6f)}, {"center", v3(0, 0.75f, 0)}});
        Node& frac = t.add("geo.voronoifracture", {{"count", 20}, {"seed", 1}});
        Node& sim = t.add("sim.rigidbody", {{"impulse", true}, {"impulse_frame", 1}, {"impulse_center", v3(0, 0.5f, -0.6f)}, {"impulse_radius", 1.5},
                                            {"start_frame", 0}, {"glue", true}, {"glue_strength", 2000}});
        t.link(box, frac);
        t.link(frac, sim);
        return sim;
    };
    TestGraph a, b;
    Node& sa = build(a);
    Node& sb = build(b);
    GeometryPtr seq10;
    for (int f = 0; f <= 30; ++f) {
        auto g = a.geo(sa, f);
        if (f == 10) seq10 = g;
    }
    auto seq30 = a.geo(sa, 30);
    auto jump30 = b.geo(sb, 30);
    CHECK(sameP(*seq30, *jump30));
    CHECK(piecePts(a, sa, 30)->points.find("orient")->f == piecePts(b, sb, 30)->points.find("orient")->f);
    a.eval.clearCache(); // keep the simulation state, drop cooked outputs: frame 10 must re-simulate
    auto back10 = a.geo(sa, 10);
    CHECK(sameP(*back10, *seq10));
    CHECK(!sameP(*back10, *seq30));
    // Before start_frame the input is shown.
    const Node* fracNode = nullptr;
    for (const auto& n : a.graph.nodes())
        if (n->def->name == "geo.voronoifracture") fracNode = n.get();
    REQUIRE(fracNode);
    a.set(sa, "start_frame", 5);
    CHECK(sameP(*a.geo(sa, 2), *a.geo(*fracNode, 0)));
    CHECK(sameP(*a.geo(sa, 5), *a.geo(*fracNode, 0)));
}

// ---------------------------------------------------------------- REQ-RBD-014

TEST_CASE("REQ-RBD-014: limits, cancellation and degenerate input") {
    TestGraph t;
    Node& src = source(t, "rbd014_three", boxes({{Vec3(0, 1, 0), Vec3(0.3f)}, {Vec3(1, 1, 0), Vec3(0.3f)}, {Vec3(2, 1, 0), Vec3(0.3f)}}));
    Node& sim = t.add("sim.rigidbody", {{"max_pieces", 2}});
    t.link(src, sim);
    CHECK(t.cookError(sim, 1).find("max_pieces") != std::string::npos);
    t.set(sim, "max_pieces", 100);
    CHECK(t.cookError(sim, 100001).find("steps") != std::string::npos);

    // Cancellation aborts, and the next cook still gives the undisturbed result.
    int polls = 0;
    t.eval.cancelCheck = [&] { return ++polls > 3; };
    CHECK(t.cookError(sim, 40).find("cancelled") != std::string::npos);
    t.eval.cancelCheck = nullptr;
    auto after = t.geo(sim, 40);
    TestGraph fresh;
    Node& src2 = source(fresh, "rbd014_three", store()["rbd014_three"]);
    Node& sim2 = fresh.add("sim.rigidbody", {{"max_pieces", 100}});
    fresh.link(src2, sim2);
    CHECK(sameP(*after, *fresh.geo(sim2, 40)));

    // Empty input.
    Node& empty = source(t, "rbd014_empty", std::make_shared<Geometry>());
    Node& simE = t.add("sim.rigidbody");
    t.link(empty, simE);
    CHECK(t.geo(simE, 10)->pointCount() == 0);
    CHECK(t.geo(simE, 10, 1)->pointCount() == 0);

    // A piece with a NaN point stays still; the other one falls.
    auto nanG = std::make_shared<Geometry>(*boxes({{Vec3(0, 1, 0), Vec3(0.3f)}, {Vec3(1, 1, 0), Vec3(0.3f)}}));
    nanG->setP(3, Vec3(std::numeric_limits<float>::quiet_NaN(), 1, 0));
    Node& srcN = source(t, "rbd014_nan", nanG);
    Node& simN = t.add("sim.rigidbody");
    t.link(srcN, simN);
    auto ptsN = piecePts(t, simN, 30);
    CHECK(warnings(t, simN).find("non-finite") != std::string::npos);
    CHECK(activeOf(*ptsN, 0) == 0);
    CHECK(ptsN->P(1).y < 0.5f);

    // Thousands of coincident points in one piece: box fallback, lands on the ground.
    auto blob = std::make_shared<Geometry>();
    for (int k = 0; k < 5001; ++k) blob->addPoint(Vec3(0, 1, 0));
    for (int k = 0; k + 2 < 5001; k += 3) blob->addTriangle(k, k + 1, k + 2);
    blob->prims.addInt("piece", 0); // one piece made of 1667 coincident triangles
    Node& srcB = source(t, "rbd014_blob", blob);
    Node& simB = t.add("sim.rigidbody", {{"min_size", 0.05}});
    t.link(srcB, simB);
    auto ptsB = piecePts(t, simB, 45);
    CHECK(ptsB->pointCount() == 1);
    CHECK(warnings(t, simB).find("convex hull") != std::string::npos);
    CHECK(std::abs(ptsB->P(0).y - 0.025f) < 0.01f);

    // Zero-volume piece (flat quad) and a single triangle: warnings, no crash, they land.
    auto flat = std::make_shared<Geometry>();
    for (int k = 0; k < 4; ++k) flat->addPoint(Vec3((float)(k & 1), 1, (float)(k >> 1)));
    flat->addQuad(0, 2, 3, 1);
    Node& srcF = source(t, "rbd014_flat", flat);
    Node& simF = t.add("sim.rigidbody");
    t.link(srcF, simF);
    CHECK(minY(*t.geo(simF, 45)) > -0.03f);
    CHECK(warnings(t, simF).find("min_size") != std::string::npos);
}

// ---------------------------------------------------------------- REQ-RBD-015

TEST_CASE("REQ-RBD-015: per-piece points carry centre, orientation, velocities, mass and size") {
    TestGraph t;
    Node& src = source(t, "rbd015", boxes({{Vec3(0, 2, 0), Vec3(1)}, {Vec3(3, 2, 0), Vec3(0.5f, 1, 0.25f)}}));
    Node& sim = t.add("sim.rigidbody", {{"density", 500}, {"initial_angular_velocity", v3(1, 2, 3)}});
    t.link(src, sim);
    auto pts = piecePts(t, sim, 20);
    REQUIRE(pts->pointCount() == 2);
    for (const char* a : {"orient", "v", "w", "piece", "id", "active", "mass", "size", "pscale", "rest"}) CHECK(pts->points.has(a));
    CHECK(std::abs(pts->points.find("mass")->f[0] - 500.0f) < 5.0f);
    CHECK(std::abs(pts->points.find("mass")->f[1] - 500.0f * 0.125f) < 0.7f);
    CHECK(length(pts->points.find("size")->getVec3(1) - Vec3(0.5f, 1, 0.25f)) < 1e-5f);
    auto in = store()["rbd015"];
    auto out = t.geo(sim, 20);
    for (size_t k = 0; k < 2; ++k) {
        const Vec4 q = orientOf(*pts, k);
        const Vec3 rest = pts->points.find("rest")->getVec3(k);
        Vec3 mean(0);
        for (size_t i = k * 8; i < k * 8 + 8; ++i) {
            CHECK(length(rotateQ(q, in->P(i) - rest) + pts->P(k) - out->P(i)) < 1e-4f);
            mean += out->P(i);
        }
        CHECK(length(mean / 8.0f - pts->P(k)) < 1e-4f); // box: centre of mass = mean of its corners
    }
    t.set(sim, "mass_mode", "mass");
    t.set(sim, "mass", 3);
    CHECK(piecePts(t, sim, 1)->points.find("mass")->f[1] == doctest::Approx(3.0f));
}

// ---------------------------------------------------------------- REQ-RBD-016

TEST_CASE("REQ-RBD-016: a rigid VAT bake of the simulation decodes back to the simulated transforms") {
    const std::string dir = freshDir("vat");
    TestGraph t;
    t.graph.settings.frameStart = 0;
    t.graph.settings.frameEnd = 29;
    Node& box = t.add("geo.box", {{"size", v3(0.8f, 2, 0.8f)}, {"center", v3(0, 1, 0)}});
    Node& frac = t.add("geo.voronoifracture", {{"count", 24}, {"seed", 2}});
    Node& sim = t.add("sim.rigidbody", {{"impulse", true}, {"impulse_frame", 3}, {"impulse_center", v3(0.3f, 0.8f, 0.5f)}, {"impulse_radius", 1.5},
                                        {"impulse_strength", 6}});
    Node& vat = t.add("out.vat", {{"name", "rbd"}, {"mode", "rigid"}, {"start_frame", 0}, {"end_frame", 29}});
    Node& cache = t.add("out.pointcache", {{"name", "rbd_pts"}, {"start_frame", 0}, {"end_frame", 29}});
    t.link(box, frac);
    t.link(frac, sim);
    t.link(sim, vat);
    t.link(sim, cache, 0, 1);
    ExportSink s;
    s.directory = dir;
    t.eval.runExport(vat.id, 0, s);
    const json meta = json::parse(std::ifstream(fs::path(dir) / "rbd_VAT.json"));
    CHECK(meta["pieces"] == 24);
    CHECK(meta["frames"] == 30);
    auto pos = loadImageFile((fs::path(dir) / "T_rbd_VAT_Pos.exr").string(), false);
    auto rot = loadImageFile((fs::path(dir) / "T_rbd_VAT_Rot.exr").string(), false);
    REQUIRE(pos);
    REQUIRE(rot);
    auto rest = t.geo(sim, 0);
    const Attribute* piece = rest->points.find("piece");
    std::map<int, int> col;
    for (size_t i = 0; i < rest->pointCount(); ++i) col.emplace(piece->i[i], 0);
    int c = 0;
    for (auto& [p, k] : col) k = c++;
    float worst = 0, travelled = 0;
    for (int f = 0; f < 30; ++f) {
        auto g = t.geo(sim, f);
        for (size_t i = 0; i < g->pointCount(); ++i) {
            const int k = col[piece->i[i]];
            const Vec3 c0 = pos->at(k, 0).xyz(), cf = pos->at(k, f).xyz();
            const Vec3 decoded = rotateQ(rot->at(k, f), toUnrealPosition(rest->P(i)) - c0) + cf;
            worst = std::max(worst, length(decoded - toUnrealPosition(g->P(i))));
            travelled = std::max(travelled, length(g->P(i) - rest->P(i)));
        }
    }
    CHECK(travelled > 0.3f); // the bake has real motion
    CHECK(worst < 0.5f);     // centimetres
    ExportSink s2;
    s2.directory = dir;
    t.eval.runExport(cache.id, 0, s2);
    REQUIRE(!s2.files.empty());
    CHECK(fs::file_size(s2.files[0].path) > 100);
}

// ---------------------------------------------------------------- REQ-RBD-017

TEST_CASE("REQ-RBD-017: 512 pieces x 60 frames simulate quickly") {
    TestGraph t;
    Node& box = t.add("geo.box", {{"size", v3(2, 2, 2)}, {"center", v3(0, 1.5f, 0)}});
    Node& frac = t.add("geo.voronoifracture", {{"count", 512}, {"seed", 4}});
    Node& sim = t.add("sim.rigidbody", {{"impulse", true}, {"impulse_center", v3(0, 1, 0)}, {"impulse_radius", 1.5}, {"impulse_strength", 3}});
    t.link(box, frac);
    t.link(frac, sim);
    t.geo(frac);
    const auto t0 = std::chrono::steady_clock::now();
    auto pts = piecePts(t, sim, 60);
    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    MESSAGE("512 pieces x 60 frames: " << secs << " s");
    CHECK(pts->pointCount() == 512);
    CHECK(secs < 20.0);
    float lowest = 1e30f, travel = 0;
    auto rest = piecePts(t, sim, 0);
    for (size_t k = 0; k < 512; ++k) {
        lowest = std::min(lowest, pts->P(k).y);
        travel = std::max(travel, length(pts->P(k) - rest->P(k)));
    }
    CHECK(lowest > -0.02f);
    CHECK(travel > 0.5f);
}

// ---------------------------------------------------------------- REQ-RBD-018

TEST_CASE("REQ-RBD-018: geo.convexhull builds closed outward hulls") {
    auto g = std::make_shared<Geometry>();
    for (int k = 0; k < 8; ++k) g->addPoint(Vec3((k & 1) ? 0.5f : -0.5f, (k & 2) ? 1.5f : 0.5f, (k & 4) ? 0.5f : -0.5f));
    for (int k = 0; k < 50; ++k) g->addPoint(Vec3(0.3f * std::sin((float)k), 1.0f + 0.3f * std::cos(1.7f * k), 0.2f * std::sin(2.3f * k)));
    TestGraph t;
    Node& src = source(t, "rbd018", g);
    Node& hull = t.add("geo.convexhull");
    t.link(src, hull);
    auto h = t.geo(hull);
    CHECK(h->pointCount() == 8);
    CHECK((h->primCount() == 6 || h->primCount() == 12));
    double vol = 0;
    const Vec3 centre(0, 1, 0);
    for (size_t r = 0; r < h->primCount(); ++r) {
        const int c = h->primVertexCount(r);
        Vec3 fc(0), n(0);
        for (int k = 0; k < c; ++k) {
            fc += h->P(h->primPoint(r, k));
            n += cross(h->P(h->primPoint(r, k)), h->P(h->primPoint(r, (k + 1) % c)));
        }
        fc /= (float)c;
        CHECK(dot(n, fc - centre) > 0); // outward (CCW from outside)
        for (int k = 1; k + 1 < c; ++k)
            vol += dot(h->P(h->primPoint(r, 0)), cross(h->P(h->primPoint(r, k)), h->P(h->primPoint(r, k + 1)))) / 6.0;
    }
    CHECK(vol == doctest::Approx(1.0).epsilon(1e-3));

    Node& two = source(t, "rbd018_two", boxes({{Vec3(0, 0, 0), Vec3(1)}, {Vec3(3, 0, 0), Vec3(1)}}));
    Node& per = t.add("geo.convexhull", {{"per_piece", true}});
    t.link(two, per);
    auto hp = t.geo(per);
    CHECK(hp->pointCount() == 16);
    std::set<int> pieces(hp->prims.find("piece")->i.begin(), hp->prims.find("piece")->i.end());
    CHECK(pieces == std::set<int>{0, 1});

    auto three = std::make_shared<Geometry>();
    for (int k = 0; k < 3; ++k) three->addPoint(Vec3((float)k, 0, (float)(k * k)));
    Node& src3 = source(t, "rbd018_three", three);
    Node& h3 = t.add("geo.convexhull");
    t.link(src3, h3);
    CHECK(t.geo(h3)->primCount() == 0);
    CHECK(warnings(t, h3).find("skipped") != std::string::npos);
}

// ---------------------------------------------------------------- REQ-RBD-019

TEST_CASE("REQ-RBD-019: the rigid-body recipes cook without warnings and export") {
    for (const char* name : {"rbd_wall_destruction_vat", "rbd_debris_steps"}) {
        CAPTURE(name);
        const fs::path file = fs::path(VFX_SOURCE_DIR) / "presets" / "recipes" / (std::string(name) + ".json");
        REQUIRE(fs::exists(file));
        Graph g;
        g.fromJson(json::parse(std::ifstream(file)));
        Evaluator ev(&g);
        const ProjectSettings& st = g.settings;
        for (const auto& n : g.nodes()) {
            CAPTURE(n->name);
            for (double f : {(double)st.frameStart, (double)st.frameStart + 20, (double)st.frameEnd}) {
                for (int o = 0; o < (int)n->def->outputs.size(); ++o) REQUIRE_NOTHROW(ev.cook(n->id, o, f));
                const NodeStatus* s = ev.status(n->id);
                REQUIRE(s);
                CHECK(s->error.empty());
                CHECK(s->warnings.empty());
            }
        }
        const std::string dir = freshDir(name);
        int exports = 0;
        for (const auto& n : g.nodes()) {
            if (!n->def->exportFn) continue;
            ExportSink s;
            s.directory = dir;
            REQUIRE_NOTHROW(ev.runExport(n->id, st.frameStart, s));
            CHECK(!s.files.empty());
            for (const auto& f : s.files) CHECK(fs::file_size(f.path) > 0);
            ++exports;
        }
        CHECK(exports >= 2);
    }
}

#else // VFX_BUILD_PHYS=OFF: the nodes exist but do not simulate.

TEST_CASE("REQ-RBD-020: without Jolt the rigid-body nodes are registered and pass the pieces through") {
    TestGraph t;
    Node& src = source(t, "rbd020", boxes({{Vec3(0, 2, 0), Vec3(1)}, {Vec3(2, 2, 0), Vec3(1)}}));
    Node& sim = t.add("sim.rigidbody");
    t.link(src, sim);
    CHECK(sameP(*t.geo(sim, 30), *store()["rbd020"]));
    CHECK(t.geo(sim, 30, 1)->pointCount() == 2);
    CHECK(warnings(t, sim).find("VFX_BUILD_PHYS=OFF") != std::string::npos);
    Node& hull = t.add("geo.convexhull");
    t.link(src, hull);
    CHECK(t.cookError(hull).find("VFX_BUILD_PHYS") != std::string::npos);
}
#endif

TEST_CASE("REQ-RBD-001: node metadata") {
    checkNodeMetadata("sim.rigidbody");
    checkNodeMetadata("geo.convexhull");
}

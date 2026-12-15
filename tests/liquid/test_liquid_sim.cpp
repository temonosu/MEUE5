// Tests for sim.liquid (FLIP liquid). Spec: docs/spec/20-liquids.md §2
#include "liquid_test_util.h"

#include "core/parallel.h"
#include "export/export.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <set>

using namespace vfxtest;
using namespace liquidtest;
namespace fs = std::filesystem;

namespace {

// test.liq_emitpts: `count` points on a line along X at height y (no prims), optional v.
struct RegisterLiquidSimTestNodes {
    RegisterLiquidSimTestNodes() {
        NodeTypeDef d;
        d.name = "test.liq_emitpts";
        d.outputs = {geoOut()};
        d.params = {P::Int("count", 10), P::Float("y", 1.0), P::Float("x0", -0.5), P::Float("dx", 0.1), P::Vec3("v", 0, 0, 0)};
        d.cook = [](CookContext& ctx) {
            auto g = std::make_shared<Geometry>();
            Attribute& v = g->points.addFloat("v", 3);
            for (int i = 0; i < ctx.i("count"); ++i) g->addPoint(Vec3(ctx.f("x0") + i * ctx.f("dx"), ctx.f("y"), 0.0f));
            v.resize(g->pointCount());
            for (size_t i = 0; i < g->pointCount(); ++i) v.setVec3(i, ctx.v3("v"));
            ctx.setOutput(g);
        };
        NodeRegistry::instance().add(d);
    }
} registerLiquidSimTestNodes;

Vec3 centroid(const Geometry& g) {
    Vec3 c(0);
    for (size_t i = 0; i < g.pointCount(); ++i) c += g.P(i);
    return g.pointCount() ? c / (float)g.pointCount() : c;
}
float maxSpeed(const Geometry& g) {
    const Attribute* v = g.points.find("v");
    float m = 0;
    for (size_t i = 0; i < g.pointCount(); ++i) m = std::max(m, length(v->getVec3(i)));
    return m;
}
bool allFinite(const Geometry& g) {
    const Attribute* v = g.points.find("v");
    for (size_t i = 0; i < g.pointCount(); ++i) {
        const Vec3 p = g.P(i), q = v->getVec3(i);
        for (int a = 0; a < 3; ++a)
            if (!std::isfinite(p[a]) || !std::isfinite(q[a])) return false;
    }
    return true;
}
std::vector<std::string> warningsOf(TestGraph& t, const Node& n) {
    const NodeStatus* st = t.eval.status(n.id);
    return st ? st->warnings : std::vector<std::string>{};
}
bool hasWarning(TestGraph& t, const Node& n, const std::string& text) {
    for (const std::string& w : warningsOf(t, n))
        if (w.find(text) != std::string::npos) return true;
    return false;
}

// Dam break: a 0.5 m column in the -X end of a 2 x 1 x 0.5 m tank (closed, open top).
Node& addDamBreak(TestGraph& t, int res = 32) {
    return t.add("sim.liquid", {{"resolution", res},
                                {"size", json::array({2.0, 1.0, 0.5})},
                                {"center", json::array({0.0, 0.5, 0.0})},
                                {"source_shape", "box"},
                                {"source_center", json::array({-0.75, 0.25, 0.0})},
                                {"source_size", json::array({0.5, 0.5, 0.5})}});
}

} // namespace

TEST_CASE("REQ-LIQUID-001: sim.liquid outputs and free fall") {
    TestGraph t;
    Node& sim = t.add("sim.liquid", {{"resolution", 32},
                                     {"size", json::array({4.0, 4.0, 4.0})},
                                     {"center", json::array({0.0, 2.0, 0.0})},
                                     {"source_center", json::array({0.0, 3.0, 0.0})},
                                     {"source_size", json::array({0.6, 0.6, 0.6})}});
    GeometryPtr g0 = t.geo(sim, 0);
    REQUIRE(g0->pointCount() > 100);
    for (const char* a : {"v", "id", "age", "pscale"}) CHECK(g0->points.find(a) != nullptr);
    CHECK(g0->points.find("id")->type == AttribType::Int);
    CHECK(g0->primCount() == 0);
    const Vec3 c0 = centroid(*g0);
    CHECK(c0.y == doctest::Approx(3.0).epsilon(0.02));
    GeometryPtr g = t.geo(sim, 10);
    std::set<int> ids;
    const Attribute* id = g->points.find("id");
    for (size_t i = 0; i < g->pointCount(); ++i) ids.insert(id->i[i]);
    CHECK(ids.size() == g->pointCount());
    const float tt = 10.0f / 30.0f;
    const float drop = c0.y - centroid(*g).y;
    CHECK(drop == doctest::Approx(0.5 * 9.81 * tt * tt).epsilon(0.1));
    CHECK(g->points.find("age")->f[0] == doctest::Approx(tt).epsilon(1e-3));
    CHECK(g->points.find("pscale")->f[0] == doctest::Approx(4.0 / 32 / 4).epsilon(1e-3));
    // velocity and surface volumes on the same grid
    VolumePtr vel = t.volume(sim, 10, 1), surf = t.volume(sim, 10, 2);
    CHECK(vel->components == 3);
    CHECK(surf->components == 1);
    CHECK(vel->nx == 32);
    CHECK(vel->nx == surf->nx);
    CHECK(vel->ny == surf->ny);
    CHECK(vel->nz == surf->nz);
    CHECK(vel->bmin.x == doctest::Approx(surf->bmin.x));
    CHECK(surf->sampleScalar(centroid(*g)) < 0);
    CHECK(surf->sampleScalar(Vec3(1.5f, 0.5f, 1.5f)) > 0);
    CHECK(vel->sampleVector(centroid(*g)).y == doctest::Approx(-9.81 * tt).epsilon(0.1));
    t.set(sim, "surface_volume", "density");
    VolumePtr dens = t.volume(sim, 10, 2);
    CHECK(dens->sampleScalar(centroid(*g)) == doctest::Approx(1.0));
    CHECK(dens->sampleScalar(Vec3(1.5f, 0.5f, 1.5f)) == doctest::Approx(0.0));

    // initial velocity without gravity: uniform translation
    TestGraph t2;
    Node& s2 = t2.add("sim.liquid", {{"resolution", 24},
                                     {"size", json::array({3.0, 3.0, 3.0})},
                                     {"center", json::array({0.0, 1.5, 0.0})},
                                     {"source_center", json::array({-0.5, 1.5, 0.0})},
                                     {"source_size", json::array({0.6, 0.6, 0.6})},
                                     {"gravity", json::array({0.0, 0.0, 0.0})},
                                     {"initial_velocity", json::array({1.5, 0.0, 0.0})}});
    const Vec3 a = centroid(*t2.geo(s2, 0)), b = centroid(*t2.geo(s2, 15));
    CHECK(b.x - a.x == doctest::Approx(1.5 * 0.5).epsilon(0.05));
    CHECK(std::abs(b.y - a.y) < 0.02f);
}

TEST_CASE("REQ-LIQUID-002: hydrostatic tank stays at rest and keeps its volume") {
    TestGraph t;
    Node& sim = t.add("sim.liquid", {{"resolution", 16},
                                     {"size", json::array({1.0, 1.0, 1.0})},
                                     {"center", json::array({0.0, 0.5, 0.0})},
                                     {"source_shape", "box"},
                                     {"source_center", json::array({0.0, 0.25, 0.0})},
                                     {"source_size", json::array({1.0, 0.5, 1.0})}});
    GeometryPtr g0 = t.geo(sim, 0);
    const size_t n0 = g0->pointCount();
    CHECK(n0 == 16 * 16 * 8 * 8);
    auto surfaceCells = [&](double frame) {
        VolumePtr s = t.volume(sim, frame, 2);
        size_t c = 0;
        for (float d : s->data) c += d < 0;
        return c;
    };
    auto topHeight = [](const Geometry& g) {
        float m = -1e9f;
        for (size_t i = 0; i < g.pointCount(); ++i) m = std::max(m, g.P(i).y);
        return m;
    };
    const size_t cells0 = surfaceCells(0);
    const float top0 = topHeight(*g0);
    GeometryPtr g = t.geo(sim, 100);
    CHECK(allFinite(*g));
    CHECK(maxSpeed(*g) < 0.1f);
    CHECK((double)g->pointCount() == doctest::Approx((double)n0).epsilon(0.05));
    CHECK((double)surfaceCells(100) == doctest::Approx((double)cells0).epsilon(0.05));
    CHECK(std::abs(topHeight(*g) - top0) < 1.0f / 16.0f);
    float meanY0 = centroid(*g0).y, meanY = centroid(*g).y;
    CHECK(std::abs(meanY - meanY0) < 0.5f / 16.0f);
}

TEST_CASE("REQ-LIQUID-003: dam break front speed, closed walls hold, open sides drain") {
    TestGraph t;
    Node& sim = addDamBreak(t);
    const size_t n0 = t.geo(sim, 0)->pointCount();
    auto front = [&](double f) {
        GeometryPtr g = t.geo(sim, f);
        std::vector<float> xs;
        for (size_t i = 0; i < g->pointCount(); ++i)
            if (g->P(i).y < 0.15f) xs.push_back(g->P(i).x);
        std::sort(xs.begin(), xs.end());
        return xs.empty() ? -1.0f : xs[(size_t)(0.995 * (double)(xs.size() - 1))]; // robust leading edge
    };
    for (int f = 0; f <= 24; ++f) {
        GeometryPtr g = t.geo(sim, f);
        CAPTURE(f);
        CHECK(allFinite(*g));
        CHECK((double)g->pointCount() == doctest::Approx((double)n0).epsilon(0.02)); // only reseeding changes the count
        const BBox b = g->bounds();
        CHECK(b.min.x >= -1.0f);
        CHECK(b.max.x <= 1.0f);
        CHECK(b.min.y >= 0.0f);
        CHECK(b.min.z >= -0.25f);
        CHECK(b.max.z <= 0.25f);
    }
    const float x1 = front(6), x2 = front(12);
    const float speed = (x2 - x1) / (6.0f / 30.0f);
    const float ref = std::sqrt(2.0f * 9.81f * 0.5f);
    CAPTURE(x1);
    CAPTURE(x2);
    CHECK(speed > 0.5f * ref);
    CHECK(speed < 1.6f * ref);

    // open +X side: liquid leaves the domain and is deleted
    t.set(sim, "wall_xmax", false);
    GeometryPtr g = t.geo(sim, 45);
    CHECK(g->pointCount() < n0);
    CHECK(g->bounds().max.x <= 1.0f);
}

TEST_CASE("REQ-LIQUID-004: collider mesh and ground plane") {
    TestGraph t;
    Node& box = t.add("geo.box", {{"size", json::array({0.5, 0.4, 0.5})}, {"center", json::array({0.0, 0.2, 0.0})}});
    Node& sim = t.add("sim.liquid", {{"resolution", 32},
                                     {"size", json::array({2.0, 2.0, 2.0})},
                                     {"center", json::array({0.0, 1.0, 0.0})},
                                     {"source_center", json::array({0.0, 0.9, 0.0})},
                                     {"source_size", json::array({0.4, 0.4, 0.4})}});
    t.link(box, sim, 1);
    const float h = 2.0f / 32;
    auto boxSdf = [](Vec3 p) {
        const Vec3 q(std::abs(p.x) - 0.25f, std::abs(p.y - 0.2f) - 0.2f, std::abs(p.z) - 0.25f);
        return length(vmax(q, Vec3(0))) + std::min(std::max(q.x, std::max(q.y, q.z)), 0.0f);
    };
    int onTop = 0, beside = 0;
    for (int f = 0; f <= 30; f += 2) {
        GeometryPtr g = t.geo(sim, f);
        CAPTURE(f);
        CHECK(allFinite(*g));
        int inside = 0;
        for (size_t i = 0; i < g->pointCount(); ++i) inside += boxSdf(g->P(i)) < -0.5f * h;
        CHECK(inside == 0);
        if (f == 12)
            for (size_t i = 0; i < g->pointCount(); ++i) onTop += g->P(i).y > 0.4f && std::abs(g->P(i).x) < 0.25f && std::abs(g->P(i).z) < 0.25f;
        if (f == 30)
            for (size_t i = 0; i < g->pointCount(); ++i) beside += g->P(i).y < 0.3f && (std::abs(g->P(i).x) > 0.3f || std::abs(g->P(i).z) > 0.3f);
    }
    CHECK(onTop > 50);
    CHECK(beside > 50);

    // ground plane
    TestGraph t2;
    Node& s2 = t2.add("sim.liquid", {{"resolution", 24},
                                     {"size", json::array({2.0, 2.0, 2.0})},
                                     {"center", json::array({0.0, 1.0, 0.0})},
                                     {"ground", true},
                                     {"ground_y", 0.5},
                                     {"source_center", json::array({0.0, 1.2, 0.0})},
                                     {"source_size", json::array({0.5, 0.5, 0.5})}});
    for (int f = 0; f <= 30; f += 3) {
        GeometryPtr g = t2.geo(s2, f);
        CAPTURE(f);
        CHECK(g->pointCount() > 0);
        CHECK(g->bounds().min.y >= 0.5f - 1e-4f);
    }
    // liquid spreads on the ground
    CHECK(t2.geo(s2, 30)->bounds().size().x > 1.0f);
}

TEST_CASE("REQ-LIQUID-005: sources, initial fill and continuous emission") {
    const float h = 2.0f / 32, pv = h * h * h / 8;
    SUBCASE("built-in sphere and emitter mesh fill") {
        TestGraph t;
        Node& sim = t.add("sim.liquid", {{"resolution", 32}, {"source_size", json::array({0.8, 0.8, 0.8})}});
        const double expected = 4.0 / 3.0 * kPi * 0.4 * 0.4 * 0.4 / pv;
        CHECK((double)t.geo(sim, 0)->pointCount() == doctest::Approx(expected).epsilon(0.1));
        Node& sph = t.add("geo.sphere", {{"radius", 0.4}, {"rows", 24}, {"columns", 48}, {"center", json::array({0.2, 1.0, 0.0})}});
        Node& s2 = t.add("sim.liquid", {{"resolution", 32}});
        t.link(sph, s2, 0);
        GeometryPtr g = t.geo(s2, 0);
        CHECK((double)g->pointCount() == doctest::Approx(expected).epsilon(0.1));
        CHECK(centroid(*g).x == doctest::Approx(0.2).epsilon(0.05));
        // points emitter: every point inside the domain becomes a particle with its v added
        Node& pts = t.add("test.liq_emitpts", {{"count", 12}, {"x0", -0.55}, {"dx", 0.1}, {"v", json::array({0.0, 1.0, 0.0})}});
        Node& s3 = t.add("sim.liquid", {{"resolution", 32}, {"initial_velocity", json::array({2.0, 0.0, 0.0})}});
        t.link(pts, s3, 0);
        GeometryPtr gp = t.geo(s3, 0);
        CHECK(gp->pointCount() == 12);
        CHECK(gp->points.find("v")->getVec3(3).x == doctest::Approx(2.0));
        CHECK(gp->points.find("v")->getVec3(3).y == doctest::Approx(1.0));
    }
    SUBCASE("continuous emission keeps the rate and the velocity") {
        TestGraph t;
        Node& sim = t.add("sim.liquid", {{"resolution", 32},
                                         {"initial_fill", false},
                                         {"source_shape", "box"},
                                         {"source_center", json::array({0.0, 1.0, 0.0})},
                                         {"source_size", json::array({0.3, 0.3, 0.3})},
                                         {"gravity", json::array({0.0, 0.0, 0.0})},
                                         {"emit_rate", 0.004},
                                         {"emit_start", 1},
                                         {"emit_end", 10},
                                         {"emit_velocity", json::array({0.0, 0.0, 1.0})},
                                         {"reseed", false},
                                         {"wall_zmax", true}});
        CHECK(t.geo(sim, 0)->pointCount() == 0);
        GeometryPtr g = t.geo(sim, 10);
        const double expected = 0.004 * 10.0 / 30.0 / pv;
        CHECK(std::abs((double)g->pointCount() - expected) <= 1.0);
        // mean velocity of the jet
        Vec3 mv(0);
        const Attribute* v = g->points.find("v");
        for (size_t i = 0; i < g->pointCount(); ++i) mv += v->getVec3(i);
        mv /= (float)g->pointCount();
        CHECK(mv.z == doctest::Approx(1.0).epsilon(0.2));
        CHECK(t.geo(sim, 14)->pointCount() == g->pointCount()); // emission stopped after emit_end
        // the particle budget stops emission with a warning
        t.set(sim, "max_particles", 20);
        CHECK(t.geo(sim, 10)->pointCount() == 20);
        CHECK(hasWarning(t, sim, "max_particles"));
    }
}

TEST_CASE("REQ-LIQUID-006: sim.liquid is deterministic") {
    auto run = [](int threads, bool sequential) {
        setParallelThreadLimit(threads);
        TestGraph t;
        Node& sim = addDamBreak(t, 24);
        if (sequential)
            for (int f = 0; f < 20; ++f) t.geo(sim, f);
        GeometryPtr g = t.geo(sim, 20);
        setParallelThreadLimit(0);
        return g;
    };
    GeometryPtr a = run(0, false), b = run(1, false), c = run(0, true), d = run(0, false);
    REQUIRE(a->pointCount() > 0);
    for (const GeometryPtr& o : {b, c, d}) {
        REQUIRE(o->pointCount() == a->pointCount());
        CHECK(o->points.find("P")->f == a->points.find("P")->f);
        CHECK(o->points.find("v")->f == a->points.find("v")->f);
        CHECK(o->points.find("id")->i == a->points.find("id")->i);
    }
}

TEST_CASE("REQ-LIQUID-007: degenerate input, limits and cancellation") {
    TestGraph t;
    // empty emitter
    Node& none = t.add("test.liq_emitpts", {{"count", 0}});
    Node& s1 = t.add("sim.liquid", {{"resolution", 16}});
    t.link(none, s1, 0);
    CHECK(t.geo(s1, 5)->pointCount() == 0);
    CHECK(hasWarning(t, s1, "no particles"));
    // emitter outside the domain
    Node& s2 = t.add("sim.liquid", {{"resolution", 16}, {"source_center", json::array({10.0, 10.0, 10.0})}});
    CHECK(t.geo(s2, 3)->pointCount() == 0);
    CHECK(hasWarning(t, s2, "outside"));
    // zero-size domain
    Node& s3 = t.add("sim.liquid", {{"size", json::array({0.0, 1.0, 1.0})}});
    CHECK(t.cookError(s3).find("size") != std::string::npos);
    // absurd resolution: hard range 256 and the cell limit
    Node& s4 = t.add("sim.liquid", {{"resolution", 100000}, {"size", json::array({10.0, 10.0, 10.0})}});
    CHECK(t.cookError(s4).find("resolution") != std::string::npos);
    // initial fill above the particle budget
    Node& s5 = t.add("sim.liquid", {{"resolution", 32}, {"max_particles", 100}});
    CHECK(t.cookError(s5).find("max_particles") != std::string::npos);
    // NaN-free under extreme settings
    Node& s6 = t.add("sim.liquid", {{"resolution", 16},
                                    {"gravity", json::array({0.0, -1000.0, 0.0})},
                                    {"initial_velocity", json::array({1e6, 0.0, 0.0})},
                                    {"viscosity", 1e3},
                                    {"flip_ratio", 1.0}});
    GeometryPtr g6 = t.geo(s6, 4);
    CHECK(allFinite(*g6));
    for (float v : t.volume(s6, 4, 1)->data) CHECK(std::isfinite(v));
    for (float v : t.volume(s6, 4, 2)->data) CHECK(std::isfinite(v));
    // cancellation
    Node& s7 = t.add("sim.liquid", {{"resolution", 16}});
    t.eval.cancelCheck = [] { return true; };
    CHECK(t.cookError(s7, 10).find("cancelled") != std::string::npos);
    t.eval.cancelCheck = nullptr;
    CHECK(t.geo(s7, 2)->pointCount() > 0);
}

TEST_CASE("REQ-LIQUID-006: a cook cancelled in the middle of a frame does not change sim.liquid when re-cooked") {
    // Before the fix the cancelled frame left the cached state half-stepped and the next cook stepped the
    // frame again on top of it (max |dP| 0.38 m for k = 4, 5, 9, 10).
    auto P = [](TestGraph& t, Node& n, double f) { return t.geo(n, f)->points.find("P")->f; };
    for (int k : {3, 4, 5, 8, 10, 13}) {
        CAPTURE(k);
        TestGraph a;
        Node& na = a.add("sim.liquid", {{"resolution", 24}, {"substeps", 4}});
        const std::vector<float> ref = P(a, na, 6);
        TestGraph b;
        Node& nb = b.add("sim.liquid", {{"resolution", 24}, {"substeps", 4}});
        b.geo(nb, 3);
        int polls = 0;
        b.eval.cancelCheck = [&] { return ++polls > k; };
        CHECK(b.cookError(nb, 6).find("cancelled") != std::string::npos);
        b.eval.cancelCheck = nullptr;
        CHECK(P(b, nb, 6) == ref);
    }
}

TEST_CASE("REQ-LIQUID-008: performance 64^3 / ~150k particles / 64 frames (manual: VFXTOOL_LIQUID_PERF=1)") {
    if (!std::getenv("VFXTOOL_LIQUID_PERF")) return;
    TestGraph t;
    // A 64^3 tank, the lower ~45 % filled by a dam-break block, plus a falling blob.
    Node& sim = t.add("sim.liquid", {{"resolution", 64},
                                     {"size", json::array({2.0, 2.0, 2.0})},
                                     {"center", json::array({0.0, 1.0, 0.0})},
                                     {"source_shape", "box"},
                                     {"source_center", json::array({-0.55, 0.45, 0.0})},
                                     {"source_size", json::array({0.9, 0.9, 1.2})}});
    const auto t0 = std::chrono::steady_clock::now();
    const size_t n0 = t.geo(sim, 0)->pointCount();
    GeometryPtr g = t.geo(sim, 63);
    const double sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    std::printf("[perf] sim.liquid 64^3: %zu particles at frame 0, %zu at frame 63, 64 frames in %.1f s (%d threads)\n", n0, g->pointCount(), sec,
                parallelThreadCount());
    CHECK(sec < 120.0);
}

TEST_CASE("REQ-LIQUID-031: liquid particles bake to a point cache") {
    TestGraph t;
    Node& sim = addDamBreak(t, 16);
    Node& pc = t.add("out.pointcache", {{"name", "LiquidPC"}, {"start_frame", 0}, {"end_frame", 9}});
    t.link(sim, pc);
    const fs::path dir = fs::temp_directory_path() / "vfxtool_liquid_tests" / "pointcache";
    fs::remove_all(dir);
    fs::create_directories(dir);
    ExportSink sink;
    sink.directory = dir.string();
    t.eval.runExport(pc.id, 0, sink);
    REQUIRE(!sink.files.empty());
    const ExportedFile& f = sink.files.front();
    CHECK(f.kind == "point_cache");
    CHECK(fs::exists(f.path));
    CHECK(f.meta.value("frames", 0) == 10);
    size_t maxPts = 0;
    for (int fr = 0; fr <= 9; ++fr) maxPts = std::max(maxPts, t.geo(sim, fr)->pointCount());
    CHECK(f.meta.value("max_points", 0) == (int)maxPts);
    CHECK(f.meta["attributes"].dump().find("\"v\"") != std::string::npos);
}

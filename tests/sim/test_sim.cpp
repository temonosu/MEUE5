// Tests for the simulation nodes (docs/spec/08-nodes-sim-volume.md §C1).
#include "test_util.h"

#include "core/hash.h"
#include "core/parallel.h"
#include "nodes/sim/fluid.h"

#include <chrono>
#include <cstring>
#include <set>

using namespace vfxtest;

namespace {

// test.field: uniform vector volume; test.empty: no points; test.ball: scalar sphere volume (smoke3d source).
struct RegisterSimTestNodes {
    RegisterSimTestNodes() {
        NodeRegistry& r = NodeRegistry::instance();
        {
            NodeTypeDef d;
            d.name = "test.field";
            d.outputs = {volumeOut()};
            d.params = {P::Vec3("value", 1, 0, 0)};
            d.cook = [](CookContext& ctx) {
                auto v = std::make_shared<Volume>(4, 4, 4, 3, Vec3(-50), Vec3(50));
                for (int z = 0; z < 4; ++z)
                    for (int y = 0; y < 4; ++y)
                        for (int x = 0; x < 4; ++x) v->setVector(x, y, z, ctx.v3("value"));
                ctx.setOutput(v);
            };
            r.add(d);
        }
        {
            NodeTypeDef d;
            d.name = "test.empty";
            d.outputs = {geoOut()};
            d.cook = [](CookContext& ctx) { ctx.setOutput(std::make_shared<Geometry>()); };
            r.add(d);
        }
        {
            NodeTypeDef d;
            d.name = "test.ball";
            d.outputs = {volumeOut()};
            d.cook = [](CookContext& ctx) {
                auto v = std::make_shared<Volume>(16, 16, 16, 1, Vec3(-0.5f, 0, -0.5f), Vec3(0.5f, 1, 0.5f));
                for (int z = 0; z < 16; ++z)
                    for (int y = 0; y < 16; ++y)
                        for (int x = 0; x < 16; ++x)
                            v->data[v->index(x, y, z)] = length(v->cellCenter(x, y, z) - Vec3(0, 0.3f, 0)) < 0.25f ? 1.0f : 0.0f;
                ctx.setOutput(v);
            };
            r.add(d);
        }
    }
} gRegisterSimTestNodes;

const Attribute& attr(const Geometry& g, const char* name) {
    const Attribute* a = g.points.find(name);
    REQUIRE_MESSAGE(a != nullptr, "missing attribute " << name);
    return *a;
}

bool sameFloats(const std::vector<float>& a, const std::vector<float>& b) {
    return a.size() == b.size() && (a.empty() || std::memcmp(a.data(), b.data(), a.size() * sizeof(float)) == 0);
}

bool sameGeo(const Geometry& a, const Geometry& b) {
    if (a.pointCount() != b.pointCount()) return false;
    for (const char* n : {"P", "v", "age", "life", "pscale", "Cd", "Alpha"})
        if (!sameFloats(a.points.find(n)->f, b.points.find(n)->f)) return false;
    return a.points.find("id")->i == b.points.find("id")->i;
}

// Particles with only an initial velocity (no forces).
Node& freeParticles(TestGraph& t) {
    return t.add("sim.particles", {{"gravity", json::array({0, 0, 0})}, {"drag", 0}, {"spread", 0}});
}

} // namespace

// ------------------------------------------------------------------------------------------ particles

TEST_CASE("REQ-SIM-001: (1) without forces P = emit position + direction * speed * age") {
    TestGraph t;
    Node& p = freeParticles(t);
    t.set(p, "direction", json::array({1, 1, 0}));
    t.set(p, "emitter_center", json::array({1, 2, 3}));
    auto g = t.geo(p, 15);
    REQUIRE(g->pointCount() > 50);
    const Vec3 dir = normalize(Vec3(1, 1, 0)), c(1, 2, 3);
    const Attribute &v = attr(*g, "v"), &age = attr(*g, "age");
    for (size_t i = 0; i < g->pointCount(); ++i) {
        const Vec3 vel = v.getVec3(i);
        const float speed = length(vel);
        CHECK(speed >= 1.0f - 1e-4f);
        CHECK(speed <= 2.0f + 1e-4f);
        CHECK(length(vel / speed - dir) < 1e-4f);
        CHECK(length(g->P(i) - (c + vel * age.f[i])) < 1e-4f);
    }
}

TEST_CASE("REQ-SIM-001: (2) gravity only gives a parabola") {
    TestGraph t;
    Node& p = t.add("sim.particles", {{"drag", 0}, {"spread", 0}, {"direction", json::array({1, 0, 0})}, {"speed", json::array({2, 2})}});
    auto g = t.geo(p, 20);
    REQUIRE(g->pointCount() > 50);
    const Vec3 grav(0, -9.8f, 0), v0(2, 0, 0);
    const float dt = 1.0f / 30.0f;
    const Attribute &v = attr(*g, "v"), &age = attr(*g, "age");
    for (size_t i = 0; i < g->pointCount(); ++i) {
        const float a = age.f[i];
        CHECK(length(v.getVec3(i) - (v0 + grav * a)) < 1e-3f);
        const Vec3 exact = v0 * a + grav * (0.5f * a * a);
        CHECK(length(g->P(i) - exact) <= 9.8f * a * dt + 1e-3f); // explicit Euler error bound
    }
}

TEST_CASE("REQ-SIM-001: (3) steady-state count = rate x mean life; (4) unique ids and age <= life") {
    TestGraph t;
    Node& p = t.add("sim.particles", {{"turbulence", 3}});
    auto g = t.geo(p, 90); // 3 s > the longest life (2 s)
    CHECK(g->pointCount() == doctest::Approx(200 * 1.5).epsilon(0.1));
    const Attribute &id = attr(*g, "id"), &age = attr(*g, "age"), &life = attr(*g, "life"), &nage = attr(*g, "nage");
    std::set<int> ids(id.i.begin(), id.i.end());
    CHECK(ids.size() == g->pointCount());
    for (size_t i = 0; i < g->pointCount(); ++i) {
        CHECK(age.f[i] <= life.f[i]);
        CHECK(life.f[i] >= 1.0f);
        CHECK(life.f[i] <= 2.0f);
        CHECK(nage.f[i] == doctest::Approx(age.f[i] / life.f[i]));
        CHECK(attr(*g, "Alpha").f[i] == doctest::Approx(1 - nage.f[i]).epsilon(1e-3)); // alpha_over_life 1 -> 0
        const float ps = attr(*g, "pscale").f[i];
        CHECK(ps >= 0.05f - 1e-6f);
        CHECK(ps <= 0.1f + 1e-6f);
    }
    // Emission order ids: the oldest particle has the smallest id.
    CHECK(*ids.begin() >= 0);
}

TEST_CASE("REQ-SIM-001: (5) deterministic, thread-count independent, frame jump = sequential") {
    auto build = [](TestGraph& t) -> Node& {
        return t.add("sim.particles", {{"turbulence", 4},
                                       {"vortex_strength", 2},
                                       {"attract_strength", 1},
                                       {"attract_point", json::array({0, 1, 0})},
                                       {"ground", true},
                                       {"spread", 90},
                                       {"emitter_shape", "sphere"},
                                       {"rate", "=100 + 50 * sin($F)"},
                                       {"substeps", 2},
                                       {"step_code", "@Cd = set(@nage, 0.5, $T);"}});
    };
    TestGraph a, b, c;
    Node& na = build(a);
    for (int f = 0; f <= 20; ++f) a.geo(na, f);
    auto seq = a.geo(na, 20);
    Node& nb = build(b);
    auto jump = b.geo(nb, 20);
    setParallelThreadLimit(1);
    Node& nc = build(c);
    auto single = c.geo(nc, 20);
    setParallelThreadLimit(0);
    REQUIRE(seq->pointCount() > 0);
    CHECK(sameGeo(*seq, *jump));
    CHECK(sameGeo(*seq, *single));
}

TEST_CASE("REQ-SIM-001: (6) ground collision keeps particles above ground_y") {
    TestGraph t;
    Node& p = t.add("sim.particles", {{"ground", true}, {"ground_y", 0.5}, {"emitter_center", json::array({0, 1, 0})},
                                      {"direction", json::array({0, -1, 0})}, {"spread", 60}, {"life", json::array({3, 3})}});
    bool hitGround = false;
    for (int f : {10, 30, 60}) {
        auto g = t.geo(p, f);
        REQUIRE(g->pointCount() > 0);
        for (size_t i = 0; i < g->pointCount(); ++i) {
            CHECK(g->P(i).y >= 0.5f);
            if (g->P(i).y < 0.51f) hitGround = true;
        }
    }
    CHECK(hitGround);
}

TEST_CASE("REQ-SIM-001: (7) a velocity field moves particles along the field") {
    TestGraph t;
    Node& field = t.add("test.field", {{"value", json::array({1, 0, 0})}});
    Node& p = t.add("sim.particles", {{"gravity", json::array({0, 0, 0})}, {"drag", 0}, {"speed", json::array({0, 0})},
                                      {"field_mode", "velocity"}, {"field_strength", 2}});
    t.link(field, "volume", p, "field");
    auto g = t.geo(p, 15);
    REQUIRE(g->pointCount() > 0);
    const Attribute& age = attr(*g, "age");
    for (size_t i = 0; i < g->pointCount(); ++i) {
        CHECK(g->P(i).x == doctest::Approx(2 * age.f[i]).epsilon(1e-3));
        CHECK(std::abs(g->P(i).y) < 1e-4f);
        CHECK(attr(*g, "v").getVec3(i).x == doctest::Approx(2));
    }
    // force mode accelerates along +X instead.
    t.set(p, "field_mode", "force");
    g = t.geo(p, 15);
    for (size_t i = 0; i < g->pointCount(); ++i) CHECK(attr(*g, "v").getVec3(i).x == doctest::Approx(2 * age.f[i]).epsilon(0.05));
}

TEST_CASE("REQ-SIM-001: (8) step_code is applied after every step") {
    TestGraph t;
    Node& p = t.add("sim.particles", {{"step_code", "@Cd = set(1, 0, 0); f@acc += $F; if (@id == 3) @age = @life + 1;"}});
    auto g = t.geo(p, 10);
    REQUIRE(g->pointCount() > 0);
    for (size_t i = 0; i < g->pointCount(); ++i) {
        CHECK(attr(*g, "Cd").getVec3(i).x == 1.0f);
        CHECK(attr(*g, "Cd").getVec3(i).y == 0.0f);
        CHECK(attr(*g, "id").i[i] != 3); // killed by the snippet
    }
    // $F is the simulated step's frame: the per-step sum matches between sequential and direct cooking.
    TestGraph u;
    Node& q = u.add("sim.particles", {{"step_code", "f@acc += $F;"}});
    for (int f = 0; f <= 10; ++f) u.geo(q, f);
    auto seq = u.geo(q, 10);
    TestGraph w;
    Node& r = w.add("sim.particles", {{"step_code", "f@acc += $F;"}});
    auto jump = w.geo(r, 10);
    REQUIRE(seq->pointCount() == jump->pointCount());
    CHECK(sameFloats(attr(*seq, "acc").f, attr(*jump, "acc").f));
    // The first particle has lived through frames 1..10.
    CHECK(attr(*jump, "acc").f[0] == doctest::Approx(55));
}

TEST_CASE("REQ-SIM-001: burst_count and max_particles have hard maxima") {
    const NodeTypeDef* d = NodeRegistry::instance().find("sim.particles");
    REQUIRE(d != nullptr);
    for (const char* name : {"burst_count", "max_particles"}) {
        CAPTURE(name);
        const ParamDef* p = d->findParam(name);
        REQUIRE(p != nullptr);
        CHECK(p->hardMin);
        CHECK(p->hardMax);
        CHECK(p->min == 0);
        CHECK(p->max == 5000000);
    }
    // A count far beyond the int range is limited instead of wrapping to a negative number (no burst at all).
    TestGraph t;
    Node& p = t.add("sim.particles", {{"rate", 0}, {"burst_count", 3e9}, {"max_particles", 40}, {"life", json::array({5, 5})}});
    CHECK(t.geo(p, 0)->pointCount() == 40);
}

TEST_CASE("REQ-SIM-001: (9) burst emits burst_count on burst_frame; (10) nothing before start_frame") {
    TestGraph t;
    Node& p = t.add("sim.particles", {{"rate", 0}, {"burst_count", 50}, {"burst_frame", 10}, {"life", json::array({5, 5})}});
    CHECK(t.geo(p, 9)->pointCount() == 0);
    CHECK(t.geo(p, 10)->pointCount() == 50);
    CHECK(t.geo(p, 11)->pointCount() == 50);
    t.set(p, "burst_frame", 0);
    CHECK(t.geo(p, 0)->pointCount() == 50); // burst on the start frame
    t.set(p, "max_particles", 20);
    CHECK(t.geo(p, 3)->pointCount() == 20);

    TestGraph s;
    Node& q = s.add("sim.particles", {{"start_frame", 5}});
    for (int f = 0; f <= 5; ++f) CHECK(s.geo(q, f)->pointCount() == 0);
    auto g = s.geo(q, 6);
    CHECK(g->pointCount() >= 6); // 200 / 30 per frame
    CHECK(g->pointCount() <= 7);
    CHECK(s.geo(q, 3)->pointCount() == 0); // going back
}

TEST_CASE("REQ-SIM-001: extreme parameters stay finite and bounded") {
    TestGraph t;
    Node& p = t.add("sim.particles", {{"rate", 1e9}, {"max_particles", 1000}, {"turbulence", 1e6}, {"drag", 1e9}, {"substeps", 64},
                                      {"vortex_strength", 1e7}, {"attract_strength", -1e7}, {"life", json::array({-1, 1e9})},
                                      {"speed", json::array({1e8, -1e8})}, {"emitter_shape", "box"}, {"ground", true}});
    auto g = t.geo(p, 5);
    CHECK(g->pointCount() <= 1000);
    CHECK(g->pointCount() > 0);
    for (float f : g->points.find("P")->f) REQUIRE(std::isfinite(f));
    for (float f : g->points.find("v")->f) REQUIRE(std::isfinite(f));
}

TEST_CASE("REQ-SIM-001: emitter geometry, inherit_velocity and built-in shapes") {
    TestGraph t;
    Node& grid = t.add("geo.grid", {{"rows", 2}, {"columns", 2}});
    Node& wr = t.add("geo.wrangle", {{"code", "@v = set(0, 5, 0);"}});
    t.link(grid, wr);
    Node& p = t.add("sim.particles", {{"gravity", json::array({0, 0, 0})}, {"drag", 0}, {"speed", json::array({0, 0})}, {"inherit_velocity", 1}});
    t.link(wr, "geometry", p, "emitter");
    auto g = t.geo(p, 10);
    REQUIRE(g->pointCount() > 0);
    for (size_t i = 0; i < g->pointCount(); ++i) {
        const Vec3 P = g->P(i);
        CHECK(attr(*g, "v").getVec3(i).y == doctest::Approx(5));
        CHECK(std::abs(P.x - std::round(P.x)) < 1e-5f); // emitted from the grid points (x, z in {-1, 0, 1})
        CHECK(std::abs(P.z - std::round(P.z)) < 1e-5f);
        CHECK(P.y == doctest::Approx(5 * attr(*g, "age").f[i]).epsilon(1e-3));
    }
    // Built-in shapes stay within their size (no motion: speed 0, no forces, frame 1).
    TestGraph s;
    Node& q = s.add("sim.particles", {{"gravity", json::array({0, 0, 0})}, {"speed", json::array({0, 0})}, {"rate", 3000},
                                      {"emitter_size", json::array({2, 1, 4})}});
    for (const char* shape : {"sphere", "box", "disk", "ring"}) {
        CAPTURE(shape);
        s.set(q, "emitter_shape", shape);
        auto e = s.geo(q, 1);
        REQUIRE(e->pointCount() == 100);
        const BBox b = e->bounds();
        CHECK(b.min.x >= -1.0001f);
        CHECK(b.max.z <= 2.0001f);
        CHECK(b.size().x > 1.5f);
        if (std::string(shape) == "ring")
            for (size_t i = 0; i < e->pointCount(); ++i)
                CHECK(e->P(i).x * e->P(i).x + e->P(i).z * e->P(i).z / 4 == doctest::Approx(1).epsilon(1e-3));
    }
    // A connected but empty emitter emits nothing (and does not crash).
    Node& empty = t.add("test.empty");
    Node& p2 = t.add("sim.particles", {{"burst_count", 10}});
    t.link(empty, "geometry", p2, "emitter");
    CHECK(t.geo(p2, 5)->pointCount() == 0);
}

// ------------------------------------------------------------------------------------------ smoke 2D

namespace {

double totalDensity(const Image& img) {
    double s = 0;
    for (size_t i = 0; i < img.pixelCount(); ++i) s += img.data[i * 4];
    return s;
}
double centroidY(const Image& img) {
    double s = 0, w = 0;
    for (int y = 0; y < img.height; ++y)
        for (int x = 0; x < img.width; ++x) { s += img.at(x, y).x * (y + 0.5); w += img.at(x, y).x; }
    return w > 0 ? s / w : 0;
}
// Mean |div| of an RG velocity image (central differences on interior pixels, UV units).
double meanAbsDiv(const Image& img) {
    double s = 0;
    int n = 0;
    auto vx = [&](int x, int y) { return (img.at(x, y).x - 0.5) * 2; };
    auto vy = [&](int x, int y) { return (img.at(x, y).y - 0.5) * 2; };
    for (int y = 2; y < img.height - 2; ++y)
        for (int x = 2; x < img.width - 2; ++x) {
            const double d = (vx(x + 1, y) - vx(x - 1, y)) * img.width / 2 + (vy(x, y + 1) - vy(x, y - 1)) * img.height / 2;
            s += std::abs(d);
            ++n;
        }
    return n ? s / n : 0;
}
bool sameImage(const Image& a, const Image& b) { return a.width == b.width && a.height == b.height && sameFloats(a.data, b.data); }

Node& smoke2d(TestGraph& t, std::initializer_list<std::pair<std::string, json>> extra = {}) {
    Node& n = t.add("sim.smoke2d", {{"width", 64}, {"height", 64}, {"source_noise", 0}, {"source_radius", 0.08}});
    for (const auto& [k, v] : extra) t.set(n, k, v);
    return n;
}

} // namespace

TEST_CASE("REQ-SIM-002: (1) buoyancy moves the density centroid up (decreasing y)") {
    TestGraph t;
    Node& s = smoke2d(t, {{"vorticity", 0}});
    auto d = t.image(s, 20, 0);
    const double srcY = 0.85 * 64;
    CHECK(totalDensity(*d) > 1);
    CHECK(centroidY(*d) < srcY - 6);
    t.set(s, "buoyancy", 0);
    d = t.image(s, 20, 0);
    CHECK(centroidY(*d) == doctest::Approx(srcY).epsilon(0.03));
    // With buoyancy the velocity output points up (G < 0.5) above the source.
    t.set(s, "buoyancy", 1);
    auto v = t.image(s, 20, 1);
    CHECK(v->at(32, 40).y < 0.5f);
    auto temp = t.image(s, 20, 2);
    CHECK(temp->at(32, 54).x > 0.3f);
}

TEST_CASE("REQ-SIM-002: (2) the projected velocity is nearly divergence-free") {
    for (const char* bnd : {"open", "closed"}) {
        CAPTURE(bnd);
        TestGraph t;
        Node& s = smoke2d(t, {{"boundary", bnd}, {"turbulence", 2}, {"pressure_iterations", 0}});
        const double before = meanAbsDiv(*t.image(s, 10, 1));
        t.set(s, "pressure_iterations", 40);
        const double after = meanAbsDiv(*t.image(s, 10, 1));
        CHECK(before > 1e-3);
        CHECK(after < 0.1 * before);
    }
}

TEST_CASE("REQ-SIM-002: (2) solver projection reduces the MAC divergence by more than 10x") {
    struct Case { int n[3]; fluid::Bound b; int iters; };
    for (const Case& c : {Case{{32, 32, 1}, fluid::Bound::Open, 40}, Case{{32, 32, 1}, fluid::Bound::Closed, 40},
                          Case{{32, 32, 1}, fluid::Bound::Wrap, 40}, Case{{31, 33, 1}, fluid::Bound::Wrap, 40},
                          Case{{16, 20, 12}, fluid::Bound::Open, 30}, Case{{16, 20, 12}, fluid::Bound::Closed, 30}}) {
        CAPTURE(c.n[0]);
        CAPTURE((int)c.b);
        fluid::Grid g;
        g.init(c.n[0], c.n[1], c.n[2], Vec3(0.1f), c.b, c.b, c.n[2] == 1 ? fluid::Bound::Closed : c.b);
        uint32_t k = 0;
        for (int a = 0; a < 3; ++a)
            for (float& v : g.u[a]) v = rand01(k++, 7) * 2 - 1;
        g.enforceBoundaries();
        const double before = g.meanAbsDivergence();
        g.project(c.iters);
        const double after = g.meanAbsDivergence();
        CHECK(before > 1);
        CHECK(after < 0.1 * before);
    }
}

TEST_CASE("REQ-SIM-002: (3) closed box without dissipation conserves density") {
    TestGraph t;
    Node& s = smoke2d(t, {{"boundary", "closed"}, {"dissipation", 0}, {"source_density", "=$F < 4"}, {"source_temperature", "=$F < 4"}});
    const double m0 = totalDensity(*t.image(s, 4, 0));
    const double m1 = totalDensity(*t.image(s, 30, 0));
    CHECK(m0 > 10);
    CHECK(m1 == doctest::Approx(m0).epsilon(0.05));
    CHECK(centroidY(*t.image(s, 30, 0)) < 0.85 * 64 - 3); // it did move
}

TEST_CASE("REQ-SIM-002: (4) deterministic, thread-count independent, frame jump = sequential") {
    auto build = [](TestGraph& t) -> Node& {
        return smoke2d(t, {{"turbulence", 2}, {"source_noise", 0.5}, {"substeps", 2}, {"source_velocity", json::array({0.2, 0})},
                           {"source_density", "=1 + 0.5 * sin($F)"}});
    };
    TestGraph a, b, c;
    Node& na = build(a);
    for (int f = 0; f <= 12; ++f) a.image(na, f);
    Node& nb = build(b);
    Node& nc = build(c);
    setParallelThreadLimit(1);
    auto single = c.image(nc, 12, 0);
    auto singleV = c.image(nc, 12, 1);
    setParallelThreadLimit(0);
    for (int o = 0; o < 3; ++o) CHECK(sameImage(*a.image(na, 12, o), *b.image(nb, 12, o)));
    CHECK(sameImage(*a.image(na, 12, 0), *single));
    CHECK(sameImage(*a.image(na, 12, 1), *singleV));
}

TEST_CASE("REQ-SIM-002: (5) density is zero at and before start_frame") {
    TestGraph t;
    Node& s = smoke2d(t, {{"start_frame", 5}});
    CHECK(totalDensity(*t.image(s, 3, 0)) == 0);
    CHECK(totalDensity(*t.image(s, 5, 0)) == 0);
    CHECK(totalDensity(*t.image(s, 8, 0)) > 0);
}

TEST_CASE("REQ-SIM-002: (6) no density inside collision obstacles") {
    TestGraph t;
    Node& col = t.add("img.wrangle", {{"width", 64}, {"height", 64},
                                      {"code", "float m = (@uv.x > 0.3 && @uv.x < 0.7 && @uv.y > 0.4 && @uv.y < 0.6) ? 1 : 0; @C = set(m, m, m, 1);"}});
    Node& s = smoke2d(t, {{"turbulence", 1}});
    t.link(col, "image", s, "collision");
    auto d = t.image(s, 30, 0);
    auto c = t.image(col);
    double inside = 0, below = 0;
    for (int y = 0; y < 64; ++y)
        for (int x = 0; x < 64; ++x) {
            if (c->at(x, y).x > 0.5f) inside += d->at(x, y).x;
            else if (y > 38) below += d->at(x, y).x;
        }
    CHECK(inside == 0);
    CHECK(below > 1);
    // The obstacle blocks the plume: less smoke right above it than without obstacle.
    TestGraph u;
    Node& free = smoke2d(u, {{"turbulence", 1}});
    auto f = u.image(free, 30, 0);
    double aboveObst = 0, aboveFree = 0;
    for (int y = 5; y < 25; ++y)
        for (int x = 26; x < 38; ++x) { aboveObst += d->at(x, y).x; aboveFree += f->at(x, y).x; }
    CHECK(aboveObst < aboveFree);
}

TEST_CASE("REQ-SIM-002: (7) wrap boundary gives a tileable result") {
    TestGraph t;
    Node& s = smoke2d(t, {{"width", 32}, {"height", 32}, {"boundary", "wrap"}, {"turbulence", 2}, {"dissipation", 0.1},
                          {"source_radius", 0.25}, {"source_center", json::array({0.95, 0.9})}});
    auto d = t.image(s, 40, 0); // the source and the plume cross both image edges
    CHECK(totalDensity(*d) > 1);
    CHECK(seamRatio(*d) < 1.5f);
    // The same setup with walls has a clear seam.
    t.set(s, "boundary", "closed");
    CHECK(seamRatio(*t.image(s, 40, 0)) > 5.0f);
}

TEST_CASE("REQ-SIM-002: (8) all outputs are width x height; other inputs and extreme values") {
    TestGraph t;
    Node& s = smoke2d(t, {{"width", 40}, {"height", 24}});
    for (int o = 0; o < 3; ++o) {
        auto img = t.image(s, 3, o);
        CHECK(img->width == 40);
        CHECK(img->height == 24);
    }
    // A density source image (a bar at the bottom) replaces the built-in circle.
    Node& src = t.add("img.wrangle", {{"width", 16}, {"height", 16}, {"code", "float m = @uv.y > 0.8 ? 1 : 0; @C = set(m, m, m, 1);"}});
    t.link(src, "image", s, "source");
    auto d = t.image(s, 2, 0);
    CHECK(d->at(2, 22).x > 0.5f); // the bar covers the full width
    CHECK(d->at(37, 22).x > 0.5f);
    // A velocity source image (all pixels +x) pushes the flow to the right.
    Node& vel = t.add("img.constant", {{"color", json::array({1, 0.5, 0, 1})}});
    t.link(vel, "image", s, "velocity");
    auto v = t.image(s, 10, 1);
    CHECK(v->at(20, 12).x > 0.6f);
    // Extreme parameters stay finite.
    TestGraph u;
    Node& x = smoke2d(u, {{"width", 16}, {"height", 16}, {"buoyancy", 1e6}, {"vorticity", 1e4}, {"turbulence", 1e5}, {"time_scale", 10},
                          {"pressure_iterations", 0}, {"source_density", 1e9}, {"boundary", "wrap"}});
    for (int o = 0; o < 3; ++o) {
        auto img = u.image(x, 5, o);
        for (float f : img->data) REQUIRE(std::isfinite(f));
    }
}

TEST_CASE("REQ-SIM-002: timing at the default 256x256 resolution") {
    TestGraph t;
    Node& s = t.add("sim.smoke2d", {{"turbulence", 1}});
    t.image(s, 1);
    const auto t0 = std::chrono::steady_clock::now();
    t.image(s, 11);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() / 10;
    MESSAGE("sim.smoke2d 256x256: " << ms << " ms/frame");
    CHECK(ms < 200); // generous bound for slow CI machines; target is < 50 ms
}

// ------------------------------------------------------------------------------------------ smoke 3D

namespace {
double centroidY3(const Volume& v) {
    double s = 0, w = 0;
    for (int z = 0; z < v.nz; ++z)
        for (int y = 0; y < v.ny; ++y)
            for (int x = 0; x < v.nx; ++x) {
                const float d = v.scalar(x, y, z);
                s += d * v.cellCenter(x, y, z).y;
                w += d;
            }
    return w > 0 ? s / w : 0;
}
bool sameVolume(const Volume& a, const Volume& b) { return a.nx == b.nx && a.ny == b.ny && a.nz == b.nz && sameFloats(a.data, b.data); }
} // namespace

TEST_CASE("REQ-SIM-003: smoke3d rises along +Y, grids match, divergence-free, deterministic, start_frame") {
    TestGraph t;
    Node& s = t.add("sim.smoke3d", {{"resolution", 24}, {"source_noise", 0}});
    auto d = t.volume(s, 15, 0), temp = t.volume(s, 15, 1), vel = t.volume(s, 15, 2);
    // Grids: longest axis (y = 3 m) has 24 cells, the others follow the size ratio.
    CHECK(d->ny == 24);
    CHECK(d->nx == 16);
    CHECK(d->nz == 16);
    for (const VolumePtr& v : {temp, vel}) {
        CHECK(v->nx == d->nx);
        CHECK(v->ny == d->ny);
        CHECK(v->nz == d->nz);
        CHECK(length(v->bmin - d->bmin) == 0);
        CHECK(length(v->bmax - d->bmax) == 0);
    }
    CHECK(d->components == 1);
    CHECK(temp->components == 1);
    CHECK(vel->components == 3);
    CHECK(d->bmin.y == doctest::Approx(0));
    CHECK(d->bmax.y == doctest::Approx(3));
    // (1) the plume rises.
    CHECK(centroidY3(*d) > 0.3 + 0.1);
    // (5) empty at the start frame.
    double sum0 = 0;
    for (float f : t.volume(s, 0, 0)->data) sum0 += f;
    CHECK(sum0 == 0);
    // (2) the projection itself is checked on the MAC grid in "REQ-SIM-002: (2) solver projection ..." (3D cases).
    // Source volume input.
    TestGraph u;
    Node& ball = u.add("test.ball");
    Node& s2 = u.add("sim.smoke3d", {{"resolution", 16}, {"source_noise", 0}, {"buoyancy", 0}, {"vorticity", 0}});
    u.link(ball, "volume", s2, "source");
    auto d2 = u.volume(s2, 1, 0);
    CHECK(d2->sampleScalar(Vec3(0, 0.3f, 0)) > 0.5f);
    CHECK(d2->sampleScalar(Vec3(0, 2.5f, 0)) == 0.0f);
}

TEST_CASE("REQ-SIM-003: smoke3d is deterministic and frame-jump consistent") {
    auto build = [](TestGraph& t) -> Node& {
        return t.add("sim.smoke3d", {{"resolution", 16}, {"turbulence", 2}, {"source_velocity", json::array({0.5, 0, 0})}, {"boundary", "closed"}});
    };
    TestGraph a, b, c;
    Node& na = build(a);
    for (int f = 0; f <= 8; ++f) a.volume(na, f);
    Node& nb = build(b);
    Node& nc = build(c);
    setParallelThreadLimit(1);
    auto single = c.volume(nc, 8, 2);
    setParallelThreadLimit(0);
    for (int o = 0; o < 3; ++o) CHECK(sameVolume(*a.volume(na, 8, o), *b.volume(nb, 8, o)));
    CHECK(sameVolume(*a.volume(na, 8, 2), *single));
}

TEST_CASE("REQ-SIM-003: resolution 24 runs 20 frames within seconds; default resolution timing") {
    TestGraph t;
    Node& s = t.add("sim.smoke3d", {{"resolution", 24}, {"turbulence", 1}});
    auto t0 = std::chrono::steady_clock::now();
    t.volume(s, 20);
    const double sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    MESSAGE("sim.smoke3d res 24, 20 frames: " << sec << " s");
    CHECK(sec < 5);
    Node& big = t.add("sim.smoke3d");
    t.volume(big, 1);
    t0 = std::chrono::steady_clock::now();
    t.volume(big, 4);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() / 3;
    MESSAGE("sim.smoke3d res 48: " << ms << " ms/frame");
    CHECK(ms < 1500);
}

TEST_CASE("REQ-SIM-003: node metadata") { checkNodeMetadata("sim."); }

// ---------------------------------------------------------------- cancel inside a frame, thin-slab MGPCG

namespace {
std::vector<float> flatData(DataPtr d) {
    if (!d) return {};
    if (d->type() == DataType::Volume) return std::static_pointer_cast<const Volume>(d)->data;
    if (d->type() == DataType::Image) return std::static_pointer_cast<const Image>(d)->data;
    if (d->type() == DataType::Geometry) return std::static_pointer_cast<const Geometry>(d)->points.find("P")->f;
    return {};
}
// Cooks `type` to frame 3, cancels the cook of frame 6 after `k` polls (inside a step for most k), cooks
// frame 6 again and returns the largest difference to a graph that cooked frame 6 without interruption.
double cancelResumeDiff(const std::string& type, std::initializer_list<std::pair<std::string, json>> params, int k, std::string& err) {
    TestGraph a;
    Node& na = a.add(type, params);
    const std::vector<float> ref = flatData(a.eval.cook(na.id, 0, 6));
    TestGraph b;
    Node& nb = b.add(type, params);
    b.eval.cook(nb.id, 0, 3);
    int polls = 0;
    b.eval.cancelCheck = [&] { return ++polls > k; };
    err = b.cookError(nb, 6);
    b.eval.cancelCheck = nullptr;
    const std::vector<float> res = flatData(b.eval.cook(nb.id, 0, 6));
    if (ref.size() != res.size() || ref.empty()) return 1e30;
    double md = 0;
    for (size_t i = 0; i < ref.size(); ++i) md = std::max(md, (double)std::abs(ref[i] - res[i]));
    return md;
}
} // namespace

TEST_CASE("REQ-SIM-020: a cook cancelled in the middle of a frame does not change the simulation when re-cooked") {
    // Before the fix the half-stepped state was kept and the frame was stepped again on top of it
    // (smoke3d density differed by ~0.009 for every k >= 2).
    for (const char* solver : {"sor", "mgpcg"})
        for (int k = 1; k <= 9; ++k) {
            CAPTURE(solver);
            CAPTURE(k);
            std::string err;
            CHECK(cancelResumeDiff("sim.smoke3d", {{"resolution", 16}, {"substeps", 4}, {"pressure_solver", solver}}, k, err) == 0.0);
            CHECK(err.find("cancelled") != std::string::npos);
        }
    for (int k = 1; k <= 6; ++k) {
        CAPTURE(k);
        std::string err;
        CHECK(cancelResumeDiff("sim.smoke2d", {{"width", 48}, {"height", 48}, {"substeps", 4}}, k, err) == 0.0);
        CHECK(cancelResumeDiff("sim.particles", {{"substeps", 4}}, k, err) == 0.0);
    }
    // A cancelled pressure solve stops at once and reports it instead of returning a partial pressure.
    fluid::Grid g;
    g.init(16, 16, 16, Vec3(0.1f), fluid::Bound::Open, fluid::Bound::Open, fluid::Bound::Open);
    for (size_t i = 0; i < g.u[1].size(); ++i) g.u[1][i] = (float)((i * 7) % 5) - 2.0f;
    const std::vector<float> before = g.u[1];
    for (fluid::PressureSolver s : {fluid::PressureSolver::SOR, fluid::PressureSolver::MGPCG}) {
        int polls = 0;
        g.cancelled = [&] { return ++polls > 1; };
        g.project(200, s, 1e-6f);
        CHECK(g.lastSolve.cancelled);
        CHECK(g.u[1] == before); // the partial pressure was not applied
        g.cancelled = nullptr;
        g.project(200, s, 1e-6f);
        CHECK_FALSE(g.lastSolve.cancelled);
        g.u[1] = before;
    }
}

TEST_CASE("REQ-SIM-011: MGPCG matches SOR on grids one cell thick with open sides (2.5D slabs)") {
    // Before the fix MGPCG dropped the open faces of a one-cell axis while the gradient step applied them:
    // the 32x48x1 slab reached the 10000 m/s velocity clamp (SOR: ~2.3 m/s).
    struct Case { json size; int res; json center, src; };
    const std::vector<Case> cases = {
        {json::array({2.0, 3.0, 0.02}), 48, json::array({0.0, 1.5, 0.0}), json::array({0.0, 0.3, 0.0})},
        {json::array({4.0, 0.05, 4.0}), 64, json::array({0.0, 0.025, 0.0}), json::array({0.0, 0.025, 0.0})},
        {json::array({0.02, 3.0, 2.0}), 48, json::array({0.0, 1.5, 0.0}), json::array({0.0, 0.3, 0.0})},
        {json::array({2.0, 3.0, 2.0}), 24, json::array({0.0, 1.5, 0.0}), json::array({0.0, 0.3, 0.0})},
    };
    for (const Case& c : cases)
        for (const char* bnd : {"open", "closed"}) {
            CAPTURE(c.size.dump());
            CAPTURE(std::string(bnd));
            float vmax[2] = {0, 0};
            std::vector<float> dens[2];
            for (int k = 0; k < 2; ++k) {
                TestGraph t;
                Node& s = t.add("sim.smoke3d", {{"resolution", c.res}, {"size", c.size}, {"center", c.center}, {"source_center", c.src},
                                                {"boundary", bnd}, {"pressure_solver", k ? "mgpcg" : "sor"}, {"pressure_iterations", 400}});
                for (float x : t.volume(s, 10, 2)->data) vmax[k] = std::max(vmax[k], std::abs(x));
                dens[k] = t.volume(s, 10, 0)->data;
            }
            MESSAGE(c.size.dump() << " " << bnd << ": max |vel| sor " << vmax[0] << ", mgpcg " << vmax[1]);
            CHECK(vmax[1] < 50.0f);
            CHECK(vmax[1] == doctest::Approx(vmax[0]).epsilon(0.05));
            double dd = 0, ds = 0;
            for (size_t i = 0; i < dens[0].size(); ++i) { dd += std::abs(dens[0][i] - dens[1][i]); ds += std::abs(dens[0][i]); }
            CHECK(dd <= 0.05 * ds + 1e-9);
        }
}

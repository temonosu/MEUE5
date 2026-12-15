// Tests for the particle quality features of sim.particles (docs/spec/08-nodes-sim-volume.md REQ-SIM-030..033,
// design in docs/spec/21-quality.md §5): collider / ground responses, secondary emission, attractor axis and
// emitter motion, rotation and flipbook frame attributes.
#include "test_util.h"

#include "core/parallel.h"

#include <cstring>
#include <set>

using namespace vfxtest;

namespace {

const Vec3 kSphereC(0, 1, 0);
constexpr float kSphereR = 0.5f;

// test.sdfsphere: signed distance to a sphere (centre (0,1,0), radius 0.5) on [-1,1] x [0,2] x [-1,1], 48^3.
// test.densbox: density 1 inside |x| < 0.5, 0.8 < y < 1.0, |z| < 0.5 (a thin floating slab), 0 elsewhere.
// test.movingpoint: one point at (0.1 * frame, 1, 0). test.vecvol: a zero vector volume.
struct RegisterParticleTestNodes {
    RegisterParticleTestNodes() {
        NodeRegistry& r = NodeRegistry::instance();
        {
            NodeTypeDef d;
            d.name = "test.sdfsphere";
            d.outputs = {volumeOut()};
            d.cook = [](CookContext& ctx) {
                auto v = std::make_shared<Volume>(48, 48, 48, 1, Vec3(-1, 0, -1), Vec3(1, 2, 1));
                for (int z = 0; z < 48; ++z)
                    for (int y = 0; y < 48; ++y)
                        for (int x = 0; x < 48; ++x) v->data[v->index(x, y, z)] = length(v->cellCenter(x, y, z) - kSphereC) - kSphereR;
                ctx.setOutput(v);
            };
            r.add(d);
        }
        {
            NodeTypeDef d;
            d.name = "test.densbox";
            d.outputs = {volumeOut()};
            d.cook = [](CookContext& ctx) {
                auto v = std::make_shared<Volume>(40, 40, 40, 1, Vec3(-1, 0, -1), Vec3(1, 2, 1));
                for (int z = 0; z < 40; ++z)
                    for (int y = 0; y < 40; ++y)
                        for (int x = 0; x < 40; ++x) {
                            const Vec3 p = v->cellCenter(x, y, z);
                            v->data[v->index(x, y, z)] = std::abs(p.x) < 0.5f && p.y > 0.8f && p.y < 1.0f && std::abs(p.z) < 0.5f ? 1.0f : 0.0f;
                        }
                ctx.setOutput(v);
            };
            r.add(d);
        }
        {
            NodeTypeDef d;
            d.name = "test.vecvol";
            d.outputs = {volumeOut()};
            d.cook = [](CookContext& ctx) { ctx.setOutput(std::make_shared<Volume>(4, 4, 4, 3, Vec3(-1), Vec3(1))); };
            r.add(d);
        }
        {
            NodeTypeDef d;
            d.name = "test.movingpoint";
            d.outputs = {geoOut()};
            d.time = TimeBehavior::Dependent;
            d.cook = [](CookContext& ctx) {
                auto g = std::make_shared<Geometry>();
                g->addPoint(Vec3(0.1f * (float)ctx.frame(), 1, 0));
                ctx.setOutput(g);
            };
            r.add(d);
        }
    }
} gRegisterParticleTestNodes;

const Attribute& attr(const Geometry& g, const char* name) {
    const Attribute* a = g.points.find(name);
    REQUIRE_MESSAGE(a, "missing attribute " << name);
    return *a;
}

// Particles falling straight down onto the sphere collider from y = 1.9 (inside the collider volume).
Node& rain(TestGraph& t, const char* response) {
    Node& sdf = t.add("test.sdfsphere");
    Node& p = t.add("sim.particles", {{"gravity", json::array({0, 0, 0})}, {"drag", 0}, {"spread", 0}, {"direction", json::array({0, -1, 0})},
                                      {"speed", json::array({3, 3})}, {"emitter_shape", "disk"}, {"emitter_size", json::array({0.6, 0, 0.6})},
                                      {"emitter_center", json::array({0, 1.9, 0})}, {"life", json::array({3, 3})}, {"rate", 300},
                                      {"bounce", 1.0}, {"friction", 0.0}, {"collision_response", response}, {"substeps", 2}});
    t.link(sdf, "volume", p, "collider");
    return p;
}

bool sameGeo(const Geometry& a, const Geometry& b) {
    if (a.pointCount() != b.pointCount() || a.points.all().size() != b.points.all().size()) return false;
    for (size_t k = 0; k < a.points.all().size(); ++k) {
        const Attribute &x = a.points.all()[k], &y = b.points.all()[k];
        if (x.name != y.name || x.f.size() != y.f.size() || x.i.size() != y.i.size()) return false;
        if (!x.f.empty() && std::memcmp(x.f.data(), y.f.data(), x.f.size() * sizeof(float)) != 0) return false;
        if (!x.i.empty() && std::memcmp(x.i.data(), y.i.data(), x.i.size() * sizeof(int32_t)) != 0) return false;
    }
    return true;
}

} // namespace

// ------------------------------------------------------------------------------------------ collisions

TEST_CASE("REQ-SIM-030: particles never enter an SDF collider; bounce reflects the normal velocity") {
    TestGraph t;
    Node& p = rain(t, "bounce");
    int bounced = 0;
    for (int f : {6, 10, 14, 20}) {
        auto g = t.geo(p, f);
        REQUIRE(g->pointCount() >= 10 * f - 1);
        const Attribute& v = attr(*g, "v");
        for (size_t i = 0; i < g->pointCount(); ++i) {
            const float d = length(g->P(i) - kSphereC);
            CHECK(d >= kSphereR - 0.03f); // projected to the surface (SDF sampling tolerance)
            if (v.getVec3(i).y > 0.5f) ++bounced;
            CHECK(length(v.getVec3(i)) <= 3.0f + 0.05f); // bounce = 1, friction = 0 keeps the speed
        }
    }
    CHECK(bounced > 50);
    // Without the collider input the same particles pass through the sphere.
    TestGraph u;
    Node& q = u.add("sim.particles", {{"gravity", json::array({0, 0, 0})}, {"drag", 0}, {"spread", 0}, {"direction", json::array({0, -1, 0})},
                                      {"speed", json::array({3, 3})}, {"emitter_center", json::array({0, 1.9, 0})}, {"life", json::array({3, 3})}});
    auto g = u.geo(q, 20);
    int inside = 0;
    for (size_t i = 0; i < g->pointCount(); ++i) inside += length(g->P(i) - kSphereC) < kSphereR - 0.05f;
    CHECK(inside > 10);
}

TEST_CASE("REQ-SIM-030: stick and kill responses; density colliders") {
    SUBCASE("stick: particles stop on the surface") {
        TestGraph t;
        Node& p = rain(t, "stick");
        auto g = t.geo(p, 25);
        const Attribute& v = attr(*g, "v");
        int stuck = 0;
        for (size_t i = 0; i < g->pointCount(); ++i) {
            const float d = length(g->P(i) - kSphereC);
            CHECK(d >= kSphereR - 0.03f);
            if (length(v.getVec3(i)) == 0.0f) {
                CHECK(d <= kSphereR + 0.03f); // stopped on the surface
                ++stuck;
            }
        }
        CHECK(stuck > 100);
        // Stuck particles stay where they are.
        auto g2 = t.geo(p, 26);
        const Attribute &id1 = attr(*g, "id"), &id2 = attr(*g2, "id");
        std::map<int, Vec3> before;
        for (size_t i = 0; i < g->pointCount(); ++i)
            if (length(v.getVec3(i)) == 0.0f) before[id1.i[i]] = g->P(i);
        int same = 0;
        for (size_t i = 0; i < g2->pointCount(); ++i) {
            auto it = before.find(id2.i[i]);
            if (it != before.end() && length(it->second - g2->P(i)) == 0.0f) ++same;
        }
        CHECK(same == (int)before.size());
    }
    SUBCASE("kill: particles that hit die") {
        TestGraph t;
        Node& p = rain(t, "kill");
        auto g = t.geo(p, 25);
        for (size_t i = 0; i < g->pointCount(); ++i) CHECK(length(g->P(i) - kSphereC) >= kSphereR - 0.03f);
        // All particles live 3 s; with kill the alive count is lower than emitted (300/s * 25/30 s = 250).
        CHECK(g->pointCount() < 200);
    }
    SUBCASE("ground with kill / stick") {
        TestGraph t;
        Node& p = t.add("sim.particles", {{"ground", true}, {"ground_y", 0.0}, {"emitter_center", json::array({0, 1, 0})}, {"collision_response", "stick"},
                                          {"life", json::array({5, 5})}, {"speed", json::array({0, 0})}});
        auto g = t.geo(p, 40);
        const Attribute& v = attr(*g, "v");
        int onGround = 0;
        for (size_t i = 0; i < g->pointCount(); ++i) {
            CHECK(g->P(i).y >= 0.0f);
            if (g->P(i).y == 0.0f) { CHECK(length(v.getVec3(i)) == 0.0f); ++onGround; }
        }
        CHECK(onGround > 20);
        t.set(p, "collision_response", "kill");
        auto k = t.geo(p, 40);
        for (size_t i = 0; i < k->pointCount(); ++i) CHECK(k->P(i).y > 0.0f);
    }
    SUBCASE("density collider: the slab holds the particles above it") {
        TestGraph t;
        Node& box = t.add("test.densbox");
        Node& p = t.add("sim.particles", {{"emitter_center", json::array({0, 1.6, 0})}, {"speed", json::array({0, 0})}, {"life", json::array({4, 4})},
                                          {"collider_mode", "density"}, {"collider_iso", 0.5}, {"bounce", 0.2}, {"substeps", 4}});
        t.link(box, "volume", p, "collider");
        auto g = t.geo(p, 45);
        REQUIRE(g->pointCount() > 100);
        int below = 0;
        for (size_t i = 0; i < g->pointCount(); ++i)
            if (std::abs(g->P(i).x) < 0.4f && std::abs(g->P(i).z) < 0.4f) below += g->P(i).y < 0.75f;
        CHECK(below == 0);
    }
}

// ------------------------------------------------------------------------------------------ secondary emission

TEST_CASE("REQ-SIM-031: trails, death and collision spawns with a generation attribute") {
    SUBCASE("trail_rate: one child per 1/rate seconds of the parent's age; children do not spawn") {
        TestGraph t;
        Node& p = t.add("sim.particles", {{"rate", 0}, {"burst_count", 1}, {"burst_frame", 0}, {"life", json::array({2, 2})},
                                          {"trail_rate", 30}, {"secondary_life", json::array({5, 5})}, {"gravity", json::array({0, 0, 0})}});
        auto g = t.geo(p, 15); // parent age 0.5 s -> 15 trail particles
        const Attribute& gen = attr(*g, "generation");
        int parents = 0, kids = 0;
        for (size_t i = 0; i < g->pointCount(); ++i) (gen.i[i] == 0 ? parents : kids)++;
        CHECK(parents == 1);
        CHECK(kids == doctest::Approx(15).epsilon(0.07));
        std::set<int> ids(attr(*g, "id").i.begin(), attr(*g, "id").i.end());
        CHECK(ids.size() == g->pointCount());
    }
    SUBCASE("death_spawn: every dying primary particle leaves N children where it died") {
        TestGraph t;
        Node& p = t.add("sim.particles", {{"rate", 0}, {"burst_count", 20}, {"burst_frame", 0}, {"life", json::array({0.5, 0.5})},
                                          {"death_spawn", 3}, {"secondary_life", json::array({2, 2})}});
        auto g = t.geo(p, 20); // all parents died at 0.5 s (frame 15)
        const Attribute& gen = attr(*g, "generation");
        int kids = 0;
        for (size_t i = 0; i < g->pointCount(); ++i) {
            CHECK(gen.i[i] == 1);
            ++kids;
        }
        CHECK(kids == 60);
    }
    SUBCASE("collision_spawn: hits on the ground spawn children") {
        TestGraph t;
        Node& p = t.add("sim.particles", {{"ground", true}, {"emitter_center", json::array({0, 0.5, 0})}, {"direction", json::array({0, -1, 0})},
                                          {"spread", 0}, {"speed", json::array({2, 2})}, {"rate", 30}, {"collision_spawn", 4}, {"bounce", 0.1}});
        auto g = t.geo(p, 20);
        const Attribute& gen = attr(*g, "generation");
        int kids = 0;
        for (size_t i = 0; i < g->pointCount(); ++i) kids += gen.i[i] == 1;
        CHECK(kids >= 4 * 10);
    }
    SUBCASE("max_particles bounds the secondary emission") {
        TestGraph t;
        Node& p = t.add("sim.particles", {{"rate", 500}, {"trail_rate", 200}, {"max_particles", 1000}});
        CHECK(t.geo(p, 30)->pointCount() <= 1000);
    }
}

TEST_CASE("REQ-SIM-031: all particle options are deterministic, thread independent and jump = sequential") {
    auto build = [](TestGraph& t) -> Node& {
        Node& sdf = t.add("test.sdfsphere");
        Node& p = t.add("sim.particles", {{"turbulence", 3}, {"emitter_center", json::array({0, 1.8, 0})}, {"collision_response", "bounce"},
                                          {"trail_rate", 20}, {"death_spawn", 2}, {"collision_spawn", 2}, {"rotation", true},
                                          {"flipbook_frames", 16}, {"frame_random_start", true}, {"attract_mode", "axis"}, {"attract_strength", 2},
                                          {"ground", true}, {"substeps", 2}, {"life", json::array({0.3, 0.8})}});
        t.link(sdf, "volume", p, "collider");
        return p;
    };
    TestGraph a, b;
    Node& pa = build(a);
    Node& pb = build(b);
    setParallelThreadLimit(1);
    auto seq = a.geo(pa, 10);
    seq = a.geo(pa, 20);
    setParallelThreadLimit(0);
    auto jump = b.geo(pb, 20);
    REQUIRE(seq->pointCount() > 50);
    CHECK(sameGeo(*seq, *jump));
    for (size_t i = 0; i < seq->pointCount(); ++i) {
        CHECK(std::isfinite(seq->P(i).x));
        CHECK(std::isfinite(seq->P(i).y));
    }
}

// ------------------------------------------------------------------------------------------ forces

TEST_CASE("REQ-SIM-032: attractor axis, emitter motion inheritance and interpolation") {
    SUBCASE("attract_mode axis pulls towards the line, not the point") {
        TestGraph t;
        Node& p = t.add("sim.particles", {{"gravity", json::array({0, 0, 0})}, {"drag", 0}, {"speed", json::array({0, 0})}, {"rate", 0},
                                          {"burst_count", 200}, {"emitter_shape", "ring"}, {"emitter_size", json::array({2, 0, 2})},
                                          {"emitter_center", json::array({0, 3, 0})}, {"attract_mode", "axis"}, {"attract_strength", 2},
                                          {"attract_point", json::array({0, 0, 0})}, {"attract_axis", json::array({0, 1, 0})}, {"life", json::array({5, 5})}});
        auto g = t.geo(p, 10);
        for (size_t i = 0; i < g->pointCount(); ++i) {
            CHECK(g->P(i).y == doctest::Approx(3.0f).epsilon(1e-4)); // no pull along the axis
            CHECK(std::hypot(g->P(i).x, g->P(i).z) < 0.95f);          // moved in from radius 1
        }
    }
    SUBCASE("inherit_emitter_motion adds the emitter velocity") {
        TestGraph t;
        Node& src = t.add("test.movingpoint");
        Node& p = t.add("sim.particles", {{"gravity", json::array({0, 0, 0})}, {"drag", 0}, {"speed", json::array({0, 0})}, {"inherit_emitter_motion", 1.0}});
        t.link(src, "geometry", p, "emitter");
        auto g = t.geo(p, 10);
        const Attribute& v = attr(*g, "v");
        REQUIRE(g->pointCount() > 10);
        for (size_t i = 0; i < g->pointCount(); ++i) CHECK(v.getVec3(i).x == doctest::Approx(3.0f).epsilon(1e-3)); // 0.1 m/frame at 30 fps
        t.set(p, "inherit_emitter_motion", 0.0);
        auto g0 = t.geo(p, 10);
        for (size_t i = 0; i < g0->pointCount(); ++i) CHECK(attr(*g0, "v").getVec3(i).x == 0.0f);
    }
    SUBCASE("interpolate_emitter spreads births along the emitter path") {
        TestGraph t;
        Node& src = t.add("test.movingpoint");
        Node& p = t.add("sim.particles", {{"gravity", json::array({0, 0, 0})}, {"drag", 0}, {"speed", json::array({0, 0})}, {"rate", 300}, {"interpolate_emitter", true}});
        t.link(src, "geometry", p, "emitter");
        auto g = t.geo(p, 10);
        std::set<int> xs;
        for (size_t i = 0; i < g->pointCount(); ++i) xs.insert((int)std::lround(g->P(i).x * 1000));
        CHECK(xs.size() > 50); // without interpolation every frame's births share one x (10 distinct values)
        t.set(p, "interpolate_emitter", false);
        auto g0 = t.geo(p, 10);
        std::set<int> xs0;
        for (size_t i = 0; i < g0->pointCount(); ++i) xs0.insert((int)std::lround(g0->P(i).x * 1000));
        CHECK(xs0.size() <= 11);
    }
}

// ------------------------------------------------------------------------------------------ rotation / frames

TEST_CASE("REQ-SIM-033: rot, frame and generation attributes") {
    SUBCASE("off by default: the attribute set is unchanged") {
        TestGraph t;
        Node& p = t.add("sim.particles");
        auto g = t.geo(p, 5);
        CHECK(!g->points.has("rot"));
        CHECK(!g->points.has("frame"));
        CHECK(!g->points.has("generation"));
    }
    SUBCASE("rot = initial + spin * age (mod 360)") {
        TestGraph t;
        Node& p = t.add("sim.particles", {{"rotation", true}, {"rotation_range", json::array({10, 10})}, {"spin_range", json::array({90, 90})}});
        auto g = t.geo(p, 20);
        const Attribute &rot = attr(*g, "rot"), &age = attr(*g, "age");
        for (size_t i = 0; i < g->pointCount(); ++i) CHECK(rot.f[i] == doctest::Approx(std::fmod(10.0f + 90.0f * age.f[i], 360.0f)).epsilon(1e-3));
    }
    SUBCASE("frame over life and at a rate") {
        TestGraph t;
        Node& p = t.add("sim.particles", {{"flipbook_frames", 16}});
        auto g = t.geo(p, 30);
        const Attribute &fr = attr(*g, "frame"), &nage = attr(*g, "nage"), &age = attr(*g, "age");
        for (size_t i = 0; i < g->pointCount(); ++i) CHECK(fr.f[i] == std::min(std::floor(nage.f[i] * 16.0f), 15.0f));
        t.set(p, "frame_mode", "rate");
        t.set(p, "frame_rate", 24.0);
        auto r = t.geo(p, 30);
        const Attribute &fr2 = attr(*r, "frame"), &age2 = attr(*r, "age");
        (void)age;
        for (size_t i = 0; i < r->pointCount(); ++i) CHECK(fr2.f[i] == std::fmod(std::floor(age2.f[i] * 24.0f), 16.0f));
        t.set(p, "frame_random_start", true);
        auto q = t.geo(p, 30);
        std::set<int> starts;
        const Attribute &fr3 = attr(*q, "frame"), &age3 = attr(*q, "age");
        for (size_t i = 0; i < q->pointCount(); ++i) {
            CHECK(fr3.f[i] >= 0);
            CHECK(fr3.f[i] < 16);
            starts.insert((int)std::fmod(fr3.f[i] - std::floor(age3.f[i] * 24.0f) + 160.0f, 16.0f));
        }
        CHECK(starts.size() > 8);
    }
    SUBCASE("limits: a non-scalar collider fails with a clear error") {
        TestGraph t;
        Node& p = t.add("sim.particles");
        Node& vec = t.add("test.vecvol");
        t.link(vec, "volume", p, "collider");
        CHECK(t.cookError(p, 3).find("collider") != std::string::npos);
    }
}

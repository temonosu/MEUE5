// fx.impact: hit stop, impact state, camera shake and the screen effects (docs/spec/29-impact.md §3, §4):
// REQ-IMP-001..006, 010..012.
#include "test_util.h"
#include "core/impact.h"
#include "core/parallel.h"
#include "core/scene.h"
#include "render/impact_post.h"
#include "render/render_internal.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

using namespace vfxtest;

namespace {

ScenePtr cookScene(TestGraph& t, const Node& n, double frame) {
    DataPtr d = t.eval.cook(n.id, 0, frame);
    REQUIRE(d->type() == DataType::Scene);
    return std::static_pointer_cast<const Scene>(d);
}

// A layer whose item tells the frame it was evaluated at: life = frame / 1000.
Node& clockLayer(TestGraph& t, const char* name = "clock") { return t.add("fx.decal", {{"start_frame", 0}, {"duration", 1000}}, name); }
double shownFrame(const ScenePtr& s) {
    REQUIRE(s->items.size() >= 1);
    return s->items[0].life * 1000.0;
}

std::vector<std::string> warningsOf(TestGraph& t, const Node& n) {
    const NodeStatus* st = t.eval.status(n.id);
    return st ? st->warnings : std::vector<std::string>{};
}

bool sameBits(const Image& a, const Image& b) {
    return a.width == b.width && a.height == b.height && std::memcmp(a.data.data(), b.data.data(), a.data.size() * sizeof(float)) == 0;
}

Image gradient(int w, int h) {
    Image img(w, h);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) img.set(x, y, Vec4((x + 0.5f) / w, (y + 0.5f) / h, 0.25f + 0.5f * ((x / 8 + y / 8) & 1), 1));
    return img;
}

Scene impactScene() {
    Scene s;
    s.impact.active = true;
    return s;
}

SceneImpactEvent fullEvent() { // the node's defaults
    TestGraph t;
    Node &a = clockLayer(t), &n = t.add("fx.impact", {{"frame", 0}});
    t.link(a, n);
    return cookScene(t, n, 0)->impact.events.at(0);
}

// A lit scene with something to see on every side of the hit.
Scene testScene() {
    Scene s;
    for (int i = 0; i < 4; ++i) {
        SceneItem it;
        it.kind = SceneItemKind::Decal;
        it.name = "d" + std::to_string(i);
        it.transform = Mat4::translate(Vec3(-1.5f + i, 0.0f, 0.3f * i)) * Mat4::scale(Vec3(0.8f, 0.5f, 0.8f));
        it.material.blend = SceneBlend::Alpha;
        it.material.tint = Vec4(0.9f - 0.2f * i, 0.3f + 0.2f * i, 0.4f, 1);
        s.items.push_back(it);
    }
    s.environment.ground = true;
    s.environment.background = Vec4(0.05f, 0.08f, 0.2f, 1);
    s.environment.ambient = Vec3(0.6f, 0.6f, 0.6f);
    s.camera.valid = true;
    s.camera.fovY = 40;
    s.hasEnvironment = true;
    return s;
}

SceneRenderOptions viewOptions(int w = 160, int h = 90) {
    SceneRenderOptions o;
    o.width = w;
    o.height = h;
    o.autoFrame = false;
    o.camera.target = Vec3(0, 0.2f, 0);
    o.camera.yaw = 25;
    o.camera.pitch = 20;
    o.camera.distance = 5;
    o.camera.fovY = 40;
    return o;
}

} // namespace

TEST_CASE("REQ-IMP-001: fx.impact node") {
    TestGraph t;
    Node &a = clockLayer(t), &n = t.add("fx.impact", {{"frame", 20}}, "hit");
    t.link(a, n);
    const NodeTypeDef& def = *n.def;
    CHECK(def.category == "Effect/Combine");
    CHECK(def.time == TimeBehavior::Dependent);

    SUBCASE("before the hit the picture is the input's") {
        const auto in = cookScene(t, a, 10), out = cookScene(t, n, 10);
        CHECK_FALSE(out->impact.active);
        CHECK(out->impact.shakeOffset.x == 0);
        CHECK(out->impact.flash.w == 0);
        REQUIRE(out->items.size() == in->items.size());
        CHECK(out->items[0].life == in->items[0].life);
        CHECK(out->impact.events.size() == 1);
        CHECK(out->impact.events[0].age == -10);
        CHECK(out->impact.events[0].name == "hit");
    }
    SUBCASE("the defaults switch every effect on at the hit, strength scales them, strength 0 is off") {
        const SceneImpact m = cookScene(t, n, 20)->impact;
        CHECK(m.active);
        CHECK(length(m.shakeOffset) > 0);
        CHECK(length(m.shakeRotation) > 0);
        CHECK(m.fovDelta == doctest::Approx(-5));
        CHECK(m.frameAmount == 1);
        CHECK(m.speedLines == doctest::Approx(0.8));
        const SceneImpact after = cookScene(t, n, 22)->impact; // after the two impact frames
        CHECK(after.frameAmount == 0);
        CHECK(after.flash.w == doctest::Approx(0.8));
        CHECK(after.radialBlur == doctest::Approx(0.12));
        CHECK(after.chromatic == doctest::Approx(0.012));
        t.set(n, "strength", 0.5);
        const SceneImpact half = cookScene(t, n, 22)->impact;
        CHECK(half.flash.w == doctest::Approx(0.4));
        CHECK(half.radialBlur == doctest::Approx(0.06));
        CHECK(length(half.shakeOffset) == doctest::Approx(0.5f * length(after.shakeOffset)));
        t.set(n, "strength", 0);
        for (int f = 18; f < 60; ++f) CHECK_FALSE(cookScene(t, n, f)->impact.active);
        CHECK(shownFrame(cookScene(t, n, 60)) == doctest::Approx(56)); // strength never changes the timing
    }
    SUBCASE("each group can be switched off") {
        for (const char* g : {"shake", "punch", "impact_frames", "flash", "radial_blur", "chromatic", "speed_lines", "hit_stop"}) t.set(n, g, false);
        for (int f = 18; f < 60; ++f) {
            const auto s = cookScene(t, n, f);
            CHECK_FALSE(s->impact.active);
            CHECK(shownFrame(s) == doctest::Approx(f));
        }
    }
}

TEST_CASE("REQ-IMP-002: hit stop time mapping") {
    SUBCASE("frozen: H + 1 equal pictures, then everything H later") {
        TestGraph t;
        Node &a = clockLayer(t), &n = t.add("fx.impact", {{"frame", 20}, {"stop_frames", 4}, {"stop_delay", 1}, {"stop_speed", 0}});
        t.link(a, n);
        for (int f = 0; f <= 21; ++f) CHECK(shownFrame(cookScene(t, n, f)) == doctest::Approx(f));
        for (int f = 21; f <= 25; ++f) CHECK(cookScene(t, n, f)->items[0].life == cookScene(t, a, 21)->items[0].life);
        for (int f = 25; f <= 60; ++f) CHECK(cookScene(t, n, f)->items[0].life == cookScene(t, a, f - 4)->items[0].life); // whole input frames, bit for bit
    }
    SUBCASE("creep: grows by exactly H, continuous and monotone") {
        for (const double speed : {0.0, 0.05, 0.3, 0.9, 5.0, -1.0, std::numeric_limits<double>::quiet_NaN()})
            for (const double frames : {1.0, 4.0, 7.5}) {
                HitStopMap m;
                m.start = 12.5;
                m.frames = frames;
                m.speed = speed;
                double prev = m.toInput(0);
                for (double f = 0.25; f < 120; f += 0.25) {
                    const double g = m.toInput(f);
                    CHECK(g >= prev - 1e-9);
                    CHECK(g - prev <= 0.25 + 1e-5);
                    prev = g;
                }
                CHECK(m.toInput(12.5) == 12.5);
                CHECK(m.toInput(m.start + m.length()) == doctest::Approx(m.start + m.length() - frames));
                CHECK(m.toInput(1000) == 1000 - frames);
                for (double g = 0; g < 60; g += 0.5) CHECK(m.toInput(m.toOutput(g)) == doctest::Approx(g));
                if (speed > 0)
                    for (double f = 0; f < 60; f += 0.5) CHECK(m.toOutput(m.toInput(f)) == doctest::Approx(f));
            }
    }
    SUBCASE("no stop = identity") {
        HitStopMap m;
        m.start = 3;
        for (double f = -5; f < 10; f += 0.5) {
            CHECK(m.toInput(f) == f);
            CHECK(m.toOutput(f) == f);
        }
    }
}

TEST_CASE("REQ-IMP-003: markers and chained impacts") {
    TestGraph t;
    Node &a = clockLayer(t), &first = t.add("fx.impact", {{"frame", 10}, {"stop_frames", 4}, {"stop_delay", 0}, {"stop_speed", 0}, {"marker", "one"}}, "first");
    // 30 on the timeline after the first stop = input frame 26.
    Node& second = t.add("fx.impact", {{"frame", 30}, {"stop_frames", 6}, {"stop_delay", 0}, {"stop_speed", 0}, {"marker", "two"}}, "second");
    t.link(a, first);
    t.link(first, second);
    CHECK(shownFrame(cookScene(t, second, 10)) == doctest::Approx(10));
    CHECK(shownFrame(cookScene(t, second, 14)) == doctest::Approx(10));
    CHECK(shownFrame(cookScene(t, second, 30)) == doctest::Approx(26));
    CHECK(shownFrame(cookScene(t, second, 36)) == doctest::Approx(26));
    CHECK(shownFrame(cookScene(t, second, 60)) == doctest::Approx(50)); // 4 + 6 frames longer

    SUBCASE("markers: the hit itself, and later ones pushed back") {
        auto marks = [&](const Node& n) {
            std::map<std::string, double> m;
            for (const SceneMarker& k : cookScene(t, n, 0)->markers) m[k.name] = k.frame;
            return m;
        };
        CHECK(marks(first) == std::map<std::string, double>{{"one", 10}});
        CHECK(marks(second) == std::map<std::string, double>{{"one", 10}, {"two", 30}});
        // A hit that comes before an upstream one moves it.
        t.set(second, "frame", 5);
        CHECK(marks(second) == std::map<std::string, double>{{"one", 16}, {"two", 5}});
        t.set(second, "marker", "");
        CHECK(marks(second) == std::map<std::string, double>{{"one", 16}});
        const auto s = cookScene(t, second, 16);
        CHECK(s->impact.events.at(0).age == doctest::Approx(0)); // the event follows its marker
    }
    SUBCASE("the first hit's shake runs on during the second one's hold") {
        t.set(second, "frame", 14); // in the middle of the first one's 16 frames of shake
        for (const char* g : {"shake", "punch", "impact_frames", "flash", "radial_blur", "chromatic", "speed_lines"}) t.set(second, g, false);
        for (int f = 10; f < 30; ++f) {
            const SceneImpact one = cookScene(t, first, f)->impact, two = cookScene(t, second, f)->impact;
            CHECK(two.events.at(0).age == doctest::Approx(f - 10));
            CHECK(two.shakeOffset.x == doctest::Approx(one.shakeOffset.x));
            CHECK(two.flash.w == doctest::Approx(one.flash.w));
        }
        for (int f = 14; f <= 20; ++f) CHECK(shownFrame(cookScene(t, second, f)) == doctest::Approx(10)); // 10..14 is the first hold, the second extends it
    }
}

TEST_CASE("REQ-IMP-004: impact state") {
    const SceneImpactEvent e = fullEvent();
    auto at = [&](double age, SceneImpactEvent ev) {
        ev.age = age;
        return evaluateImpactEvents({ev}, 30);
    };
    SUBCASE("inactive before the hit and after the last effect") {
        for (double a : {-100.0, -1.0, -0.01, 16.0, 17.0, 1e6, std::numeric_limits<double>::infinity(), std::numeric_limits<double>::quiet_NaN()}) {
            const SceneImpact s = at(a, e);
            CAPTURE(a);
            CHECK_FALSE(s.active);
            CHECK(length(s.shakeOffset) + length(s.shakeRotation) + std::abs(s.fovDelta) + s.frameAmount + s.flash.w + s.radialBlur + s.chromatic + s.speedLines == 0.0f);
        }
        CHECK(at(15.5, e).active);
        CHECK_FALSE(SceneImpact{}.active);
        CHECK_FALSE(evaluateImpactEvents({}, 30).active);
    }
    SUBCASE("envelopes") {
        CHECK(impactEnvelope(0, 10, 2) == 1);
        CHECK(impactEnvelope(5, 10, 2) == doctest::Approx(0.25));
        CHECK(impactEnvelope(5, 10, 1) == doctest::Approx(0.5));
        CHECK(impactEnvelope(10, 10, 1) == 0);
        CHECK(impactEnvelope(-1, 10, 1) == 0);
        CHECK(impactEnvelope(0, 0, 1) == 0);
    }
    SUBCASE("shake: deterministic, full kick at the hit, never above the amplitude, alternating") {
        for (int seed = 0; seed < 20; ++seed)
            for (int axis = 0; axis < 6; ++axis) {
                CHECK(std::abs(impactShakeNoise(0, axis, seed)) >= 0.6f);
                for (int k = 0; k < 20; ++k) CHECK(impactShakeNoise(k, axis, seed) * impactShakeNoise(k + 1, axis, seed) < 0);
                for (double x = 0; x < 20; x += 0.13) CHECK(std::abs(impactShakeNoise(x, axis, seed)) <= 1.0f);
            }
        SceneImpactEvent o = e;
        o.shakeSeed = 5;
        CHECK(at(3, e).shakeOffset.x == at(3, e).shakeOffset.x);
        CHECK(at(3, e).shakeOffset.x != at(3, o).shakeOffset.x);
        for (double a = 0; a < 16; a += 0.25) {
            const SceneImpact s = at(a, e);
            const float env = impactEnvelope(a, 16, 2);
            for (int c = 0; c < 3; ++c) {
                CHECK(std::abs((&s.shakeOffset.x)[c]) <= 0.08f * env + 1e-6f);
                CHECK(std::abs((&s.shakeRotation.x)[c]) <= 1.2f * env + 1e-6f);
            }
        }
    }
    SUBCASE("impact frames alternate, then flash, blur and fringes begin") {
        SceneImpactEvent f = e;
        f.frameCount = 3;
        f.frameHold = 2;
        const float want[] = {0, 0, 1, 1, 0, 0};
        for (int k = 0; k < 6; ++k) {
            const SceneImpact s = at(k, f);
            CHECK(s.frameAmount == 1);
            CHECK(s.frameInvert == want[k]);
            CHECK(s.flash.w == 0);
            CHECK(s.radialBlur == 0);
            CHECK(s.chromatic == 0);
        }
        CHECK(at(6, f).frameAmount == 0);
        CHECK(at(6, f).flash.w == doctest::Approx(0.8));
        CHECK(at(6, f).radialBlur == doctest::Approx(0.12));
        f.frameAlternate = false;
        f.frameInvertFirst = true;
        for (int k = 0; k < 6; ++k) CHECK(at(k, f).frameInvert == 1);
        f.frameCount = 0;
        CHECK(at(0, f).flash.w == doctest::Approx(0.8)); // no impact frames: the flash is the hit
    }
    SUBCASE("several hits: shake adds up, the stronger screen effect and the newest centre win") {
        SceneImpactEvent x = e, y = e;
        x.age = 4;
        y.age = 2;
        y.center = Vec3(5, 0, 0);
        y.flashAmount = 0.1f;
        const SceneImpact sx = evaluateImpactEvents({x}, 30), sy = evaluateImpactEvents({y}, 30), s = evaluateImpactEvents({y, x}, 30);
        CHECK(s.shakeOffset.x == doctest::Approx(sx.shakeOffset.x + sy.shakeOffset.x));
        CHECK(s.fovDelta == doctest::Approx(sx.fovDelta + sy.fovDelta));
        CHECK(s.flash.w == std::max(sx.flash.w, sy.flash.w));
        CHECK(s.center.x == 5);
        CHECK(s.events.size() == 2);
    }
}

TEST_CASE("REQ-IMP-005: impacts through merge, transform and time shift") {
    TestGraph t;
    Node &a = clockLayer(t), &n = t.add("fx.impact", {{"frame", 10}, {"stop_frames", 0}, {"center", json::array({1, 2, 3})}}, "hit");
    t.link(a, n);

    SUBCASE("fx.merge keeps the impact of any input, the same hit through two branches counts once") {
        Node &b = clockLayer(t, "other"), &m = t.add("fx.merge");
        t.link(b, m);
        t.link(n, m);
        const SceneImpact one = cookScene(t, n, 12)->impact, s = cookScene(t, m, 12)->impact;
        CHECK(s.active);
        CHECK(s.events.size() == 1);
        CHECK(s.flash.w == one.flash.w);
        CHECK(s.shakeOffset.x == one.shakeOffset.x);
        Node& x = t.add("fx.transform", {{"translate", json::array({0, 0, 0})}});
        t.link(n, x);
        t.link(x, m);
        CHECK(cookScene(t, m, 12)->impact.events.size() == 1);
        CHECK(cookScene(t, m, 12)->impact.shakeOffset.x == one.shakeOffset.x);
        t.set(x, "translate", json::array({1, 0, 0})); // now another hit
        CHECK(cookScene(t, m, 12)->impact.events.size() == 2);
    }
    SUBCASE("fx.transform moves the centre") {
        Node& x = t.add("fx.transform", {{"translate", json::array({10, 0, 0})}, {"uniform_scale", 2}});
        t.link(n, x);
        const SceneImpact s = cookScene(t, x, 12)->impact;
        CHECK(s.center.x == doctest::Approx(12));
        CHECK(s.center.y == doctest::Approx(4));
        CHECK(s.events[0].center.z == doctest::Approx(6));
    }
    SUBCASE("fx.timeshift: the hit moves, its effects keep their length in output frames") {
        Node& s = t.add("fx.timeshift", {{"delay", 10}});
        t.link(n, s);
        for (int f = 0; f < 60; ++f) {
            const SceneImpact got = cookScene(t, s, f)->impact, want = cookScene(t, n, f - 10)->impact;
            CHECK(got.active == want.active);
            CHECK(got.flash.w == want.flash.w);
            CHECK(got.shakeOffset.x == want.shakeOffset.x);
        }
        t.set(s, "delay", 0);
        t.set(s, "speed", 0.5); // input frame 10 plays at output frame 20
        for (int f = 0; f < 60; ++f) CHECK(cookScene(t, s, f)->impact.events.at(0).age == doctest::Approx(f - 20));
        t.set(s, "speed", 2);
        for (int f = 0; f < 30; ++f) CHECK(cookScene(t, s, f)->impact.events.at(0).age == doctest::Approx(f - 5));
        t.set(s, "integer_frames", true);
        t.set(s, "speed", 0.4);
        CHECK(cookScene(t, s, 27)->impact.events.at(0).age == doctest::Approx(2)); // rounding holds the picture, not the hit
        t.set(s, "integer_frames", false);
        t.set(s, "speed", 1);
        t.set(s, "mode", "hold");
        t.set(s, "range_start", 0);
        t.set(s, "range_end", 12); // the picture stays at frame 12, the shake still fades out
        CHECK(cookScene(t, s, 15)->impact.events.at(0).age == doctest::Approx(5));
        CHECK_FALSE(cookScene(t, s, 40)->impact.active);
        t.set(s, "mode", "loop");
        t.set(s, "range_end", 29); // the hit comes back with every loop
        CHECK(cookScene(t, s, 42)->impact.events.at(0).age == doctest::Approx(2));
        t.set(s, "speed", 0);
        CHECK(cookScene(t, s, 42)->impact.events.at(0).age == doctest::Approx(-10));
    }
}

TEST_CASE("REQ-IMP-006: photosensitivity") {
    const SceneImpactEvent e = fullEvent();
    CHECK(impactFlashesPerSecond({e}, 30) >= 1);
    CHECK(impactFlashesPerSecond({e}, 30) <= kMaxFlashesPerSecond);
    CHECK(impactFlashesPerSecond({e}, 60) <= kMaxFlashesPerSecond);
    CHECK(impactFlashesPerSecond({}, 30) == 0);
    SceneImpactEvent many = e;
    many.frameCount = 12;
    CHECK(impactFlashesPerSecond({many}, 30) > kMaxFlashesPerSecond);
    many.frameAlternate = false;
    CHECK(impactFlashesPerSecond({many}, 30) <= kMaxFlashesPerSecond);
    std::vector<SceneImpactEvent> burst; // harmless alone, too many together
    for (int i = 0; i < 5; ++i) {
        burst.push_back(e);
        burst.back().age = -5.0 * i;
    }
    CHECK(impactFlashesPerSecond(burst, 30) > kMaxFlashesPerSecond);
    for (int i = 0; i < 5; ++i) burst[(size_t)i].age = -60.0 * i;
    CHECK(impactFlashesPerSecond(burst, 30) <= kMaxFlashesPerSecond);

    TestGraph t;
    Node &a = clockLayer(t), &n = t.add("fx.impact", {{"frame", 10}});
    t.link(a, n);
    cookScene(t, n, 0);
    CHECK(warningsOf(t, n).empty());
    t.set(n, "frames_count", 12);
    cookScene(t, n, 0);
    bool warned = false;
    for (const std::string& w : warningsOf(t, n)) warned = warned || w.find("photosensitivity") != std::string::npos;
    CHECK(warned);
}

TEST_CASE("REQ-IMP-006: hits brought together by fx.merge and fx.timeshift are checked together") {
    TestGraph t;
    Node &a = clockLayer(t), &one = t.add("fx.impact", {{"frame", 20}}, "one"), &two = t.add("fx.impact", {{"frame", 28}}, "two"), &m = t.add("fx.merge");
    auto warned = [&](const Node& n, double frame) {
        cookScene(t, n, frame);
        for (const std::string& w : warningsOf(t, n))
            if (w.find("photosensitivity") != std::string::npos) return true;
        return false;
    };
    t.link(a, one);
    t.link(a, two);
    t.link(one, m);
    CHECK_FALSE(warned(m, 22)); // one harmless hit
    t.link(two, m);
    for (int f : {0, 22, 60}) {
        CHECK(warned(m, f)); // two hits within 8 frames, seen at every frame
        CHECK_FALSE(warned(one, f));
        CHECK_FALSE(warned(two, f));
    }
    t.set(two, "frame", 80);
    CHECK_FALSE(warned(m, 22)); // two seconds apart

    Node &early = t.add("fx.impact", {{"frame", 10}}, "early"), &late = t.add("fx.impact", {{"frame", 46}}, "late"), &fast = t.add("fx.timeshift", {{"speed", 1}});
    t.link(a, early);
    t.link(early, late);
    t.link(late, fast);
    CHECK_FALSE(warned(fast, 22));
    t.set(fast, "speed", 4); // hits at 2.5 and 11.5
    CHECK(warned(fast, 22));
    CHECK_FALSE(warned(late, 22));
    t.set(fast, "speed", 0); // a still picture does not flash
    CHECK_FALSE(warned(fast, 22));

    Node& loop = t.add("fx.timeshift", {{"mode", "loop"}, {"range_start", 18}, {"range_end", 24}});
    t.link(one, loop);
    CHECK(warned(loop, 22)); // a hit every 7 frames
    t.set(loop, "range_end", 80);
    CHECK_FALSE(warned(loop, 22));
}

TEST_CASE("REQ-IMP-005: fx.timeshift plays only the hits inside its range") {
    TestGraph t;
    Node &a = clockLayer(t), &hit = t.add("fx.impact", {{"frame", 20}, {"stop_frames", 0}}, "hit"), &s = t.add("fx.timeshift", {{"mode", "hold"}});
    t.link(a, hit);
    t.link(hit, s);
    auto range = [&](double lo, double hi) {
        t.set(s, "range_start", lo);
        t.set(s, "range_end", hi);
    };
    range(0, 15); // the picture stops before the hit
    for (int f = 0; f <= 60; ++f) CHECK_FALSE_MESSAGE(cookScene(t, s, f)->impact.active, f);
    range(30, 60); // ... and starts after it
    for (int f = 0; f <= 60; ++f) CHECK_FALSE_MESSAGE(cookScene(t, s, f)->impact.active, f);
    CHECK(cookScene(t, s, 22)->impact.events.empty());
    range(0, 22); // held during the hit: its effects still fade out
    for (int f = 0; f <= 60; ++f) CHECK_MESSAGE(cookScene(t, s, f)->impact.active == cookScene(t, hit, f)->impact.active, f);
    CHECK(cookScene(t, s, 30)->impact.events.at(0).age == doctest::Approx(10));
    range(20, 20); // both ends count
    CHECK(cookScene(t, s, 25)->impact.active);
    t.set(s, "mode", "clip"); // the layer, hit included, is gone outside the range
    range(22, 25);
    for (int f = 0; f <= 60; ++f) CHECK_FALSE_MESSAGE(cookScene(t, s, f)->impact.active, f);
    range(0, 25);
    CHECK(cookScene(t, s, 25)->impact.active);
    CHECK_FALSE(cookScene(t, s, 26)->impact.active);
}

TEST_CASE("REQ-IMP-005: a hit that reaches fx.merge by two routes counts once at fractional frames") {
    TestGraph t;
    Node &a = clockLayer(t), &hit1 = t.add("fx.impact", {{"frame", 6.2}, {"shake_duration", 40}}, "hit1"), &hit2 = t.add("fx.impact", {{"frame", 13.7}}, "hit2"), &m = t.add("fx.merge");
    t.link(a, hit1);
    t.link(hit1, hit2);
    t.link(hit1, m);
    t.link(hit2, m);
    for (int f = 0; f <= 50; ++f) {
        const SceneImpact got = cookScene(t, m, f)->impact, want = cookScene(t, hit2, f)->impact; // hit2 carries both hits
        CHECK_MESSAGE(got.events.size() == 2, f);
        CHECK(length(got.shakeOffset - want.shakeOffset) < 1e-5f);
    }
    // Moved there and back by 0.3 frames: the hit and its marker are still one.
    Node &there = t.add("fx.timeshift", {{"delay", 0.3}}), &back = t.add("fx.timeshift", {{"delay", -0.3}}), &n = t.add("fx.merge");
    t.link(hit1, there);
    t.link(there, back);
    t.link(hit1, n);
    t.link(back, n);
    for (int f = 0; f <= 50; ++f) CHECK_MESSAGE(cookScene(t, n, f)->impact.events.size() == 1, f);
    CHECK(cookScene(t, n, 0)->markers.size() == 1);
    // A hit of its own close by stays a second one.
    Node &other = t.add("fx.impact", {{"frame", 6.25}, {"shake_duration", 40}}, "hit1b"), &k = t.add("fx.merge");
    t.link(a, other);
    t.link(hit1, k);
    t.link(other, k);
    CHECK(cookScene(t, k, 10)->impact.events.size() == 2);
}

TEST_CASE("REQ-TL-003: fx.timeshift clip asks for its input outside the range only when markers can come from it") {
    TestGraph t;
    Node &a = clockLayer(t, "layer"), &between = t.add("fx.transform"), &clip = t.add("fx.timeshift", {{"mode", "clip"}, {"range_start", 0}, {"range_end", 60}});
    t.link(a, between);
    t.link(between, clip);
    Node& behind = t.add("fx.impact", {{"frame", 5}}, "behind"); // downstream: says nothing about the input
    t.link(clip, behind);
    const uint64_t before = t.eval.cookCount();
    CHECK(cookScene(t, clip, 100)->items.empty());
    CHECK(t.eval.cookCount() == before + 1); // the clip alone
    CHECK(t.eval.status(a.id) == nullptr);

    SUBCASE("with a marker upstream the empty frame carries it") {
        Node& mark = t.add("fx.marker", {{"frame", 12}}, "go");
        t.link(mark, between);
        t.link(a, mark);
        const ScenePtr s = cookScene(t, clip, 100);
        CHECK(s->items.empty());
        REQUIRE(s->markers.size() == 1);
        CHECK(s->markers[0].frame == doctest::Approx(12));
    }
    SUBCASE("the marker of an fx.impact counts too") {
        Node& hit = t.add("fx.impact", {{"frame", 12}}, "hit");
        t.link(a, hit);
        t.link(hit, between);
        CHECK(cookScene(t, clip, 100)->markers.size() == 1);
    }
    SUBCASE("an input error there does not fail a frame that is empty anyway") {
        t.set(between, "translate", json::array({json{{"expr", "exp(1000 * ($F == 60)) - 1"}}, 0, 0})); // infinite at the last frame of the range
        CHECK(cookScene(t, clip, 100)->items.empty());
        Node& mark = t.add("fx.marker", {{"frame", 12}}, "go");
        t.link(a, mark);
        t.link(mark, between);
        ScenePtr s;
        CHECK_NOTHROW(s = cookScene(t, clip, 100));
        REQUIRE(s);
        CHECK(s->items.empty());
        CHECK_FALSE(warningsOf(t, clip).empty()); // says that the markers are missing
        CHECK(cookScene(t, clip, -5)->markers.size() == 1); // the first frame of the range is fine
        CHECK_THROWS_AS(t.eval.cook(clip.id, 0, 60), CookError); // inside the range the error counts
    }
}

TEST_CASE("REQ-IMP-005: fx.timeshift loop lets the effects of a hit run on into the next repetition") {
    TestGraph t;
    Node &a = clockLayer(t), &hit = t.add("fx.impact", {{"frame", 28}, {"stop_frames", 0}}, "hit"), &s = t.add("fx.timeshift", {{"mode", "loop"}, {"range_start", 10}, {"range_end", 29}});
    t.link(a, hit);
    t.link(hit, s);
    // Hits at output 8, 18 (= input 28), 38, 58 ...: every one lasts its 16 frames.
    for (int f = 30; f <= 80; ++f) {
        const int since = (f - 28) % 20;
        const SceneImpact got = cookScene(t, s, f)->impact, want = cookScene(t, hit, 28 + since)->impact;
        CHECK_MESSAGE(got.active == want.active, f);
        CHECK_MESSAGE(length(got.shakeOffset - want.shakeOffset) < 1e-6f, f);
        CHECK(got.flash.w == doctest::Approx(want.flash.w));
        CHECK(shownFrame(cookScene(t, s, f)) == doctest::Approx(10 + (f - 10) % 20));
    }
    // A shake longer than the loop: the repetitions overlap and add up.
    t.set(hit, "shake_duration", 50);
    const SceneImpact s40 = cookScene(t, s, 60)->impact; // hits at 48, 28, 8 (ages 12, 32 and - over - 52)
    const Vec3 sum = cookScene(t, hit, 40)->impact.shakeOffset + cookScene(t, hit, 60)->impact.shakeOffset;
    CHECK(length(s40.shakeOffset - sum) < 1e-5f);
    // Played twice as fast the repetitions are 10 frames apart, backwards 20.
    t.set(hit, "shake_duration", 16);
    t.set(s, "speed", 2);
    CHECK(cookScene(t, s, 22)->impact.active); // input 24 of the second pass: the hit of this pass comes at 24, the last one was at 14
    std::vector<double> ages;
    for (const SceneImpactEvent& e : cookScene(t, s, 22)->impact.events) ages.push_back(e.age);
    std::sort(ages.begin(), ages.end());
    REQUIRE(ages.size() >= 2);
    CHECK(ages[ages.size() - 1] - ages[ages.size() - 2] == doctest::Approx(10));
    t.set(s, "speed", -1);
    int active = 0;
    for (int f = 100; f < 120; ++f) active += cookScene(t, s, f)->impact.active;
    CHECK(active == 16);
}

TEST_CASE("REQ-IMP-011: screen effects keep light above white") {
    Image img(96, 64);
    for (int y = 0; y < img.height; ++y)
        for (int x = 0; x < img.width; ++x) img.set(x, y, x < 64 ? Vec4(8, 4, 2, 1) : Vec4(0.5f, 0.25f, 0.1f, 1));
    const Mat4 vp = Mat4::identity();
    auto run = [&](auto&& change) {
        Scene s = impactScene();
        s.impact.center = Vec3(-0.6f, 0, 0);
        change(s.impact);
        Image out = img;
        applyImpactPost(out, s, SceneRenderOptions{}, vp);
        return out;
    };
    auto near = [](Vec4 a, Vec4 b) { return std::abs(a.x - b.x) < 1e-3f * b.x && std::abs(a.y - b.y) < 1e-3f * b.y && std::abs(a.z - b.z) < 1e-3f * b.z; };
    CHECK(near(run([](SceneImpact& m) { m.radialBlur = 0.1f; }).at(20, 10), Vec4(8, 4, 2, 1)));
    CHECK(near(run([](SceneImpact& m) { m.chromatic = 0.05f; }).at(20, 10), Vec4(8, 4, 2, 1)));
    const Image lines = run([](SceneImpact& m) { m.speedLines = 1, m.lineInner = 3; }); // no line reaches the picture
    CHECK(near(lines.at(5, 5), Vec4(8, 4, 2, 1)));
    CHECK(near(lines.at(90, 5), Vec4(0.5f, 0.25f, 0.1f, 1)));
    const Image flash = run([](SceneImpact& m) { m.flash = Vec4(1, 1, 1, 0.5f); });
    CHECK(flash.at(5, 5).x == doctest::Approx(srgbToLinear(0.5f * (linearToSrgb(8.0f) + 1.0f))));
    CHECK(flash.at(90, 5).x == doctest::Approx(srgbToLinear(0.5f * (linearToSrgb(0.5f) + 1.0f))));
    const Image tones = run([](SceneImpact& m) { m.frameAmount = 1, m.frameThreshold = 0.8f; }); // two colours are two colours
    CHECK(tones.at(5, 5).x == doctest::Approx(1));
    CHECK(tones.at(90, 5).x == doctest::Approx(0));
    img.set(3, 3, Vec4(std::numeric_limits<float>::max(), -5, 1, 1));
    for (const float v : run([](SceneImpact& m) { m.flash = Vec4(1, 1, 1, 0.1f); }).data) CHECK(std::isfinite(v));
}

TEST_CASE("REQ-IMP-012: the size of a scene includes its hits and markers") {
    Scene s;
    const size_t empty = s.memoryUsage();
    s.impact.events.resize(100);
    CHECK(s.memoryUsage() >= empty + 100 * sizeof(SceneImpactEvent));
    const size_t hits = s.memoryUsage();
    s.markers.resize(50);
    s.markers[0].comment = std::string(1000, 'x');
    CHECK(s.memoryUsage() >= hits + 50 * sizeof(SceneMarker) + 1000);
}

TEST_CASE("REQ-IMP-010: camera shake and fov punch") {
    Camera cam;
    cam.target = Vec3(0.3f, 0.5f, -0.2f);
    cam.yaw = 35;
    cam.pitch = 20;
    cam.distance = 6;
    const Mat4 rest = cam.view();
    const CameraBasis b = cameraBasis(cam);

    SUBCASE("zero shake is bit-identical") {
        const Mat4 look = Mat4::lookAt(cam.position(), cam.target, Vec3(0, 1, 0));
        CHECK(std::memcmp(&rest, &look, sizeof(Mat4)) == 0);
    }
    SUBCASE("view() and the basis agree and the axes point as documented") {
        cam.shakeOffset = Vec3(0.1f, 0.2f, 0.3f);
        const CameraBasis m = cameraBasis(cam);
        CHECK(length(m.pos - (b.pos + b.right * 0.1f + b.up * 0.2f - b.fwd * 0.3f)) < 1e-5f);
        CHECK(length(cam.view().transformPoint(m.pos)) < 1e-4f);
        // The camera moves right: a point in front moves to the left of the picture.
        Camera r;
        r.shakeOffset = Vec3(0.5f, 0, 0);
        CHECK(r.view().transformPoint(r.target).x < -0.4f);
        Camera pitch, yaw, roll;
        pitch.shakeRotation = Vec3(10, 0, 0); // looks up: the target sinks
        yaw.shakeRotation = Vec3(0, 10, 0);   // looks right: the target moves left
        roll.shakeRotation = Vec3(0, 0, 10);  // clockwise: a point on the right moves up in the picture
        CHECK(pitch.view().transformPoint(pitch.target).y < -0.1f);
        CHECK(yaw.view().transformPoint(yaw.target).x < -0.1f);
        const CameraBasis rb = cameraBasis(Camera{});
        CHECK(roll.view().transformPoint(roll.target + rb.right).y > 0.1f);
        for (const Camera& c : {pitch, yaw, roll}) {
            const CameraBasis q = cameraBasis(c);
            CHECK(length(q.fwd) == doctest::Approx(1));
            CHECK(std::abs(dot(q.fwd, q.right)) < 1e-5f);
            CHECK(std::abs(dot(q.up, q.right)) < 1e-5f);
            CHECK(dot(cross(q.right, q.fwd), q.up) == doctest::Approx(1));
        }
    }
    SUBCASE("the punch is a zoom") {
        Scene s = impactScene();
        s.camera.valid = true;
        s.camera.fovY = 50;
        s.impact.fovDelta = -10;
        SceneRenderOptions o;
        Camera same;
        same.fovY = 50;
        applyImpactCamera(same, s, o);
        CHECK(same.fovY == doctest::Approx(40));
        Camera tele;
        tele.fovY = 20;
        tele.orthoHeight = 3;
        applyImpactCamera(tele, s, o);
        const float zoom = std::tan(20 * kDegToRad) / std::tan(25 * kDegToRad);
        CHECK(std::tan(0.5f * tele.fovY * kDegToRad) == doctest::Approx(std::tan(10 * kDegToRad) * zoom));
        CHECK(tele.orthoHeight == doctest::Approx(3 * zoom));
    }
}

TEST_CASE("REQ-IMP-011: screen effects") {
    const int W = 96, H = 54;
    SceneRenderOptions o;
    const Mat4 vp = Mat4::perspective(40 * kDegToRad, (float)W / H, 0.1f, 100) * Mat4::lookAt(Vec3(0, 0, 5), Vec3(0, 0, 0), Vec3(0, 1, 0));
    auto run = [&](const Image& in, const Scene& s) {
        Image out = in;
        applyImpactPost(out, s, o, vp);
        return out;
    };
    auto flat = [&](Vec4 c) {
        Image i(W, H);
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x) i.set(x, y, c);
        return i;
    };
    auto near = [](Vec4 a, Vec4 b, float eps) { return std::abs(a.x - b.x) <= eps && std::abs(a.y - b.y) <= eps && std::abs(a.z - b.z) <= eps && std::abs(a.w - b.w) <= eps; };

    SUBCASE("two-tone, inverted, partial") {
        Scene s = impactScene();
        s.impact.frameAmount = 1;
        s.impact.frameThreshold = 0.5f; // display brightness; linear 0.2 = 0.485, 0.25 = 0.537
        s.impact.frameDark = Vec3(0.1f, 0, 0);
        s.impact.frameLight = Vec3(0, 0.5f, 1);
        CHECK(near(run(flat(Vec4(0.1f, 0.1f, 0.1f, 1)), s).at(3, 3), Vec4(0.1f, 0, 0, 1), 1e-3f));
        CHECK(near(run(flat(Vec4(0.5f, 0.5f, 0.5f, 1)), s).at(3, 3), Vec4(0, 0.5f, 1, 1), 1e-3f));
        s.impact.frameInvert = 1;
        CHECK(near(run(flat(Vec4(0.1f, 0.1f, 0.1f, 1)), s).at(3, 3), Vec4(0, 0.5f, 1, 1), 1e-3f));
        s.impact.frameInvert = 0;
        s.impact.frameAmount = 0.5f;
        const Vec4 half = run(flat(Vec4(0, 0, 0, 1)), s).at(3, 3);
        CHECK(half.x == doctest::Approx(srgbToLinear(0.5f * linearToSrgb(0.1f))).epsilon(0.01));
        // A transparent background keeps its alpha: no opaque silhouettes out of nothing.
        CHECK(run(flat(Vec4(0, 0, 0, 0)), s).at(3, 3).w == 0);
    }
    SUBCASE("flash") {
        Scene s = impactScene();
        s.impact.flash = Vec4(1, 0.5f, 0.25f, 0.5f);
        const Image in = flat(Vec4(0, 0, 0, 1)), out = run(in, s);
        CHECK(near(out.at(0, 0), Vec4(srgbToLinear(0.5f), srgbToLinear(0.5f * linearToSrgb(0.5f)), srgbToLinear(0.5f * linearToSrgb(0.25f)), 1), 1e-3f));
        CHECK(near(out.at(0, 0), out.at(W / 2, H / 2), 1e-6f)); // even without a falloff
        s.impact.flashFalloff = 1;
        const Image f = run(in, s);
        CHECK(f.at(W / 2, H / 2).x == doctest::Approx(srgbToLinear(0.5f)).epsilon(0.02));
        CHECK(f.at(W - 1, H / 2).x == doctest::Approx(srgbToLinear(0.5f / 5)).epsilon(0.05)); // 1 / (1 + 4 r^2) at r = 1
    }
    SUBCASE("blur and fringes leave an even picture alone and work along the radius") {
        Scene s = impactScene();
        s.impact.radialBlur = 0.3f;
        s.impact.chromatic = 0.1f;
        const Vec4 c(0.3f, 0.5f, 0.2f, 1);
        const Image even = run(flat(c), s);
        for (int y = 0; y < H; y += 7)
            for (int x = 0; x < W; x += 7) CHECK(near(even.at(x, y), c, 1e-3f));
        // A white bar right of the centre: its red image moves towards the centre, the blue one away.
        s.impact.radialBlur = 0;
        Image bar = flat(Vec4(0, 0, 0, 1));
        for (int y = 0; y < H; ++y)
            for (int x = 70; x < 76; ++x) bar.set(x, y, Vec4(1, 1, 1, 1));
        const Image out = run(bar, s);
        double cr = 0, cb = 0, sr = 0, sb = 0;
        for (int x = W / 2; x < W; ++x) {
            const Vec4 p = out.at(x, H / 2);
            cr += x * p.x; sr += p.x;
            cb += x * p.z; sb += p.z;
        }
        REQUIRE(sr > 0);
        REQUIRE(sb > 0);
        CHECK(cr / sr < cb / sb);
        // The blur smears outwards: energy beyond the bar, none between the centre and it.
        s.impact.chromatic = 0;
        s.impact.radialBlur = 0.2f;
        const Image sm = run(bar, s);
        CHECK(sm.at(79, H / 2).x > 0.01f);
        CHECK(sm.at(60, H / 2).x < 1e-4f);
    }
    SUBCASE("speed lines: free zone, colour, pattern follows the seed, solid in impact frames") {
        Scene s = impactScene();
        s.impact.speedLines = 1;
        s.impact.lineInner = 0.5f;
        s.impact.lineDensity = 60;
        const Image in = flat(Vec4(0, 0, 0, 1)), out = run(in, s);
        int lit = 0;
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x) {
                const float ex = (x + 0.5f - 0.5f * W) / (0.5f * W), ey = (y + 0.5f - 0.5f * H) / (0.5f * H);
                if (ex * ex + ey * ey <= 0.25f) CHECK(out.at(x, y).x == 0);
                else if (out.at(x, y).x > 0.2f) ++lit;
            }
        CHECK(lit > W * H / 50);
        CHECK(lit < W * H / 2);
        Scene other = s;
        other.impact.lineSeed = 3;
        CHECK_FALSE(sameBits(out, run(in, other)));
        s.impact.speedLines = 0.3f;
        s.impact.frameAmount = 1;
        s.impact.frameThreshold = 0.9f;
        int white = 0;
        const Image two = run(in, s);
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x) white += two.at(x, y).x > 0.9f;
        CHECK(white > W * H / 100); // although the faint lines are below the threshold
    }
    SUBCASE("centre behind the camera = middle of the picture") {
        Scene s = impactScene();
        s.impact.radialBlur = 0.3f;
        const Image in = gradient(W, H);
        s.impact.center = Vec3(0, 0, 50);
        Scene mid = s;
        mid.impact.center = Vec3(0, 0, 0);
        CHECK(sameBits(run(in, s), run(in, mid)));
        s.impact.center = Vec3(1, 0, 0);
        CHECK_FALSE(sameBits(run(in, s), run(in, mid)));
    }
}

TEST_CASE("REQ-IMP-012: inactive impacts, determinism and extreme settings") {
    const Scene plain = testScene();
    const SceneRenderOptions o = viewOptions();
    const auto base = renderSceneCpu(plain, o);
    Scene s = plain;
    SceneImpactEvent e = fullEvent();
    e.center = Vec3(0.5f, 0.2f, 0);

    SUBCASE("inactive = bit-identical") {
        e.age = -3;
        s.impact = evaluateImpactEvents({e}, 30);
        CHECK(sameBits(*base, *renderSceneCpu(s, o)));
        e.age = 40;
        s.impact = evaluateImpactEvents({e}, 30);
        CHECK(sameBits(*base, *renderSceneCpu(s, o)));
    }
    SUBCASE("applyPost = false leaves the shake and the screen effects out (baking)") {
        e.age = 2;
        s.impact = evaluateImpactEvents({e}, 30);
        REQUIRE(s.impact.active);
        CHECK_FALSE(sameBits(*base, *renderSceneCpu(s, o)));
        SceneRenderOptions raw = o;
        raw.applyPost = false;
        CHECK(sameBits(*renderSceneCpu(plain, raw), *renderSceneCpu(s, raw)));
    }
    SUBCASE("one thread = all threads") {
        for (const double age : {0.0, 2.0, 5.0}) {
            e.age = age;
            s.impact = evaluateImpactEvents({e}, 30);
            const auto many = renderSceneCpu(s, o);
            setParallelThreadLimit(1);
            const auto one = renderSceneCpu(s, o);
            setParallelThreadLimit(0);
            CHECK(sameBits(*many, *one));
        }
    }
    SUBCASE("extreme and non-finite settings stay finite") {
        const float inf = std::numeric_limits<float>::infinity(), nan = std::numeric_limits<float>::quiet_NaN();
        for (const float v : {1e9f, -1e9f, inf, nan}) {
            s.impact = SceneImpact{};
            s.impact.active = true;
            s.impact.center = Vec3(v, v, v);
            s.impact.shakeOffset = Vec3(v, v, v);
            s.impact.shakeRotation = Vec3(v, v, v);
            s.impact.fovDelta = v;
            s.impact.frameAmount = s.impact.frameThreshold = s.impact.frameInvert = v;
            s.impact.flash = Vec4(v, v, v, v);
            s.impact.flashFalloff = v;
            s.impact.radialBlur = s.impact.chromatic = s.impact.speedLines = v;
            s.impact.lineDensity = s.impact.lineInner = s.impact.lineSeed = v;
            const auto img = renderSceneCpu(s, o);
            bool ok = true;
            for (float x : img->data) ok = ok && std::isfinite(x);
            CAPTURE(v);
            CHECK(ok);
        }
    }
}

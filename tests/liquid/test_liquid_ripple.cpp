// Tests for sim.ripple (2D height-field waves). Spec: docs/spec/20-liquids.md §5
#include "liquid_test_util.h"

#include "core/hash.h"

#include <chrono>

using namespace vfxtest;

namespace {

// test.liq_disk: white disk (uv centre, radius) on black. test.liq_pulse: one point at `p`, present
// only at frame `frame` (an impulse) or always (frame < 0).
struct RegisterRippleTestNodes {
    RegisterRippleTestNodes() {
        NodeRegistry& r = NodeRegistry::instance();
        {
            NodeTypeDef d;
            d.name = "test.liq_disk";
            d.outputs = {imageOut()};
            d.params = {P::Vec2("center", 0.25, 0.25), P::Float("radius", 0.05)};
            d.cook = [](CookContext& ctx) {
                auto img = std::make_shared<Image>(64, 64, Vec4(0, 0, 0, 1));
                const Vec2 c = ctx.v2("center");
                for (int y = 0; y < 64; ++y)
                    for (int x = 0; x < 64; ++x)
                        if (length(Vec2((x + 0.5f) / 64 - c.x, (y + 0.5f) / 64 - c.y)) < ctx.f("radius")) img->set(x, y, Vec4(1, 1, 1, 1));
                ctx.setOutput(img);
            };
            r.add(d);
        }
        {
            NodeTypeDef d;
            d.name = "test.liq_pulse";
            d.outputs = {geoOut()};
            d.time = TimeBehavior::Dependent;
            d.params = {P::Vec3("p", 0, 0, 0), P::Int("frame", 1)};
            d.cook = [](CookContext& ctx) {
                auto g = std::make_shared<Geometry>();
                const int f = ctx.i("frame");
                if (f < 0 || (int)std::lround(ctx.frame()) == f) g->addPoint(ctx.v3("p"));
                ctx.setOutput(g);
            };
            r.add(d);
        }
    }
} registerRippleTestNodes;

float height(const Image& img, int x, int y) { return img.at(x, y).x - 0.5f; }

double energy(const Image& hImg, const Image& vImg, float cpx, float scale) {
    double e = 0;
    const int W = hImg.width, H = hImg.height;
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) {
            const float v = vImg.at(x, y).x;
            const float h0 = height(hImg, x, y) / scale;
            const float gx = (x + 1 < W ? height(hImg, x + 1, y) / scale : h0) - h0;
            const float gy = (y + 1 < H ? height(hImg, x, y + 1) / scale : h0) - h0;
            e += (double)v * v + (double)cpx * cpx * (gx * gx + gy * gy);
        }
    return e;
}

} // namespace

TEST_CASE("REQ-LIQUID-040: sim.ripple drops spread as rings at the wave speed") {
    TestGraph t;
    Node& rip = t.add("sim.ripple", {{"width", 128},
                                     {"height", 128},
                                     {"wave_speed", 0.3},
                                     {"damping", 0.0},
                                     {"boundary", "absorb"},
                                     {"drop_rate", 30.0},
                                     {"drop_end", 1},
                                     {"drop_radius", 0.015},
                                     {"seed", 3}});
    ImagePtr img0 = t.image(rip, 0);
    CHECK(img0->width == 128);
    CHECK(img0->height == 128);
    CHECK(img0->at(10, 10).x == doctest::Approx(0.5f));
    CHECK(img0->at(10, 10).w == doctest::Approx(1.0f));
    // exactly one drop (rate 30 / s for one frame), at the hashed position
    const float cx = rand01(0, 3, 1) * 128, cy = rand01(0, 3, 2) * 128;
    ImagePtr img = t.image(rip, 16);
    const float expectR = 0.3f * 128 * 15.0f / 30.0f; // drop at frame 1, 15 frames of travel
    // radial profile of |h| around the drop
    std::vector<double> ring(64, 0.0);
    std::vector<int> cnt(64, 0);
    for (int y = 0; y < 128; ++y)
        for (int x = 0; x < 128; ++x) {
            const int r = (int)std::lround(std::sqrt((x + 0.5f - cx) * (x + 0.5f - cx) + (y + 0.5f - cy) * (y + 0.5f - cy)));
            if (r < 64) { ring[(size_t)r] += std::abs(height(*img, x, y)); cnt[(size_t)r]++; }
        }
    int best = 4;
    for (int r = 4; r < 64; ++r)
        if (cnt[(size_t)r] && ring[(size_t)r] / cnt[(size_t)r] > ring[(size_t)best] / std::max(1, cnt[(size_t)best])) best = r;
    CAPTURE(cx);
    CAPTURE(cy);
    CHECK((float)best == doctest::Approx(expectR).epsilon(0.15));
    // determinism
    TestGraph t2;
    Node& rip2 = t2.add("sim.ripple", {{"width", 128},
                                       {"height", 128},
                                       {"wave_speed", 0.3},
                                       {"damping", 0.0},
                                       {"boundary", "absorb"},
                                       {"drop_rate", 30.0},
                                       {"drop_end", 1},
                                       {"drop_radius", 0.015},
                                       {"seed", 3}});
    CHECK(t2.image(rip2, 16)->data == img->data);
}

TEST_CASE("REQ-LIQUID-040: sim.ripple wrap is tileable, image and point emitters push the water") {
    TestGraph t;
    Node& rain = t.add("sim.ripple", {{"width", 96}, {"height", 96}, {"drop_rate", 40.0}, {"boundary", "wrap"}});
    ImagePtr img = t.image(rain, 30);
    CHECK(seamRatio(*img) < 3.0f);
    // the waves are visible
    const auto st = img->stats();
    CHECK(st.max.x - st.min.x > 0.05f);

    Node& disk = t.add("test.liq_disk");
    Node& rip = t.add("sim.ripple", {{"width", 64}, {"height", 64}, {"drop_rate", 0.0}, {"boundary", "absorb"}});
    t.link(disk, rip, 0);
    ImagePtr a = t.image(rip, 3);
    CHECK(height(*a, 16, 16) < -0.1f);                    // pushed down under the disk
    CHECK(std::abs(height(*a, 48, 48)) < 1e-4f);          // far side still calm

    Node& pt = t.add("test.liq_pulse", {{"p", json::array({0.5, 0.0, -0.5})}, {"frame", -1}});
    Node& rp = t.add("sim.ripple", {{"width", 64}, {"height", 64}, {"drop_rate", 0.0}, {"boundary", "absorb"}, {"point_area", json::array({2.0, 2.0})}});
    t.link(pt, "geometry", rp, "points");
    ImagePtr b = t.image(rp, 3);
    // (0.5, -0.5) on xz with area 2 -> uv (0.75, 0.25)
    CHECK(height(*b, 48, 16) < -0.1f);
    CHECK(std::abs(height(*b, 16, 48)) < 1e-4f);
    CHECK(t.image(rp, 3, 1)->width == 64); // velocity output
}

TEST_CASE("REQ-LIQUID-041: ripple energy decays with damping, is kept by reflecting walls and leaves through absorbing ones") {
    const float speed = 1.0f, cpx = speed * 64;
    auto build = [&](TestGraph& t, const char* boundary, float damping) -> Node& {
        Node& pulse = t.add("test.liq_pulse", {{"p", json::array({0.0, 0.0, 0.0})}, {"frame", 1}});
        Node& rip = t.add("sim.ripple", {{"width", 64},
                                         {"height", 64},
                                         {"wave_speed", speed},
                                         {"damping", damping},
                                         {"drop_rate", 0.0},
                                         {"boundary", boundary},
                                         {"point_radius", 0.06},
                                         {"output_scale", 1.0}});
        t.link(pulse, "geometry", rip, "points");
        return rip;
    };
    auto E = [&](TestGraph& t, Node& n, int f) { return energy(*t.image(n, f), *t.image(n, f, 1), cpx, 1.0f); };

    TestGraph td;
    Node& damped = build(td, "reflect", 0.5f);
    double prev = E(td, damped, 3);
    CHECK(prev > 0);
    for (int f = 8; f <= 43; f += 5) { // sampled every 5 frames (the discrete energy wobbles ~1 % in between)
        const double e = E(td, damped, f);
        CAPTURE(f);
        CHECK(e < prev);
        prev = e;
    }
    CHECK(prev < 0.5 * E(td, damped, 3));

    TestGraph tr;
    Node& refl = build(tr, "reflect", 0.0f);
    const double e0 = E(tr, refl, 4);
    for (int f : {10, 20, 30, 40}) {
        CAPTURE(f);
        CHECK(E(tr, refl, f) == doctest::Approx(e0).epsilon(0.1));
    }
    TestGraph ta;
    Node& abs = build(ta, "absorb", 0.0f);
    const double a0 = E(ta, abs, 4);
    CHECK(a0 == doctest::Approx(e0).epsilon(0.05)); // same before the wave reaches the border
    CHECK(E(ta, abs, 40) < 0.3 * E(tr, refl, 40));
    // the reflected ring comes back to the centre: centre amplitude around frame 31 (pulse at frame 1,
    // 32 px to the wall and back at 64 px/s ~ 1 s) is much larger with reflecting walls
    double cr = 0, ca = 0;
    for (int f = 28; f <= 36; ++f) {
        cr = std::max(cr, (double)std::abs(height(*tr.image(refl, f), 32, 32)));
        ca = std::max(ca, (double)std::abs(height(*ta.image(abs, f), 32, 32)));
    }
    CHECK(cr > 3 * ca);
}

TEST_CASE("REQ-LIQUID-040: sim.ripple bounds the drop work per frame and can be cancelled inside a frame") {
    // Before the fix drop_rate 3e6 with drop_radius 1.0 stamped 100000 drops of 513^2 px: 51 s for one
    // 256x256 frame, and a cancel was only seen between frames.
    TestGraph t;
    Node& r = t.add("sim.ripple", {{"width", 256}, {"height", 256}, {"drop_rate", 3e6}, {"drop_radius", 1.0}});
    auto t0 = std::chrono::steady_clock::now();
    ImagePtr img = t.image(r, 1);
    double sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    MESSAGE("sim.ripple drop_rate 3e6, drop_radius 1 (clamped to 0.5): frame 1 in " << sec << " s");
    REQUIRE(img);
    CHECK(sec < 3);
    const NodeStatus* st = t.eval.status(r.id);
    REQUIRE(st);
    bool left = false;
    for (const std::string& w : st->warnings) left = left || w.find("left out") != std::string::npos;
    CHECK(left);
    for (float v : img->data) CHECK(std::isfinite(v));
    // the radius hard range
    const ParamDef* pr = nullptr;
    for (const ParamDef& p : NodeRegistry::instance().find("sim.ripple")->params)
        if (p.name == "drop_radius") pr = &p;
    REQUIRE(pr);
    CHECK(pr->hardMax);
    CHECK(pr->max <= 0.5);
    // many points with a large radius are bounded the same way
    Node& pts = t.add("geo.sphere", {{"rows", 40}, {"columns", 50}, {"radius", 0.8}});
    Node& r2 = t.add("sim.ripple", {{"width", 256}, {"height", 256}, {"drop_rate", 0}, {"point_radius", 0.5}});
    t.link(pts, r2, 1);
    t0 = std::chrono::steady_clock::now();
    t.image(r2, 2);
    sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    CHECK(sec < 3);

    // Cancelling inside a frame fails at once, and the re-cook equals an uninterrupted cook.
    auto addRipple = [](TestGraph& g) -> Node& { return g.add("sim.ripple", {{"width", 128}, {"height", 128}, {"drop_rate", 3000}, {"drop_radius", 0.05}}); };
    TestGraph a;
    Node& na = addRipple(a);
    const std::vector<float> ref = a.image(na, 4)->data;
    for (int k : {1, 2, 3, 5, 9}) {
        CAPTURE(k);
        TestGraph b;
        Node& nb = addRipple(b);
        b.image(nb, 2);
        int polls = 0;
        b.eval.cancelCheck = [&] { return ++polls > k; };
        CHECK(b.cookError(nb, 4).find("cancelled") != std::string::npos);
        b.eval.cancelCheck = nullptr;
        CHECK(b.image(nb, 4)->data == ref);
    }
}

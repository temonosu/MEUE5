// Tests for the HDR colour nodes img.tonemap / img.grade (docs/spec/07-nodes-image.md REQ-IMG-071, REQ-IMG-072;
// design in docs/spec/21-quality.md §6).
#include "test_util.h"

#include <cmath>

using namespace vfxtest;

namespace {

// 16 x 1 ramp: R = G = B = 2^(x - 6) (1/64 .. 512), alpha 0.5.
Node& hdrRamp(TestGraph& t) {
    return t.add("img.wrangle", {{"width", 16}, {"height", 1}, {"code", "float v = pow(2, @x - 6); @C = set(v, v, v, 0.5);"}});
}

} // namespace

TEST_CASE("REQ-IMG-071: img.tonemap maps HDR to 0..1 monotonically with exposure") {
    for (const char* op : {"aces", "filmic", "reinhard", "reinhard_white", "clamp"}) {
        CAPTURE(op);
        TestGraph t;
        Node& src = hdrRamp(t);
        Node& tm = t.add("img.tonemap", {{"operator", op}});
        t.link(src, tm);
        ImagePtr out = t.image(tm);
        float prev = -1;
        for (int x = 0; x < 16; ++x) {
            const Vec4 c = out->at(x, 0);
            CHECK(c.x >= 0.0f);
            CHECK(c.x <= 1.0f);
            CHECK(c.x >= prev - 1e-6f); // monotonic
            CHECK(c.w == 0.5f);         // alpha passes through
            prev = c.x;
        }
        if (std::string(op) != "clamp") {
            CHECK(out->at(15, 0).x > 0.9f);   // 512 -> nearly white
            CHECK(out->at(6, 0).x < out->at(9, 0).x); // 1 and 8 stay distinguishable (no flat clip)
        }
    }
    // Reinhard is exactly x / (1 + x); +1 stop of exposure doubles the input.
    TestGraph t;
    Node& src = hdrRamp(t);
    Node& tm = t.add("img.tonemap", {{"operator", "reinhard"}, {"exposure", 1.0}});
    t.link(src, tm);
    ImagePtr out = t.image(tm);
    for (int x = 0; x < 16; ++x) {
        const float v = 2.0f * std::pow(2.0f, (float)x - 6.0f);
        CHECK(out->at(x, 0).x == doctest::Approx(v / (1 + v)).epsilon(1e-5));
    }
    // reinhard_white reaches 1 at the white point.
    Node& w = t.add("img.tonemap", {{"operator", "reinhard_white"}, {"white_point", 4.0}});
    Node& four = t.add("img.wrangle", {{"width", 2}, {"height", 2}, {"code", "@C = set(4, 4, 4, 1);"}});
    t.link(four, w);
    CHECK(t.image(w)->at(0, 0).x == doctest::Approx(1.0f).epsilon(1e-5));
    // alpha_from_luminance raises alpha to the tone-mapped brightness; NaN input becomes 0.
    Node& nanSrc = t.add("img.wrangle", {{"width", 2}, {"height", 1}, {"code", "@C = set(@x == 0 ? 0/0 : 8, 8, 8, 0);"}});
    Node& al = t.add("img.tonemap", {{"alpha_from_luminance", true}});
    t.link(nanSrc, al);
    ImagePtr a = t.image(al);
    CHECK(std::isfinite(a->at(0, 0).x));
    CHECK(a->at(1, 0).w > 0.8f);
}

TEST_CASE("REQ-IMG-072: img.grade lift / gamma / gain, log contrast around the pivot, saturation") {
    TestGraph t;
    Node& src = hdrRamp(t);
    Node& id = t.add("img.grade");
    t.link(src, id);
    ImagePtr in = t.image(src), out = t.image(id);
    for (size_t i = 0; i < in->data.size(); ++i) CHECK(out->data[i] == doctest::Approx(in->data[i])); // defaults = identity
    // gain doubles, lift raises blacks only.
    Node& g = t.add("img.grade", {{"gain", json::array({2, 2, 2, 1})}, {"lift", json::array({0.1, 0.1, 0.1, 1})}});
    t.link(src, g);
    ImagePtr go = t.image(g);
    CHECK(go->at(0, 0).x == doctest::Approx(2.0f / 64 + 0.1f * (1 - 1.0f / 64)).epsilon(1e-4));
    CHECK(go->at(15, 0).x == doctest::Approx(1024.0f).epsilon(1e-4)); // above 1: no lift
    // contrast in log space keeps the pivot and scales ratios: (x / p)^c.
    Node& c = t.add("img.grade", {{"contrast", 2.0}, {"pivot", 1.0}});
    t.link(src, c);
    ImagePtr co = t.image(c);
    CHECK(co->at(6, 0).x == doctest::Approx(1.0f));        // pivot unchanged
    CHECK(co->at(7, 0).x == doctest::Approx(4.0f));        // 2 -> 4
    CHECK(co->at(5, 0).x == doctest::Approx(0.25f));       // 0.5 -> 0.25
    // saturation 0 gives luminance grey; mix 0 is the input.
    Node& col = t.add("img.wrangle", {{"width", 2}, {"height", 2}, {"code", "@C = set(1, 0.2, 0.1, 1);"}});
    Node& s0 = t.add("img.grade", {{"saturation", 0.0}});
    t.link(col, s0);
    const Vec4 grey = t.image(s0)->at(0, 0);
    CHECK(grey.x == doctest::Approx(grey.y));
    CHECK(grey.y == doctest::Approx(grey.z));
    Node& m0 = t.add("img.grade", {{"saturation", 0.0}, {"mix", 0.0}});
    t.link(col, m0);
    CHECK(t.image(m0)->at(0, 0).x == doctest::Approx(1.0f));
}

TEST_CASE("REQ-IMG-071: filmic reaches 1 at white_point, not at half of it") {
    TestGraph t;
    // R = 1, 2, 3, 4 across a 4 x 1 image.
    Node& src = t.add("img.wrangle", {{"width", 4}, {"height", 1}, {"code", "float v = @x + 1; @C = set(v, v, v, 1);"}});
    Node& tm = t.add("img.tonemap", {{"operator", "filmic"}, {"white_point", 4.0}});
    t.link(src, tm);
    ImagePtr out = t.image(tm);
    CHECK(out->at(3, 0).x == doctest::Approx(1.0f).epsilon(1e-4)); // white_point -> 1
    CHECK(out->at(1, 0).x < 0.99f);                                // white_point / 2 stays below 1
    CHECK(out->at(0, 0).x < out->at(1, 0).x);
    CHECK(out->at(1, 0).x < out->at(2, 0).x); // 2 and 3 stay distinct
    CHECK(out->at(2, 0).x < out->at(3, 0).x);
}

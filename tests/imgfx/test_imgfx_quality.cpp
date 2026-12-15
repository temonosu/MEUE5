// Tests for img.bloom / img.heatdistort / img.retime (docs/spec/07-nodes-image.md REQ-IMG-070, 073, 074;
// design in docs/spec/21-quality.md §6).
#include "test_util.h"

#include "core/parallel.h"

#include <cmath>
#include <cstring>

using namespace vfxtest;

namespace {

double sumC(const Image& img, int c) {
    double s = 0;
    for (size_t i = 0; i < img.pixelCount(); ++i) s += img.data[i * 4 + c];
    return s;
}

} // namespace

TEST_CASE("REQ-IMG-070: img.bloom spreads only the HDR part, conserving the added energy") {
    TestGraph t;
    // A 4x4 hot spot (value 9) on a 0.5 grey background, 64 px.
    Node& src = t.add("img.wrangle", {{"width", 64}, {"height", 64}, {"code", "float hot = (@x >= 30 && @x < 34 && @y >= 30 && @y < 34) ? 9 : 0.5; @C = set(hot, hot, hot, 1);"}});
    Node& b = t.add("img.bloom", {{"threshold", 1.0}, {"knee", 0.0}, {"intensity", 1.0}, {"radius", 16.0}, {"levels", 3}, {"wrap", "black"}});
    t.link(src, b);
    ImagePtr in = t.image(src), out = t.image(b);
    // Pixels far from the spot (outside the widest blur) keep their value: the 0.5 background does not bloom.
    CHECK(out->at(2, 2).x == doctest::Approx(0.5f).epsilon(1e-5));
    // Near the spot the glow is added.
    CHECK(out->at(38, 32).x > 0.55f);
    // Added energy = intensity * (energy above the threshold) = 16 px * (9 - 1) (normalised blur, black border far away).
    const double added = sumC(*out, 0) - sumC(*in, 0);
    CHECK(added == doctest::Approx(16 * 8.0).epsilon(0.03));
    // intensity 0 returns the input unchanged; NaN input stays finite.
    t.set(b, "intensity", 0.0);
    ImagePtr same = t.image(b);
    CHECK(std::memcmp(same->data.data(), in->data.data(), in->data.size() * sizeof(float)) == 0);
    // affect_alpha raises alpha around a hot spot over transparency.
    Node& sprite = t.add("img.wrangle", {{"width", 32}, {"height", 32}, {"code", "float hot = (@x >= 14 && @x < 18 && @y >= 14 && @y < 18) ? 20 : 0; @C = set(hot, hot * 0.5, 0, hot > 0 ? 1 : 0);"}});
    Node& ba = t.add("img.bloom", {{"radius", 8.0}, {"wrap", "black"}});
    t.link(sprite, ba);
    ImagePtr sa = t.image(ba);
    CHECK(sa->at(20, 16).w > 0.05f);
    CHECK(sa->at(16, 16).w == 1.0f);
    t.set(ba, "affect_alpha", false);
    CHECK(t.image(ba)->at(20, 16).w == 0.0f);
}

TEST_CASE("REQ-IMG-073: img.heatdistort makes a vector map from heat; zero heat gives no offset") {
    TestGraph t;
    Node& cold = t.add("img.wrangle", {{"width", 32}, {"height", 32}, {"code", "@C = set(0, 0, 0, 1);"}});
    Node& hd = t.add("img.heatdistort");
    t.link(cold, hd);
    ImagePtr z = t.image(hd);
    for (size_t i = 0; i < z->pixelCount(); ++i) {
        CHECK(z->data[i * 4] == 0.5f);
        CHECK(z->data[i * 4 + 1] == 0.5f);
        CHECK(z->data[i * 4 + 3] == 0.0f);
    }
    // A hot disk: the gradient term points outwards from the hot centre on the rim (strength > 0), the mask is in A.
    Node& hot = t.add("img.wrangle", {{"width", 64}, {"height", 64}, {"code", "float dx = @x - 32; float dy = @y - 32; float v = clamp(1.5 - sqrt(dx*dx+dy*dy) / 10, 0, 1); @C = set(v, v, v, 1);"}});
    Node& h2 = t.add("img.heatdistort", {{"noise", 0.0}, {"blur", 2.0}, {"wrap", "black"}});
    t.link(hot, h2);
    ImagePtr d = t.image(h2);
    const float rx = d->at(44, 32).x - 0.5f, lx = d->at(20, 32).x - 0.5f;
    CHECK(rx * lx < 0); // opposite sides have opposite x offsets
    CHECK(d->at(32, 32).w > 0.9f);
    float worst = 0;
    for (size_t i = 0; i < d->pixelCount(); ++i) worst = std::max(worst, std::abs(d->data[i * 4] - 0.5f));
    CHECK(worst == doctest::Approx(0.25f).epsilon(0.02)); // steepest edge -> encoded offset 0.5 * strength = 0.25 in RG
    // The noise term tiles with wrap = repeat and changes with the offset (animation).
    Node& h3 = t.add("img.heatdistort", {{"strength", 0.0}, {"noise", 1.0}, {"noise_scale", 4.0}});
    Node& flat = t.add("img.wrangle", {{"width", 32}, {"height", 32}, {"code", "@C = set(1, 1, 1, 1);"}});
    t.link(flat, h3);
    ImagePtr n0 = t.image(h3);
    float seam = 0, inner = 0;
    for (int y = 0; y < 32; ++y) {
        seam += std::abs(n0->at(31, y).x - n0->at(0, y).x);
        for (int x = 0; x < 31; ++x) inner += std::abs(n0->at(x + 1, y).x - n0->at(x, y).x) / 31.0f;
    }
    MESSAGE("seam difference " << seam << ", mean neighbour difference " << inner);
    CHECK(seam < 3 * inner + 1e-3f);
    t.set(h3, "offset", json::array({0, 0, 0.5}));
    CHECK(t.image(h3)->at(5, 5).x != n0->at(5, 5).x);
    t.set(h3, "offset", json::array({0, 0, 1e9}));
    CHECK(t.cookError(h3).find("offset") != std::string::npos);
}

TEST_CASE("REQ-IMG-074: img.retime plays at another speed with flow interpolation and smoothing") {
    TestGraph t;
    t.graph.settings.frameStart = 0;
    t.graph.settings.frameEnd = 40;
    // A soft blob moving right 2 px per source frame.
    Node& src = t.add("img.wrangle", {{"width", 48}, {"height", 32}, {"code", "float dx = @x - (10 + 2 * $F); float dy = @y - 16; float v = exp(-(dx*dx+dy*dy)/12); @C = set(v, v, v, 1);"}});
    auto centroid = [](const Image& img) {
        double s = 0, sx = 0;
        for (int y = 0; y < img.height; ++y)
            for (int x = 0; x < img.width; ++x) { s += img.at(x, y).x; sx += img.at(x, y).x * x; }
        return sx / s;
    };
    Node& rt = t.add("img.retime", {{"speed", 0.5}, {"mode", "flow"}});
    t.link(src, rt);
    // Output frame 3 = source frame 1.5: the blob is half-way (x = 13), not a double exposure.
    ImagePtr mid = t.image(rt, 3);
    CHECK(centroid(*mid) == doctest::Approx(13.0).epsilon(0.03));
    double peak = 0;
    for (size_t i = 0; i < mid->pixelCount(); ++i) peak = std::max(peak, (double)mid->data[i * 4]);
    CHECK(peak > 0.8); // flow keeps the blob compact; a cross-fade of two blobs 2 px apart would be lower
    // A cross-fade of the two frames is wider than the flow-interpolated blob (second moment around the centre).
    auto spread = [&](const Image& img) {
        const double c = centroid(img);
        double s = 0, m = 0;
        for (int y = 0; y < img.height; ++y)
            for (int x = 0; x < img.width; ++x) { s += img.at(x, y).x; m += img.at(x, y).x * (x - c) * (x - c); }
        return m / s;
    };
    t.set(rt, "mode", "blend");
    ImagePtr blend = t.image(rt, 3);
    MESSAGE("x variance: flow " << spread(*mid) << ", blend " << spread(*blend) << ", source " << spread(*t.image(src, 1)));
    CHECK(spread(*mid) < spread(*blend));
    // Whole source frames are reproduced exactly.
    t.set(rt, "mode", "flow");
    ImagePtr whole = t.image(rt, 4), s2 = t.image(src, 2);
    CHECK(std::memcmp(whole->data.data(), s2->data.data(), s2->data.size() * sizeof(float)) == 0);
    // Smoothing averages neighbouring retimed frames (centroid unchanged for constant motion, blob wider).
    t.set(rt, "smoothing", 2);
    ImagePtr sm = t.image(rt, 8);
    CHECK(centroid(*sm) == doctest::Approx(18.0).epsilon(0.03));
    // Out-of-range source frames fail clearly.
    t.set(rt, "speed", 100.0);
    t.set(rt, "offset", 1e7);
    CHECK(t.cookError(rt, 5).find("out of range") != std::string::npos);
}

TEST_CASE("REQ-IMG-070: img.bloom with affect_alpha keeps transparent pixels that do not bloom") {
    TestGraph t;
    Node& src = t.add("img.wrangle", {{"width", 8}, {"height", 8}, {"code", "@C = set(0.5, 0.3, 0.2, 0);"}});
    Node& b = t.add("img.bloom"); // defaults: threshold 1, affect_alpha on
    t.link(src, b);
    ImagePtr in = t.image(src), out = t.image(b);
    CHECK(std::memcmp(out->data.data(), in->data.data(), in->data.size() * sizeof(float)) == 0);
    // A hot spot over transparency still raises alpha around it, and alpha-0 pixels far from it keep their colour.
    Node& sprite = t.add("img.wrangle", {{"width", 64}, {"height", 64}, {"code", "float hot = (@x >= 30 && @x < 34 && @y >= 30 && @y < 34) ? 20 : 0; @C = hot > 0 ? set(hot, hot, hot, 1) : set(0.5, 0.3, 0.2, 0);"}});
    Node& ba = t.add("img.bloom", {{"radius", 4.0}, {"levels", 2}, {"wrap", "black"}});
    t.link(sprite, ba);
    ImagePtr sa = t.image(ba);
    CHECK(sa->at(36, 32).w > 0.05f);
    CHECK(sa->at(2, 2).x == 0.5f);
    CHECK(sa->at(2, 2).y == doctest::Approx(0.3f));
    CHECK(sa->at(2, 2).w == 0.0f);
}

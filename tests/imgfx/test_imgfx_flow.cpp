// img.flowmap extensions for flow-map materials (docs/spec/27-flowmap.md §3.1): the along_u jet mode and the
// phase-noise channel in B. The six older modes must keep their exact output (REQ-FLOW-031).
#include "test_util.h"

#include <cmath>
#include <cstdint>
#include <cstring>

using namespace vfxtest;

namespace {

// FNV-1a (64 bit) of the float bytes of an image.
uint64_t fnv1a(const Image& img) {
    uint64_t h = 1469598103934665603ull;
    const unsigned char* p = reinterpret_cast<const unsigned char*>(img.data.data());
    const size_t n = img.data.size() * sizeof(float);
    for (size_t i = 0; i < n; ++i) {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    return h;
}

Vec2 dec(const Image& img, int x, int y) { return Vec2(img.at(x, y).x * 2 - 1, img.at(x, y).y * 2 - 1); }

// Channel `c` of an image copied into R (for seamRatio, which reads R).
std::shared_ptr<Image> channel(const Image& img, int c) {
    auto out = std::make_shared<Image>(img.width, img.height);
    for (int y = 0; y < img.height; ++y)
        for (int x = 0; x < img.width; ++x) {
            const Vec4 v = img.at(x, y);
            const float s = c == 0 ? v.x : c == 1 ? v.y : c == 2 ? v.z : v.w;
            out->set(x, y, Vec4(s, s, s, 1));
        }
    return out;
}

} // namespace

TEST_CASE("REQ-FLOW-030: img.flowmap along_u is a sheared jet along +u, tileable and seeded") {
    TestGraph t;
    Node& f = t.add("img.flowmap", {{"mode", "along_u"}, {"width", 64}, {"height", 32}, {"strength", 0.8}, {"shear", 0.6}, {"turbulence", 0}});
    auto a = t.image(f);
    REQUIRE(a->width == 64);
    REQUIRE(a->height == 32);
    // No turbulence: G = 0.5 exactly, R follows the profile 1 - shear (2v - 1)^2 and does not depend on u.
    for (int y = 0; y < 32; ++y) {
        const float v = (y + 0.5f) / 32.0f;
        const float want = 0.5f + 0.5f * 0.8f * (1.0f - 0.6f * (2 * v - 1) * (2 * v - 1));
        for (int x = 0; x < 64; x += 7) {
            CAPTURE(x);
            CAPTURE(y);
            CHECK(a->at(x, y).y == 0.5f);
            CHECK(a->at(x, y).x == doctest::Approx(want).epsilon(1e-5));
        }
    }
    // Rows 0 and H-1 have the same speed (tiles in v), the edge is 1 - shear of the centre.
    CHECK(a->at(3, 0).x == doctest::Approx(a->at(3, 31).x).epsilon(1e-6));
    CHECK(dec(*a, 0, 16).x > dec(*a, 0, 0).x);
    // B = 0 and A = 1 unless phase_noise is on.
    CHECK(a->stats().max.z == 0.0f);
    CHECK(a->stats().min.w == 1.0f);

    // Turbulence: curl noise on top, still tileable in u and v, |v| <= 1, seeded.
    t.set(f, "turbulence", 0.6);
    t.set(f, "seed", 5);
    auto b = t.image(f);
    float maxLen = 0, minG = 1, maxG = 0;
    for (int y = 0; y < 32; ++y)
        for (int x = 0; x < 64; ++x) {
            maxLen = std::max(maxLen, length(dec(*b, x, y)));
            minG = std::min(minG, b->at(x, y).y);
            maxG = std::max(maxG, b->at(x, y).y);
        }
    CHECK(maxLen <= 1.0f + 1e-5f);
    CHECK(maxG - minG > 0.05f); // the noise bends the jet
    CHECK(seamRatio(*channel(*b, 0)) < 3.0f);
    CHECK(seamRatio(*channel(*b, 1)) < 3.0f);
    // The mean flow still runs along +u.
    double meanU = 0;
    for (int y = 0; y < 32; ++y)
        for (int x = 0; x < 64; ++x) meanU += dec(*b, x, y).x;
    CHECK(meanU / (64 * 32) > 0.3);
    auto b2 = t.image(f);
    CHECK(fnv1a(*b2) == fnv1a(*b));
    t.set(f, "seed", 6);
    CHECK(fnv1a(*t.image(f)) != fnv1a(*b));
    // Strength scales the jet; extreme values stay finite and clamped.
    t.set(f, "strength", 1000);
    t.set(f, "shear", 1);
    auto c = t.image(f);
    for (size_t i = 0; i < c->data.size(); ++i) REQUIRE(std::isfinite(c->data[i]));
    CHECK(c->stats().max.x <= 1.0f);
    CHECK(c->stats().min.x >= 0.0f);
}

TEST_CASE("REQ-FLOW-031: img.flowmap phase_noise writes a tileable 0..1 noise into B; old modes are unchanged") {
    TestGraph t;
    Node& f = t.add("img.flowmap", {{"mode", "vortex"}, {"width", 64}, {"height", 64}, {"phase_noise", true}, {"phase_scale", 3}});
    auto a = t.image(f);
    float mn = 1, mx = 0;
    for (size_t i = 0; i < a->pixelCount(); ++i) {
        mn = std::min(mn, a->data[i * 4 + 2]);
        mx = std::max(mx, a->data[i * 4 + 2]);
        CHECK(a->data[i * 4 + 3] == 1.0f);
    }
    CHECK(mn >= 0.0f);
    CHECK(mx <= 1.0f);
    CHECK(mn < 1e-6f); // normalised to the full range
    CHECK(mx > 1.0f - 1e-6f);
    CHECK(seamRatio(*channel(*a, 2)) < 3.0f);
    // B does not change RG.
    t.set(f, "phase_noise", false);
    auto off = t.image(f);
    for (size_t i = 0; i < a->pixelCount(); ++i) {
        CHECK(a->data[i * 4 + 0] == off->data[i * 4 + 0]);
        CHECK(a->data[i * 4 + 1] == off->data[i * 4 + 1]);
    }
    // Seeded.
    t.set(f, "phase_noise", true);
    t.set(f, "seed", 9);
    CHECK(fnv1a(*channel(*t.image(f), 2)) != fnv1a(*channel(*a, 2)));

    // Off: B = 0, A = 1 in every mode.
    Node& h = t.add("img.noise", {{"width", 32}, {"height", 32}, {"scale", 3}});
    for (const char* mode : {"from_height", "curl_from_height", "radial", "vortex", "direction", "noise", "along_u"}) {
        CAPTURE(mode);
        TestGraph g;
        Node& hn = g.add("img.noise", {{"width", 32}, {"height", 32}, {"scale", 3}});
        Node& m = g.add("img.flowmap", {{"mode", mode}, {"width", 32}, {"height", 32}});
        if (std::string(mode).find("height") != std::string::npos) g.link(hn, m);
        auto im = g.image(m);
        CHECK(im->stats().max.z == 0.0f);
        CHECK(im->stats().min.z == 0.0f);
        CHECK(im->stats().min.w == 1.0f);
    }
    (void)h;

    // The six older modes with their defaults give the exact output of the build before the extension
    // (hashes recorded from that build).
    struct Case {
        const char* mode;
        std::initializer_list<std::pair<std::string, json>> extra;
        uint64_t hash;
    };
    const Case cases[] = {
        {"from_height", {}, 7897145426797346425ull},
        {"curl_from_height", {}, 11210533878293157543ull},
        {"radial", {}, 11265702078651299703ull},
        {"vortex", {}, 2671667020379356603ull},
        {"direction", {}, 8368997450800497539ull},
        {"noise", {}, 10195228436175796396ull},
        {"noise", {{"seed", 3}, {"scale", 5}, {"strength", 0.7}, {"blur", 2}, {"width", 96}, {"height", 48}}, 6094876528757723664ull},
        {"vortex", {{"strength", 0.5}, {"blur", 3}, {"center", json::array({0.3, 0.6})}}, 4633000668161377938ull},
    };
    for (const Case& c : cases) {
        CAPTURE(c.mode);
        TestGraph g;
        Node& hn = g.add("img.noise", {{"width", 64}, {"height", 64}, {"scale", 3}});
        Node& m = g.add("img.flowmap", {{"mode", c.mode}});
        for (const auto& [k, v] : c.extra) g.set(m, k, v);
        if (std::string(c.mode).find("height") != std::string::npos) {
            g.link(hn, m);
            g.set(m, "strength", 0.3);
        }
        const uint64_t hv = fnv1a(*g.image(m));
        CHECK(hv == c.hash);
    }
}

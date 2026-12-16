// Tests of img.toon (cel-shading stylizer). Spec: docs/spec/25-toon.md §4 (REQ-TOON-020)
#include "test_util.h"

#include "core/toon.h"

#include <cmath>
#include <cstring>
#include <set>

using namespace vfxtest;

namespace {

// toontest.circle: a disc (alpha 1 inside, 0 outside) with a colour gradient (warm, brighter toward +x).
struct RegisterToonImageNodes {
    RegisterToonImageNodes() {
        NodeTypeDef d;
        d.name = "toontest.circle";
        d.label = "Toon Test Circle";
        d.category = "Test";
        d.description = "Disc with a colour gradient for the img.toon tests.";
        d.outputs = {imageOut()};
        d.params = {P::Int("size", 64).hardRange(4, 512), P::Float("radius", 20)};
        d.cook = [](CookContext& ctx) {
            const int n = ctx.i("size");
            const float r = ctx.f("radius");
            auto img = std::make_shared<Image>(n, n);
            for (int y = 0; y < n; ++y)
                for (int x = 0; x < n; ++x) {
                    const float dx = x + 0.5f - n * 0.5f, dy = y + 0.5f - n * 0.5f;
                    const bool in = std::sqrt(dx * dx + dy * dy) < r;
                    const float t = saturate((float)x / (float)(n - 1));
                    img->set(x, y, in ? Vec4(0.9f * t + 0.05f, 0.5f * t + 0.02f, 0.2f * t + 0.01f, 1.0f) : Vec4(0, 0, 0, 0));
                }
            ctx.setOutput(img);
        };
        NodeRegistry::instance().add(d);
    }
} registerToonImageNodes;

bool near3(Vec4 c, Vec4 r, float eps = 1e-5f) { return std::abs(c.x - r.x) < eps && std::abs(c.y - r.y) < eps && std::abs(c.z - r.z) < eps; }
bool transparentNeighbour(const Image& im, int x, int y) {
    const int d[4][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}};
    for (auto& o : d) {
        const int xx = x + o[0], yy = y + o[1];
        if (xx < 0 || yy < 0 || xx >= im.width || yy >= im.height) continue;
        if (im.at(xx, yy).w < 0.5f) return true;
    }
    return false;
}

} // namespace

TEST_CASE("REQ-TOON-020: img.toon bands, tint, hard alpha, outline, band lines, tiling and determinism") {
    checkNodeMetadata("img.toon");
    TestGraph t;
    Node& c = t.add("toontest.circle", {{"size", 64}, {"radius", 20}});
    Node& toon = t.add("img.toon", {{"bands", 3}, {"outline_width", 0}});
    t.link(c, toon);

    // Ramp mode without lines: at most N luminances inside the mask; hard alpha.
    auto img = t.image(toon);
    std::set<float> lums;
    int inside = 0;
    for (int y = 0; y < 64; ++y)
        for (int x = 0; x < 64; ++x) {
            const Vec4 p = img->at(x, y);
            CHECK((p.w == 0.0f || p.w == 1.0f));
            if (p.w == 1.0f) {
                lums.insert(luminance(p));
                ++inside;
            }
        }
    CHECK(inside > 1000);
    CHECK(lums.size() <= 3);
    CHECK(lums.size() >= 2);

    // Tint keeps the hue (R / G ratio) where the value is not tiny.
    t.set(toon, "color_mode", "tint");
    img = t.image(toon);
    const auto src = t.image(c);
    for (int y = 0; y < 64; ++y)
        for (int x = 0; x < 64; ++x) {
            const Vec4 s = src->at(x, y), o = img->at(x, y);
            if (luminance(s) > 0.01f && s.w > 0) CHECK(o.x / o.y == doctest::Approx(s.x / s.y).epsilon(1e-4));
        }
    t.set(toon, "color_mode", "ramp");

    // Outline: the silhouette ring is exactly the line colour.
    t.set(toon, "outline_width", 1);
    t.set(toon, "line_color", json::array({0.9, 0.1, 0.2, 1}));
    img = t.image(toon);
    int ring = 0;
    for (int y = 0; y < 64; ++y)
        for (int x = 0; x < 64; ++x)
            if (img->at(x, y).w >= 0.5f && transparentNeighbour(*img, x, y)) {
                CHECK(near3(img->at(x, y), Vec4(0.9f, 0.1f, 0.2f, 1)));
                ++ring;
            }
    CHECK(ring > 80);
    // Outside: more covered pixels, about perimeter x width.
    auto countA = [](const Image& im) {
        int n = 0;
        for (size_t i = 0; i < im.pixelCount(); ++i) n += im.data[i * 4 + 3] > 0 ? 1 : 0;
        return n;
    };
    const int before = countA(*img);
    t.set(toon, "outline_position", "outside");
    t.set(toon, "outline_width", 2);
    img = t.image(toon);
    const int grown = countA(*img) - before;
    const float perim = 2.0f * 3.14159265f * 20.0f;
    CHECK(grown > perim * 1.5f);
    CHECK(grown < perim * 3.5f);
    t.set(toon, "outline_position", "inside");
    t.set(toon, "outline_width", 0);

    // Band lines only where the band changes (on the darker side).
    t.set(toon, "band_line_width", 1);
    t.set(toon, "line_color", json::array({1, 0, 1, 1}));
    img = t.image(toon);
    const auto plain = [&] {
        t.set(toon, "band_line_width", 0);
        auto p = t.image(toon);
        t.set(toon, "band_line_width", 1);
        return p;
    }();
    int lines = 0;
    for (int y = 1; y < 63; ++y)
        for (int x = 1; x < 63; ++x) {
            if (!near3(img->at(x, y), Vec4(1, 0, 1, 1))) continue;
            ++lines;
            // A brighter band among the 4-neighbours of the unlined image.
            const float l = luminance(plain->at(x, y));
            bool brighter = false;
            const int d[4][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}};
            for (auto& o : d) {
                const Vec4 q = plain->at(x + o[0], y + o[1]);
                brighter = brighter || (q.w >= 0.5f && luminance(q) > l + 1e-4f);
            }
            CHECK(brighter);
        }
    CHECK(lines > 10);
    t.set(toon, "band_line_width", 0);

    // Repeat: a tileable input stays tileable.
    Node& noise = t.add("img.noise", {{"width", 96}, {"height", 96}, {"scale", 3}, {"tileable", true}});
    Node& tn = t.add("img.toon", {{"mask_source", "luminance"}, {"alpha_mode", "keep"}, {"outline_width", 2}, {"band_line_width", 1},
                                  {"wrap", "repeat"}, {"smoothing", 1.5}});
    t.link(noise, tn);
    const auto tiled = t.image(tn);
    CHECK(seamRatio(*tiled) < 2.0f);

    // Deterministic: a second evaluator gives the same bits.
    TestGraph t2;
    Node& n2 = t2.add("img.noise", {{"width", 96}, {"height", 96}, {"scale", 3}, {"tileable", true}});
    Node& tn2 = t2.add("img.toon", {{"mask_source", "luminance"}, {"alpha_mode", "keep"}, {"outline_width", 2}, {"band_line_width", 1},
                                    {"wrap", "repeat"}, {"smoothing", 1.5}});
    t2.link(n2, tn2);
    const auto again = t2.image(tn2);
    CHECK(std::memcmp(again->data.data(), tiled->data.data(), tiled->data.size() * sizeof(float)) == 0);
}

TEST_CASE("REQ-TOON-020: img.toon tint stays finite for tiny values and the luminance mask ignores the source channel") {
    // Tint with a tiny source channel: no HDR blow-up; the source channel still lands on the band brightness.
    TestGraph t;
    Node& c = t.add("img.constant", {{"width", 8}, {"height", 8}, {"color", json::array({1e-5, 0.8, 0.3, 1})}});
    Node& toon = t.add("img.toon", {{"source", "r"}, {"bands", 3}, {"color_mode", "tint"}, {"outline_width", 0}, {"alpha_mode", "keep"}});
    t.link(c, toon);
    auto img = t.image(toon);
    const float qt = 1.0f / 3.0f; // band 0 of 3
    for (size_t i = 0; i < img->pixelCount(); ++i) {
        const Vec4 p = img->at((int)(i % 8), (int)(i / 8));
        CHECK(std::isfinite(p.x));
        CHECK(std::max(std::max(p.x, p.y), p.z) <= 16.0f + qt + 1e-4f);
        CHECK(p.x == doctest::Approx(qt).epsilon(1e-4));
    }
    // A value of 0 gives grey at the band brightness.
    t.set(c, "color", json::array({0, 0, 0, 1}));
    img = t.image(toon);
    CHECK(near3(img->at(3, 3), Vec4(qt, qt, qt, 1)));
    // Normal values keep the exact gain (the channel equals the band brightness, the hue is unchanged).
    t.set(c, "color", json::array({0.2, 0.1, 0.05, 1}));
    img = t.image(toon);
    CHECK(img->at(3, 3).x == doctest::Approx(qt).epsilon(1e-5));
    CHECK(img->at(3, 3).x / img->at(3, 3).y == doctest::Approx(2.0f).epsilon(1e-5));

    // mask_source luminance uses the pixel's luminance, not the source channel: bright red (lum ~0.27) is below 0.5.
    TestGraph t2;
    Node& red = t2.add("img.constant", {{"width", 8}, {"height", 8}, {"color", json::array({0.9, 0.1, 0.1, 1})}});
    Node& tm = t2.add("img.toon", {{"source", "r"}, {"mask_source", "luminance"}, {"alpha_mode", "hard"}, {"alpha_threshold", 0.5},
                                   {"outline_width", 0}});
    t2.link(red, tm);
    CHECK(t2.image(tm)->at(4, 4).w == 0.0f);
    t2.set(red, "color", json::array({0.9, 0.9, 0.9, 1}));
    CHECK(t2.image(tm)->at(4, 4).w == 1.0f);
}

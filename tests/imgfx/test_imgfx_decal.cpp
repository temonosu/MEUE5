// Tests for the decal texture generators img.cracks / img.splatter / img.scorch.
// Spec: docs/spec/24-decals.md §3 (REQ-DECAL-001..004).
#include "test_util.h"

#include "core/parallel.h"

#include <chrono>
#include <cmath>
#include <vector>

using namespace vfxtest;

namespace {

float maxAbsDiff(const Image& a, const Image& b) {
    REQUIRE(a.width == b.width);
    REQUIRE(a.height == b.height);
    float m = 0;
    for (size_t i = 0; i < a.data.size(); ++i) m = std::max(m, std::abs(a.data[i] - b.data[i]));
    return m;
}
double sumR(const Image& img) {
    double s = 0;
    for (size_t i = 0; i < img.pixelCount(); ++i) s += img.data[i * 4];
    return s;
}
int countAbove(const Image& img, float thr) {
    int n = 0;
    for (size_t i = 0; i < img.pixelCount(); ++i) n += img.data[i * 4] > thr;
    return n;
}
float borderMax(const Image& img) {
    float m = 0;
    for (int x = 0; x < img.width; ++x) m = std::max({m, img.at(x, 0).x, img.at(x, img.height - 1).x});
    for (int y = 0; y < img.height; ++y) m = std::max({m, img.at(0, y).x, img.at(img.width - 1, y).x});
    return m;
}
// Greyscale outputs: R = G = B, A = 1, all finite.
void checkGrey(const Image& img) {
    for (size_t i = 0; i < img.pixelCount(); ++i) {
        const float* p = &img.data[i * 4];
        REQUIRE(std::isfinite(p[0]));
        CHECK(p[1] == p[0]);
        CHECK(p[2] == p[0]);
        CHECK(p[3] == 1.0f);
    }
}
float pixelRadius(const Image& img, int x, int y, float cu = 0.5f, float cv = 0.5f) {
    const float S = (float)std::min(img.width, img.height);
    return std::hypot((x + 0.5f - cu * img.width) / S, (y + 0.5f - cv * img.height) / S);
}
// Number of pixels in the 8-connected component of `in` that contains `seed` (0 if seed is not in it).
int componentSize(const std::vector<uint8_t>& in, int w, int h, int seed) {
    if (seed < 0 || !in[(size_t)seed]) return 0;
    std::vector<uint8_t> seen(in.size(), 0);
    std::vector<int> stack = {seed};
    seen[(size_t)seed] = 1;
    int n = 0;
    while (!stack.empty()) {
        const int i = stack.back();
        stack.pop_back();
        ++n;
        const int x = i % w, y = i / w;
        for (int dy = -1; dy <= 1; ++dy)
            for (int dx = -1; dx <= 1; ++dx) {
                const int nx = x + dx, ny = y + dy;
                if (nx < 0 || ny < 0 || nx >= w || ny >= h) continue;
                const int j = ny * w + nx;
                if (in[(size_t)j] && !seen[(size_t)j]) { seen[(size_t)j] = 1; stack.push_back(j); }
            }
    }
    return n;
}

} // namespace

TEST_CASE("REQ-DECAL-001: img.cracks makes radial impact cracks and tileable fissure networks with a growth map") {
    TestGraph t;
    const int N = 160;
    Node& cr = t.add("img.cracks", {{"width", N}, {"height", N}});
    auto mask = t.image(cr, 0, 0), height = t.image(cr, 0, 1), growth = t.image(cr, 0, 2), glow = t.image(cr, 0, 3);
    for (const ImagePtr& img : {mask, height, growth, glow}) {
        CHECK(img->width == N);
        CHECK(img->height == N);
        checkGrey(*img);
    }
    const float width = 0.012f * N;
    int glowPixels = 0;
    for (int y = 0; y < N; ++y)
        for (int x = 0; x < N; ++x) {
            const float m = mask->at(x, y).x, h = height->at(x, y).x, g = growth->at(x, y).x, gl = glow->at(x, y).x;
            CHECK(m >= 0.0f);
            CHECK(m <= 1.0f);
            CHECK(g >= 0.0f);
            CHECK(g <= 1.0f);
            CHECK(gl >= 0.0f);
            CHECK(gl <= m + 1e-6f);
            CHECK(h <= 1.0f);
            if (m == 0.0f) CHECK(h == 1.0f);
            if (m == 0.0f) CHECK(g == 0.0f);
            if (m > 0.5f) CHECK(g > 0.0f);
            glowPixels += gl > 0.5f;
        }
    CHECK(glowPixels > 0);
    // The growth spans the whole range along the solid cracks (the farthest tip appears last).
    float solidMin = 1;
    for (size_t i = 0; i < mask->pixelCount(); ++i)
        if (mask->data[i * 4] > 0.5f) solidMin = std::min(solidMin, growth->data[i * 4]);
    CHECK(solidMin < 0.1f);
    CHECK(glowPixels < countAbove(*mask, 0.5f));
    CHECK(height->stats().min.x < 0.3f); // depth 1: the crack centre goes deep

    // Radial: a crack reaches the impact point, the crack density falls outward, nothing beyond the reach.
    float nearCentre = 0, growthCentre = 0;
    double area[3] = {0, 0, 0}, ring[3] = {0, 0, 0};
    const float radius = 0.45f;
    for (int y = 0; y < N; ++y)
        for (int x = 0; x < N; ++x) {
            const float r = pixelRadius(*mask, x, y) / radius;
            const float m = mask->at(x, y).x;
            if (r * radius * N <= 3 * width) {
                nearCentre = std::max(nearCentre, m);
                if (m > 0.5f) growthCentre = std::max(growthCentre, growth->at(x, y).x);
            }
            for (int k = 0; k < 3; ++k)
                if (r >= 0.05f + 0.3f * k && r < 0.35f + 0.3f * k) { area[k] += m; ring[k] += 1; }
            if (r > 1.5f) CHECK(m == 0.0f);
        }
    CHECK(nearCentre > 0.5f);
    CHECK(growthCentre >= 0.95f);
    CHECK(area[0] / ring[0] > area[1] / ring[1]);
    CHECK(area[1] / ring[1] > area[2] / ring[2]);
    CHECK(area[2] > 0);

    // Growth: thresholding the growth map at 1 - g keeps one connected piece around the centre, which
    // grows with g (fx.decal erosion_mode grow).
    const int centreIdx = [&] {
        int best = -1;
        float bd = 1e30f;
        for (int y = 0; y < N; ++y)
            for (int x = 0; x < N; ++x)
                if (mask->at(x, y).x > 0.5f) {
                    const float d = pixelRadius(*mask, x, y);
                    if (d < bd) { bd = d; best = y * N + x; }
                }
        return best;
    }();
    REQUIRE(centreIdx >= 0);
    int prevArea = 0;
    for (float g : {0.2f, 0.3f, 0.4f, 0.6f, 0.8f}) {
        CAPTURE(g);
        std::vector<uint8_t> on((size_t)N * N);
        int total = 0;
        for (size_t i = 0; i < on.size(); ++i) { on[i] = growth->data[i * 4] >= 1.0f - g && growth->data[i * 4] > 0; total += on[i]; }
        // Detached fragments next to the front may appear with it (growth jumps small gaps), so the
        // centre component holds nearly, not exactly, everything.
        const int comp = componentSize(on, N, N, centreIdx);
        CHECK(comp >= total * 0.9);
        CHECK(total > prevArea);
        prevArea = total;
    }

    // Side cracks add area; doubling the width roughly doubles it.
    Node& b0 = t.add("img.cracks", {{"width", N}, {"height", N}, {"branches", 0}});
    Node& b0w = t.add("img.cracks", {{"width", N}, {"height", N}, {"branches", 0}, {"crack_width", 0.024}});
    const double a0 = sumR(*t.image(b0)), a2 = sumR(*mask), a0w = sumR(*t.image(b0w));
    CHECK(a2 > a0);
    CHECK(a0w / a0 > 1.6);
    CHECK(a0w / a0 < 2.4);

    // Network + tileable: no seam (on the slightly blurred height so single pixels do not dominate).
    Node& net = t.add("img.cracks", {{"width", 128}, {"height", 96}, {"pattern", "network"}, {"cells", 6}});
    Node& blur = t.add("img.blur", {{"radius", 2}});
    t.link(net, blur, 0, 1);
    CHECK(seamRatio(*t.image(blur)) < 2.5f);
    auto netMask = t.image(net);
    CHECK(netMask->width == 128);
    CHECK(netMask->height == 96);
    CHECK(countAbove(*netMask, 0.5f) > 128 * 96 / 50);
    CHECK(borderMax(*netMask) > 0.5f); // a network covers the whole image
    // The growth of a network is also connected from the start pixel.
    auto netGrowth = t.image(net, 0, 2);
    CHECK(netGrowth->stats().max.x == doctest::Approx(1.0f));

    // Seed changes the pattern; cooking is deterministic and thread-count invariant.
    Node& seeded = t.add("img.cracks", {{"width", N}, {"height", N}, {"seed", 7}});
    CHECK(maxAbsDiff(*t.image(seeded), *mask) > 0.5f);
    TestGraph t2;
    Node& again = t2.add("img.cracks", {{"width", N}, {"height", N}});
    for (int o = 0; o < 4; ++o) CHECK(maxAbsDiff(*t2.image(again, 0, o), *t.image(cr, 0, o)) == 0.0f);
    setParallelThreadLimit(1);
    TestGraph t1;
    Node& single = t1.add("img.cracks", {{"width", N}, {"height", N}});
    Node& singleNet = t1.add("img.cracks", {{"width", 128}, {"height", 96}, {"pattern", "network"}, {"cells", 6}});
    std::vector<ImagePtr> one;
    for (int o = 0; o < 4; ++o) one.push_back(t1.image(single, 0, o));
    auto oneNet = t1.image(singleNet, 0, 2);
    setParallelThreadLimit(0);
    for (int o = 0; o < 4; ++o) CHECK(maxAbsDiff(*one[(size_t)o], *t.image(cr, 0, o)) == 0.0f);
    CHECK(maxAbsDiff(*oneNet, *netGrowth) == 0.0f);
}

TEST_CASE("REQ-DECAL-002: img.splatter makes a liquid splat stamp") {
    TestGraph t;
    const int N = 256;
    // A plain disc: area of the blob alone.
    Node& disc = t.add("img.splatter", {{"width", N}, {"height", N}, {"droplets", 0}, {"streaks", 0}, {"blob_noise", 0}, {"size", 0.2}});
    auto dm = t.image(disc);
    CHECK(sumR(*dm) == doctest::Approx(kPi * 0.2 * 0.2 * N * N).epsilon(0.1));

    Node& sp = t.add("img.splatter", {{"width", N}, {"height", N}});
    auto mask = t.image(sp, 0, 0), height = t.image(sp, 0, 1);
    checkGrey(*mask);
    checkGrey(*height);
    CHECK(mask->at(N / 2, N / 2).x == 1.0f);
    CHECK(borderMax(*mask) == 0.0f);
    for (size_t i = 0; i < mask->pixelCount(); ++i) {
        if (height->data[i * 4] > 0) CHECK(mask->data[i * 4] > 0);
        CHECK(height->data[i * 4] <= 1.0f);
    }
    CHECK(height->at(N / 2, N / 2).x > 0.9f); // the middle of the blob is thick
    {
        // A tiny merge radius must not flatten the inside (the smooth union is a stable log-sum-exp).
        Node& tiny = t.add("img.splatter", {{"width", N}, {"height", N}, {"merge", 1e-5}, {"thickness", 0.03}});
        auto th = t.image(tiny, 0, 1);
        CHECK(th->at(N / 2, N / 2).x > 0.9f);
        CHECK(th->stats().nonFinite == 0);
    }
    // Droplets and streaks add separate pieces outside the blob.
    int outside = 0;
    for (int y = 0; y < N; ++y)
        for (int x = 0; x < N; ++x) outside += pixelRadius(*mask, x, y) > 0.3f && mask->at(x, y).x > 0.5f;
    CHECK(outside > 20);

    // Thrown to the right: the droplet mass lies right of the centre.
    Node& thrown = t.add("img.splatter", {{"width", N}, {"height", N}, {"size", 0.12}, {"directionality", 1}, {"direction", 0}, {"droplets", 200}});
    auto tm = t.image(thrown);
    double sx = 0, sw = 0;
    for (int y = 0; y < N; ++y)
        for (int x = 0; x < N; ++x)
            if (pixelRadius(*tm, x, y) > 0.12f * 1.6f) { sx += tm->at(x, y).x * (x + 0.5) / N; sw += tm->at(x, y).x; }
    REQUIRE(sw > 0);
    CHECK(sx / sw > 0.55);
    CHECK(borderMax(*tm) == 0.0f);

    // Deterministic, seed-dependent and thread-count invariant.
    Node& seeded = t.add("img.splatter", {{"width", N}, {"height", N}, {"seed", 3}});
    CHECK(maxAbsDiff(*t.image(seeded), *mask) > 0.5f);
    setParallelThreadLimit(1);
    TestGraph t1;
    Node& one = t1.add("img.splatter", {{"width", N}, {"height", N}});
    auto m1 = t1.image(one, 0, 0), h1 = t1.image(one, 0, 1);
    setParallelThreadLimit(0);
    CHECK(maxAbsDiff(*m1, *mask) == 0.0f);
    CHECK(maxAbsDiff(*h1, *height) == 0.0f);

    // Performance guard: 5000 droplets at 512^2 (spec: < 2 s in Release; the test bound is looser).
    Node& many = t.add("img.splatter", {{"width", 512}, {"height", 512}, {"droplets", 5000}, {"streaks", 500}});
    const auto t0 = std::chrono::steady_clock::now();
    auto big = t.image(many);
    const double sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    MESSAGE("img.splatter 5000 droplets + 500 streaks at 512^2: " << sec << " s");
    CHECK(sec < 6.0);
    CHECK(big->stats().nonFinite == 0);
}

TEST_CASE("REQ-DECAL-003: img.scorch makes a burn mark with rays and embers") {
    TestGraph t;
    const int N = 200;
    Node& sc = t.add("img.scorch", {{"width", N}, {"height", N}});
    auto soot = t.image(sc, 0, 0), embers = t.image(sc, 0, 1);
    checkGrey(*soot);
    checkGrey(*embers);
    CHECK(soot->at(N / 2, N / 2).x >= 0.9f);
    CHECK(borderMax(*soot) == 0.0f);
    CHECK(borderMax(*embers) == 0.0f);
    CHECK(embers->stats().max.x > 0.1f);
    // Radial profile: the mean soot per ring never increases outward.
    const int bins = 12;
    std::vector<double> s(bins, 0), n(bins, 0);
    for (int y = 0; y < N; ++y)
        for (int x = 0; x < N; ++x) {
            const int b = (int)(pixelRadius(*soot, x, y) / 0.6f * bins);
            if (b < bins) { s[(size_t)b] += soot->at(x, y).x; n[(size_t)b] += 1; }
        }
    for (int b = 1; b < bins; ++b) {
        CAPTURE(b);
        CHECK(s[(size_t)b] / n[(size_t)b] <= s[(size_t)b - 1] / n[(size_t)b - 1] + 0.02);
    }
    // Blast rays: more variation around the circle at the radius.
    auto angularVariance = [&](const Image& img) {
        double m = 0, m2 = 0;
        const int K = 720;
        for (int k = 0; k < K; ++k) {
            const float a = kTwoPi * k / K;
            const float v = img.sample(0.5f + 0.4f * std::cos(a), 0.5f + 0.4f * std::sin(a), WrapMode::Clamp).x;
            m += v;
            m2 += v * v;
        }
        m /= K;
        return m2 / K - m * m;
    };
    Node& noRays = t.add("img.scorch", {{"width", N}, {"height", N}, {"rays", 0}});
    CHECK(angularVariance(*soot) > angularVariance(*t.image(noRays)));
    // Embers only where the burn is not faint: with a linear profile (core 0, falloff 1) and a round
    // outline, g < 0.05 means r > 0.95 radius.
    Node& lin = t.add("img.scorch", {{"width", N}, {"height", N}, {"core", 0}, {"falloff", 1}, {"edge_noise", 0}, {"rays", 0}, {"embers", 1}, {"radius", 0.4}});
    auto le = t.image(lin, 0, 1);
    CHECK(le->stats().max.x > 0.2f);
    for (int y = 0; y < N; ++y)
        for (int x = 0; x < N; ++x)
            if (pixelRadius(*le, x, y) > 0.95f * 0.4f + 1.0f / N) CHECK(le->at(x, y).x == 0.0f);
    // Deterministic and thread-count invariant.
    Node& seeded = t.add("img.scorch", {{"width", N}, {"height", N}, {"seed", 4}});
    CHECK(maxAbsDiff(*t.image(seeded), *soot) > 0.05f);
    setParallelThreadLimit(1);
    TestGraph t1;
    Node& one = t1.add("img.scorch", {{"width", N}, {"height", N}});
    auto s1 = t1.image(one, 0, 0), e1 = t1.image(one, 0, 1);
    setParallelThreadLimit(0);
    CHECK(maxAbsDiff(*s1, *soot) == 0.0f);
    CHECK(maxAbsDiff(*e1, *embers) == 0.0f);
}

TEST_CASE("REQ-DECAL-004: decal generators stay finite for extreme parameters and sizes") {
    TestGraph t;
    using Params = std::vector<std::pair<std::string, json>>;
    const std::vector<std::pair<std::string, Params>> cases = {
        {"img.cracks", {{"cells", 1e9}, {"width", 64}, {"height", 64}}},
        {"img.cracks", {{"crack_width", 0}, {"width", 64}, {"height", 64}}},
        {"img.cracks", {{"radius", 0}, {"width", 64}, {"height", 64}}},
        {"img.cracks", {{"pattern", "network"}, {"cells", 1}, {"branches", 1e6}, {"width", 64}, {"height", 64}}},
        {"img.cracks", {{"width", 1}, {"height", 1}}},
        {"img.cracks", {{"width", 4096}, {"height", 16}, {"pattern", "network"}}},
        {"img.cracks", {{"width", 4096}, {"height", 16}}},
        {"img.cracks", {{"roughness", 1e30}, {"roughness_scale", -5}, {"edge_softness", 1e9}, {"depth", -1}, {"width", 48}, {"height", 48}}},
        {"img.splatter", {{"droplets", 3e9}, {"width", 64}, {"height", 64}}},
        {"img.splatter", {{"size", 0}, {"merge", 0}, {"edge_softness", 0}, {"width", 64}, {"height", 64}}},
        {"img.splatter", {{"streak_length", json::array({1e9, -1e9})}, {"droplet_size", json::array({-1, 1e9})}, {"width", 64}, {"height", 64}}},
        {"img.splatter", {{"width", 1}, {"height", 1}}},
        {"img.splatter", {{"width", 4096}, {"height", 16}}},
        {"img.scorch", {{"radius", 0}, {"width", 64}, {"height", 64}}},
        {"img.scorch", {{"rays", 1e9}, {"ray_length", 1e9}, {"falloff", 0}, {"core", 2}, {"width", 64}, {"height", 64}}},
        {"img.scorch", {{"width", 1}, {"height", 1}}},
        {"img.scorch", {{"width", 4096}, {"height", 16}}},
    };
    for (const auto& [type, params] : cases) {
        std::string desc = type;
        for (const auto& [k, v] : params) desc += " " + k + "=" + v.dump();
        CAPTURE(desc);
        Node& n = t.add(type);
        for (const auto& [k, v] : params) t.set(n, k, v);
        for (int o = 0; o < (int)n.def->outputs.size(); ++o) {
            auto img = t.image(n, 0, o);
            CHECK(!img->empty());
            CHECK(img->stats().nonFinite == 0);
            CHECK(img->stats().min.x >= -10.0f);
            CHECK(img->stats().max.x <= 1.0f);
        }
    }
    checkNodeMetadata("img.");
}

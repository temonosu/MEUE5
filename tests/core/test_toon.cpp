// Tests of the toon building blocks (src/core/toon.h). Spec: docs/spec/25-toon.md §2 (REQ-TOON-001..006).
#include <doctest.h>

#include "core/distance_transform.h"
#include "core/toon.h"

#include <cmath>
#include <limits>
#include <set>

using namespace vfx;

namespace {

std::vector<uint8_t> discMask(int w, int h, float cx, float cy, float r) {
    std::vector<uint8_t> m((size_t)w * h);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) m[(size_t)y * w + x] = std::hypot(x + 0.5f - cx, y + 0.5f - cy) < r ? 1 : 0;
    return m;
}
bool hasOutside4(const std::vector<uint8_t>& m, int w, int h, int x, int y) {
    const int d[4][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}};
    for (auto& o : d) {
        const int xx = x + o[0], yy = y + o[1];
        if (xx < 0 || yy < 0 || xx >= w || yy >= h) continue;
        if (!m[(size_t)yy * w + xx]) return true;
    }
    return false;
}
int countPositive(const std::vector<float>& p) {
    int n = 0;
    for (float v : p) n += v > 0 ? 1 : 0;
    return n;
}

} // namespace

TEST_CASE("REQ-TOON-001: quantize and bandIndex give N stepped levels, soft steps and safe edge cases") {
    for (int N : {2, 3, 4, 7}) {
        CAPTURE(N);
        std::set<float> levels;
        float prev = -1;
        for (int i = 0; i <= 10000; ++i) {
            const float v = (float)i * 1e-4f;
            const float q = toon::quantize(v, N, 0.0f);
            levels.insert(q);
            CHECK(q >= prev);
            prev = q;
            CHECK(toon::bandIndex(v, N) == (int)std::lround(q * (N - 1)));
        }
        CHECK(levels.size() == (size_t)N);
        for (int k = 0; k < N; ++k) CHECK(levels.count((float)k / (float)(N - 1)) == 1);
        // Soft steps are continuous and equal the hard steps away from the band ends.
        const float s = 0.3f;
        float last = toon::quantize(0.0f, N, s);
        float maxJump = 0;
        for (int i = 1; i <= 10000; ++i) {
            const float v = (float)i * 1e-4f;
            const float q = toon::quantize(v, N, s);
            maxJump = std::max(maxJump, std::abs(q - last));
            last = q;
            const float x = v * N, f = x - std::min(std::floor(x), (float)(N - 1));
            if (f < 1.0f - s - 1e-3f) CHECK(q == doctest::Approx(toon::quantize(v, N, 0.0f)));
        }
        CHECK(maxJump < 0.05f);
    }
    CHECK(toon::quantize(0.3f, 1, 0.0f) == 1.0f);
    CHECK(toon::quantize(0.37f, 0, 0.0f) == doctest::Approx(0.37f));
    CHECK(toon::quantize(std::numeric_limits<float>::quiet_NaN(), 3, 0.0f) == 0.0f);
    CHECK(toon::quantize(-2.0f, 3, 0.0f) == 0.0f);
    CHECK(toon::quantize(5.0f, 3, 0.0f) == 1.0f);
    CHECK(toon::bandIndex(0.5f, 0) == 0);
    CHECK(toon::bandIndex(1.0f, 4) == 3);
}

TEST_CASE("REQ-TOON-002: hardAlpha is a step at the threshold or a smoothstep around it") {
    CHECK(toon::hardAlpha(0.49f, 0.5f, 0.0f) == 0.0f);
    CHECK(toon::hardAlpha(0.5f, 0.5f, 0.0f) == 1.0f);
    CHECK(toon::hardAlpha(0.9f, 0.5f, 0.0f) == 1.0f);
    CHECK(toon::hardAlpha(std::numeric_limits<float>::quiet_NaN(), 0.5f, 0.0f) == 0.0f);
    for (float a = 0; a <= 1.0f; a += 0.01f) CHECK(toon::hardAlpha(a, 0.4f, 0.2f) == doctest::Approx(smoothstep(0.3f, 0.5f, a)));
}

TEST_CASE("REQ-TOON-003: outline inside / outside from the exact distance transform") {
    const int W = 64, H = 64;
    const auto m = discMask(W, H, 32, 32, 20);
    toon::LineOptions o;
    o.outlineWidth = 1;
    toon::LinePlanes L;
    toon::computeLines(W, H, m, nullptr, nullptr, o, L);
    REQUIRE(L.outline.size() == (size_t)W * H);
    int ring = 0;
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) {
            const size_t i = (size_t)y * W + x;
            if (!m[i]) {
                CHECK(L.outline[i] == 0.0f);
                continue;
            }
            if (hasOutside4(m, W, H, x, y)) CHECK(L.outline[i] == 1.0f);
            ring += L.outline[i] >= 1.0f ? 1 : 0;
        }
    const float perim = 2.0f * 3.14159265f * 20.0f;
    CHECK(ring > perim * 0.75f);
    CHECK(ring < perim * 1.25f);
    o.outlineWidth = 3;
    toon::computeLines(W, H, m, nullptr, nullptr, o, L);
    int ring3 = 0;
    for (float v : L.outline) ring3 += v >= 1.0f ? 1 : 0;
    CHECK(ring3 > ring * 2.4f);
    CHECK(ring3 < ring * 3.6f);

    // Outside: only non-mask pixels; a mask touching the left border does not draw a line along the right border.
    std::vector<uint8_t> edge((size_t)W * H, 0);
    for (int y = 10; y < 50; ++y)
        for (int x = 0; x < 20; ++x) edge[(size_t)y * W + x] = 1;
    o.outlineWidth = 2;
    o.outlineOutside = true;
    toon::computeLines(W, H, edge, nullptr, nullptr, o, L);
    for (size_t i = 0; i < edge.size(); ++i)
        if (edge[i]) CHECK(L.outline[i] == 0.0f);
    for (int y = 0; y < H; ++y) CHECK(L.outline[(size_t)y * W + W - 1] == 0.0f);
    CHECK(countPositive(L.outline) > 40);
    // Inside, non-periodic: the image border is no edge.
    o.outlineOutside = false;
    toon::computeLines(W, H, edge, nullptr, nullptr, o, L);
    for (int y = 12; y < 48; ++y) CHECK(L.outline[(size_t)y * W + 0] == 0.0f);
    // Periodic: a band touching both side borders has no seam line there.
    std::vector<uint8_t> band((size_t)W * H, 0);
    for (int y = 20; y < 40; ++y)
        for (int x = 0; x < W; ++x) band[(size_t)y * W + x] = 1;
    o.periodic = true;
    toon::computeLines(W, H, band, nullptr, nullptr, o, L);
    for (int y = 24; y < 36; ++y) {
        CHECK(L.outline[(size_t)y * W + 0] == 0.0f);
        CHECK(L.outline[(size_t)y * W + W - 1] == 0.0f);
    }
    CHECK(L.outline[(size_t)20 * W + 5] == 1.0f);
}

TEST_CASE("REQ-TOON-004: the rim lies on the light-facing side only") {
    const int W = 64, H = 64;
    const auto m = discMask(W, H, 32, 32, 20);
    toon::LineOptions o;
    o.rimWidth = 2;
    o.rimDir = Vec2(1, 0);
    toon::LinePlanes L;
    toon::computeLines(W, H, m, nullptr, nullptr, o, L);
    REQUIRE(L.rim.size() == (size_t)W * H);
    int n = 0;
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x)
            if (L.rim[(size_t)y * W + x] > 0) {
                ++n;
                CHECK(x + 0.5f > 32.0f);
            }
    CHECK(n > 20);
    o.rimFacing = 1.01f;
    toon::computeLines(W, H, m, nullptr, nullptr, o, L);
    CHECK(countPositive(L.rim) == 0);
}

TEST_CASE("REQ-TOON-005: inner lines on the farther surface, band lines on the darker band") {
    const int W = 64, H = 64;
    const auto a = discMask(W, H, 26, 32, 14), b = discMask(W, H, 40, 32, 14);
    std::vector<uint8_t> m((size_t)W * H);
    std::vector<float> z((size_t)W * H, 1.0f);
    for (size_t i = 0; i < m.size(); ++i) {
        m[i] = a[i] || b[i];
        if (a[i]) z[i] = 0.2f; // disc a is nearer and covers b where they overlap
        else if (b[i]) z[i] = 0.6f;
    }
    toon::LineOptions o;
    o.innerWidth = 1;
    o.depthThreshold = 0.1f;
    toon::LinePlanes L;
    toon::computeLines(W, H, m, z.data(), nullptr, o, L);
    REQUIRE(L.inner.size() == m.size());
    int n = 0;
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) {
            const size_t i = (size_t)y * W + x;
            if (L.inner[i] == 0) continue;
            ++n;
            CHECK(!a[i]);
            CHECK(b[i]);
            // Next to the near disc's edge.
            bool nearA = false;
            for (int dy = -1; dy <= 1; ++dy)
                for (int dx = -1; dx <= 1; ++dx) {
                    const int xx = x + dx, yy = y + dy;
                    if (xx >= 0 && yy >= 0 && xx < W && yy < H && a[(size_t)yy * W + xx]) nearA = true;
                }
            CHECK(nearA);
        }
    CHECK(n > 10);
    o.depthThreshold = 0.45f;
    toon::computeLines(W, H, m, z.data(), nullptr, o, L);
    CHECK(countPositive(L.inner) == 0);

    // Band lines: a left-to-right gradient banded in 3; lines sit on the lower (darker) band of each boundary.
    std::vector<uint8_t> full((size_t)W * H, 1);
    std::vector<int> band((size_t)W * H);
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) band[(size_t)y * W + x] = toon::bandIndex((x + 0.5f) / W, 3);
    toon::LineOptions ob;
    ob.bandLineWidth = 1;
    toon::computeLines(W, H, full, nullptr, band.data(), ob, L);
    REQUIRE(L.band.size() == full.size());
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) {
            const bool line = L.band[(size_t)y * W + x] > 0;
            const bool boundary = x + 1 < W && band[(size_t)y * W + x + 1] > band[(size_t)y * W + x];
            CHECK(line == boundary);
        }
}

TEST_CASE("REQ-TOON-006: opacity-weighted smoothing") {
    const int W = 48, H = 40;
    std::vector<float> v((size_t)W * H), a((size_t)W * H, 1.0f);
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) v[(size_t)y * W + x] = ((x * 7 + y * 13) % 11) / 10.0f;
    std::vector<float> s = v;
    toon::smoothWeighted(s, a, W, H, 0.0f, false);
    CHECK(s == v);
    // Uniform opacity: a plain Gaussian (the variation shrinks, the mean is kept).
    s = v;
    toon::smoothWeighted(s, a, W, H, 2.0f, true);
    double m0 = 0, m1 = 0, var0 = 0, var1 = 0;
    for (size_t i = 0; i < v.size(); ++i) { m0 += v[i]; m1 += s[i]; }
    m0 /= v.size();
    m1 /= v.size();
    for (size_t i = 0; i < v.size(); ++i) { var0 += (v[i] - m0) * (v[i] - m0); var1 += (s[i] - m1) * (s[i] - m1); }
    CHECK(m1 == doctest::Approx(m0).epsilon(1e-3));
    CHECK(var1 < var0 * 0.2);
    // No bleeding: pixels with a = 0 keep their value, and a constant region weighted by a stays constant.
    std::vector<float> c((size_t)W * H), wa((size_t)W * H, 0.0f);
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) {
            const bool in = x < W / 2;
            c[(size_t)y * W + x] = in ? 0.7f : 0.1f;
            wa[(size_t)y * W + x] = in ? 1.0f : 0.0f;
        }
    toon::smoothWeighted(c, wa, W, H, 3.0f, false);
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) CHECK(c[(size_t)y * W + x] == doctest::Approx(x < W / 2 ? 0.7f : 0.1f).epsilon(1e-4));
}

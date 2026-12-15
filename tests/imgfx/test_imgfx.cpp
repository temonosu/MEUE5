// Tests for the image filter and time nodes (src/nodes/imgfx). Spec: docs/spec/07-nodes-image.md §B2.
#include "test_util.h"

#include "core/parallel.h"

#include <cmath>
#include <map>
#include <set>

using namespace vfxtest;

namespace {

// Pixel generator used as test input.
Node& pix(TestGraph& t, int w, int h, const std::string& code) { return t.add("img.wrangle", {{"width", w}, {"height", h}, {"code", code}}); }
Node& noise(TestGraph& t, int size, double scale = 8, json offset = json::array({0, 0, 0})) {
    return t.add("img.noise", {{"width", size}, {"height", size}, {"scale", scale}, {"offset", offset}});
}
Node& filter(TestGraph& t, const std::string& type, Node& in, std::initializer_list<std::pair<std::string, json>> params = {}) {
    Node& n = t.add(type, params);
    t.link(in, n);
    return n;
}
float maxDiff(const Image& a, const Image& b, int channels = 4) {
    REQUIRE(a.width == b.width);
    REQUIRE(a.height == b.height);
    float m = 0;
    for (size_t i = 0; i < a.pixelCount(); ++i)
        for (int c = 0; c < channels; ++c) m = std::max(m, std::abs(a.data[i * 4 + c] - b.data[i * 4 + c]));
    return m;
}
double sumR(const Image& img) {
    double s = 0;
    for (size_t i = 0; i < img.pixelCount(); ++i) s += img.data[i * 4];
    return s;
}
float stddevR(const Image& img) {
    const double m = sumR(img) / (double)img.pixelCount();
    double v = 0;
    for (size_t i = 0; i < img.pixelCount(); ++i) v += (img.data[i * 4] - m) * (img.data[i * 4] - m);
    return (float)std::sqrt(v / (double)img.pixelCount());
}
int countAbove(const Image& img, float thr) {
    int n = 0;
    for (size_t i = 0; i < img.pixelCount(); ++i) n += img.data[i * 4] > thr;
    return n;
}
const char* kImpulse = "@C = set(vec3(1 - step(0.5, abs(@x - 16) + abs(@y - 16))), 1);"; // 1 at (16,16)
const char* kCircle = "@C = set(vec3(1 - step(16, length(@uv - 0.5) * 64)), 1);";      // radius 16 px, 64x64

} // namespace

TEST_CASE("REQ-IMG-040: img.blur is a normalised, symmetric, tile-safe Gaussian") {
    TestGraph t;
    Node& imp = pix(t, 33, 33, kImpulse);
    Node& b = filter(t, "img.blur", imp, {{"radius", 4}});
    auto out = t.image(b);
    CHECK(out->width == 33);
    CHECK(sumR(*out) == doctest::Approx(1.0).epsilon(1e-4));
    const float c = out->at(16, 16).x;
    CHECK(c == out->stats().max.x);
    CHECK(out->at(19, 16).x == doctest::Approx(out->at(13, 16).x).epsilon(1e-5));
    CHECK(out->at(19, 16).x == doctest::Approx(out->at(16, 19).x).epsilon(1e-5));
    CHECK(out->at(18, 18).x == doctest::Approx(out->at(14, 14).x).epsilon(1e-5));
    CHECK(out->at(19, 16).x > 0.0f);
    CHECK(out->at(16, 16).w == doctest::Approx(1.0f)); // constant alpha stays 1
    // sigma = radius / 2: the impulse response is a Gaussian with that sigma
    CHECK(out->at(18, 16).x / c == doctest::Approx(std::exp(-0.5f)).epsilon(0.02));

    Node& n = noise(t, 64, 6);
    Node& bn = filter(t, "img.blur", n, {{"radius", 6}});
    auto in = t.image(n), bo = t.image(bn);
    CHECK(bo->stats().mean.x == doctest::Approx(in->stats().mean.x).epsilon(1e-4)); // mean preserved (repeat)
    CHECK(seamRatio(*bo) < 2.5f);                                                    // no seam on a tileable input
    CHECK(stddevR(*bo) < stddevR(*in));
    t.set(bn, "radius", 0);
    CHECK(maxDiff(*t.image(bn), *in) == 0.0f);
    // channels = r: G/B/A pass through
    t.set(b, "channels", "r");
    out = t.image(b);
    CHECK(out->at(16, 16).y == doctest::Approx(1.0f));
    CHECK(out->at(16, 16).x < 0.2f);
}

TEST_CASE("REQ-IMG-041: img.directionalblur spreads an impulse along the angle") {
    TestGraph t;
    Node& imp = pix(t, 33, 33, kImpulse);
    Node& d = filter(t, "img.directionalblur", imp, {{"angle", 0}, {"distance", 8}, {"samples", 9}});
    auto out = t.image(d);
    for (int x = 12; x <= 20; ++x) CHECK(out->at(x, 16).x == doctest::Approx(1.0f / 9));
    CHECK(out->at(10, 16).x == 0.0f);
    CHECK(out->at(16, 14).x == 0.0f);
    CHECK(sumR(*out) == doctest::Approx(1.0).epsilon(1e-4));
    t.set(d, "angle", 90);
    out = t.image(d);
    CHECK(out->at(16, 13).x == doctest::Approx(1.0f / 9).epsilon(1e-3));
    CHECK(out->at(13, 16).x == doctest::Approx(0.0f).epsilon(1e-6));
    t.set(d, "angle", 45); // counter-clockwise on screen: towards upper right / lower left
    out = t.image(d);
    CHECK(out->at(18, 14).x > 0.05f);
    CHECK(out->at(14, 18).x > 0.05f);
    CHECK(out->at(18, 18).x == doctest::Approx(0.0f).epsilon(1e-6));
    CHECK(out->at(14, 14).x == doctest::Approx(0.0f).epsilon(1e-6));
}

TEST_CASE("REQ-IMG-042: img.radialblur keeps the centre and radial symmetry") {
    TestGraph t;
    Node& rings = pix(t, 65, 65, "@C = set(vec3(0.5 + 0.5 * sin(length(@uv - 0.5) * 60)), 1);");
    Node& r = filter(t, "img.radialblur", rings, {{"strength", 0.3}});
    auto in = t.image(rings), out = t.image(r);
    CHECK(out->at(32, 32).x == doctest::Approx(in->at(32, 32).x).epsilon(1e-5));
    CHECK(out->at(44, 32).x == doctest::Approx(out->at(20, 32).x).epsilon(1e-4));
    CHECK(out->at(44, 32).x == doctest::Approx(out->at(32, 44).x).epsilon(1e-4));
    CHECK(out->at(41, 41).x == doctest::Approx(out->at(23, 23).x).epsilon(1e-4));
    CHECK(maxDiff(*out, *in, 1) > 0.05f); // the rings get smeared
    t.set(r, "mode", "spin");
    out = t.image(r);
    CHECK(out->at(32, 32).x == doctest::Approx(in->at(32, 32).x).epsilon(1e-5));
    // Spinning a radially symmetric image changes it only by resampling error.
    double err = 0;
    for (int y = 16; y < 49; ++y)
        for (int x = 16; x < 49; ++x) err += std::abs(out->at(x, y).x - in->at(x, y).x);
    CHECK(err / (33 * 33) < 0.03);
}


TEST_CASE("REQ-IMG-042: img.radialblur wrap only controls edge sampling; the result is not tileable") {
    TestGraph t;
    Node& n = noise(t, 64, 4); // tileable input
    CHECK(seamRatio(*t.image(n)) < 2.5f);
    Node& r = filter(t, "img.radialblur", n, {{"strength", 0.5}, {"wrap", "repeat"}});
    for (const char* mode : {"zoom", "spin"}) {
        CAPTURE(mode);
        t.set(r, "mode", mode);
        // The blur direction on opposite edges is not the same, so a seam appears although the input tiles
        // (measured: about 8 for zoom, 4.7 for spin; the input is below 2.5).
        CHECK(seamRatio(*t.image(r)) > 3.5f);
    }
    // wrap still decides what is read outside the image.
    t.set(r, "mode", "zoom");
    t.set(r, "center", json::array({0.0, 0.5})); // spin / zoom about a point on the left edge reads beyond it
    t.set(r, "strength", -0.5);
    auto rep = t.image(r);
    t.set(r, "wrap", "black");
    CHECK(maxDiff(*t.image(r), *rep) > 0.01f);
    const NodeTypeDef* d = NodeRegistry::instance().find("img.radialblur");
    CHECK(d->description.find("not tileable") != std::string::npos);
    CHECK(d->findParam("wrap")->help.find("does not make the result tileable") != std::string::npos);
}

TEST_CASE("REQ-IMG-043: img.warp is identity for a uniform map and translates with a constant vector") {
    TestGraph t;
    Node& src = pix(t, 64, 16, "@C = set(frac(@uv.x * 3), @uv.y, 0, 1);");
    Node& flat = t.add("img.constant", {{"width", 64}, {"height", 16}, {"color", json::array({0.3, 0.3, 0.3, 1})}});
    Node& w = t.add("img.warp", {{"strength", 0.25}});
    t.link(src, w, 0);
    t.link(flat, w, 1);
    auto in = t.image(src);
    CHECK(maxDiff(*t.image(w), *in) < 1e-6f);
    Node& vec = t.add("img.constant", {{"width", 8}, {"height", 8}, {"color", json::array({1, 0.5, 0, 1})}}); // v = (1, 0)
    t.link(vec, w, 1);
    t.set(w, "mode", "vector");
    auto out = t.image(w);
    for (int x = 0; x < 64; x += 5) CHECK(out->at(x, 3).x == doctest::Approx(in->at((x + 16) % 64, 3).x).epsilon(1e-4));
    // Gradient mode: offset follows the brightness gradient of the map.
    Node& ramp = pix(t, 64, 16, "@C = set(vec3(@uv.x), 1);");
    t.link(ramp, w, 1);
    t.set(w, "mode", "gradient");
    t.set(w, "wrap", "clamp");
    t.set(w, "strength", 0.125); // gradient 1 per UV -> 8 px
    out = t.image(w);
    CHECK(out->at(20, 3).x == doctest::Approx(in->at(28, 3).x).epsilon(1e-3));
}

TEST_CASE("REQ-IMG-044: img.noisewarp distorts seamlessly and keeps the mean") {
    TestGraph t;
    Node& n = noise(t, 64, 4);
    Node& w = filter(t, "img.noisewarp", n, {{"strength", 0}});
    auto in = t.image(n);
    CHECK(maxDiff(*t.image(w), *in) == 0.0f);
    t.set(w, "strength", 0.05);
    auto out = t.image(w);
    CHECK(maxDiff(*out, *in) > 0.05f);
    CHECK(seamRatio(*out) < 2.5f);
    CHECK(out->stats().mean.x == doctest::Approx(in->stats().mean.x).epsilon(0.05));
    t.set(w, "offset", json::array({0, 0, "=$F * 0.1"})); // animated evolution
    CHECK(maxDiff(*t.image(w, 3), *t.image(w, 0)) > 0.01f);
    CHECK(t.eval.isTimeDependent(w.id));
}

TEST_CASE("REQ-IMG-045: img.slopeblur follows the slope map") {
    TestGraph t;
    Node& n = noise(t, 48, 4);
    Node& flat = t.add("img.constant", {{"width", 48}, {"height", 48}, {"color", json::array({0.5, 0.5, 0.5, 1})}});
    Node& slope = noise(t, 48, 3, json::array({0.3, 0.1, 2}));
    Node& s = t.add("img.slopeblur", {{"intensity", 6}});
    t.link(n, s, 0);
    t.link(flat, s, 1);
    auto in = t.image(n);
    CHECK(maxDiff(*t.image(s), *in) < 1e-6f); // uniform slope: unchanged
    t.link(slope, s, 1);
    CHECK(maxDiff(*t.image(s), *in) > 0.02f);
    t.set(s, "mode", "min");
    auto lo = t.image(s);
    t.set(s, "mode", "max");
    auto hi = t.image(s);
    bool minOk = true, maxOk = true;
    for (size_t i = 0; i < in->pixelCount(); ++i) {
        minOk &= lo->data[i * 4] <= in->data[i * 4] + 1e-6f;
        maxOk &= hi->data[i * 4] >= in->data[i * 4] - 1e-6f;
    }
    CHECK(minOk);
    CHECK(maxOk);
    CHECK(lo->stats().mean.x < in->stats().mean.x);
}

TEST_CASE("REQ-IMG-046: img.polar maps stripes to rings and rays and round-trips") {
    TestGraph t;
    Node& hs = pix(t, 64, 64, "@C = set(vec3(step(0.5, frac(@uv.y * 4))), 1);"); // horizontal stripes
    Node& p = filter(t, "img.polar", hs);
    auto out = t.image(p);
    // Depends only on the radius: the 4 symmetric pixels at the same radius agree.
    for (int r = 3; r < 30; r += 3) {
        CAPTURE(r);
        const float a = out->at(32 + r, 32).x;
        CHECK(out->at(31 - r, 32).x == doctest::Approx(a).epsilon(1e-4));
        CHECK(out->at(32, 31 - r).x == doctest::Approx(a).epsilon(1e-4));
    }
    CHECK(out->stats().max.x - out->stats().min.x > 0.9f);
    Node& vs = pix(t, 64, 64, "@C = set(vec3(step(0.5, frac(@uv.x * 4))), 1);"); // vertical stripes -> rays
    t.link(vs, p);
    out = t.image(p);
    for (int k = 2; k < 12; ++k) { // along the ray at ~20 degrees from +x, the value is constant
        const float fx = 32 + k * 2 * std::cos(0.35f), fy = 32 + k * 2 * std::sin(0.35f);
        CHECK(out->at((int)fx, (int)fy).x == doctest::Approx(out->at(36, 33).x));
    }
    // Round trip rect -> polar -> rect of a smooth image.
    Node& smooth = pix(t, 64, 64, "@C = set(vec3(0.5 + 0.25 * sin(@uv.x * 6.2831853) + 0.25 * @uv.y), 1);");
    Node& back = t.add("img.polar", {{"mode", "polar_to_rect"}});
    t.link(smooth, p);
    t.link(p, back);
    auto orig = t.image(smooth), rt = t.image(back);
    double err = 0;
    int cnt = 0;
    for (int y = 16; y < 58; ++y)
        for (int x = 0; x < 64; ++x, ++cnt) err += std::abs(rt->at(x, y).x - orig->at(x, y).x);
    CHECK(err / cnt < 0.03);
}

TEST_CASE("REQ-IMG-047: img.swirl rotates inside the radius only") {
    TestGraph t;
    Node& n = noise(t, 65, 6);
    Node& s = filter(t, "img.swirl", n, {{"radius", 0.25}, {"angle", 180}});
    auto in = t.image(n), out = t.image(s);
    CHECK(out->at(32, 32).x == doctest::Approx(in->at(32, 32).x).epsilon(1e-5));
    CHECK(out->at(32 + 20, 32).x == in->at(32 + 20, 32).x);
    CHECK(out->at(2, 60).x == in->at(2, 60).x);
    CHECK(out->at(5, 5).x == in->at(5, 5).x);
    float inside = 0;
    for (int y = 24; y < 41; ++y)
        for (int x = 24; x < 41; ++x) inside = std::max(inside, std::abs(out->at(x, y).x - in->at(x, y).x));
    CHECK(inside > 0.05f);
}

TEST_CASE("REQ-IMG-048: img.normalmap produces unit DirectX/OpenGL normals") {
    TestGraph t;
    Node& flat = t.add("img.constant", {{"width", 16}, {"height", 16}, {"color", json::array({0.4, 0.4, 0.4, 1})}});
    Node& nm = filter(t, "img.normalmap", flat);
    auto out = t.image(nm);
    CHECK(out->at(5, 5).x == doctest::Approx(0.5f));
    CHECK(out->at(5, 5).y == doctest::Approx(0.5f));
    CHECK(out->at(5, 5).z == doctest::Approx(1.0f));
    Node& rampX = pix(t, 32, 32, "@C = set(vec3(@uv.x), 1);"); // rises to the right
    t.link(rampX, nm);
    t.set(nm, "wrap", "clamp");
    out = t.image(nm);
    CHECK(out->at(16, 16).x < 0.5f);
    CHECK(out->at(16, 16).y == doctest::Approx(0.5f));
    Node& rampY = pix(t, 32, 32, "@C = set(vec3(@uv.y), 1);"); // rises towards the bottom
    t.link(rampY, nm);
    auto dx = t.image(nm);
    t.set(nm, "format", "opengl");
    auto gl = t.image(nm);
    CHECK(dx->at(16, 16).y < 0.5f);
    CHECK(dx->at(16, 16).y + gl->at(16, 16).y == doctest::Approx(1.0f)); // green flipped
    CHECK(dx->at(16, 16).x == doctest::Approx(gl->at(16, 16).x));
    // Unit length everywhere on a noisy height map, alpha source too.
    Node& n = noise(t, 32, 4);
    t.link(n, nm);
    t.set(nm, "strength", 20);
    out = t.image(nm);
    for (size_t i = 0; i < out->pixelCount(); i += 7) {
        const Vec3 v(out->data[i * 4] * 2 - 1, out->data[i * 4 + 1] * 2 - 1, out->data[i * 4 + 2] * 2 - 1);
        CHECK(length(v) == doctest::Approx(1.0f).epsilon(1e-4));
    }
    t.set(nm, "height_in_alpha", true); // noise alpha is 1: flat
    CHECK(t.image(nm)->at(3, 3).z == doctest::Approx(1.0f));
}

TEST_CASE("REQ-IMG-044: img.noisewarp stays finite for extreme offsets") {
    TestGraph t;
    Node& n = noise(t, 32, 4);
    Node& w = filter(t, "img.noisewarp", n, {{"scale", 1024}, {"octaves", 12}, {"offset", json::array({1000, -1000, 1e8})}});
    for (float v : t.image(w)->data) REQUIRE(std::isfinite(v));
    t.set(w, "offset", json::array({1e30, 0, 0})); // beyond the noise lattice: a clear error instead of NaN
    CHECK(t.cookError(w).find("offset is too large") != std::string::npos);
    t.set(w, "offset", json::array({0, 0, 1e30}));
    CHECK(t.cookError(w).find("offset is too large") != std::string::npos);
    t.set(w, "offset", json::array({0, 0, 0}));
    CHECK(t.cookError(w).empty());
}

TEST_CASE("REQ-IMG-049: img.flowmap noise mode is divergence-free, tileable and seeded") {
    TestGraph t;
    // rms of the divergence and of the curl (central differences on the wrapped grid, per UV unit).
    auto divCurl = [](const Image& img) {
        const int W = img.width, H = img.height;
        auto vx = [&](int x, int y) { return img.at((x + W) % W, (y + H) % H).x * 2 - 1; };
        auto vy = [&](int x, int y) { return img.at((x + W) % W, (y + H) % H).y * 2 - 1; };
        double div = 0, curl = 0;
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x) {
                const double dxx = (vx(x + 1, y) - vx(x - 1, y)) * 0.5 * W, dyx = (vx(x, y + 1) - vx(x, y - 1)) * 0.5 * H;
                const double dxy = (vy(x + 1, y) - vy(x - 1, y)) * 0.5 * W, dyy = (vy(x, y + 1) - vy(x, y - 1)) * 0.5 * H;
                div += (dxx + dyy) * (dxx + dyy);
                curl += (dxy - dyx) * (dxy - dyx);
            }
        return std::pair<double, double>(std::sqrt(div / (W * H)), std::sqrt(curl / (W * H)));
    };
    Node& f = t.add("img.flowmap", {{"width", 64}, {"height", 64}, {"mode", "noise"}, {"scale", 3}, {"seed", 3}});
    auto a = t.image(f);
    auto [div, curl] = divCurl(*a);
    CHECK(curl > 1.0);          // it swirls
    CHECK(div < 0.01 * curl);   // and has no sources or sinks (the old 3D-slice version had div ~ 0.3 curl)
    CHECK(seamRatio(*a) < 3.0f);
    float maxLen = 0;
    for (int y = 0; y < 64; ++y)
        for (int x = 0; x < 64; ++x) maxLen = std::max(maxLen, length(Vec2(a->at(x, y).x * 2 - 1, a->at(x, y).y * 2 - 1)));
    CHECK(maxLen == doctest::Approx(1.0f).epsilon(1e-4)); // strength = the longest vector
    CHECK(a->stats().min.z == 0.0f);
    CHECK(a->stats().max.z == 0.0f);
    // Non-square image, lower strength and a blur keep the property.
    t.set(f, "height", 32);
    t.set(f, "strength", 0.5);
    t.set(f, "blur", 2);
    auto b = t.image(f);
    std::tie(div, curl) = divCurl(*b);
    CHECK(curl > 0.1);
    CHECK(div < 0.01 * curl);
    CHECK(seamRatio(*b) < 3.0f);
    // seed and scale change the pattern; the same seed repeats it.
    t.set(f, "height", 64);
    t.set(f, "strength", 1);
    t.set(f, "blur", 0);
    CHECK(maxDiff(*t.image(f), *a) == 0.0f);
    t.set(f, "seed", 4);
    CHECK(maxDiff(*t.image(f), *a) > 0.1f);
    t.set(f, "seed", 3);
    t.set(f, "scale", 6);
    auto c = t.image(f);
    CHECK(maxDiff(*c, *a) > 0.1f);
    CHECK(divCurl(*c).second > 1.15 * divCurl(*a).second); // more cells -> tighter swirls
}

TEST_CASE("REQ-IMG-049: img.flowmap generates direction, radial, vortex and noise flow") {
    TestGraph t;
    auto dec = [](const Image& img, int x, int y) { return Vec2(img.at(x, y).x * 2 - 1, img.at(x, y).y * 2 - 1); };
    Node& f = t.add("img.flowmap", {{"width", 32}, {"height", 32}, {"mode", "direction"}, {"direction", json::array({0.5, -0.25})}});
    auto out = t.image(f);
    CHECK(out->width == 32);
    CHECK(out->stats().min.x == doctest::Approx(0.75f));
    CHECK(out->stats().max.x == doctest::Approx(0.75f));
    CHECK(out->at(7, 9).y == doctest::Approx(0.375f));
    t.set(f, "blur", 4); // blurring a constant field changes nothing
    CHECK(t.image(f)->at(0, 31).x == doctest::Approx(0.75f));
    t.set(f, "blur", 0);
    t.set(f, "mode", "radial");
    out = t.image(f);
    CHECK(dec(*out, 28, 16).x > 0.9f);  // right of the centre: +x
    CHECK(dec(*out, 16, 28).y > 0.9f);  // below the centre: +y (down)
    CHECK(dec(*out, 3, 15).x < -0.9f);  // left: -x
    t.set(f, "mode", "vortex");
    out = t.image(f);
    for (int y = 0; y < 32; y += 3)
        for (int x = 0; x < 32; x += 3) {
            const Vec2 d((x + 0.5f) / 32 - 0.5f, (y + 0.5f) / 32 - 0.5f);
            CHECK(std::abs(dot(normalize(d), dec(*out, x, y))) < 0.02f); // perpendicular to the radius
        }
    t.set(f, "mode", "noise");
    out = t.image(f);
    float maxLen = 0;
    for (int y = 0; y < 32; ++y)
        for (int x = 0; x < 32; ++x) maxLen = std::max(maxLen, length(dec(*out, x, y)));
    CHECK(maxLen <= 1.0f + 1e-5f);
    CHECK(maxLen > 0.9f);
    CHECK(seamRatio(*out) < 3.0f);
    // Height modes: gradient and its perpendicular; need an input.
    t.set(f, "mode", "from_height");
    CHECK(t.cookError(f).find("height") != std::string::npos);
    Node& h = noise(t, 32, 3);
    t.link(h, f);
    t.set(f, "strength", 0.3);
    auto grad = t.image(f);
    t.set(f, "mode", "curl_from_height");
    auto curl = t.image(f);
    float maxDot = 0, maxL = 0;
    for (int y = 0; y < 32; ++y)
        for (int x = 0; x < 32; ++x) {
            maxDot = std::max(maxDot, std::abs(dot(dec(*grad, x, y), dec(*curl, x, y))));
            maxL = std::max({maxL, length(dec(*grad, x, y)), length(dec(*curl, x, y))});
        }
    CHECK(maxDot < 1e-4f);
    CHECK(maxL <= 1.0f + 1e-5f);
    CHECK(maxL > 0.05f);
}

TEST_CASE("REQ-IMG-050: img.sdf is an exact signed distance field") {
    TestGraph t;
    Node& c = pix(t, 64, 64, kCircle);
    Node& s = filter(t, "img.sdf", c, {{"spread", 32}});
    auto out = t.image(s);
    float worst = 0;
    for (int y = 0; y < 64; ++y)
        for (int x = 0; x < 64; ++x) {
            const float r = std::hypot(x + 0.5f - 32, y + 0.5f - 32);
            const float expect = saturate(0.5f + (16 - r) / 64.0f);
            worst = std::max(worst, std::abs(out->at(x, y).x - expect));
        }
    CHECK(worst <= 1.0f / 64.0f); // <= 1 px
    CHECK(out->at(32, 32).x > out->at(40, 32).x); // increases towards the centre
    CHECK(out->at(48, 32).x == doctest::Approx(0.5f).epsilon(0.02)); // the boundary is ~0.5
    // Monotonic decrease along a radius.
    for (int x = 33; x < 63; ++x) CHECK(out->at(x, 32).x <= out->at(x - 1, 32).x);
    // repeat: an off-edge circle wraps around; distances are periodic.
    Node& edge = pix(t, 32, 32, "@C = set(vec3(1 - step(4, length(@uv) * 32)), 1);"); // quarter disc at the corner
    t.link(edge, s);
    t.set(s, "wrap", "repeat");
    t.set(s, "spread", 8);
    out = t.image(s);
    // The opposite corner is sqrt(2) px from pixel (0,0) across the wrapped border.
    CHECK(out->at(31, 31).x == doctest::Approx(0.5f - (std::sqrt(2.0f) - 0.5f) / 16).epsilon(1e-4));
    CHECK(out->at(0, 31).x == doctest::Approx(out->at(31, 0).x));
    t.set(s, "wrap", "clamp");
    CHECK(t.image(s)->at(31, 31).x == 0.0f);
}

TEST_CASE("REQ-IMG-051: img.erode shrinks and grows a disc by the radius") {
    TestGraph t;
    Node& c = pix(t, 64, 64, kCircle);
    Node& e = filter(t, "img.erode", c, {{"radius", 3}});
    const float pi = 3.14159265f;
    const int a0 = countAbove(*t.image(c), 0.5f);
    const int ae = countAbove(*t.image(e), 0.5f);
    t.set(e, "mode", "dilate");
    const int ad = countAbove(*t.image(e), 0.5f);
    CHECK((float)a0 == doctest::Approx(pi * 16 * 16).epsilon(0.05));
    CHECK((float)ae == doctest::Approx(pi * 13 * 13).epsilon(0.08));
    CHECK((float)ad == doctest::Approx(pi * 19 * 19).epsilon(0.08));
    auto dil = t.image(e);
    CHECK(dil->at(32 + 17, 32).x == 1.0f);
    CHECK(dil->at(32 + 20, 32).x == 0.0f);
    t.set(e, "radius", 0);
    CHECK(maxDiff(*t.image(e), *t.image(c)) == 0.0f);
}

TEST_CASE("REQ-IMG-052: img.edge is zero on flat images and lines a step") {
    TestGraph t;
    Node& flat = t.add("img.constant", {{"width", 16}, {"height", 16}, {"color", json::array({0.7, 0.2, 0.1, 1})}});
    Node& e = filter(t, "img.edge", flat);
    CHECK(t.image(e)->stats().max.x == doctest::Approx(0.0f).epsilon(1e-6));
    Node& step = pix(t, 32, 16, "@C = set(vec3(step(0.5, @uv.x)), 1);");
    t.link(step, e);
    t.set(e, "wrap", "clamp");
    auto out = t.image(e);
    for (int y = 0; y < 16; ++y) {
        CHECK(out->at(15, y).x == doctest::Approx(1.0f));
        CHECK(out->at(16, y).x == doctest::Approx(1.0f));
        CHECK(out->at(5, y).x == 0.0f);
        CHECK(out->at(25, y).x == 0.0f);
    }
    t.set(e, "strength", 0.5);
    CHECK(t.image(e)->at(15, 3).x == doctest::Approx(0.5f));
}

TEST_CASE("REQ-IMG-053: img.glow only adds light") {
    TestGraph t;
    Node& n = noise(t, 48, 4);
    Node& g = filter(t, "img.glow", n, {{"threshold", 0.5}, {"radius", 6}});
    auto in = t.image(n), out = t.image(g);
    bool geq = true;
    for (size_t i = 0; i < in->pixelCount() * 4; ++i) geq &= out->data[i] >= in->data[i] - 1e-6f;
    CHECK(geq);
    CHECK(out->stats().mean.x > in->stats().mean.x + 0.01f);
    CHECK(out->stats().mean.w == doctest::Approx(1.0f)); // alpha untouched
    t.set(g, "tint", json::array({1, 0, 0, 1}));
    out = t.image(g);
    CHECK(maxDiff(*out, *in) > 0.01f);
    CHECK(out->stats().mean.y == doctest::Approx(in->stats().mean.y)); // tinted red only
    t.set(g, "intensity", 0);
    CHECK(maxDiff(*t.image(g), *in) == 0.0f);
}

TEST_CASE("REQ-IMG-054: img.sharpen boosts detail and leaves flat images alone") {
    TestGraph t;
    Node& n = noise(t, 48, 8);
    Node& s = filter(t, "img.sharpen", n, {{"amount", 1}});
    auto in = t.image(n), out = t.image(s);
    CHECK(stddevR(*out) > stddevR(*in) * 1.05f);
    CHECK(out->stats().mean.x == doctest::Approx(in->stats().mean.x).epsilon(1e-3));
    t.set(s, "amount", 0);
    CHECK(maxDiff(*t.image(s), *in) == 0.0f);
    Node& flat = t.add("img.constant", {{"width", 16}, {"height", 16}, {"color", json::array({0.3, 0.6, 0.9, 1})}});
    t.link(flat, s);
    t.set(s, "amount", 2);
    CHECK(maxDiff(*t.image(s), *t.image(flat)) < 1e-5f);
}

TEST_CASE("REQ-IMG-055: img.edgepad fills transparent RGB with the nearest opaque colour") {
    TestGraph t;
    Node& src = pix(t, 32, 8, "float l = 1 - step(8, @x); float r = step(24, @x); @C = set(l, r, 0, l + r);");
    Node& p = filter(t, "img.edgepad", src, {{"pixels", 100}});
    auto in = t.image(src), out = t.image(p);
    CHECK(out->at(10, 3).x == 1.0f);
    CHECK(out->at(10, 3).y == 0.0f);
    CHECK(out->at(21, 3).y == 1.0f);
    CHECK(out->at(21, 3).x == 0.0f);
    for (size_t i = 0; i < in->pixelCount(); ++i) {
        CHECK(out->data[i * 4 + 3] == in->data[i * 4 + 3]); // alpha unchanged
        if (in->data[i * 4 + 3] > 0.5f)
            for (int c = 0; c < 3; ++c) CHECK(out->data[i * 4 + c] == in->data[i * 4 + c]); // opaque unchanged
    }
    t.set(p, "pixels", 2);
    out = t.image(p);
    CHECK(out->at(9, 0).x == 1.0f);  // 2 px from the red block
    CHECK(out->at(10, 0).x == 0.0f); // 3 px: beyond the limit
}

TEST_CASE("REQ-IMG-056: img.flipbook lays frames out row-major from the top-left") {
    TestGraph t;
    Node& anim = pix(t, 8, 8, "@C = set($F / 16, @uv.x, 0, 1);");
    Node& fb = filter(t, "img.flipbook", anim, {{"columns", 4}, {"rows", 4}});
    auto out = t.image(fb);
    REQUIRE(out->width == 32);
    REQUIRE(out->height == 32);
    for (int i = 0; i < 16; ++i) {
        CAPTURE(i);
        const int ox = (i % 4) * 8, oy = (i / 4) * 8;
        CHECK(out->at(ox + 3, oy + 5).x == doctest::Approx(i / 16.0f));
        CHECK(out->at(ox + 7, oy).y == doctest::Approx(7.5f / 8));
    }
    CHECK(!t.eval.isTimeDependent(fb.id));
    CHECK(maxDiff(*t.image(fb, 7), *out) == 0.0f);
    t.set(fb, "frame_step", 2);
    t.set(fb, "cell_width", 4);
    t.set(fb, "cell_height", 4);
    out = t.image(fb);
    CHECK(out->width == 16);
    CHECK(out->at(4 * 3, 4).x == doctest::Approx(14 / 16.0f)); // cell 7 = frame 14
    t.set(fb, "frame_step", 1);
    t.set(fb, "loop_blend", 2);
    out = t.image(fb);
    // Cross-fade weights 1/3 and 2/3 towards the frames one loop earlier; the next step (3/3) is cell 0 itself.
    CHECK(out->at(12, 12).x == doctest::Approx((15 + (-1 - 15) * 2 / 3.0f) / 16.0f)); // last cell: 2/3 of frame -1
    CHECK(out->at(8, 12).x == doctest::Approx((14 + (-2 - 14) * 1 / 3.0f) / 16.0f));  // 1/3 of frame -2
    CHECK(out->at(4, 12).x == doctest::Approx(13 / 16.0f));                           // untouched
    CHECK(out->at(0, 0).x == doctest::Approx(0.0f));                                  // the first cell is never blended
    t.set(fb, "loop_blend", 1000); // limited to cells - 1: cell 1 is the first blended one, cell 0 stays frame 0
    out = t.image(fb);
    CHECK(out->at(0, 0).x == doctest::Approx(0.0f));
    CHECK(out->at(4, 0).x == doctest::Approx((1 + (-15 - 1) * 1 / 16.0f) / 16.0f));
    CHECK(out->at(12, 12).x == doctest::Approx((15 + (-1 - 15) * 15 / 16.0f) / 16.0f));
    t.set(fb, "loop_blend", 2);
    t.set(fb, "columns", 64);
    t.set(fb, "cell_width", 256);
    CHECK(t.cookError(fb).find("8192") != std::string::npos);
    // start_frame defaults to $FSTART.
    TestGraph t2;
    t2.graph.settings.frameStart = 3;
    Node& anim2 = pix(t2, 4, 4, "@C = set($F / 16, 0, 0, 1);");
    Node& fb2 = filter(t2, "img.flipbook", anim2, {{"columns", 2}, {"rows", 1}});
    CHECK(t2.image(fb2)->at(0, 0).x == doctest::Approx(3 / 16.0f));
}

TEST_CASE("REQ-IMG-057: img.subuv plays back cells with nearest, blend and loop") {
    TestGraph t;
    Node& anim = pix(t, 8, 8, "@C = set($F / 16, @uv.x, 0, 1);");
    Node& fb = filter(t, "img.flipbook", anim, {{"columns", 4}, {"rows", 4}});
    Node& s = filter(t, "img.subuv", fb, {{"columns", 4}, {"rows", 4}, {"mode", "nearest"}});
    auto out = t.image(s, 3); // frame defaults to $F
    REQUIRE(out->width == 8);
    CHECK(out->at(2, 2).x == doctest::Approx(3 / 16.0f));
    CHECK(out->at(5, 2).y == doctest::Approx(5.5f / 8));
    t.set(s, "frame", 5.7);
    CHECK(t.image(s)->at(1, 1).x == doctest::Approx(5 / 16.0f));
    t.set(s, "mode", "blend");
    t.set(s, "frame", 5.5);
    CHECK(t.image(s)->at(1, 1).x == doctest::Approx(5.5f / 16));
    t.set(s, "frame", 17);
    CHECK(t.image(s)->at(1, 1).x == doctest::Approx(1 / 16.0f)); // loops
    t.set(s, "frame", 15.5);
    CHECK(t.image(s)->at(1, 1).x == doctest::Approx(7.5f / 16)); // last cell blends into the first
    t.set(s, "loop", false);
    t.set(s, "frame", 20);
    CHECK(t.image(s)->at(1, 1).x == doctest::Approx(15 / 16.0f)); // holds the last cell
    // motion_vectors with a zero motion atlas equals blend; a constant MV shifts the sampling.
    t.set(s, "loop", true);
    t.set(s, "frame", 2.5);
    auto blended = t.image(s);
    Node& mv = t.add("img.constant", {{"width", 32}, {"height", 32}, {"color", json::array({0.5, 0.5, 0, 1})}});
    t.link(mv, s, 1);
    t.set(s, "mode", "motion_vectors");
    CHECK(maxDiff(*t.image(s), *blended) < 1e-6f);
    t.set(mv, "color", json::array({1, 0.5, 0, 1}));
    t.set(s, "mv_strength", 0.25);
    auto shifted = t.image(s);
    // G = cell u: frame i0 sampled at u - 0.125, frame i1 at u + 0.125 -> the mix keeps G but R is unchanged.
    CHECK(shifted->at(4, 4).x == doctest::Approx(2.5f / 16));
    CHECK(shifted->at(4, 4).y == doctest::Approx(blended->at(4, 4).y).epsilon(1e-4));
    CHECK(shifted->at(0, 4).y != doctest::Approx(blended->at(0, 4).y)); // the wrap seam moved
    t.set(s, "mode", "motion_vectors");
    t.graph.disconnect(s.id, 1);
    CHECK(t.cookError(s).find("motion") != std::string::npos);
}

TEST_CASE("REQ-IMG-058: img.accumulate bakes a threshold map and max/average/add") {
    TestGraph t;
    Node& wipe = pix(t, 32, 4, "@C = set(vec3(step(@uv.x, $F / 16.0)), 1);"); // left-to-right wipe over 16 frames
    Node& acc = filter(t, "img.accumulate", wipe, {{"start_frame", 0}, {"end_frame", 16}});
    auto out = t.image(acc);
    for (int x = 0; x < 32; ++x) {
        const float u = (x + 0.5f) / 32;
        CHECK(out->at(x, 2).x == doctest::Approx(std::ceil(16 * u) / 16));
        CHECK(std::abs(out->at(x, 2).x - u) <= 1.0f / 16 + 1e-6f); // linear gradient
        if (x > 0) CHECK(out->at(x, 2).x >= out->at(x - 1, 2).x);
    }
    CHECK(!t.eval.isTimeDependent(acc.id));
    CHECK(maxDiff(*t.image(acc, 9), *out) == 0.0f);
    t.set(acc, "invert", true);
    CHECK(t.image(acc)->at(31, 0).x == doctest::Approx(0.0f));
    t.set(acc, "invert", false);
    t.set(acc, "threshold", 2); // never reached -> 1
    CHECK(t.image(acc)->stats().min.x == 1.0f);
    t.set(acc, "mode", "max");
    CHECK(t.image(acc)->stats().min.x == 1.0f);
    t.set(acc, "mode", "average");
    out = t.image(acc);
    // pixel x = 8 (u = 0.265625) is on from frame 5 to 16: 12 of 17 frames
    CHECK(out->at(8, 0).x == doctest::Approx(12.0f / 17));
    CHECK(out->at(8, 0).w == doctest::Approx(1.0f));
    t.set(acc, "mode", "add");
    CHECK(t.image(acc)->at(8, 0).x == doctest::Approx(12.0f));
    // Defaults follow the project range ($FSTART..$FEND).
    Node& acc2 = filter(t, "img.accumulate", wipe, {{"mode", "max"}});
    t.graph.settings.frameEnd = 4;
    CHECK(t.image(acc2)->at(31, 0).x == 0.0f); // the wipe has not reached the right edge by frame 4
}

TEST_CASE("REQ-IMG-059: img.feedback decays, resets at start_frame and is deterministic") {
    TestGraph t;
    Node& pulse = pix(t, 4, 4, "@C = set(vec3(1 - step(0.5, abs($F - 2))), 1);"); // lit at frame 2 only
    Node& fb = filter(t, "img.feedback", pulse, {{"decay", 0.5}});
    CHECK(t.eval.isTimeDependent(fb.id));
    CHECK(t.image(fb, 1)->at(1, 1).x == 0.0f);
    CHECK(t.image(fb, 2)->at(1, 1).x == doctest::Approx(1.0f));
    CHECK(t.image(fb, 3)->at(1, 1).x == doctest::Approx(0.5f));
    CHECK(t.image(fb, 6)->at(1, 1).x == doctest::Approx(0.0625f));
    const float again = t.image(fb, 6)->at(2, 2).x;
    t.image(fb, 1); // rewind
    CHECK(t.image(fb, 6)->at(2, 2).x == again);
    t.set(fb, "start_frame", 3); // the pulse happens before the start: nothing to remember
    CHECK(t.image(fb, 5)->at(1, 1).x == 0.0f);
    t.set(fb, "start_frame", 0);
    t.set(fb, "mode", "add");
    Node& half = t.add("img.constant", {{"width", 4}, {"height", 4}, {"color", json::array({0.5, 0.5, 0.5, 1})}});
    t.link(half, fb);
    CHECK(t.image(fb, 2)->at(0, 0).x == doctest::Approx(0.875f)); // 0.5, 0.75, 0.875
    // Flow input carries the state: 1 px per frame to the right.
    Node& dot = pix(t, 16, 4, "@C = set(vec3((1 - step(0.5, abs($F - 2))) * (1 - step(0.5, abs(@x - 4)))), 1);");
    Node& flow = t.add("img.constant", {{"width", 16}, {"height", 4}, {"color", json::array({1, 0.5, 0, 1})}});
    Node& adv = t.add("img.feedback", {{"decay", 0.5}, {"flow_strength", 1.0 / 16}});
    t.link(dot, adv, 0);
    t.link(flow, adv, 1);
    auto f4 = t.image(adv, 4);
    CHECK(f4->at(6, 1).x == doctest::Approx(0.25f));
    CHECK(f4->at(4, 1).x == doctest::Approx(0.0f));
}

TEST_CASE("REQ-IMG-059: img.feedback refuses to replay more than 100000 frames from start_frame") {
    TestGraph t;
    Node& in = t.add("img.constant", {{"width", 2}, {"height", 2}});
    Node& fb = filter(t, "img.feedback", in, {{"start_frame", -1e9}});
    const std::string err = t.cookError(fb, 0); // used to step through a million frames (start clamped to -1e6)
    CHECK(err.find("frame range too long (max 100000 frames") != std::string::npos);
    CHECK(err.find("start_frame") != std::string::npos);
    t.set(fb, "start_frame", 0);
    CHECK(t.cookError(fb, 100001).find("too long") != std::string::npos);
    CHECK(t.cookError(fb, 2e9).find("too long") != std::string::npos);
    CHECK(t.cookError(fb, 40).empty());
    t.set(fb, "start_frame", 5e8); // before the start: the input passes through, nothing is replayed
    CHECK(t.cookError(fb, 0).empty());
    t.set(fb, "start_frame", 5e8);
    CHECK(t.cookError(fb, 5e8 + 3).empty());
}

TEST_CASE("REQ-IMG-060: img.opticalflow recovers a known translation") {
    TestGraph t;
    const double md = 0.1;
    auto meanFlowPx = [&](const Image& img) { // decoded mean flow in pixels
        const Image::Stats s = img.stats();
        return Vec2((s.mean.x - 0.5f) * 2 * (float)md * img.width, (s.mean.y - 0.5f) * 2 * (float)md * img.height);
    };
    Node& a = noise(t, 64, 8);
    Node& b = noise(t, 64, 8, json::array({-3.0 / 64, 0, 0})); // content moved 3 px to the right
    Node& of = t.add("img.opticalflow", {{"max_displacement", md}});
    t.link(a, of, 0);
    t.link(b, of, 1);
    Vec2 f = meanFlowPx(*t.image(of));
    CHECK(f.x == doctest::Approx(3.0f).epsilon(0.3));
    CHECK(std::abs(f.y) < 0.9f);
    Node& c = noise(t, 64, 8, json::array({0, -2.0 / 64, 0})); // moved 2 px down
    t.link(c, of, 1);
    f = meanFlowPx(*t.image(of));
    CHECK(f.y == doctest::Approx(2.0f).epsilon(0.3));
    CHECK(std::abs(f.x) < 0.6f);
    t.link(a, of, 1); // identical images: zero flow
    auto same = t.image(of);
    CHECK(same->stats().min.x == 0.5f);
    CHECK(same->stats().max.y == 0.5f);
}

TEST_CASE("REQ-IMG-061: img.motionvectors encodes per-cell motion of a flipbook") {
    TestGraph t;
    Node& n = noise(t, 32, 4, json::array({"=$F * -2 / 32", 0, 0})); // 2 px to the right per frame
    Node& fb = filter(t, "img.flipbook", n, {{"columns", 2}, {"rows", 2}});
    Node& mv = filter(t, "img.motionvectors", fb, {{"columns", 2}, {"rows", 2}, {"max_displacement", 0.1}});
    auto out = t.image(mv);
    REQUIRE(out->width == 64);
    auto cellMean = [&](const Image& img, int i) {
        Vec2 m(0, 0);
        const int ox = (i % 2) * 32, oy = (i / 2) * 32;
        for (int y = 0; y < 32; ++y)
            for (int x = 0; x < 32; ++x) m += Vec2(img.at(ox + x, oy + y).x, img.at(ox + x, oy + y).y);
        return m / 1024.0f;
    };
    for (int i = 0; i < 3; ++i) {
        CAPTURE(i);
        const Vec2 m = cellMean(*out, i);
        CHECK((m.x - 0.5f) * 2 * 0.1f * 32 == doctest::Approx(2.0f).epsilon(0.3)); // decoded: 2 px right
        CHECK(std::abs(m.y - 0.5f) < 0.05f);
    }
    CHECK(cellMean(*out, 3).x < 0.5f); // loop: the last cell jumps back to the first
    t.set(mv, "loop", false);
    const Vec2 last = cellMean(*t.image(mv), 3);
    CHECK(last.x == 0.5f);
    CHECK(last.y == 0.5f);
    t.set(n, "offset", json::array({0, 0, 0})); // static atlas: all 0.5
    auto still = t.image(mv);
    CHECK(still->stats().min.x == 0.5f);
    CHECK(still->stats().max.x == 0.5f);
    CHECK(still->stats().max.y == 0.5f);
}

TEST_CASE("REQ-NFR-004: imgfx nodes match the spec and document themselves") {
    // Parameter and port names from docs/spec/07-nodes-image.md §B2.
    const std::map<std::string, std::pair<std::vector<std::string>, std::vector<std::string>>> spec = {
        {"img.blur", {{"image"}, {"radius", "wrap", "channels"}}},
        {"img.directionalblur", {{"image"}, {"angle", "distance", "samples", "wrap"}}},
        {"img.radialblur", {{"image"}, {"mode", "center", "strength", "samples"}}},
        {"img.warp", {{"image", "map"}, {"mode", "strength", "wrap"}}},
        {"img.noisewarp", {{"image"}, {"strength", "scale", "octaves", "offset", "seed", "tileable"}}},
        {"img.slopeblur", {{"image", "slope"}, {"intensity", "samples", "mode"}}},
        {"img.polar", {{"image"}, {"mode", "center", "radius"}}},
        {"img.swirl", {{"image"}, {"angle", "radius", "center"}}},
        {"img.normalmap", {{"image"}, {"strength", "format", "wrap", "height_in_alpha"}}},
        {"img.flowmap", {{"image"}, {"mode", "width", "height", "strength", "direction", "center", "scale", "seed", "blur"}}},
        {"img.sdf", {{"image"}, {"threshold", "spread", "wrap"}}},
        {"img.erode", {{"image"}, {"mode", "radius", "wrap"}}},
        {"img.edge", {{"image"}, {"strength", "wrap"}}},
        {"img.glow", {{"image"}, {"threshold", "radius", "intensity", "tint"}}},
        {"img.sharpen", {{"image"}, {"amount", "radius"}}},
        {"img.edgepad", {{"image"}, {"pixels", "alpha_threshold"}}},
        {"img.flipbook", {{"image"}, {"columns", "rows", "start_frame", "frame_step", "cell_width", "cell_height", "loop_blend"}}},
        {"img.subuv", {{"atlas", "mv"}, {"columns", "rows", "frame", "mode", "mv_strength", "loop"}}},
        {"img.accumulate", {{"image"}, {"mode", "start_frame", "end_frame", "threshold", "invert"}}},
        {"img.feedback", {{"image", "flow"}, {"decay", "mode", "flow_strength", "start_frame"}}},
        {"img.opticalflow", {{"a", "b"}, {"levels", "iterations", "smoothness", "max_displacement"}}},
        {"img.motionvectors", {{"atlas"}, {"columns", "rows", "loop", "max_displacement", "levels", "iterations", "smoothness"}}},
    };
    for (const auto& [name, io] : spec) {
        CAPTURE(name);
        const NodeTypeDef* d = NodeRegistry::instance().find(name);
        REQUIRE(d != nullptr);
        CHECK(d->inputs.size() == io.first.size());
        for (size_t i = 0; i < io.first.size() && i < d->inputs.size(); ++i) CHECK(d->inputs[i].name == io.first[i]);
        for (const std::string& p : io.second) CHECK_MESSAGE(d->findParam(p) != nullptr, "missing parameter " << p);
        for (const ParamDef& p : d->params) {
            CAPTURE(p.name);
            CHECK(!p.help.empty());
        }
        CHECK(d->category.rfind("Image/", 0) == 0);
    }
    // Spec defaults that matter for recipes.
    auto def = [](const char* node, const char* param) { return NodeRegistry::instance().find(node)->findParam(param); };
    CHECK(def("img.blur", "channels")->defString == "rgba");
    CHECK(def("img.blur", "wrap")->defString == "repeat");
    CHECK(def("img.flowmap", "mode")->defString == "vortex");
    CHECK(def("img.sdf", "wrap")->defString == "clamp");
    CHECK(def("img.subuv", "mode")->defString == "blend");
    CHECK(def("img.subuv", "frame")->defExpr == "$F");
    CHECK(def("img.flipbook", "start_frame")->defExpr == "$FSTART");
    CHECK(def("img.accumulate", "end_frame")->defExpr == "$FEND");
    CHECK(def("img.accumulate", "mode")->defString == "threshold_time");
    CHECK(NodeRegistry::instance().find("img.flipbook")->time == TimeBehavior::Independent);
    CHECK(NodeRegistry::instance().find("img.accumulate")->time == TimeBehavior::Independent);
    CHECK(NodeRegistry::instance().find("img.feedback")->time == TimeBehavior::Dependent);
    checkNodeMetadata("img.");
}

TEST_CASE("REQ-NFR-004: imgfx results do not depend on the thread count and survive extreme parameters") {
    TestGraph t;
    Node& n = noise(t, 48, 5);
    Node& n2 = noise(t, 48, 5, json::array({0.03, 0.02, 0}));
    Node& blur = filter(t, "img.blur", n, {{"radius", 5}});
    Node& er = filter(t, "img.erode", n, {{"radius", 4}});
    Node& sdf = filter(t, "img.sdf", n, {{"wrap", "repeat"}});
    Node& of = t.add("img.opticalflow");
    t.link(n, of, 0);
    t.link(n2, of, 1);
    std::vector<Node*> nodes = {&blur, &er, &sdf, &of};
    std::vector<ImagePtr> multi;
    for (Node* x : nodes) multi.push_back(t.image(*x));
    setParallelThreadLimit(1);
    TestGraph t1; // fresh caches
    Node& m = noise(t1, 48, 5);
    Node& m2 = noise(t1, 48, 5, json::array({0.03, 0.02, 0}));
    std::vector<ImagePtr> single = {t1.image(filter(t1, "img.blur", m, {{"radius", 5}})), t1.image(filter(t1, "img.erode", m, {{"radius", 4}})),
                                    t1.image(filter(t1, "img.sdf", m, {{"wrap", "repeat"}}))};
    Node& of1 = t1.add("img.opticalflow");
    t1.link(m, of1, 0);
    t1.link(m2, of1, 1);
    single.push_back(t1.image(of1));
    setParallelThreadLimit(0);
    for (size_t i = 0; i < nodes.size(); ++i) CHECK(maxDiff(*multi[i], *single[i]) == 0.0f);

    // Extreme values: clamped, never crash, still produce an image of the input size.
    const std::vector<std::pair<std::string, std::pair<std::string, json>>> extremes = {
        {"img.blur", {"radius", 1e9}},          {"img.directionalblur", {"distance", -5}}, {"img.radialblur", {"samples", 0}},
        {"img.noisewarp", {"scale", 0}},        {"img.slopeblur", {"samples", -3}},       {"img.polar", {"radius", 0}},
        {"img.swirl", {"radius", -1}},          {"img.normalmap", {"strength", 1e30}},    {"img.sdf", {"spread", 0}},
        {"img.erode", {"radius", 1e9}},         {"img.glow", {"radius", -4}},             {"img.sharpen", {"radius", 1e9}},
        {"img.edgepad", {"pixels", -1}},        {"img.edge", {"strength", 1e30}},
    };
    for (const auto& [type, pv] : extremes) {
        CAPTURE(type);
        Node& x = t.add(type);
        t.link(n, x, 0);
        if (type == "img.slopeblur") t.link(n2, x, 1);
        t.set(x, pv.first, pv.second);
        auto img = t.image(x);
        CHECK(img->width == 48);
    }
    Node& fm = t.add("img.flowmap", {{"width", 0}, {"height", 100000}, {"mode", "noise"}, {"scale", -1}});
    CHECK(!t.image(fm)->empty());
}

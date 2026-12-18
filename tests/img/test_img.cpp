// Tests for the image generator / colour / channel nodes in src/nodes/img (docs/spec/07-nodes-image.md §B1).
#include "test_util.h"

#include "core/image_io.h"
#include "core/parallel.h"

#include <chrono>
#include <filesystem>
#include <set>

using namespace vfxtest;
using doctest::Approx;

namespace {

Node& wrangle(TestGraph& t, int w, int h, const std::string& code) {
    return t.add("img.wrangle", {{"width", w}, {"height", h}, {"code", code}});
}
Node& constant(TestGraph& t, float r, float g, float b, float a = 1, int size = 4) {
    return t.add("img.constant", {{"width", size}, {"height", size}, {"color", json::array({r, g, b, a})}});
}
// A single-input filter node fed by `src`.
Node& filter(TestGraph& t, Node& src, const std::string& type, std::initializer_list<std::pair<std::string, json>> params = {}) {
    Node& n = t.add(type, params);
    t.link(src, n);
    return n;
}
float maxAbsDiff(const Image& a, const Image& b) {
    REQUIRE(a.width == b.width);
    REQUIRE(a.height == b.height);
    float m = 0;
    for (size_t i = 0; i < a.data.size(); ++i) m = std::max(m, std::abs(a.data[i] - b.data[i]));
    return m;
}
json colorRamp(std::initializer_list<std::pair<float, Vec4>> keys) {
    json arr = json::array();
    for (auto& [p, v] : keys) arr.push_back({{"pos", p}, {"value", {v.x, v.y, v.z, v.w}}});
    return {{"interp", "linear"}, {"keys", arr}};
}
// A non-tileable test image with distinct values per pixel.
const char* kXY = "@C = set(@x / @resx, @y / @resy, 0.5, 1);";

} // namespace

TEST_CASE("REQ-IMG-010: img.gradient linear, radial and angular values") {
    TestGraph t;
    Node& g = t.add("img.gradient", {{"width", 64}, {"height", 8}});
    auto img = t.image(g);
    CHECK(img->width == 64);
    CHECK(img->at(0, 4).x == Approx(0.5f / 64).epsilon(1e-3));
    CHECK(img->at(63, 4).x == Approx(63.5f / 64).epsilon(1e-3));
    CHECK(0.5f * (img->at(31, 0).x + img->at(32, 0).x) == Approx(0.5f)); // midpoint
    CHECK(img->at(5, 0).y == img->at(5, 0).x);
    CHECK(img->at(5, 0).w == 1.0f);
    t.set(g, "ramp", json{{"interp", "linear"}, {"keys", {{{"pos", 0}, {"value", 1}}, {{"pos", 1}, {"value", 0}}}}});
    CHECK(t.image(g)->at(0, 4).x == Approx(1 - 0.5f / 64).epsilon(1e-3)); // passes through the ramp

    // radial: centre 0, on the radius 1 (radius = distance to the centre of pixel 64)
    Node& r = t.add("img.gradient", {{"width", 65}, {"height", 65}, {"type", "radial"}, {"start", json::array({0.5, 0.5})},
                                      {"end", json::array({64.5 / 65, 0.5})}});
    img = t.image(r);
    CHECK(img->at(32, 32).x == Approx(0));
    CHECK(img->at(64, 32).x == Approx(1));
    CHECK(img->at(32, 0).x == Approx(1)); // same distance upward
    CHECK(img->at(48, 32).x == Approx(0.5).epsilon(1e-3));

    // angular: one turn, clockwise on screen starting at start->end (right)
    t.set(r, "type", "angular");
    img = t.image(r);
    CHECK(img->at(64, 32).x == Approx(0.0).epsilon(1e-4));
    CHECK(img->at(32, 64).x == Approx(0.25).epsilon(1e-4)); // down
    CHECK(img->at(0, 32).x == Approx(0.5).epsilon(1e-4));   // left
    CHECK(img->at(32, 0).x == Approx(0.75).epsilon(1e-4));  // up

    // repeat modes beyond the end point
    Node& m = t.add("img.gradient", {{"width", 64}, {"height", 1}, {"end", json::array({0.5, 0.5})}, {"repeat", "mirror"}});
    img = t.image(m);
    CHECK(img->at(16, 0).x == Approx(img->at(47, 0).x)); // ping-pong: symmetric around u = 0.5
    t.set(m, "repeat", "repeat");
    CHECK(t.image(m)->at(48, 0).x == Approx(t.image(m)->at(16, 0).x)); // saw-tooth period 0.5
    t.set(m, "repeat", "clamp");
    CHECK(t.image(m)->at(48, 0).x == 1.0f);
    // diamond / square: centre 0, axis point on the radius 1
    t.set(r, "type", "square");
    CHECK(t.image(r)->at(64, 64).x == Approx(1));
    t.set(r, "type", "diamond");
    CHECK(t.image(r)->at(48, 48).x == Approx(1).epsilon(1e-3));
}

TEST_CASE("REQ-IMG-011: img.shape masks have the analytic area and symmetry") {
    TestGraph t;
    Node& s = t.add("img.shape", {{"width", 256}, {"height", 256}, {"size", json::array({0.25, 0.25})}, {"softness", 0.01}});
    auto img = t.image(s);
    CHECK(img->at(128, 128).x == 1.0f);
    CHECK(img->at(0, 0).x == 0.0f);
    CHECK(img->at(128, 128).w == 1.0f); // written to A too
    CHECK(img->stats().mean.x == Approx(kPi * 0.0625f).epsilon(0.01));
    t.set(s, "shape", "rect");
    t.set(s, "size", json::array({0.25, 0.125}));
    CHECK(t.image(s)->stats().mean.x == Approx(0.125f).epsilon(0.01));
    t.set(s, "shape", "ring");
    t.set(s, "size", json::array({0.25, 0.25}));
    img = t.image(s);
    CHECK(img->at(128, 128).x == 0.0f);
    CHECK(img->at(128 + 64, 128).x == Approx(1).epsilon(0.05)); // on the ring
    CHECK(img->stats().mean.x == Approx(kTwoPi * 0.25f * 0.05f).epsilon(0.03));
    for (const char* shape : {"star", "polygon", "cross", "capsule", "rounded_rect", "circle"}) {
        CAPTURE(shape);
        t.set(s, "shape", shape);
        img = t.image(s);
        CHECK(img->at(128, 128).x == Approx(1));
        CHECK(img->at(2, 2).x == 0.0f);
        float asym = 0;
        for (int y = 0; y < 256; y += 3)
            for (int x = 0; x < 128; ++x) asym = std::max(asym, std::abs(img->at(x, y).x - img->at(255 - x, y).x));
        CHECK(asym < 1e-3f); // left/right symmetric
    }
    // capsule (stadium) area: rectangle + circle
    t.set(s, "shape", "capsule");
    t.set(s, "size", json::array({0.3, 0.1}));
    CHECK(t.image(s)->stats().mean.x == Approx(4 * 0.2f * 0.1f + kPi * 0.01f).epsilon(0.02));
    // rotation by 90 degrees swaps the axes of a rect
    t.set(s, "shape", "rect");
    t.set(s, "rotation", 90);
    img = t.image(s);
    CHECK(img->at(128, 128 + 60).x == 1.0f);
    CHECK(img->at(128 + 60, 128).x == 0.0f);
}

TEST_CASE("REQ-IMG-012: img.pattern is periodic and tileable") {
    TestGraph t;
    Node& p = t.add("img.pattern", {{"width", 64}, {"height", 64}, {"pattern", "checker"}, {"softness", 0}});
    auto img = t.image(p);
    // 8 cells of 8 px: neighbouring cells are inverted, diagonal ones equal
    CHECK(img->at(3, 3).x == 1.0f);
    CHECK(img->at(11, 3).x == 0.0f);
    CHECK(img->at(3, 11).x == 0.0f);
    CHECK(img->at(11, 11).x == 1.0f);
    CHECK(img->at(3 + 56, 3).x == 0.0f); // last column differs from the first (even cell count wraps cleanly)
    t.set(p, "frequency", json::array({7.6, 8.2}));
    CHECK(maxAbsDiff(*t.image(p), *img) == 0.0f); // rounded to 8, 8

    t.set(p, "frequency", json::array({8, 8}));
    t.set(p, "pattern", "stripes");
    t.set(p, "thickness", 0.3);
    t.set(p, "softness", 0.02);
    t.set(p, "width", 128);
    t.set(p, "height", 128);
    CHECK(t.image(p)->stats().mean.x == Approx(0.3).epsilon(0.03));
    for (const char* pat : {"stripes", "grid", "dots", "hex", "waves", "bricks"}) {
        CAPTURE(pat);
        t.set(p, "pattern", pat);
        t.set(p, "softness", 0.3);
        img = t.image(p);
        CHECK(img->stats().max.x - img->stats().min.x > 0.5f);
        CHECK(seamRatio(*img) < 2.5f);
        // exact period of 128 / 8 = 16 px horizontally
        CHECK(std::abs(img->at(5, 37).x - img->at(5 + 16, 37).x) < 1e-4f);
    }
}

TEST_CASE("REQ-IMG-013: img.load reads files written by writeImageFile") {
    TestGraph t;
    Node& src = wrangle(t, 16, 8, "@C = set(@uv.x, @uv.y, 0.25, 1 - @uv.x * 0.5);");
    auto ref = t.image(src);
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / "vfxtool_test_img_load";
    std::filesystem::create_directories(dir);
    const std::string png = (dir / "a.png").string(), exr = (dir / "a.exr").string(), png8 = (dir / "b.png").string();
    ImageWriteOptions o;
    o.format = ImageFileFormat::PNG16;
    REQUIRE(writeImageFile(png, *ref, o));
    o.format = ImageFileFormat::EXR32;
    REQUIRE(writeImageFile(exr, *ref, o));
    o.format = ImageFileFormat::PNG8;
    o.srgbEncode = true;
    REQUIRE(writeImageFile(png8, *ref, o));

    Node& ld = t.add("img.load", {{"file", png}, {"srgb_to_linear", false}});
    auto img = t.image(ld);
    CHECK(img->width == 16);
    CHECK(img->height == 8);
    CHECK(maxAbsDiff(*img, *ref) < 1.0f / 65535 * 1.5f);
    t.set(ld, "file", exr);
    CHECK(maxAbsDiff(*t.image(ld), *ref) == 0.0f);
    t.set(ld, "file", png8);
    t.set(ld, "srgb_to_linear", true);
    CHECK(maxAbsDiff(*t.image(ld), *ref) < 0.01f); // sRGB-encoded 8-bit decoded back to linear
    // relative paths resolve against the current directory
    const auto cwd = std::filesystem::current_path();
    std::filesystem::current_path(dir);
    t.set(ld, "file", "a.exr");
    CHECK(maxAbsDiff(*t.image(ld), *ref) == 0.0f);
    std::filesystem::current_path(cwd);
    // missing / empty file -> error
    const std::string late = (dir / "late_created.png").string();
    std::error_code rmEc;
    std::filesystem::remove(late, rmEc);
    t.set(ld, "file", late);
    CHECK(t.cookError(ld).find("late_created") != std::string::npos);

    // Creating the missing file at the same path recovers automatically on the next cook.
    Image imgA(4, 4, Vec4(0.2f, 0.4f, 0.6f, 1.0f));
    Image imgB(6, 4, Vec4(0.8f, 0.1f, 0.3f, 1.0f));
    ImageWriteOptions o16;
    o16.format = ImageFileFormat::PNG16;
    REQUIRE(writeImageFile(late, imgA, o16));
    Node& inv = filter(t, ld, "img.invert");
    const uint64_t cooksBefore = t.eval.cookCount();
    auto outA = t.image(inv);
    CHECK(outA->width == 4);
    CHECK(outA->at(0, 0).x == Approx(0.8f).epsilon(1e-3));
    const uint64_t cooksAfterFirst = t.eval.cookCount();
    CHECK(cooksAfterFirst > cooksBefore);

    // Unchanged file: cache hit (neither img.load nor downstream recooks).
    CHECK(t.image(inv)->at(0, 0).x == Approx(0.8f).epsilon(1e-3));
    CHECK(t.eval.cookCount() == cooksAfterFirst);

    // Overwriting the same path invalidates img.load and its downstream node automatically.
    const auto prevTime = std::filesystem::last_write_time(late);
    REQUIRE(writeImageFile(late, imgB, o16));
    std::filesystem::last_write_time(late, prevTime + std::chrono::seconds(2));
    auto outB = t.image(inv);
    CHECK(outB->width == 6);
    CHECK(outB->at(0, 0).x == Approx(0.2f).epsilon(1e-3));
    CHECK(t.eval.cookCount() > cooksAfterFirst);

    // Deleting the file afterwards fails the cook again.
    std::filesystem::remove(late, rmEc);
    CHECK(t.cookError(inv).find("late_created") != std::string::npos);

    t.set(ld, "file", "");
    CHECK(!t.cookError(ld).empty());
    std::filesystem::remove_all(dir);
}

TEST_CASE("REQ-IMG-014: img.blend modes, opacity and mask") {
    TestGraph t;
    Node& a = constant(t, 0.5, 0.5, 0.5);
    Node& b = constant(t, 0.25, 0.25, 0.25, 1, 2); // different size: matched to a
    Node& bl = t.add("img.blend");
    t.link(a, bl, 0);
    t.link(b, bl, 1);
    const std::pair<const char*, float> expected[] = {
        {"normal", 0.25f}, {"add", 0.75f},  {"subtract", 0.25f}, {"multiply", 0.125f},  {"screen", 0.625f},     {"overlay", 0.25f},
        {"max", 0.5f},     {"min", 0.25f},  {"difference", 0.25f}, {"divide", 2.0f},    {"soft_light", 0.375f},
    };
    for (auto& [mode, v] : expected) {
        CAPTURE(mode);
        t.set(bl, "mode", mode);
        auto img = t.image(bl);
        CHECK(img->width == 4);
        CHECK(img->at(1, 1).x == Approx(v));
        CHECK(img->at(1, 1).w == Approx(1));
    }
    t.set(bl, "mode", "divide");
    t.set(bl, "clamp", true);
    CHECK(t.image(bl)->at(0, 0).x == Approx(1)); // divide 2 clamped
    t.set(bl, "clamp", false);
    t.set(bl, "mode", "multiply");
    t.set(bl, "opacity", 0);
    CHECK(t.image(bl)->at(0, 0).x == Approx(0.5)); // opacity 0 -> a
    t.set(bl, "opacity", 0.5);
    CHECK(t.image(bl)->at(0, 0).x == Approx(0.3125));
    // mask: left half 0, right half 1
    t.set(bl, "opacity", 1);
    Node& mask = wrangle(t, 4, 4, "@C = set(vec3(@x >= 2 ? 1 : 0), 1);");
    t.link(mask, bl, 2);
    auto img = t.image(bl);
    CHECK(img->at(0, 0).x == Approx(0.5));
    CHECK(img->at(3, 0).x == Approx(0.125));
    // normal uses b's alpha as coverage
    Node& b2 = constant(t, 0.25, 0.25, 0.25, 0.5);
    t.link(b2, bl, 1);
    t.set(bl, "mode", "normal");
    t.set(bl, "channels", "rgba");
    Node& a2 = constant(t, 0.5, 0.5, 0.5, 0.0);
    t.link(a2, bl, 0);
    img = t.image(bl);
    CHECK(img->at(3, 3).x == Approx(0.375));
    CHECK(img->at(3, 3).w == Approx(0.5)); // alpha over: 0.5 + 0 * 0.5
    CHECK(img->at(0, 3).w == Approx(0.0)); // masked out
}

TEST_CASE("REQ-IMG-015: img.levels maps the input range and applies gamma") {
    TestGraph t;
    Node& c = constant(t, 0.25, 0.75, 0.5, 1);
    Node& lv = filter(t, c, "img.levels", {{"in_black", 0.25}, {"in_white", 0.75}, {"out_black", 0.1}, {"out_white", 0.9}});
    auto img = t.image(lv);
    CHECK(img->at(0, 0).x == Approx(0.1));
    CHECK(img->at(0, 0).y == Approx(0.9));
    CHECK(img->at(0, 0).z == Approx(0.5));
    CHECK(img->at(0, 0).w == Approx(1)); // rgb only
    t.set(lv, "gamma", 2);
    CHECK(t.image(lv)->at(0, 0).z == Approx(0.1 + 0.8 * std::sqrt(0.5)));
    t.set(lv, "gamma", 1);
    t.set(lv, "in_white", 0.5);
    CHECK(t.image(lv)->at(0, 0).y == Approx(0.9)); // clamped
    t.set(lv, "clamp", false);
    CHECK(t.image(lv)->at(0, 0).y == Approx(0.1 + 0.8 * 2)); // extrapolated
    t.set(lv, "channels", "r");
    CHECK(t.image(lv)->at(0, 0).y == Approx(0.75)); // untouched
}

TEST_CASE("REQ-IMG-016: img.ramp maps grey values to ramp colours") {
    TestGraph t;
    Node& g = wrangle(t, 3, 1, "@C = set(vec3(@x * 0.5), 0.3);");
    const Vec4 red(1, 0, 0, 1), green(0, 1, 0, 1), blue(0, 0, 1, 1);
    Node& rp = filter(t, g, "img.ramp", {{"color_ramp", colorRamp({{0.0f, red}, {0.5f, green}, {1.0f, blue}})}});
    auto img = t.image(rp);
    CHECK(img->at(0, 0).x == Approx(1));
    CHECK(img->at(1, 0).y == Approx(1));
    CHECK(img->at(1, 0).x == Approx(0));
    CHECK(img->at(2, 0).z == Approx(1));
    CHECK(img->at(2, 0).w == Approx(0.3)); // alpha preserved
    t.set(rp, "preserve_alpha", false);
    CHECK(t.image(rp)->at(2, 0).w == Approx(1));
    t.set(rp, "source", "a"); // alpha 0.3 everywhere
    t.set(rp, "color_ramp", colorRamp({{0.0f, red}, {1.0f, blue}}));
    CHECK(t.image(rp)->at(0, 0).x == Approx(0.7));
}

TEST_CASE("REQ-IMG-017: img.adjust exposure, saturation and hue") {
    TestGraph t;
    Node& c = constant(t, 0.2, 0.3, 0.4, 0.6);
    Node& adj = filter(t, c, "img.adjust", {{"exposure", 1}});
    auto img = t.image(adj);
    CHECK(img->at(0, 0).x == Approx(0.4));
    CHECK(img->at(0, 0).y == Approx(0.6));
    CHECK(img->at(0, 0).z == Approx(0.8));
    CHECK(img->at(0, 0).w == Approx(0.6));
    t.set(adj, "exposure", 0);
    t.set(adj, "saturation", 0);
    img = t.image(adj);
    const float lum = 0.2126f * 0.2f + 0.7152f * 0.3f + 0.0722f * 0.4f;
    CHECK(img->at(0, 0).x == Approx(lum));
    CHECK(img->at(0, 0).z == Approx(lum));
    Node& red = constant(t, 1, 0, 0);
    Node& hue = filter(t, red, "img.adjust", {{"hue_shift", 120}});
    img = t.image(hue);
    CHECK(img->at(0, 0).x == Approx(0).epsilon(1e-4));
    CHECK(img->at(0, 0).y == Approx(1));
    CHECK(img->at(0, 0).z == Approx(0).epsilon(1e-4));
    t.set(hue, "hue_shift", -120);
    CHECK(t.image(hue)->at(0, 0).z == Approx(1));
    t.set(hue, "hue_shift", 0);
    t.set(hue, "contrast", 0);
    CHECK(t.image(hue)->at(0, 0).x == Approx(0.5));
    t.set(hue, "contrast", 1);
    t.set(hue, "brightness", -0.5);
    t.set(hue, "gamma", 0.5);
    CHECK(t.image(hue)->at(0, 0).x == Approx(0.25));
}

TEST_CASE("REQ-IMG-018: img.invert twice restores the image") {
    TestGraph t;
    Node& n = t.add("img.noise", {{"width", 32}, {"height", 32}});
    Node& i1 = filter(t, n, "img.invert");
    Node& i2 = filter(t, i1, "img.invert");
    auto src = t.image(n), inv = t.image(i1);
    CHECK(inv->at(5, 7).x == Approx(1 - src->at(5, 7).x));
    CHECK(inv->at(5, 7).w == Approx(1)); // alpha untouched by default (rgb)
    CHECK(maxAbsDiff(*t.image(i2), *src) < 1e-6f);
    t.set(i1, "channels", "a");
    CHECK(t.image(i1)->at(5, 7).w == Approx(0));
    CHECK(t.image(i1)->at(5, 7).x == src->at(5, 7).x);
}

TEST_CASE("REQ-IMG-019: img.clamp limits the value range") {
    TestGraph t;
    Node& g = wrangle(t, 32, 4, "@C = vec4(@uv.x * 3 - 1);");
    Node& cl = filter(t, g, "img.clamp");
    Image::Stats s = t.image(cl)->stats();
    CHECK(s.min.x == 0.0f);
    CHECK(s.max.x == 1.0f);
    CHECK(s.min.w == 0.0f); // default channels = rgba
    CHECK(s.max.w == 1.0f);
    t.set(cl, "min", 0.2);
    t.set(cl, "max", 0.6);
    t.set(cl, "channels", "rgb");
    s = t.image(cl)->stats();
    CHECK(s.min.y == Approx(0.2));
    CHECK(s.max.z == Approx(0.6));
    CHECK(s.max.w > 1.5f); // alpha passes through
}

TEST_CASE("REQ-IMG-020: img.math operations") {
    TestGraph t;
    Node& a = constant(t, 0.5, 0.5, 0.5, 1);
    Node& m = filter(t, a, "img.math");
    auto val = [&](const char* op, double value, double value2 = 1) {
        t.set(m, "operation", op);
        t.set(m, "value", value);
        t.set(m, "value2", value2);
        return t.image(m)->at(1, 1).x;
    };
    CHECK(val("add", 2) == Approx(2.5));
    CHECK(val("subtract", 2) == Approx(-1.5));
    CHECK(val("multiply", 2) == Approx(1.0));
    CHECK(val("divide", 2) == Approx(0.25));
    CHECK(val("divide", 0) == 0.0f);
    CHECK(val("power", 2) == Approx(0.25));
    CHECK(val("min", 0.3) == Approx(0.3));
    CHECK(val("max", 0.3) == Approx(0.5));
    CHECK(val("sqrt", 0) == Approx(std::sqrt(0.5)));
    CHECK(val("floor", 0) == 0.0f);
    CHECK(val("fract", 0) == Approx(0.5));
    CHECK(val("mod", 0.3) == Approx(0.2));
    CHECK(val("mod", 0) == 0.0f);
    CHECK(val("step", 0.3) == 1.0f);
    CHECK(val("step", 0.7) == 0.0f);
    CHECK(val("smoothstep", 0, 1) == Approx(0.5));
    CHECK(val("smoothstep", 0.5, 1) == Approx(0));
    CHECK(val("one_minus", 0) == Approx(0.5));
    CHECK(val("average", 1.5) == Approx(1.0));
    CHECK(val("abs", 0) == Approx(0.5));
    // b connected overrides value
    Node& b = constant(t, 0.25, 0.25, 0.25, 1);
    t.link(b, m, 1);
    CHECK(val("add", 100) == Approx(0.75));
    CHECK(val("average", 100) == Approx(0.375));
    // channels: only r
    t.set(m, "channels", "r");
    auto img = t.image(m);
    CHECK(img->at(0, 0).x == Approx(0.375));
    CHECK(img->at(0, 0).y == Approx(0.5));
    Node& neg = constant(t, -1, -1, -1, 1);
    Node& pw = filter(t, neg, "img.math", {{"operation", "power"}, {"value", 0.5}});
    CHECK(t.image(pw)->at(0, 0).x == 0.0f); // NaN guarded
}

TEST_CASE("REQ-IMG-021: img.threshold is a monotonic soft step") {
    TestGraph t;
    Node& g = wrangle(t, 65, 2, "@C = set(vec3(@uv.x), 1);");
    Node& th = filter(t, g, "img.threshold");
    auto img = t.image(th);
    CHECK(img->at(31, 0).x == 0.0f); // u = 0.4846
    CHECK(img->at(33, 0).x == 1.0f);
    CHECK(img->at(33, 0).w == 1.0f);
    t.set(th, "softness", 0.2);
    img = t.image(th);
    CHECK(img->at(32, 0).x == Approx(0.5)); // u = 0.5
    CHECK(img->at(20, 0).x == 0.0f);
    float prev = 2;
    for (double tv : {0.1, 0.3, 0.5, 0.7, 0.9}) {
        t.set(th, "threshold", tv);
        const float mean = t.image(th)->stats().mean.x;
        CHECK(mean < prev); // raising the threshold shrinks the mask
        prev = mean;
    }
    t.set(th, "invert", true);
    t.set(th, "threshold", 0.5);
    CHECK(t.image(th)->at(10, 0).x == 1.0f);
    t.set(th, "invert", false);
    t.set(g, "code", "@C = set(@uv.x, 0, 0, 1);");
    t.set(th, "source", "g"); // g = 0 everywhere
    CHECK(t.image(th)->stats().max.x == 0.0f);
}

TEST_CASE("REQ-IMG-022: img.histogramscan sweeps from black to white") {
    TestGraph t;
    Node& g = wrangle(t, 64, 2, "@C = set(vec3(@uv.x), 1);");
    Node& hs = filter(t, g, "img.histogramscan", {{"position", 0}});
    CHECK(t.image(hs)->stats().max.x == 0.0f);
    t.set(hs, "position", 1);
    CHECK(t.image(hs)->stats().min.x == 1.0f);
    float prev = -1;
    for (double p : {0.1, 0.3, 0.5, 0.7, 0.9}) {
        t.set(hs, "position", p);
        auto img = t.image(hs);
        CHECK(img->stats().mean.x > prev);
        prev = img->stats().mean.x;
        for (int x = 1; x < 64; ++x) CHECK(img->at(x, 0).x >= img->at(x - 1, 0).x); // monotonic in the input
    }
    t.set(hs, "position", 0.5);
    t.set(hs, "contrast", 1);
    auto img = t.image(hs);
    CHECK(img->at(30, 0).x == 0.0f);
    CHECK(img->at(33, 0).x == 1.0f);
    CHECK(img->at(33, 0).w == 1.0f);
}

TEST_CASE("REQ-IMG-023: img.posterize produces at most `steps` levels") {
    TestGraph t;
    Node& g = wrangle(t, 256, 1, "@C = set(@uv.x, @uv.x, @uv.x, 0.123);");
    Node& p = filter(t, g, "img.posterize", {{"steps", 4}});
    for (int steps : {2, 4, 7}) {
        t.set(p, "steps", steps);
        auto img = t.image(p);
        std::set<float> values;
        for (int x = 0; x < 256; ++x) values.insert(img->at(x, 0).x);
        CHECK((int)values.size() <= steps);
        CHECK((int)values.size() == steps);
        CHECK(*values.begin() == 0.0f);
        CHECK(*values.rbegin() == 1.0f);
        CHECK(img->at(0, 0).w == Approx(0.123)); // rgb only
    }
}

TEST_CASE("REQ-IMG-024: img.channelpack packs greyscale inputs into RGBA") {
    TestGraph t;
    Node& cp = t.add("img.channelpack", {{"width", 8}, {"height", 4}, {"b_default", 0.3}});
    auto img = t.image(cp); // nothing connected: defaults at width x height
    CHECK(img->width == 8);
    CHECK(img->at(1, 1).x == 0.0f);
    CHECK(img->at(1, 1).z == Approx(0.3));
    CHECK(img->at(1, 1).w == 1.0f);
    Node& gx = wrangle(t, 16, 16, "@C = set(vec3(@uv.x), 1);");
    Node& gy = wrangle(t, 32, 32, "@C = set(0, @uv.y, 0, 1);");
    t.link(gy, "image", cp, "g");
    CHECK(t.image(cp)->width == 32); // first connected input
    t.link(gx, "image", cp, "r");
    t.set(cp, "g_source", "g");
    img = t.image(cp);
    CHECK(img->width == 16); // r is now the first connected input
    auto rx = t.image(gx);
    for (int x = 0; x < 16; x += 5) {
        CHECK(img->at(x, 3).x == Approx(rx->at(x, 3).x));
        CHECK(img->at(x, 3).y == Approx(3.5f / 16).epsilon(1e-3)); // g resampled to 16 px
        CHECK(img->at(x, 3).z == Approx(0.3));
        CHECK(img->at(x, 3).w == 1.0f);
    }
    t.set(cp, "g_source", "luminance");
    CHECK(t.image(cp)->at(0, 3).y == Approx(0.7152f * 3.5f / 16).epsilon(1e-3));
}

TEST_CASE("REQ-IMG-025: img.shuffle swaps channels") {
    TestGraph t;
    Node& c = constant(t, 0.1, 0.2, 0.3, 0.4);
    Node& sh = filter(t, c, "img.shuffle");
    auto img = t.image(sh); // identity by default
    CHECK(img->at(0, 0).x == Approx(0.1));
    CHECK(img->at(0, 0).w == Approx(0.4));
    t.set(sh, "r_from", "b");
    t.set(sh, "b_from", "r");
    t.set(sh, "a_from", "one");
    t.set(sh, "g_from", "zero");
    img = t.image(sh);
    CHECK(img->at(0, 0).x == Approx(0.3));
    CHECK(img->at(0, 0).y == 0.0f);
    CHECK(img->at(0, 0).z == Approx(0.1));
    CHECK(img->at(0, 0).w == 1.0f);
    t.set(sh, "g_from", "luminance");
    CHECK(t.image(sh)->at(0, 0).y == Approx(0.2126 * 0.1 + 0.7152 * 0.2 + 0.0722 * 0.3));
}

TEST_CASE("REQ-IMG-026: img.premultiply round trip") {
    TestGraph t;
    Node& src = wrangle(t, 16, 16, "@C = set(@uv.x, @uv.y, 0.7, 0.1 + 0.9 * @uv.x);");
    Node& pre = filter(t, src, "img.premultiply");
    Node& un = filter(t, pre, "img.premultiply", {{"mode", "unpremultiply"}});
    auto a = t.image(src), p = t.image(pre);
    CHECK(p->at(3, 9).z == Approx(0.7f * a->at(3, 9).w));
    CHECK(p->at(3, 9).w == a->at(3, 9).w);
    CHECK(maxAbsDiff(*t.image(un), *a) < 1e-5f);
    Node& zero = constant(t, 0.5, 0.5, 0.5, 0);
    Node& un0 = filter(t, zero, "img.premultiply", {{"mode", "unpremultiply"}});
    CHECK(t.image(un0)->at(0, 0).x == 0.0f);
}

TEST_CASE("REQ-IMG-027: img.transform shifts and rotates in UV space") {
    TestGraph t;
    Node& src = wrangle(t, 16, 16, kXY);
    Node& xf = filter(t, src, "img.transform", {{"translate", json::array({0.5, 0})}, {"filter", "nearest"}});
    auto in = t.image(src), img = t.image(xf);
    for (int y = 0; y < 16; y += 5)
        for (int x = 0; x < 16; ++x) CHECK(img->at((x + 8) % 16, y).x == in->at(x, y).x); // moved right, wrapped
    t.set(xf, "filter", "bilinear");
    CHECK(maxAbsDiff(*t.image(xf), *img) < 1e-5f); // half-period shift lands on pixel centres
    t.set(xf, "translate", json::array({0, 0.25}));
    CHECK(t.image(xf)->at(3, 4).y == Approx(in->at(3, 0).y)); // moved down
    // 90 degrees counter-clockwise: out(x, y) = in(W-1-y, x)
    t.set(xf, "translate", json::array({0, 0}));
    t.set(xf, "rotate", 90);
    img = t.image(xf);
    float err = 0;
    for (int y = 0; y < 16; ++y)
        for (int x = 0; x < 16; ++x) {
            const Vec4 a = img->at(x, y), b = in->at(15 - y, x);
            err = std::max({err, std::abs(a.x - b.x), std::abs(a.y - b.y)});
        }
    CHECK(err < 1e-4f);
    // scale 2 around the centre: the pixel next to the centre comes from closer in
    t.set(xf, "rotate", 0);
    t.set(xf, "scale", json::array({2, 2}));
    t.set(xf, "filter", "nearest");
    t.set(xf, "wrap", "black");
    img = t.image(xf);
    CHECK(img->at(12, 8).x == Approx(in->at(10, 8).x));
    t.set(xf, "scale", json::array({0.5, 0.5}));
    CHECK(t.image(xf)->at(1, 1).w == 0.0f); // outside the shrunk image: black
}

TEST_CASE("REQ-IMG-028: img.tile repeats the input periodically") {
    TestGraph t;
    Node& src = wrangle(t, 32, 32, kXY);
    Node& tl = filter(t, src, "img.tile", {{"keep_size", false}});
    auto in = t.image(src), img = t.image(tl);
    REQUIRE(img->width == 64);
    REQUIRE(img->height == 64);
    float err = 0;
    for (int y = 0; y < 64; ++y)
        for (int x = 0; x < 64; ++x) err = std::max(err, std::abs(img->at(x, y).x - in->at(x % 32, y % 32).x));
    CHECK(err < 1e-5f);
    t.set(tl, "offset", 0.5);
    img = t.image(tl);
    CHECK(img->at(3, 40).x == Approx(in->at(19, 8).x)); // second row shifted by half a tile
    t.set(tl, "offset", 0);
    t.set(tl, "keep_size", true);
    t.set(tl, "columns", 4);
    img = t.image(tl);
    CHECK(img->width == 32);
    err = 0;
    for (int y = 0; y < 32; ++y)
        for (int x = 0; x < 32; ++x) err = std::max({err, std::abs(img->at(x, y).x - img->at((x + 8) % 32, y).x), std::abs(img->at(x, y).y - img->at(x, (y + 16) % 32).y)});
    CHECK(err < 1e-5f); // periods 8 px and 16 px
    CHECK(img->stats().mean.x == Approx(in->stats().mean.x).epsilon(1e-3));
    t.set(tl, "keep_size", false);
    t.set(tl, "columns", 256);
    t.set(src, "width", 64);
    CHECK(t.cookError(tl).find("8192") != std::string::npos);
}

TEST_CASE("REQ-IMG-029: img.maketileable removes the seam and keeps the centre") {
    TestGraph t;
    Node& src = wrangle(t, 128, 128, "@C = set(vec3(@uv.x * 0.7 + @uv.y * 0.3 + 0.1 * sin(@uv.x * 9)), 1);");
    Node& mt = filter(t, src, "img.maketileable");
    auto in = t.image(src), img = t.image(mt);
    CHECK(seamRatio(*in) > 10.0f);
    CHECK(seamRatio(*img) < 2.5f);
    for (int y = 40; y < 88; y += 7)
        for (int x = 40; x < 88; x += 5) CHECK(img->at(x, y).x == Approx(in->at(x, y).x));
    t.set(mt, "blend_width", 0.4);
    CHECK(seamRatio(*t.image(mt)) < 2.5f);
}

TEST_CASE("REQ-IMG-030: img.mirror symmetrises and flips") {
    TestGraph t;
    Node& n = t.add("img.noise", {{"width", 64}, {"height", 48}});
    Node& mr = filter(t, n, "img.mirror");
    auto in = t.image(n), img = t.image(mr);
    for (int y = 0; y < 48; y += 7)
        for (int x = 0; x < 32; ++x) {
            CHECK(img->at(x, y).x == in->at(x, y).x);         // left half kept
            CHECK(img->at(63 - x, y).x == img->at(x, y).x);   // symmetric
        }
    t.set(mr, "mode", "xy");
    img = t.image(mr);
    CHECK(img->at(60, 40).x == in->at(3, 7).x);
    t.set(mr, "mode", "y");
    img = t.image(mr);
    CHECK(img->at(5, 47).x == img->at(5, 0).x);
    CHECK(img->at(5, 30).x == in->at(5, 17).x);
    t.set(mr, "mode", "flip_x");
    Node& mr2 = filter(t, mr, "img.mirror", {{"mode", "flip_x"}});
    CHECK(t.image(mr)->at(0, 5).x == in->at(63, 5).x);
    CHECK(maxAbsDiff(*t.image(mr2), *in) == 0.0f);
    t.set(mr, "mode", "flip_y");
    t.set(mr2, "mode", "flip_y");
    CHECK(t.image(mr)->at(3, 0).x == in->at(3, 47).x);
    CHECK(maxAbsDiff(*t.image(mr2), *in) == 0.0f);
}

TEST_CASE("REQ-IMG-031: img.resize changes the size and preserves the mean") {
    TestGraph t;
    Node& n = t.add("img.noise", {{"width", 128}, {"height", 96}});
    Node& rs = filter(t, n, "img.resize", {{"width", 64}, {"height", 48}});
    const Vec4 mean = t.image(n)->stats().mean;
    auto img = t.image(rs);
    CHECK(img->width == 64);
    CHECK(img->height == 48);
    CHECK(img->stats().mean.x == Approx(mean.x).epsilon(1e-4));
    t.set(rs, "width", 37); // non-integer factor
    CHECK(t.image(rs)->stats().mean.x == Approx(mean.x).epsilon(1e-4));
    t.set(rs, "width", 300); // enlarge x, shrink y
    t.set(rs, "height", 50);
    img = t.image(rs);
    CHECK(img->width == 300);
    CHECK(img->stats().mean.x == Approx(mean.x).epsilon(0.01));
    t.set(rs, "height", 200);
    t.set(rs, "filter", "nearest");
    img = t.image(rs);
    CHECK(img->height == 200);
    CHECK(img->stats().mean.x == Approx(mean.x).epsilon(0.02));
    // a constant image stays constant
    Node& c = constant(t, 0.3, 0.3, 0.3, 1, 8);
    Node& rc = filter(t, c, "img.resize", {{"width", 13}, {"height", 5}});
    CHECK(t.image(rc)->stats().max.x == Approx(0.3));
    CHECK(t.image(rc)->stats().min.x == Approx(0.3));
}

TEST_CASE("REQ-IMG-032: img.crop size and pixel correspondence") {
    TestGraph t;
    Node& src = wrangle(t, 64, 64, kXY);
    Node& cr = filter(t, src, "img.crop", {{"offset", json::array({0.25, 0.5})}, {"size", json::array({0.5, 0.25})}});
    auto in = t.image(src), img = t.image(cr);
    REQUIRE(img->width == 32);
    REQUIRE(img->height == 16);
    for (int y = 0; y < 16; y += 3)
        for (int x = 0; x < 32; x += 3) {
            CHECK(img->at(x, y).x == in->at(16 + x, 32 + y).x);
            CHECK(img->at(x, y).y == in->at(16 + x, 32 + y).y);
        }
    t.set(cr, "size", json::array({0, 0}));
    CHECK(t.image(cr)->width == 1); // at least one pixel
}

TEST_CASE("REQ-IMG-033: img.atlas places input i at cell (i % columns, i / columns)") {
    TestGraph t;
    Node& at = t.add("img.atlas");
    CHECK(!t.cookError(at).empty()); // no inputs
    for (int i = 0; i < 5; ++i) t.link(constant(t, 0.1f * (i + 1), 0, 0, 1, 4), at);
    auto img = t.image(at); // auto columns: 3
    REQUIRE(img->width == 12);
    REQUIRE(img->height == 8);
    for (int r = 0; r < 2; ++r)
        for (int c = 0; c < 3; ++c) {
            const int i = r * 3 + c;
            CAPTURE(i);
            CHECK(img->at(c * 4 + 1, r * 4 + 2).x == Approx(i < 5 ? 0.1f * (i + 1) : 0.0f));
        }
    CHECK(img->at(9, 5).w == 0.0f); // empty cell
    t.set(at, "columns", 2);
    t.set(at, "cell_width", 8);
    img = t.image(at);
    CHECK(img->width == 16);
    CHECK(img->height == 12);
    CHECK(img->at(8 + 3, 4 + 1).x == Approx(0.4)); // cell (1,1) = input 3
    t.set(at, "cell_width", 8192);
    CHECK(t.cookError(at).find("8192") != std::string::npos);
}

TEST_CASE("REQ-IMG-034: img.scatter is reproducible, tileable and count-dependent") {
    TestGraph t;
    Node& sc = t.add("img.scatter", {{"width", 128}, {"height", 128}, {"count", 0}});
    CHECK(t.image(sc)->stats().max.x == 0.0f);
    CHECK(t.image(sc)->stats().max.w == 0.0f);
    t.set(sc, "count", 50);
    auto a = t.image(sc);
    CHECK(a->stats().max.x > 0.4f);
    CHECK(a->stats().max.x <= 1.0f); // max blend never exceeds the brightest stamp
    t.eval.clearCache();
    CHECK(maxAbsDiff(*t.image(sc), *a) == 0.0f); // deterministic
    setParallelThreadLimit(1);
    t.eval.clearCache();
    CHECK(maxAbsDiff(*t.image(sc), *a) == 0.0f); // independent of the thread count
    setParallelThreadLimit(0);
    // count has a hard maximum: 3e9 neither wraps to a negative number nor asks for billions of stamps.
    const ParamDef* countDef = NodeRegistry::instance().find("img.scatter")->findParam("count");
    CHECK(countDef->hardMin);
    CHECK(countDef->hardMax);
    CHECK(countDef->max == 100000);
    Node& many = t.add("img.scatter", {{"width", 8}, {"height", 8}, {"count", 3e9}, {"scale", json::array({0.01, 0.01})}});
    CHECK(many.params[(size_t)(countDef - NodeRegistry::instance().find("img.scatter")->params.data())].v[0] == 100000);
    CHECK(t.image(many)->stats().max.x > 0.0f);
    CHECK(seamRatio(*a) < 2.5f);
    t.set(sc, "seed", 7);
    CHECK(maxAbsDiff(*t.image(sc), *a) > 0.1f);
    float prev = 0;
    for (int count : {20, 80, 300}) {
        t.set(sc, "count", count);
        const float mean = t.image(sc)->stats().mean.x;
        CHECK(mean > prev);
        prev = mean;
    }
    // add accumulates, alpha composites
    t.set(sc, "blend", "add");
    const float addMean = t.image(sc)->stats().mean.x;
    t.set(sc, "blend", "max");
    CHECK(addMean > t.image(sc)->stats().mean.x);
    // custom stamp: a hard square fully inside the stamp cell
    Node& stamp = t.add("img.shape", {{"width", 32}, {"height", 32}, {"shape", "rect"}, {"size", json::array({0.3, 0.3})}, {"softness", 0}});
    t.link(stamp, sc);
    t.set(sc, "count", 1);
    t.set(sc, "intensity", json::array({1, 1}));
    t.set(sc, "rotation", json::array({0, 0}));
    t.set(sc, "scale", json::array({0.25, 0.25}));
    auto img = t.image(sc);
    // stamp is 32 px wide, square covers 60% of it -> about (0.6*32)^2 pixels
    CHECK(img->stats().mean.x * 128 * 128 == Approx(0.36 * 32 * 32).epsilon(0.1));
    CHECK(img->stats().max.x == Approx(1));
}

TEST_CASE("REQ-IMG-002: img.noise stays finite for extreme lacunarity, gain, scale and offset") {
    TestGraph t;
    const NodeTypeDef* def = NodeRegistry::instance().find("img.noise");
    REQUIRE(def != nullptr);
    CHECK(def->findParam("lacunarity")->hardMin);
    CHECK(def->findParam("lacunarity")->hardMax);
    CHECK(def->findParam("lacunarity")->min == 1);
    CHECK(def->findParam("lacunarity")->max == 16);
    CHECK(def->findParam("gain")->hardMax);
    CHECK(def->findParam("gain")->max == 1);
    Node& n = t.add("img.noise", {{"width", 16}, {"height", 16}});
    auto finite01 = [&]() {
        auto img = t.image(n);
        bool ok = true, varies = false;
        for (size_t i = 0; i < img->pixelCount(); ++i) {
            const float v = img->data[i * 4];
            ok = ok && std::isfinite(v) && v >= -0.01f && v <= 1.01f && img->data[i * 4 + 3] == 1.0f;
            varies = varies || std::abs(v - img->data[0]) > 1e-3f;
        }
        return ok && varies;
    };
    const Image plain = *t.image(n);
    // lacunarity 1e6 used to give an all-NaN image (the octave frequencies overflowed); it is limited to 16
    // and octaves beyond the lattice range are dropped (16^11 cells is still far too many).
    for (bool tile : {true, false})
        for (const char* basis : {"perlin", "value", "worley_f1", "worley_f2f1", "cell"})
            for (const char* fractal : {"fbm", "ridged", "billow", "turbulence"}) {
                CAPTURE(tile);
                CAPTURE(basis);
                CAPTURE(fractal);
                t.set(n, "tileable", tile);
                t.set(n, "basis", basis);
                t.set(n, "fractal", fractal);
                t.set(n, "lacunarity", 1e6);
                t.set(n, "octaves", 12);
                t.set(n, "gain", 1e6);
                CHECK(finite01());
                t.set(n, "lacunarity", -1e6); // limited to 1
                t.set(n, "gain", -1e6);       // limited to 0
                CHECK(finite01());
                t.set(n, "lacunarity", 2);
                t.set(n, "gain", 0.5);
                t.set(n, "octaves", 4);
            }
    t.set(n, "tileable", true);
    t.set(n, "basis", "perlin");
    t.set(n, "fractal", "fbm");
    CHECK(maxAbsDiff(*t.image(n), plain) == 0.0f); // ordinary settings are untouched
    t.set(n, "scale", 1e6);
    t.set(n, "octaves", 12);
    CHECK(t.cookError(n).empty());
    for (float v : t.image(n)->data) REQUIRE(std::isfinite(v));
    t.set(n, "offset", json::array({500, -500, 1e8}));
    for (float v : t.image(n)->data) REQUIRE(std::isfinite(v));
    // Beyond the lattice range of the noise there is nothing sensible to compute: a clear error, not NaN.
    for (const auto& [name, value] : std::vector<std::pair<std::string, json>>{
             {"scale", 1e30}, {"stretch", json::array({1e30, 1})}, {"offset", json::array({1e30, 0, 0})}, {"offset", json::array({0, 0, -1e30})}}) {
        CAPTURE(name);
        t.set(n, "scale", 4);
        t.set(n, "stretch", json::array({1, 1}));
        t.set(n, "offset", json::array({0, 0, 0}));
        t.set(n, name, value);
        const std::string err = t.cookError(n);
        CHECK(err.find("too large") != std::string::npos);
        CHECK(err.find("offset") != std::string::npos);
    }
}

TEST_CASE("REQ-IMG-010..034: extreme parameters give finite results") {
    TestGraph t;
    auto finite = [&](const Node& n) {
        auto img = t.image(n);
        for (float v : img->data)
            if (!std::isfinite(v)) return false;
        return !img->empty();
    };
    Node& g = t.add("img.gradient", {{"width", 8}, {"height", 8}, {"start", json::array({0.5, 0.5})}, {"end", json::array({0.5, 0.5})}, {"type", "radial"}, {"repeat", "repeat"}});
    CHECK(finite(g));
    Node& sh = t.add("img.shape", {{"width", 8}, {"height", 8}, {"size", json::array({0, -1})}, {"shape", "star"}, {"inner_ratio", 0}});
    CHECK(finite(sh));
    Node& pt = t.add("img.pattern", {{"width", 8}, {"height", 8}, {"frequency", json::array({0, -5})}, {"pattern", "hex"}});
    CHECK(finite(pt));
    Node& lv = filter(t, g, "img.levels", {{"in_black", 0.5}, {"in_white", 0.5}, {"clamp", false}});
    CHECK(finite(lv));
    Node& xf = filter(t, g, "img.transform", {{"scale", json::array({0, 0})}, {"rotate", 1e6}});
    CHECK(finite(xf));
    Node& rs = filter(t, g, "img.resize", {{"width", 1}, {"height", 1}});
    CHECK(t.image(rs)->width == 1);
    Node& sc = t.add("img.scatter", {{"width", 16}, {"height", 16}, {"scale", json::array({5, -1})}, {"count", 10}});
    CHECK(finite(sc));
    Node& adj = filter(t, g, "img.adjust", {{"exposure", 1000}, {"gamma", 0}});
    CHECK(finite(adj));
}

TEST_CASE("REQ-IMG-062: img.equalize spreads the values evenly and keeps their order") {
    TestGraph t;
    // A strongly skewed source: fbm noise pushed through a gamma, so most pixels are dark.
    Node& n = t.add("img.noise", {{"width", 128}, {"height", 128}, {"scale", 5}, {"seed", 3}});
    Node& skew = filter(t, n, "img.levels", {{"gamma", 0.3}});
    Node& eq = filter(t, skew, "img.equalize");
    auto src = t.image(skew);
    auto img = t.image(eq);
    REQUIRE(img->width == 128);
    int srcBuckets[10] = {}, buckets[10] = {};
    for (int y = 0; y < 128; ++y)
        for (int x = 0; x < 128; ++x) {
            const float v = img->at(x, y).x;
            CHECK(v >= 0.0f);
            CHECK(v <= 1.0f);
            ++buckets[std::min(9, (int)(v * 10))];
            ++srcBuckets[std::clamp((int)(src->at(x, y).x * 10), 0, 9)];
            CHECK(img->at(x, y).w == src->at(x, y).w); // alpha untouched (channels = rgb)
        }
    const int total = 128 * 128;
    int worstSrc = 0;
    for (int b = 0; b < 10; ++b) {
        CAPTURE(b);
        CHECK(std::abs(buckets[b] - total / 10) <= total * 15 / 1000); // 10% +- 1.5% of the pixels each
        worstSrc = std::max(worstSrc, std::abs(srcBuckets[b] - total / 10));
    }
    CHECK(worstSrc > total * 5 / 100); // the input really was uneven
    // The order of the values is kept.
    for (int k = 0; k < 2000; ++k) {
        const int x0 = (k * 37) % 128, y0 = (k * 91) % 128, x1 = (k * 53 + 7) % 128, y1 = (k * 29 + 11) % 128;
        const float a = src->at(x0, y0).x, b = src->at(x1, y1).x;
        if (a < b) CHECK(img->at(x0, y0).x <= img->at(x1, y1).x);
        if (a > b) CHECK(img->at(x0, y0).x >= img->at(x1, y1).x);
    }
    // amount = 0 is the input; a constant image is left alone.
    t.set(eq, "amount", 0);
    CHECK(maxAbsDiff(*t.image(eq), *src) < 1e-6f);
    Node& c = constant(t, 0.3f, 0.3f, 0.3f, 1);
    Node& ceq = filter(t, c, "img.equalize");
    CHECK(t.image(ceq)->at(1, 1).x == Approx(0.3));
    // Unlinked: every channel gets its own curve, so a dim channel is stretched to the full range too.
    Node& grad = t.add("img.gradient", {{"width", 64}, {"height", 4}});
    Node& ch = filter(t, grad, "img.equalize", {{"linked", false}, {"channels", "rgba"}});
    CHECK(t.image(ch)->at(63, 0).x == Approx(1.0).epsilon(0.02));
}

TEST_CASE("REQ-NFR-004: every img node documents itself") {
    checkNodeMetadata("img.");
    for (const char* type : {"img.gradient", "img.shape", "img.pattern", "img.load", "img.blend", "img.levels", "img.ramp", "img.adjust",
                             "img.invert", "img.clamp", "img.math", "img.threshold", "img.histogramscan", "img.posterize",
                             "img.channelpack", "img.shuffle", "img.premultiply", "img.transform", "img.tile", "img.maketileable",
                             "img.mirror", "img.resize", "img.crop", "img.atlas", "img.scatter", "img.equalize"}) {
        CAPTURE(type);
        const NodeTypeDef* d = NodeRegistry::instance().find(type);
        REQUIRE(d != nullptr);
        CHECK(d->description.size() >= 20);
        for (const ParamDef& p : d->params) {
            CAPTURE(p.name);
            CHECK(!p.help.empty());
        }
    }
}

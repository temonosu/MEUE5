// Data model tests. Requirement IDs refer to docs/spec/01-requirements.md.
#include <doctest.h>

#include "core/geometry.h"
#include "core/image.h"
#include "core/image_io.h"
#include "core/noise.h"
#include "core/ramp.h"
#include "core/volume.h"

#include "stb_image.h"

using namespace vfx;

static Geometry makeQuad() {
    Geometry g;
    int a = g.addPoint({0, 0, 0}), b = g.addPoint({0, 0, 1}), c = g.addPoint({1, 0, 1}), d = g.addPoint({1, 0, 0});
    g.addQuad(a, b, c, d);
    return g;
}

TEST_CASE("REQ-DATA-001: geometry keeps its structural invariants") {
    Geometry g;
    CHECK(g.validate().empty());
    CHECK(g.pointCount() == 0);
    g = makeQuad();
    CHECK(g.validate().empty());
    CHECK(g.pointCount() == 4);
    CHECK(g.vertexCount() == 4);
    CHECK(g.primCount() == 1);
    CHECK(g.triangleCount() == 2);
    int line[2] = {0, 2};
    g.addPrim(line, false);
    CHECK(g.polylineCount() == 1);
    CHECK(g.validate().empty());
    g.computePointNormals();
    CHECK(g.points.find("N")->getVec3(0).y == doctest::Approx(1.0f)); // counter-clockwise from above -> +Y
}

TEST_CASE("REQ-DATA-002: attributes of every type resize with defaults") {
    Geometry g = makeQuad();
    Attribute& cd = g.points.addFloat("Cd", 3, 1.0f);
    CHECK(cd.size() == 4);
    CHECK(cd.getVec3(2).y == 1.0f);
    g.points.addInt("id", 7);
    g.points.addString("name");
    g.addPoint({5, 5, 5});
    CHECK(g.points.find("Cd")->getVec3(4).x == 1.0f);
    CHECK(g.points.find("id")->i[4] == 7);
    CHECK(g.points.find("name")->s.size() == 5);
    // Re-adding with another tuple size converts in place.
    Attribute& cd4 = g.points.addFloat("Cd", 4, 1.0f);
    CHECK(cd4.tupleSize == 4);
    CHECK(cd4.getVec4(0).x == 1.0f);
    CHECK(g.points.remove("id"));
    CHECK(!g.points.has("id"));
    CHECK(g.validate().empty());
}

TEST_CASE("REQ-DATA-003: merge unions attributes and offsets topology") {
    Geometry a = makeQuad(), b = makeQuad();
    a.points.addFloat("Cd", 3, 0.25f);
    b.points.addFloat("pscale", 1, 2.0f);
    b.prims.addInt("piece", 3);
    a.merge(b);
    CHECK(a.validate().empty());
    CHECK(a.pointCount() == 8);
    CHECK(a.primCount() == 2);
    CHECK(a.primPoint(1, 0) == 4);
    CHECK(a.points.find("pscale")->getFloat(0) == 2.0f);  // default of the incoming attribute
    CHECK(a.points.find("pscale")->getFloat(5) == 2.0f);
    CHECK(a.points.find("Cd")->getVec3(6).x == 0.25f);    // other had no Cd -> this attribute's default
    CHECK(a.prims.find("piece")->i[1] == 3);
}

TEST_CASE("REQ-DATA-004: deleting points and prims keeps geometry consistent") {
    Geometry g = makeQuad();
    Geometry h = makeQuad();
    Mat4 m = Mat4::translate({5, 0, 0});
    h.transform(m);
    g.merge(h);
    std::vector<uint8_t> delPrim = {1, 0};
    g.deletePrims(delPrim);
    CHECK(g.validate().empty());
    CHECK(g.primCount() == 1);
    CHECK(g.pointCount() == 4); // unused points removed
    CHECK(g.P(0).x == doctest::Approx(5.0f));
    std::vector<uint8_t> delPt = {1, 0, 0, 0};
    g.deletePoints(delPt);
    CHECK(g.validate().empty());
    CHECK(g.primCount() == 0); // the quad referenced the deleted point
    CHECK(g.pointCount() == 3);
    Geometry t = makeQuad();
    t.triangulate();
    CHECK(t.primCount() == 2);
    CHECK(t.validate().empty());
}

TEST_CASE("REQ-DATA-005: image is RGBA float with top-left origin and wrap modes") {
    Image img(4, 2);
    img.set(0, 0, {1, 0, 0, 1});
    img.set(3, 1, {0, 1, 0, 1});
    CHECK(img.sample(0.125f, 0.25f).x == doctest::Approx(1.0f)); // centre of pixel (0,0)
    CHECK(img.fetch(-1, 0, WrapMode::Repeat).y == 0.0f);
    CHECK(img.fetch(-1, 1, WrapMode::Repeat).y == 1.0f);         // wraps to x=3
    CHECK(img.fetch(7, 1, WrapMode::Clamp).y == 1.0f);
    CHECK(img.fetch(-1, 0, WrapMode::Black).x == 0.0f);
    CHECK(img.fetch(4, 1, WrapMode::Mirror).y == 1.0f);          // mirror of x=3
    Image big = img.resized(8, 4);
    CHECK(big.width == 8);
    Image small = Image(4, 4, Vec4(0.5f)).resized(2, 2);
    CHECK(small.at(1, 1).x == doctest::Approx(0.5f));
    Image::Stats s = img.stats();
    CHECK(s.max.x == 1.0f);
    CHECK(s.min.x == 0.0f);
}

TEST_CASE("REQ-DATA-006: volume samples trilinearly at cell centres") {
    Volume v(2, 2, 2, 1, Vec3(0), Vec3(2));
    v.data[v.index(0, 0, 0)] = 1.0f;
    CHECK(v.sampleScalar({0.5f, 0.5f, 0.5f}) == doctest::Approx(1.0f));
    CHECK(v.sampleScalar({1.0f, 0.5f, 0.5f}) == doctest::Approx(0.5f));
    CHECK(v.sampleScalar({-5.0f, 0.5f, 0.5f}) == doctest::Approx(1.0f)); // clamped outside
    Volume vec(2, 2, 2, 3, Vec3(-1), Vec3(1));
    vec.setVector(1, 1, 1, {1, 2, 3});
    CHECK(vec.vector(1, 1, 1).z == 3.0f);
    CHECK(vec.cellCenter(0, 0, 0).x == doctest::Approx(-0.5f));
}

TEST_CASE("REQ-NOISE-001: noise is deterministic and seed dependent") {
    NoiseParams np;
    float a = fractalNoise3(np, {0.3f, 1.7f, 2.2f});
    CHECK(a == fractalNoise3(np, {0.3f, 1.7f, 2.2f}));
    NoiseParams other = np;
    other.seed = 5;
    CHECK(a != fractalNoise3(other, {0.3f, 1.7f, 2.2f}));
}

TEST_CASE("REQ-NOISE-001: gradient noise has no zero lines or flat directions along the lattice") {
    // Axis-aligned gradient sets make a 2D slice exactly zero along whole cell edges (a visible grid in
    // ridged / billow noise and in normal maps). Sample the middle of many cell edges in the planes an
    // image uses (z = 0 for 3D, z = w = 0 for 4D): no edge may be zero along its length.
    int zero2 = 0, zero3 = 0, zero4 = 0;
    float lo3 = 1e9f, hi3 = -1e9f;
    auto flat = [](float a, float b) { return std::fabs(a) < 1e-4f && std::fabs(b) < 1e-4f; };
    for (int y = 0; y < 24; ++y)
        for (int x = 0; x < 24; ++x) {
            // two points on the vertical edge x = const (and on the horizontal one for 3D)
            const float fx = (float)x, a = (float)y + 0.3f, b = (float)y + 0.7f;
            zero2 += flat(perlin2(fx, a, 0, 0, 3), perlin2(fx, b, 0, 0, 3));
            zero3 += flat(perlin3(fx, a, 0.0f, 0, 0, 0, 3), perlin3(fx, b, 0.0f, 0, 0, 0, 3));
            zero3 += flat(perlin3(a, fx, 0.0f, 0, 0, 0, 3), perlin3(b, fx, 0.0f, 0, 0, 0, 3));
            zero4 += flat(perlin4(fx, a, 0.0f, 0.0f, 0, 0, 0, 0, 3), perlin4(fx, b, 0.0f, 0.0f, 0, 0, 0, 0, 3));
            const float v = perlin3(fx, a, 0.0f, 0, 0, 0, 3);
            lo3 = std::min(lo3, v);
            hi3 = std::max(hi3, v);
        }
    CHECK(zero2 == 0);
    CHECK(zero3 == 0);
    CHECK(zero4 == 0);
    CHECK(hi3 - lo3 > 0.3f);
    // Still zero at the lattice points themselves, and bounded.
    CHECK(perlin3(3.0f, 5.0f, 7.0f) == doctest::Approx(0.0f).epsilon(1e-5));
    for (int k = 0; k < 4000; ++k) {
        const float t = (float)k * 0.137f;
        CHECK(std::fabs(perlin3(t, t * 0.71f + 0.3f, t * 0.39f)) <= 1.25f);
    }
}

TEST_CASE("REQ-NOISE-002: periodic noise repeats exactly for every basis and fractal mode") {
    for (NoiseBasis b : {NoiseBasis::Perlin, NoiseBasis::Value, NoiseBasis::WorleyF1, NoiseBasis::WorleyF2F1, NoiseBasis::Cell})
        for (FractalMode f : {FractalMode::FBM, FractalMode::Turbulence, FractalMode::Ridged, FractalMode::Billow}) {
            NoiseParams np;
            np.basis = b;
            np.fractal = f;
            np.octaves = 4;
            np.period[0] = 4;
            np.period[1] = 3;
            np.period[2] = 2;
            for (int k = 0; k < 20; ++k) {
                Vec3 p(0.13f * k + 0.05f, 0.21f * k + 0.5f, 0.37f * k);
                float v0 = fractalNoise3(np, p);
                CHECK(v0 == doctest::Approx(fractalNoise3(np, p + Vec3(4, 0, 0))).epsilon(1e-3));
                CHECK(v0 == doctest::Approx(fractalNoise3(np, p + Vec3(0, 3, 0))).epsilon(1e-3));
                CHECK(v0 == doctest::Approx(fractalNoise3(np, p + Vec3(0, 0, 2))).epsilon(1e-3));
            }
        }
}

TEST_CASE("REQ-NOISE-003: fractal noise stays within [0, 1]") {
    for (NoiseBasis b : {NoiseBasis::Perlin, NoiseBasis::Value, NoiseBasis::WorleyF1, NoiseBasis::WorleyF2, NoiseBasis::WorleyF2F1, NoiseBasis::Cell})
        for (FractalMode f : {FractalMode::FBM, FractalMode::Turbulence, FractalMode::Ridged, FractalMode::Billow}) {
            NoiseParams np;
            np.basis = b;
            np.fractal = f;
            float lo = 1e9f, hi = -1e9f;
            for (int k = 0; k < 4000; ++k) {
                float v = fractalNoise3(np, Vec3(0.173f * k, 0.091f * k + 3, 0.057f * k));
                lo = std::min(lo, v);
                hi = std::max(hi, v);
            }
            CHECK(lo >= -0.05f);
            CHECK(hi <= 1.05f);
            CHECK(hi - lo > 0.2f); // not degenerate
        }
}

TEST_CASE("REQ-NOISE-004: curl noise is approximately divergence free") {
    NoiseParams np;
    np.octaves = 2;
    const float e = 0.05f;
    double div = 0, mag = 0;
    for (int k = 0; k < 50; ++k) {
        Vec3 p(0.31f * k, 0.17f * k + 1, 0.23f * k + 2);
        Vec3 dx = curlNoise3(np, p + Vec3(e, 0, 0)) - curlNoise3(np, p - Vec3(e, 0, 0));
        Vec3 dy = curlNoise3(np, p + Vec3(0, e, 0)) - curlNoise3(np, p - Vec3(0, e, 0));
        Vec3 dz = curlNoise3(np, p + Vec3(0, 0, e)) - curlNoise3(np, p - Vec3(0, 0, e));
        div += std::abs((dx.x + dy.y + dz.z) / (2 * e));
        mag += length(curlNoise3(np, p));
    }
    CHECK(mag > 1.0);
    CHECK(div / mag < 0.15);
}

TEST_CASE("REQ-PARAM-003: ramps interpolate linear, constant and smooth") {
    Ramp r = Ramp::floatKeys({{0.0f, 0.0f}, {0.5f, 1.0f}, {1.0f, 0.0f}});
    CHECK(r.evalFloat(0.25f) == doctest::Approx(0.5f));
    CHECK(r.evalFloat(-1.0f) == 0.0f);
    CHECK(r.evalFloat(2.0f) == 0.0f);
    r.interp = Ramp::Interp::Constant;
    CHECK(r.evalFloat(0.49f) == 0.0f);
    CHECK(r.evalFloat(0.75f) == 1.0f);
    r.interp = Ramp::Interp::Smooth;
    CHECK(r.evalFloat(0.5f) == doctest::Approx(1.0f));
    {
        // Smooth never overshoots its keys, however unevenly they are spaced (alpha ramps stay 0..1),
        // passes through every key and is monotone between neighbours.
        Ramp s = Ramp::floatKeys({{0.0f, 0.0f}, {0.9f, 0.9f}, {0.95f, 1.0f}, {1.0f, 0.0f}});
        s.interp = Ramp::Interp::Smooth;
        float lo = 1e9f, hi = -1e9f, prev = s.evalFloat(0.0f);
        for (int k = 0; k <= 2000; ++k) {
            const float t = (float)k / 2000.0f, v = s.evalFloat(t);
            lo = std::min(lo, v);
            hi = std::max(hi, v);
            if (t <= 0.95f) CHECK(v >= prev - 1e-5f); // rising part stays rising
            prev = v;
        }
        CHECK(lo >= 0.0f);
        CHECK(hi <= 1.0f);
        CHECK(s.evalFloat(0.9f) == doctest::Approx(0.9f));
        CHECK(s.evalFloat(0.95f) == doctest::Approx(1.0f));
        // ... and is still smoother than linear: the midpoint of an ease between two flat ends.
        Ramp e = Ramp::floatKeys({{0.0f, 0.0f}, {0.5f, 0.0f}, {1.0f, 1.0f}});
        e.interp = Ramp::Interp::Smooth;
        CHECK(e.evalFloat(0.6f) < 0.2f); // leaves the flat key with zero slope
    }
    Ramp c = Ramp::fromJson(r.toJson(false));
    CHECK(c.keys.size() == 3);
    CHECK(c.interp == Ramp::Interp::Smooth);
    CHECK_THROWS(Ramp::fromJson(json::parse(R"({"keys":[]})")));
    Ramp col = Ramp::fromJson(json::parse(R"({"interp":"linear","keys":[{"pos":0,"value":[1,0,0]},{"pos":1,"value":[0,0,1,0.5]}]})"));
    CHECK(col.eval(0.5f).x == doctest::Approx(0.5f));
    CHECK(col.eval(1.0f).w == doctest::Approx(0.5f));
}

TEST_CASE("REQ-IO-001: PNG encoder writes valid 8 and 16 bit files") {
    Image img(5, 3);
    for (int y = 0; y < 3; ++y)
        for (int x = 0; x < 5; ++x) img.set(x, y, {x / 4.0f, y / 2.0f, 0.25f, 1.0f - x / 8.0f});
    for (int channels : {1, 2, 3, 4}) {
        std::vector<uint8_t> png = encodePng(img, channels, 8, false);
        int w, h, n;
        stbi_uc* p = stbi_load_from_memory(png.data(), (int)png.size(), &w, &h, &n, 0);
        REQUIRE(p != nullptr);
        CHECK(w == 5);
        CHECK(h == 3);
        CHECK(n == channels);
        CHECK(p[(1 * 5 + 4) * channels] == 255); // R of pixel (4,1)
        stbi_image_free(p);
    }
    std::vector<uint8_t> png16 = encodePng(img, 4, 16, false);
    CHECK(stbi_is_16_bit_from_memory(png16.data(), (int)png16.size()));
    int w, h, n;
    stbi_us* p = stbi_load_16_from_memory(png16.data(), (int)png16.size(), &w, &h, &n, 4);
    REQUIRE(p != nullptr);
    CHECK(p[(0 * 5 + 2) * 4] == 32768); // 0.5 * 65535 + 0.5
    CHECK(p[(2 * 5 + 0) * 4 + 1] == 65535);
    stbi_image_free(p);
}

TEST_CASE("REQ-IO-002: EXR half and float round-trip") {
    Image img(37, 21);
    for (int y = 0; y < 21; ++y)
        for (int x = 0; x < 37; ++x) img.set(x, y, {x * 0.5f - 3.0f, y * 100.0f, std::sin((float)x), 0.5f});
    for (bool half : {true, false})
        for (int channels : {1, 3, 4}) {
            std::vector<uint8_t> exr = encodeExr(img, channels, half);
            std::string err;
            auto back = decodeExr(exr.data(), exr.size(), &err);
            REQUIRE_MESSAGE(back != nullptr, err);
            CHECK(back->width == 37);
            CHECK(back->height == 21);
            CHECK(back->at(10, 5).x == doctest::Approx(img.at(10, 5).x).epsilon(half ? 1e-3 : 1e-6));
            if (channels >= 3) {
                CHECK(back->at(36, 20).y == doctest::Approx(2000.0f).epsilon(1e-3));
                CHECK(back->at(7, 3).z == doctest::Approx(std::sin(7.0f)).epsilon(half ? 1e-3 : 1e-6));
            }
            if (channels == 4) CHECK(back->at(0, 0).w == doctest::Approx(0.5f));
        }
    CHECK(halfToFloat(floatToHalf(1.0f)) == 1.0f);
    CHECK(halfToFloat(floatToHalf(-0.375f)) == -0.375f);
    CHECK(halfToFloat(floatToHalf(1e9f)) == doctest::Approx(65504.0f));
    CHECK(halfToFloat(floatToHalf(1e-6f)) == doctest::Approx(1e-6f).epsilon(0.05));
}

TEST_CASE("REQ-IO-003: sRGB encoding applies to colour channels only") {
    Image img(1, 1, Vec4(0.5f, 0.5f, 0.5f, 0.5f));
    std::vector<uint8_t> png = encodePng(img, 4, 8, true);
    int w, h, n;
    stbi_uc* p = stbi_load_from_memory(png.data(), (int)png.size(), &w, &h, &n, 4);
    REQUIRE(p != nullptr);
    CHECK(p[0] == 188); // linear 0.5 -> sRGB 0.735
    CHECK(p[3] == 128); // alpha stays linear
    stbi_image_free(p);
}

TEST_CASE("REQ-DATA-002: attribute references stay valid while more attributes are added") {
    Geometry g;
    g.addPoints(4);
    Attribute& uv = g.points.addFloat("uv", 2);
    for (int k = 0; k < 40; ++k) g.points.addFloat("extra" + std::to_string(k), 3);
    uv.setVec2(3, Vec2(0.25f, 0.75f)); // would be a dangling reference with a reallocating container
    CHECK(g.points.find("uv") == &uv);
    CHECK(g.points.find("uv")->getVec2(3).y == 0.75f);
    CHECK(g.points.all()[0].name == "P");
    CHECK(g.validate().empty());
}

TEST_CASE("REQ-DATA-004: deleting prims removes only the points those prims owned") {
    Geometry g = makeQuad();
    const int loose = g.addPoint({5, 0, 5}); // never referenced by a prim
    const int e = g.addPoint({2, 0, 0}), f = g.addPoint({2, 0, 1});
    g.addQuad(3, 2, f, e); // shares points 2 and 3 with the first quad
    (void)loose;
    {
        Geometry h = g;
        std::vector<uint8_t> del = {1, 0};
        h.deletePrims(del, true);
        CHECK(h.validate().empty());
        CHECK(h.primCount() == 1);
        CHECK(h.pointCount() == 5); // points 0 and 1 are gone; shared and loose points stay
    }
    {
        Geometry h = g;
        std::vector<uint8_t> del = {1, 1};
        h.deletePrims(del, true); // every prim deleted: their points go, the loose point stays
        CHECK(h.validate().empty());
        CHECK(h.primCount() == 0);
        REQUIRE(h.pointCount() == 1);
        CHECK(h.P(0).x == 5.0f);
    }
    {
        Geometry h = g;
        std::vector<uint8_t> del = {1, 1};
        h.deletePrims(del, false);
        CHECK(h.pointCount() == 7);
    }
}

TEST_CASE("REQ-DATA-001: concave polygons triangulate without leaving their outline") {
    // An L shape in the XZ plane (CCW seen from +Y), a concave quad (arrow head) and a convex quad.
    auto build = [](const std::vector<Vec3>& pts) {
        Geometry g;
        std::vector<int> ids;
        for (const Vec3& p : pts) ids.push_back(g.addPoint(p));
        g.addPrim(ids, true);
        return g;
    };
    auto areaOf = [](const Geometry& g, bool& allUp) {
        std::vector<int32_t> tv;
        g.triangleVertices(tv);
        double area = 0;
        allUp = true;
        for (size_t t = 0; t + 2 < tv.size(); t += 3) {
            const Vec3 a = g.P((size_t)g.vertexPoint[(size_t)tv[t]]), b = g.P((size_t)g.vertexPoint[(size_t)tv[t + 1]]), c = g.P((size_t)g.vertexPoint[(size_t)tv[t + 2]]);
            const Vec3 n = cross(b - a, c - a);
            area += 0.5 * length(n);
            if (n.y < -1e-6f) allUp = false; // a flipped triangle means it left the polygon
        }
        return area;
    };
    // CCW from +Y means the normal (Newell) points +Y: go around x→z clockwise when looking down -Y... use z,x order.
    const std::vector<Vec3> ell = {{0, 0, 0}, {0, 0, 2}, {1, 0, 2}, {1, 0, 1}, {2, 0, 1}, {2, 0, 0}};
    Geometry g = build(ell);
    bool up = false;
    CHECK(g.triangleCount() == 4);
    CHECK(areaOf(g, up) == doctest::Approx(3.0));
    CHECK(up);
    Geometry tri = g;
    tri.triangulate();
    CHECK(tri.validate().empty());
    CHECK(tri.primCount() == 4);
    CHECK(areaOf(tri, up) == doctest::Approx(3.0));
    CHECK(up);
    // Concave quad: reflex corner at index 2.
    Geometry arrow = build({{0, 0, 0}, {-1, 0, 2}, {0, 0, 1}, {1, 0, 2}});
    CHECK(areaOf(arrow, up) == doctest::Approx(1.0));
    CHECK(up);
    // A star with 5 reflex corners.
    std::vector<Vec3> star;
    for (int k = 0; k < 10; ++k) {
        const float a = -(float)k * 3.14159265f / 5.0f, r = (k % 2) ? 0.4f : 1.0f; // negative angle = CCW from +Y
        star.push_back({r * std::cos(a), 0, r * std::sin(a)});
    }
    Geometry sg = build(star);
    const double expected = 10 * 0.5 * 1.0 * 0.4 * std::sin(3.14159265 / 5.0);
    CHECK(areaOf(sg, up) == doctest::Approx(expected).epsilon(1e-4));
    CHECK(up);
    // Convex polygons keep the simple fan from corner 0.
    Geometry quad = makeQuad();
    std::vector<int> corners;
    quad.polygonTriangles(0, corners);
    CHECK(corners == std::vector<int>{0, 1, 2, 0, 2, 3});
}

TEST_CASE("REQ-DATA-005: resizing filters each axis on its own") {
    // 8x2 image: top row 0, bottom row 1, with a horizontal ramp in green.
    Image img(8, 2);
    for (int y = 0; y < 2; ++y)
        for (int x = 0; x < 8; ++x) img.set(x, y, Vec4((float)y, (float)x, 0, 1));
    // Shrink x by 4 (area average) while enlarging y by 2 (linear between pixel centres).
    const Image r = img.resized(2, 4);
    REQUIRE(r.width == 2);
    REQUIRE(r.height == 4);
    const float expectY[4] = {0.0f, 0.25f, 0.75f, 1.0f};
    for (int y = 0; y < 4; ++y) {
        CHECK(r.at(0, y).x == doctest::Approx(expectY[y]));
        CHECK(r.at(1, y).x == doctest::Approx(expectY[y]));
        CHECK(r.at(0, y).y == doctest::Approx(1.5f)); // mean of 0..3
        CHECK(r.at(1, y).y == doctest::Approx(5.5f)); // mean of 4..7
        CHECK(r.at(0, y).w == doctest::Approx(1.0f));
    }
    // Pure downscale keeps the mean; non-integer ratios too.
    const Image s = img.resized(3, 1);
    CHECK((s.at(0, 0).x + s.at(1, 0).x + s.at(2, 0).x) / 3 == doctest::Approx(0.5f));
    CHECK((s.at(0, 0).y + s.at(1, 0).y + s.at(2, 0).y) / 3 == doctest::Approx(3.5f));
    // Enlarging reproduces the source at matching centres and never overshoots.
    const Image big = img.resized(16, 2);
    const Image::Stats st = big.stats();
    CHECK(st.min.y >= 0.0f);
    CHECK(st.max.y <= 7.0f);
    CHECK(big.at(0, 0).y == doctest::Approx(0.0f));
    CHECK(big.at(15, 1).y == doctest::Approx(7.0f));
}

TEST_CASE("REQ-IO-002: the EXR reader rejects truncated and hostile files without reading past the buffer") {
    Image img(8, 4, Vec4(0.25f, 0.5f, 0.75f, 1));
    const std::vector<uint8_t> exr = encodeExr(img, 4, true);
    std::string err;
    // Every truncation fails cleanly. Each prefix is copied to an exactly-sized heap block so that a read
    // past the end is visible to sanitizers and guard-malloc.
    for (size_t n = 0; n < exr.size(); ++n) {
        std::vector<uint8_t> cut(exr.begin(), exr.begin() + (std::ptrdiff_t)n);
        CHECK_MESSAGE(decodeExr(cut.data(), cut.size(), &err) == nullptr, n);
    }
    // A header whose strings are not terminated inside the file.
    std::vector<uint8_t> open(exr.begin(), exr.begin() + 8);
    open.insert(open.end(), 64, (uint8_t)'A');
    CHECK(decodeExr(open.data(), open.size(), &err) == nullptr);
    CHECK(err.find("truncated") != std::string::npos);
    // A data window that claims a gigantic image must fail before anything is allocated.
    std::vector<uint8_t> huge = exr;
    const char key[] = "dataWindow";
    auto it = std::search(huge.begin(), huge.end(), key, key + sizeof key - 1);
    REQUIRE(it != huge.end());
    const size_t at = (size_t)(it - huge.begin()) + sizeof key + sizeof "box2i" + 4; // name\0 type\0 length
    const int32_t window[4] = {0, 0, 2000000000, 2000000000};
    std::memcpy(huge.data() + at, window, sizeof window);
    CHECK(decodeExr(huge.data(), huge.size(), &err) == nullptr);
    CHECK(err.find("too large") != std::string::npos);
    const int32_t wide[4] = {0, 0, 30000, 30000}; // within the per-axis limit, far more rows than the file holds
    std::memcpy(huge.data() + at, wide, sizeof wide);
    CHECK(decodeExr(huge.data(), huge.size(), &err) == nullptr);
}

TEST_CASE("REQ-NOISE-001: every basis stays finite for coordinates beyond the int range and for NaN") {
    const float nan = std::numeric_limits<float>::quiet_NaN(), inf = std::numeric_limits<float>::infinity();
    for (float c : {3.0e9f, -3.0e9f, 1.0e30f, -1.0e30f, inf, -inf, nan}) {
        CHECK(std::isfinite(perlin2(c, 0.3f, 0, 0, 1)));
        CHECK(std::isfinite(perlin3(0.3f, c, 0.7f, 0, 0, 0, 1)));
        CHECK(std::isfinite(perlin4(0.3f, 0.2f, c, 0.1f, 0, 0, 0, 0, 1)));
        CHECK(std::isfinite(value3(c, c, c, 0, 0, 0, 1)));
        CHECK(std::isfinite(worley2(c, 0.5f, 0, 0, 1, 1.0f).f1));
        CHECK(std::isfinite(worley3(0.5f, 0.5f, c, 0, 0, 0, 1, 1.0f).f1));
    }
}

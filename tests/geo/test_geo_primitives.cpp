// Tests for the generator nodes of src/nodes/geo (06-nodes-geometry.md §A1).
#include "geo_test_helpers.h"

#include <set>

using namespace geotest;
using doctest::Approx;

TEST_CASE("REQ-GEO-010: geo.box builds six independent faces") {
    TestGraph t;
    Node& box = t.add("geo.box", {{"size", json::array({1, 2, 3})}, {"center", json::array({1, 0, -1})}});
    auto g = t.geo(box);
    CHECK(g->pointCount() == 24);
    CHECK(g->primCount() == 6);
    BBox b = g->bounds();
    CHECK(b.size().x == Approx(1));
    CHECK(b.size().y == Approx(2));
    CHECK(b.size().z == Approx(3));
    CHECK(b.center().x == Approx(1));
    CHECK(b.center().z == Approx(-1));
    CHECK(totalArea(*g) == Approx(2 * (1 * 2 + 2 * 3 + 3 * 1)));
    // Flat normals: the stored N equals the winding normal and points away from the centre.
    const Attribute& N = attr(*g, "N");
    const std::vector<Vec3> wn = windingNormals(g);
    for (size_t i = 0; i < g->pointCount(); ++i) {
        CHECK(dot(wn[i], N.getVec3(i)) == Approx(1));
        CHECK(dot(N.getVec3(i), g->P(i) - Vec3(1, 0, -1)) > 0);
    }
    // Each face has a full 0-1 uv square.
    const Attribute& uv = attr(*g, "uv");
    for (size_t r = 0; r < g->primCount(); ++r) {
        float lo = 1, hi = 0;
        for (int k = 0; k < 4; ++k) {
            Vec2 u = uv.getVec2(g->primPoint(r, k));
            lo = std::min({lo, u.x, u.y});
            hi = std::max({hi, u.x, u.y});
        }
        CHECK(lo == 0.0f);
        CHECK(hi == 1.0f);
    }
    t.set(box, "divisions", 3);
    g = t.geo(box);
    CHECK(g->pointCount() == 6 * 16);
    CHECK(g->primCount() == 6 * 9);
    CHECK(totalArea(*g) == Approx(22));
    CHECK(countOutward(g, [&](size_t i) { return g->P(i) - Vec3(1, 0, -1); }) == (int)g->pointCount());
}

TEST_CASE("REQ-GEO-011: geo.sphere is a UV sphere with a duplicated seam") {
    TestGraph t;
    Node& s = t.add("geo.sphere", {{"radius", 2}, {"center", json::array({0, 1, 0})}});
    auto g = t.geo(s);
    const Vec3 c(0, 1, 0);
    CHECK(g->pointCount() == 17 * 33 - 2); // one point per pole row belongs to no triangle and is removed
    const Attribute& N = attr(*g, "N");
    const Attribute& uv = attr(*g, "uv");
    for (size_t i = 0; i < g->pointCount(); ++i) {
        CHECK(distance(g->P(i), c) == Approx(2).epsilon(1e-5));
        CHECK(dot(N.getVec3(i), normalize(g->P(i) - c)) == Approx(1).epsilon(1e-5));
    }
    // u seam: uv.x reaches 0 and 1 on separate points at the same position; v = 0 is the north pole.
    int seamPairs = 0;
    for (size_t i = 0; i < g->pointCount(); ++i)
        if (uv.getVec2(i).x == 0.0f)
            for (size_t j = 0; j < g->pointCount(); ++j)
                if (uv.getVec2(j).x == 1.0f && distance(g->P(i), g->P(j)) < 1e-5f) ++seamPairs;
    CHECK(seamPairs == 15); // every ring except the poles
    CHECK(g->P(0).y == Approx(3));
    CHECK(uv.getVec2(0).y == 0.0f);
    CHECK(countOutward(g, [&](size_t i) { return g->P(i) - c; }) == (int)g->pointCount());
    CHECK(totalArea(*g) == Approx(4 * kPi * 4).epsilon(0.02));
    // v_range 0-0.5: upper hemisphere dome, bounds halved in Y.
    t.set(s, "v_range", json::array({0, 0.5}));
    g = t.geo(s);
    BBox b = g->bounds();
    CHECK(b.min.y == Approx(1).epsilon(1e-5));
    CHECK(b.max.y == Approx(3));
    CHECK(b.size().x == Approx(4).epsilon(1e-3));
    CHECK(attr(*g, "uv").getVec2(g->pointCount() - 1).y == 1.0f); // renormalised to 0-1
}

TEST_CASE("REQ-GEO-012: geo.tube builds cylinders and cones around Y") {
    TestGraph t;
    Node& tube = t.add("geo.tube", {{"center", json::array({0, 1, 0})}});
    auto g = t.geo(tube);
    BBox b = g->bounds();
    CHECK(b.min.y == Approx(0));
    CHECK(b.max.y == Approx(2));
    CHECK(b.size().x == Approx(2));
    CHECK(b.size().z == Approx(2).epsilon(1e-3));
    CHECK(g->primCount() == 24);
    auto radial = [&](size_t i) { Vec3 p = g->P(i); return Vec3(p.x, 0, p.z); };
    CHECK(countOutward(g, radial) == (int)g->pointCount());
    // v = 0 is the top ring.
    const Attribute& uv = attr(*g, "uv");
    for (size_t i = 0; i < g->pointCount(); ++i)
        if (uv.getVec2(i).y == 0.0f) CHECK(g->P(i).y == Approx(2));
    // Caps add one fan triangle per column at each end.
    t.set(tube, "caps", true);
    g = t.geo(tube);
    CHECK(g->primCount() == 24 + 2 * 24);
    CHECK(countOutward(g, [&](size_t i) { return g->P(i) - Vec3(0, 1, 0); }) == (int)g->pointCount());
    // Top radius 0: cone with its apex on the axis.
    t.set(tube, "caps", false);
    t.set(tube, "radius", json::array({1, 0}));
    g = t.geo(tube);
    for (size_t i = 0; i < g->pointCount(); ++i)
        if (g->P(i).y > 1.999f) CHECK(length(Vec3(g->P(i).x, 0, g->P(i).z)) < 1e-5f);
    CHECK(countOutward(g, [&](size_t i) { return g->P(i) - Vec3(0, 1, 0); }) == (int)g->pointCount());
    const Attribute& N = attr(*g, "N");
    CHECK(N.getVec3(30).y > 0.4f); // cone normals tilt upward (slope 2:1)
}

TEST_CASE("REQ-GEO-013: geo.torus lies in XZ with points on the tube surface") {
    TestGraph t;
    Node& tor = t.add("geo.torus");
    auto g = t.geo(tor);
    BBox b = g->bounds();
    CHECK(b.size().x == Approx(2.5).epsilon(1e-3));
    CHECK(b.size().z == Approx(2.5).epsilon(2e-3));
    CHECK(b.size().y == Approx(0.5).epsilon(2e-3));
    auto ringPoint = [&](size_t i) { Vec3 p = g->P(i); return normalize(Vec3(p.x, 0, p.z)); };
    for (size_t i = 0; i < g->pointCount(); ++i) CHECK(distance(g->P(i), ringPoint(i)) == Approx(0.25).epsilon(1e-4));
    CHECK(countOutward(g, [&](size_t i) { return g->P(i) - ringPoint(i); }) == (int)g->pointCount());
    CHECK(g->primCount() == 12 * 32);
}

TEST_CASE("REQ-GEO-014: geo.disk builds disks, rings and sectors") {
    TestGraph t;
    Node& d = t.add("geo.disk", {{"inner_radius", 0.5}, {"segments", 256}, {"rings", 3}});
    auto g = t.geo(d);
    CHECK(totalArea(*g) == Approx(kPi * (1 - 0.25)).epsilon(0.005));
    const Attribute& uv = attr(*g, "uv");
    for (size_t i = 0; i < g->pointCount(); ++i) {
        const float r = length(g->P(i)), v = uv.getVec2(i).y;
        if (std::abs(r - 0.5f) < 1e-4f) CHECK(v == 0.0f);
        if (std::abs(r - 1.0f) < 1e-4f) CHECK(v == 1.0f);
        CHECK(uv.getVec2(i).x >= 0.0f);
        CHECK(uv.getVec2(i).x <= 1.0f);
    }
    // Normals follow the orientation (and match the winding).
    const char* orients[] = {"xz", "xy", "zy"};
    const Vec3 expect[] = {{0, 1, 0}, {0, 0, 1}, {1, 0, 0}};
    for (int o = 0; o < 3; ++o) {
        t.set(d, "orientation", orients[o]);
        g = t.geo(d);
        CAPTURE(orients[o]);
        CHECK(countOutward(g, [&](size_t) { return expect[o]; }) == (int)g->pointCount());
        CHECK(dot(attr(*g, "N").getVec3(0), expect[o]) == Approx(1));
    }
    // Full disk, planar uv: centre maps to (0.5, 0.5) and the bounding square to 0-1.
    t.set(d, "inner_radius", 0);
    t.set(d, "orientation", "xz");
    t.set(d, "uv_mode", "planar");
    g = t.geo(d);
    CHECK(totalArea(*g) == Approx(kPi).epsilon(0.005));
    const Attribute& uvp = attr(*g, "uv");
    CHECK(uvp.getVec2(0).x == Approx(0.5));
    CHECK(uvp.getVec2(0).y == Approx(0.5));
    for (size_t i = 0; i < g->pointCount(); ++i) {
        CHECK(uvp.getVec2(i).x >= -1e-6f);
        CHECK(uvp.getVec2(i).y <= 1 + 1e-6f);
        CHECK(uvp.getVec2(i).y == Approx(0.5f + 0.5f * g->P(i).z).epsilon(1e-5)); // image top toward -Z (as geo.grid)
    }
    CHECK(countOutward(g, [&](size_t) { return Vec3(0, 1, 0); }) == (int)g->pointCount());
    // Sector: 90 degrees has a quarter of the area.
    t.set(d, "arc", json::array({0, 90}));
    CHECK(totalArea(*t.geo(d)) == Approx(kPi / 4).epsilon(0.005));
}

TEST_CASE("REQ-GEO-015: geo.circle is one polyline with curveu") {
    TestGraph t;
    Node& c = t.add("geo.circle", {{"radius", 2}, {"segments", 256}});
    auto g = t.geo(c);
    REQUIRE(g->primCount() == 1);
    CHECK(g->primClosed[0] == 1);
    CHECK(g->pointCount() == 256);
    for (size_t i = 0; i < g->pointCount(); ++i) CHECK(length(g->P(i)) == Approx(2).epsilon(1e-5));
    CHECK(primLength(*g, 0) == Approx(2 * kPi * 2).epsilon(0.001));
    CHECK(attr(*g, "curveu").getFloat(128) == Approx(0.5));
    // Open quarter arc: from +X counter-clockwise (seen from +Y) to -Z.
    t.set(c, "closed", false);
    t.set(c, "arc", json::array({0, 90}));
    g = t.geo(c);
    CHECK(g->primClosed[0] == 0);
    CHECK(g->pointCount() == 257);
    CHECK(primLength(*g, 0) == Approx(2 * kPi * 2 * 0.25).epsilon(0.001));
    CHECK(g->P(0).x == Approx(2));
    CHECK(g->P(256).z == Approx(-2));
    const Attribute& cu = attr(*g, "curveu");
    CHECK(cu.getFloat(0) == 0.0f);
    CHECK(cu.getFloat(256) == Approx(1));
    for (size_t i = 1; i < g->pointCount(); ++i) CHECK(cu.getFloat(i) > cu.getFloat(i - 1));
    t.set(c, "orientation", "xy");
    CHECK(t.geo(c)->P(256).y == Approx(2));
}

TEST_CASE("REQ-GEO-016: geo.line has evenly spaced points") {
    TestGraph t;
    Node& l = t.add("geo.line", {{"origin", json::array({1, 2, 3})}, {"direction", json::array({0, 0, 2})}, {"length", 4}, {"points", 5}});
    auto g = t.geo(l);
    CHECK(g->pointCount() == 5);
    REQUIRE(g->primCount() == 1);
    CHECK(g->primClosed[0] == 0);
    CHECK(distance(g->P(0), Vec3(1, 2, 3)) < 1e-6f);
    CHECK(distance(g->P(4), Vec3(1, 2, 7)) < 1e-5f);
    const Attribute& cu = attr(*g, "curveu");
    for (int k = 0; k < 5; ++k) {
        CHECK(cu.getFloat(k) == Approx(k / 4.0));
        if (k) CHECK(distance(g->P(k), g->P(k - 1)) == Approx(1));
    }
    t.set(l, "direction", json::array({0, 0, 0})); // degenerate direction falls back to +Y
    CHECK(t.geo(l)->P(4).y == Approx(6));
}

TEST_CASE("REQ-GEO-017: geo.spiral radius, height and total rotation") {
    TestGraph t;
    Node& s = t.add("geo.spiral", {{"radius_start", 1}, {"radius_end", 2}, {"height", 3}, {"turns", 2.5}, {"points", 200}});
    auto g = t.geo(s);
    CHECK(g->pointCount() == 200);
    const Vec3 a = g->P(0), b = g->P(199);
    CHECK(length(Vec3(a.x, 0, a.z)) == Approx(1));
    CHECK(a.y == Approx(0));
    CHECK(length(Vec3(b.x, 0, b.z)) == Approx(2));
    CHECK(b.y == Approx(3));
    double total = 0;
    for (size_t i = 1; i < g->pointCount(); ++i) {
        const double a0 = std::atan2(-g->P(i - 1).z, g->P(i - 1).x), a1 = std::atan2(-g->P(i).z, g->P(i).x);
        double d = a1 - a0;
        while (d > kPi) d -= 2 * kPi;
        while (d < -kPi) d += 2 * kPi;
        total += d;
    }
    CHECK(total * kRadToDeg == Approx(2.5 * 360).epsilon(1e-4));
    CHECK(attr(*g, "curveu").getFloat(199) == Approx(1));
}

TEST_CASE("REQ-GEO-018: geo.curve interpolates control points") {
    TestGraph t;
    Node& c = t.add("geo.curve", {{"points", "0 0 0, 0 1 0, 1 1 0, 2 0 1"}, {"segments", 4}});
    const Vec3 cp[4] = {{0, 0, 0}, {0, 1, 0}, {1, 1, 0}, {2, 0, 1}};
    // catmull_rom (default) passes through every control point.
    auto g = t.geo(c);
    CHECK(g->pointCount() == 3 * 4 + 1);
    for (int k = 0; k < 4; ++k) CHECK(distance(g->P(k * 4), cp[k]) < 1e-5f);
    CHECK(attr(*g, "curveu").getFloat(12) == Approx(1));
    // polyline: the control points as they are.
    t.set(c, "interpolation", "polyline");
    g = t.geo(c);
    CHECK(g->pointCount() == 4);
    for (int k = 0; k < 4; ++k) CHECK(distance(g->P(k), cp[k]) < 1e-6f);
    t.set(c, "closed", true);
    g = t.geo(c);
    CHECK(g->primClosed[0] == 1);
    // bezier: passes through the end points, not (in general) the inner ones.
    t.set(c, "closed", false);
    t.set(c, "interpolation", "bezier");
    g = t.geo(c);
    CHECK(distance(g->P(0), cp[0]) < 1e-6f);
    CHECK(distance(g->P(g->pointCount() - 1), cp[3]) < 1e-5f);
    CHECK(distance(g->P(4), cp[1]) > 0.1f);
    // Malformed strings fail with a message.
    for (const char* bad : {"0 0, 1 1 1", "a b c, 1 2 3", "1 2 3", "", "1 2 3 4, 0 0 0"}) {
        t.set(c, "points", bad);
        CAPTURE(bad);
        CHECK(!t.cookError(c).empty());
    }
}

TEST_CASE("REQ-GEO-023: geo.slash builds a crescent with Alpha") {
    TestGraph t;
    Node& s = t.add("geo.slash", {{"segments", 40}, {"rows", 4}});
    auto g = t.geo(s);
    CHECK(g->pointCount() == 41 * 5);
    CHECK(g->primCount() == 40 * 4);
    const Attribute& uv = attr(*g, "uv");
    const Attribute& alpha = attr(*g, "Alpha");
    float amin = 1e9f, amax = -1e9f;
    for (size_t i = 0; i < g->pointCount(); ++i) {
        const Vec3 p = g->P(i);
        const float ang = std::atan2(-p.z, p.x) * kRadToDeg;
        amin = std::min(amin, ang);
        amax = std::max(amax, ang);
        const Vec2 u = uv.getVec2(i);
        CHECK(u.x >= 0.0f);
        CHECK(u.x <= 1.0f);
        CHECK(u.y >= 0.0f);
        CHECK(u.y <= 1.0f);
        if (u.y == 1.0f) CHECK(length(p) == Approx(1)); // outer edge on the radius
        if (u.x == 0.0f || u.x == 1.0f) {
            CHECK(length(p) == Approx(1)); // zero width at both ends
            CHECK(alpha.getFloat(i) == 0.0f);
        }
        if (u.x == 0.5f) {
            CHECK(alpha.getFloat(i) == Approx(1));
            if (u.y == 0.0f) CHECK(length(p) == Approx(1 - 0.35)); // full width in the middle
        }
    }
    CHECK(amax - amin == Approx(140).epsilon(1e-4));
    // Faces point along +Y for the xz orientation.
    const std::vector<Vec3> wn = windingNormals(g);
    CHECK(wn[2 * 41 + 20].y == Approx(1));
    // cone_angle lifts the inner edge out of the plane.
    t.set(s, "cone_angle", 20);
    g = t.geo(s);
    CHECK(g->bounds().size().y > 0.05f);
}

TEST_CASE("REQ-GEO-024: geo.lightning trunk, branches and seeds") {
    TestGraph t;
    Node& l = t.add("geo.lightning", {{"seed", 3}});
    auto g = t.geo(l);
    REQUIRE(g->primCount() == 4);
    const Attribute& br = attr(*g, "branch", AttribOwner::Primitive);
    CHECK(br.i[0] == 0);
    CHECK(br.i[1] == 1);
    CHECK(g->primVertexCount(0) == 65);
    CHECK(distance(g->P(g->primPoint(0, 0)), Vec3(0, 2, 0)) < 1e-6f);
    CHECK(distance(g->P(g->primPoint(0, 64)), Vec3(0, 0, 0)) < 1e-6f);
    const Attribute& w = attr(*g, "width");
    CHECK(w.getFloat(g->primPoint(0, 10)) == 1.0f);
    CHECK(w.getFloat(g->primPoint(1, 1)) < 1.0f);
    CHECK(attr(*g, "curveu").getFloat(g->primPoint(0, 64)) == Approx(1));
    float dev = 0;
    for (int k = 0; k < 65; ++k) dev = std::max(dev, length(Vec3(g->P(g->primPoint(0, k)).x, 0, g->P(g->primPoint(0, k)).z)));
    CHECK(dev > 0.05f); // the trunk is displaced
    // Same seed -> identical; another seed -> different shape.
    auto g2 = t.geo(l);
    t.set(l, "seed", 4);
    auto g3 = t.geo(l);
    float same = 0, diff = 0;
    for (int k = 0; k < 65; ++k) {
        same = std::max(same, distance(g->P(k), g2->P(k)));
        diff = std::max(diff, distance(g->P(k), g3->P(k)));
    }
    CHECK(same == 0.0f);
    CHECK(diff > 0.01f);
    // amplitude 0 -> straight trunk.
    t.set(l, "amplitude", 0);
    t.set(l, "branches", 0);
    g = t.geo(l);
    CHECK(g->primCount() == 1);
    for (size_t i = 0; i < g->pointCount(); ++i) CHECK(length(Vec3(g->P(i).x, 0, g->P(i).z)) < 1e-6f);
}

TEST_CASE("REQ-GEO-025: geo.crossplanes are evenly rotated around the axis") {
    TestGraph t;
    Node& c = t.add("geo.crossplanes", {{"count", 3}, {"size", json::array({2, 4})}});
    auto g = t.geo(c);
    REQUIRE(g->primCount() == 3);
    const std::vector<Vec3> wn = windingNormals(g);
    for (int k = 0; k < 3; ++k) {
        const Vec3 n = wn[k * 4];
        CHECK(std::abs(n.y) < 1e-6f); // the planes contain the Y axis
        const Vec3 m = wn[((k + 1) % 3) * 4];
        CHECK(std::abs(dot(n, m)) == Approx(std::cos(60 * kDegToRad)));
    }
    CHECK(g->bounds().size().y == Approx(4));
    const Attribute& uv = attr(*g, "uv");
    for (int k = 0; k < 3; ++k) {
        CHECK(uv.getVec2(k * 4).x == 0.0f);
        CHECK(uv.getVec2(k * 4 + 2).y == 1.0f);
        CHECK(g->P(k * 4).y == Approx(2)); // v = 0 at the top
    }
    t.set(c, "axis", "x");
    t.set(c, "count", 4);
    g = t.geo(c);
    CHECK(g->primCount() == 4);
    for (const Vec3& n : windingNormals(g)) CHECK(std::abs(n.x) < 1e-6f);
}

TEST_CASE("REQ-GEO-031: geo.pointcloud fills shapes reproducibly") {
    TestGraph t;
    Node& pc = t.add("geo.pointcloud", {{"count", 4000}, {"size", json::array({2, 1, 4})}, {"center", json::array({1, 2, 3})}});
    const Vec3 c(1, 2, 3), h(1, 0.5f, 2);
    const char* shapes[] = {"box", "sphere", "sphere_surface", "disk", "ring"};
    for (const char* shape : shapes) {
        CAPTURE(shape);
        t.set(pc, "shape", shape);
        auto g = t.geo(pc);
        CHECK(g->pointCount() == 4000);
        CHECK(g->primCount() == 0);
        Vec3 mean(0);
        for (size_t i = 0; i < g->pointCount(); ++i) {
            const Vec3 q = (g->P(i) - c);
            const Vec3 e = q / h;
            const std::string s = shape;
            if (s == "box") CHECK((std::abs(e.x) <= 1.0001f && std::abs(e.y) <= 1.0001f && std::abs(e.z) <= 1.0001f));
            if (s == "sphere") CHECK(length(e) <= 1.0001f);
            if (s == "sphere_surface") CHECK(length(e) == Approx(1).epsilon(1e-4));
            if (s == "disk") CHECK((q.y == Approx(0) && e.x * e.x + e.z * e.z <= 1.0002f));
            if (s == "ring") CHECK((q.y == Approx(0) && e.x * e.x + e.z * e.z == Approx(1).epsilon(1e-4)));
            mean += g->P(i);
        }
        mean /= (float)g->pointCount();
        CHECK(distance(mean, c) < 0.06f);
        CHECK(attr(*g, "id").i[3999] == 3999);
    }
    // Reproducible with the same seed, different with another.
    auto a = t.geo(pc);
    t.set(pc, "seed", 1);
    auto b = t.geo(pc);
    t.set(pc, "seed", 0);
    auto a2 = t.geo(pc);
    CHECK(distance(a->P(10), a2->P(10)) == 0.0f);
    CHECK(distance(a->P(10), b->P(10)) > 0.0f);
    // Uniform in the ball: about 1/8 of the points lie within half the radius.
    t.set(pc, "shape", "sphere");
    t.set(pc, "size", json::array({2, 2, 2}));
    auto g = t.geo(pc);
    int inner = 0;
    for (size_t i = 0; i < g->pointCount(); ++i) inner += distance(g->P(i), c) < 0.5f ? 1 : 0;
    CHECK(inner / 4000.0 == Approx(0.125).epsilon(0.2));
}

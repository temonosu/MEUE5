// Tests for the curve and copy nodes of src/nodes/geo (06-nodes-geometry.md §A1), plus metadata.
#include "geo_test_helpers.h"

#include <chrono>
#include <map>

using namespace geotest;
using doctest::Approx;

namespace {

// testgeo.movers: 3 points whose numbering rotates every frame; point with id k sits at x = k + 0.1 * frame, z = 0.
struct RegisterGeoTestNodes {
    RegisterGeoTestNodes() {
        NodeTypeDef d;
        d.name = "testgeo.movers";
        d.label = "Movers";
        d.outputs = {geoOut()};
        d.time = TimeBehavior::Dependent;
        d.cook = [](CookContext& ctx) {
            auto g = std::make_shared<Geometry>();
            Attribute& id = g->points.addInt("id");
            const int f = (int)std::lround(ctx.frame());
            for (int k = 0; k < 3; ++k) {
                const int pid = (k + f) % 3;
                const int p = g->addPoint(Vec3((float)pid + 0.1f * (float)ctx.frame(), 0, 0));
                id.i[p] = pid;
            }
            ctx.setOutput(g);
        };
        NodeRegistry::instance().add(d);
    }
} registerGeoTestNodes;

} // namespace

TEST_CASE("REQ-GEO-019: geo.resample count mode is equal in arc length, not in chord, on bent curves") {
    TestGraph t;
    Node& c = t.add("geo.curve", {{"points", "0 0 0, 1 0 0, 1 3 0"}, {"interpolation", "polyline"}}); // an L of length 4
    Node& r = t.add("geo.resample", {{"segments", 3}});
    t.link(c, r);
    auto g = t.geo(r);
    REQUIRE(g->primVertexCount(0) == 4);
    // Arc length along the original polyline: x + y on this L. Spacing 4/3 everywhere.
    for (int k = 0; k < 4; ++k) {
        const Vec3 p = g->P(g->primPoint(0, k));
        CHECK(p.x + p.y == Approx(k * 4.0 / 3.0).epsilon(0.01));
    }
    // The chord across the corner is shorter than the arc (1.054 instead of 1.333); the straight ones are not.
    CHECK(distance(g->P(g->primPoint(0, 0)), g->P(g->primPoint(0, 1))) == Approx(std::sqrt(1.0 + 1.0 / 9.0)).epsilon(0.01));
    CHECK(distance(g->P(g->primPoint(0, 1)), g->P(g->primPoint(0, 2))) == Approx(4.0 / 3.0).epsilon(0.01));
    CHECK(distance(g->P(g->primPoint(0, 2)), g->P(g->primPoint(0, 3))) == Approx(4.0 / 3.0).epsilon(0.01));
}

TEST_CASE("REQ-GEO-019: geo.resample spaces points evenly and interpolates attributes") {
    TestGraph t;
    Node& c = t.add("geo.curve", {{"points", "0 0 0, 1 0 0, 1 3 0"}, {"interpolation", "polyline"}});
    Node& w = t.add("geo.wrangle", {{"code", "@heat = @P.y * 2;"}});
    Node& grid = t.add("geo.grid", {{"rows", 1}, {"columns", 1}});
    Node& m = t.add("geo.merge");
    Node& r = t.add("geo.resample", {{"segments", 8}});
    t.link(c, w);
    t.link(w, m);
    t.link(grid, m);
    t.link(m, r);
    auto g = t.geo(r);
    REQUIRE(g->primCount() == 2);
    // The grid polygon passes through unchanged.
    CHECK(g->primClosed[0] == 1);
    CHECK(g->primVertexCount(0) == 4);
    CHECK(totalArea(*g) == Approx(4));
    const size_t cp = 1;
    REQUIRE(g->primVertexCount(cp) == 9);
    for (int k = 1; k < 9; ++k) CHECK(distance(g->P(g->primPoint(cp, k)), g->P(g->primPoint(cp, k - 1))) == Approx(0.5).epsilon(0.01));
    CHECK(distance(g->P(g->primPoint(cp, 0)), Vec3(0, 0, 0)) < 1e-6f);
    CHECK(distance(g->P(g->primPoint(cp, 8)), Vec3(1, 3, 0)) < 1e-5f);
    const Attribute& heat = attr(*g, "heat");
    const Attribute& cu = attr(*g, "curveu");
    for (int k = 0; k < 9; ++k) {
        const int p = g->primPoint(cp, k);
        CHECK(heat.getFloat(p) == Approx(g->P(p).y * 2).epsilon(1e-5)); // linearly interpolated
        CHECK(cu.getFloat(p) == Approx(k / 8.0));
    }
    // length mode: equal spacing close to the requested length (straight line so chords equal arcs).
    Node& line = t.add("geo.line", {{"direction", json::array({1, 0, 0})}, {"length", 4}, {"points", 3}});
    Node& r3 = t.add("geo.resample", {{"mode", "length"}, {"length", 0.3}});
    t.link(line, r3);
    g = t.geo(r3);
    REQUIRE(g->primVertexCount(0) == 14); // round(4 / 0.3) = 13 segments
    for (int k = 1; k < 14; ++k) CHECK(distance(g->P(g->primPoint(0, k)), g->P(g->primPoint(0, k - 1))) == Approx(4.0 / 13).epsilon(0.01));
    // Empty input -> empty output.
    Node& e = t.add("geo.merge");
    Node& r2 = t.add("geo.resample");
    t.link(e, r2);
    CHECK(t.geo(r2)->pointCount() == 0);
}

TEST_CASE("REQ-GEO-020: geo.curveframe adds orthonormal parallel-transport frames") {
    TestGraph t;
    Node& c = t.add("geo.curve", {{"points", "0 0 0, 1 1 0, 2 0 1, 3 2 2, 1 3 0"}});
    Node& f = t.add("geo.curveframe");
    t.link(c, f);
    auto g = t.geo(f);
    const Attribute& T = attr(*g, "tangentu");
    const Attribute& N = attr(*g, "N");
    const Attribute& U = attr(*g, "up");
    for (size_t i = 0; i < g->pointCount(); ++i) {
        const Vec3 a = T.getVec3(i), b = N.getVec3(i), u = U.getVec3(i);
        CHECK(length(a) == Approx(1).epsilon(1e-4));
        CHECK(length(b) == Approx(1).epsilon(1e-4));
        CHECK(length(u) == Approx(1).epsilon(1e-4));
        CHECK(std::abs(dot(a, b)) < 1e-4f);
        CHECK(std::abs(dot(a, u)) < 1e-4f);
        CHECK(std::abs(dot(b, u)) < 1e-4f);
        if (i > 0) CHECK(dot(U.getVec3(i - 1), u) > 0.5f); // smooth: no flips between neighbours
    }
    // Straight line: identical frames everywhere (no twist), tangent = direction, up = hint made perpendicular.
    Node& l = t.add("geo.line", {{"direction", json::array({1, 1, 0})}, {"points", 6}});
    Node& f2 = t.add("geo.curveframe", {{"tangent_attribute", "tan"}});
    t.link(l, f2);
    g = t.geo(f2);
    const Vec3 dir = normalize(Vec3(1, 1, 0));
    for (size_t i = 0; i < g->pointCount(); ++i) {
        CHECK(dot(attr(*g, "tan").getVec3(i), dir) == Approx(1));
        CHECK(distance(attr(*g, "up").getVec3(i), normalize(Vec3(-1, 1, 0))) < 1e-5f);
        CHECK(distance(attr(*g, "N").getVec3(i), Vec3(0, 0, 1)) < 1e-5f);
    }
    t.set(f2, "tangent_attribute", "P");
    CHECK(!t.cookError(f2).empty());
}

TEST_CASE("REQ-GEO-021: geo.sweep builds ribbons, tubes and crosses along curves") {
    TestGraph t;
    Node& l = t.add("geo.line", {{"direction", json::array({1, 0, 0})}, {"length", 2}, {"points", 5}});
    Node& w = t.add("geo.wrangle", {{"code", "@Cd = set(@P.x, 0, 0); @Alpha = 0.5;"}});
    Node& s = t.add("geo.sweep", {{"width", 0.4}});
    t.link(l, w);
    t.link(w, s);
    auto g = t.geo(s);
    CHECK(g->pointCount() == 10);
    CHECK(g->primCount() == (5 - 1) * 1);
    const Attribute& uv = attr(*g, "uv");
    for (int k = 0; k < 5; ++k) {
        CHECK(distance(g->P(k * 2), g->P(k * 2 + 1)) == Approx(0.4)); // ribbon width
        CHECK(uv.getVec2(k * 2).x == Approx(k / 4.0));
        CHECK(uv.getVec2(k * 2).y == 0.0f);
        CHECK(uv.getVec2(k * 2 + 1).y == 1.0f);
    }
    CHECK(uv.getVec2(0).x == 0.0f);
    CHECK(uv.getVec2(9).x == Approx(1));
    CHECK(countOutward(g, [](size_t) { return Vec3(0, 1, 0); }) == 10); // the ribbon faces `up`
    CHECK(attr(*g, "Cd").getVec3(8).x == Approx(2));                   // carried from the curve
    CHECK(attr(*g, "Alpha").getFloat(3) == Approx(0.5));
    CHECK(attr(*g, "curveu").getFloat(9) == Approx(1));
    // width_ramp 0 -> 1: zero width at the start.
    t.set(s, "width_ramp", ramp01(0, 1));
    g = t.geo(s);
    CHECK(distance(g->P(0), g->P(1)) < 1e-6f);
    CHECK(distance(g->P(8), g->P(9)) == Approx(0.4));
    CHECK(distance(g->P(4), g->P(5)) == Approx(0.2));
    // Tube: (points-1) x columns faces, radius = width / 2, outward normals.
    t.set(s, "width_ramp", ramp01(1, 1));
    t.set(s, "mode", "tube");
    t.set(s, "columns", 6);
    g = t.geo(s);
    CHECK(g->primCount() == 4 * 6);
    for (size_t i = 0; i < g->pointCount(); ++i) CHECK(length(Vec3(0, g->P(i).y, g->P(i).z)) == Approx(0.2));
    CHECK(countOutward(g, [&](size_t i) { return Vec3(0, g->P(i).y, g->P(i).z); }) == (int)g->pointCount());
    // Cross: two ribbons.
    t.set(s, "mode", "cross");
    g = t.geo(s);
    CHECK(g->primCount() == 4 * 2);
    BBox b = g->bounds();
    CHECK(b.size().y == Approx(0.4));
    CHECK(b.size().z == Approx(0.4));
    // uv length mode: u = arc length x uv_scale.
    t.set(s, "mode", "ribbon");
    t.set(s, "uv_mode", "length");
    t.set(s, "uv_scale", 2);
    g = t.geo(s);
    CHECK(attr(*g, "uv").getVec2(9).x == Approx(4));
    // Twist 90 degrees: the end of the ribbon is vertical.
    t.set(s, "uv_mode", "normalized");
    t.set(s, "twist", 90);
    g = t.geo(s);
    CHECK(std::abs(g->P(9).y - g->P(8).y) == Approx(0.4));
}

TEST_CASE("REQ-GEO-022: geo.revolve turns profiles into surfaces of revolution") {
    TestGraph t;
    Node& l = t.add("geo.line", {{"origin", json::array({1, 0, 0})}, {"length", 2}, {"points", 3}});
    Node& r = t.add("geo.revolve", {{"segments", 16}});
    t.link(l, r);
    auto g = t.geo(r);
    CHECK(g->pointCount() == 17 * 3);
    CHECK(g->primCount() == 16 * 2);
    for (size_t i = 0; i < g->pointCount(); ++i) CHECK(length(Vec3(g->P(i).x, 0, g->P(i).z)) == Approx(1));
    BBox b = g->bounds();
    CHECK(b.min.y == Approx(0));
    CHECK(b.max.y == Approx(2));
    auto radial = [&](size_t i) { return Vec3(g->P(i).x, 0, g->P(i).z); };
    CHECK(countOutward(g, radial) == (int)g->pointCount());
    for (size_t i = 0; i < g->pointCount(); ++i) CHECK(dot(attr(*g, "N").getVec3(i), normalize(radial(i))) == Approx(1).epsilon(1e-4));
    const Attribute& uv = attr(*g, "uv");
    CHECK(uv.getVec2(g->pointCount() - 1).x == 1.0f);
    CHECK(uv.getVec2(2).y == Approx(1)); // v = profile curveu
    // Cone from a slanted profile: radius 1 at the bottom, 0 at the top.
    Node& c = t.add("geo.curve", {{"points", "1 0 0, 0 1 0"}, {"interpolation", "polyline"}});
    Node& r2 = t.add("geo.revolve", {{"segments", 64}});
    t.link(c, r2);
    g = t.geo(r2);
    for (size_t i = 0; i < g->pointCount(); ++i) CHECK(length(Vec3(g->P(i).x, 0, g->P(i).z)) == Approx(1 - g->P(i).y).epsilon(1e-5));
    CHECK(totalArea(*g) == Approx(kPi * std::sqrt(2.0)).epsilon(0.005)); // lateral area pi * r * slant
    // angle < 360 leaves an open half surface on the -Z side (right-hand rotation about +Y).
    t.set(r, "angle", 180);
    g = t.geo(r);
    b = g->bounds();
    CHECK(b.max.z == Approx(0).epsilon(1e-5));
    CHECK(b.min.z == Approx(-1));
    CHECK(distance(g->P(0), g->P(16 * 3)) == Approx(2)); // first and last rings do not meet
    CHECK(countOutward(g, radial) == (int)g->pointCount());
}

TEST_CASE("REQ-GEO-026: geo.connectpoints joins points in order") {
    TestGraph t;
    Node& pc = t.add("geo.pointcloud", {{"count", 10}, {"shape", "box"}});
    Node& cp = t.add("geo.connectpoints");
    t.link(pc, cp);
    auto g = t.geo(cp);
    REQUIRE(g->primCount() == 1);
    CHECK(g->primClosed[0] == 0);
    CHECK(g->pointCount() == 10);
    for (int k = 0; k < 10; ++k) CHECK(g->primPoint(0, k) == k);
    CHECK(attr(*g, "curveu").getFloat(9) == Approx(1));
    CHECK(attr(*g, "id").i[5] == 5); // point attributes are kept
    // Sort by an attribute (ascending): key = -ptnum reverses the order.
    Node& w = t.add("geo.wrangle", {{"code", "@key = -@ptnum;"}});
    t.link(pc, w);
    t.link(w, cp);
    t.set(cp, "sort_attribute", "key");
    t.set(cp, "closed", true);
    g = t.geo(cp);
    CHECK(g->primClosed[0] == 1);
    for (int k = 0; k < 10; ++k) CHECK(g->primPoint(0, k) == 9 - k);
    // Unknown attribute: warning, point order.
    t.set(cp, "sort_attribute", "nothing");
    CHECK(t.geo(cp)->primPoint(0, 0) == 0);
}

TEST_CASE("REQ-GEO-027: geo.carve cuts curves by curveu range") {
    TestGraph t;
    Node& c = t.add("geo.curve", {{"points", "0 0 0, 1 0 0, 1 3 0"}, {"interpolation", "polyline"}});
    Node& cv = t.add("geo.carve", {{"start", 0.1}, {"end", 0.9}});
    t.link(c, cv);
    auto g = t.geo(cv);
    REQUIRE(g->primCount() == 1);
    CHECK(primLength(*g, 0) == Approx(4 * 0.8));
    const int n = g->primVertexCount(0);
    CHECK(n == 3);
    CHECK(distance(g->P(g->primPoint(0, 0)), Vec3(0.4f, 0, 0)) < 1e-5f);
    CHECK(distance(g->P(g->primPoint(0, n - 1)), Vec3(1, 2.6f, 0)) < 1e-5f);
    CHECK(attr(*g, "curveu").getFloat(g->primPoint(0, n - 1)) == Approx(1));
    t.set(cv, "start", 0.25);
    t.set(cv, "end", 0.6);
    g = t.geo(cv);
    CHECK(primLength(*g, 0) == Approx(4 * 0.35));
    t.set(cv, "start", 0.7);
    g = t.geo(cv);
    CHECK(g->primCount() == 0);
    CHECK(g->pointCount() == 0);
    // Animated end grows the curve.
    t.set(cv, "start", 0);
    t.set(cv, "end", "=$F / 10");
    CHECK(primLength(*t.geo(cv, 5), 0) == Approx(2));
}

TEST_CASE("REQ-GEO-028: geo.trail connects positions over past frames") {
    TestGraph t;
    Node& l = t.add("geo.line", {{"direction", json::array({0, 0, 1})}, {"points", 2}});
    Node& xf = t.add("geo.transform", {{"translate", json::array({"=$F * 0.3", 0, 0})}});
    Node& tr = t.add("geo.trail");
    t.link(l, xf);
    t.link(xf, tr);
    CHECK(tr.def->time == TimeBehavior::Dependent);
    // 0.3 m/frame = 9 m/s; trail length = speed * (length * step) / fps = 9 * 10 / 30 = 3.
    auto g = t.geo(tr, 20);
    REQUIRE(g->primCount() == 2);
    CHECK(g->primVertexCount(0) == 11);
    CHECK(primLength(*g, 0) == Approx(3).epsilon(1e-4));
    CHECK(primLength(*g, 1) == Approx(3).epsilon(1e-4));
    const Attribute& cu = attr(*g, "curveu");
    CHECK(cu.getFloat(g->primPoint(0, 0)) == 0.0f);
    CHECK(cu.getFloat(g->primPoint(0, 10)) == Approx(1));
    CHECK(g->P(g->primPoint(0, 0)).x == Approx(6)); // current position first
    CHECK(g->P(g->primPoint(0, 10)).x == Approx(3));
    // Before the start frame the samples clamp: at frame 5 only 5 frames of history exist.
    CHECK(primLength(*t.geo(tr, 5), 0) == Approx(1.5).epsilon(1e-4));
    t.set(tr, "step", 2);
    CHECK(primLength(*t.geo(tr, 30), 0) == Approx(6).epsilon(1e-4));
    // Points are matched by id even when their numbering changes between frames.
    Node& mv = t.add("testgeo.movers");
    Node& tr2 = t.add("geo.trail", {{"length", 4}});
    t.link(mv, tr2);
    g = t.geo(tr2, 7);
    REQUIRE(g->primCount() == 3);
    for (size_t r = 0; r < 3; ++r) {
        CHECK(primLength(*g, r) == Approx(0.4).epsilon(1e-4));
        for (int k = 0; k < 5; ++k) CHECK(g->P(g->primPoint(r, k)).x == Approx(g->P(g->primPoint(r, 0)).x - 0.1 * k));
    }
    // Without ids the point number is used: the movers then jump between ids.
    t.set(tr2, "id_attribute", "");
    CHECK(primLength(*t.geo(tr2, 7), 0) > 1.0);
}

TEST_CASE("REQ-GEO-029: geo.array handles 100000 copies quickly and limits the output size") {
    TestGraph t;
    Node& grid = t.add("geo.grid", {{"rows", 4}, {"columns", 4}}); // 25 points, 64 vertices
    Node& a = t.add("geo.array", {{"count", 100000}, {"translate", json::array({0, 1, 0})}});
    t.link(grid, a);
    const auto t0 = std::chrono::steady_clock::now();
    auto g = t.geo(a); // used to take 36 s and 1.7 GB (every copy was merged onto the whole output so far)
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    MESSAGE("geo.array 100000 x 25 points: " << seconds << " s");
    CHECK(seconds < 20.0);
    REQUIRE(g->pointCount() == 2500000);
    CHECK(g->primCount() == 1600000);
    // The copies are in order.
    const Attribute& cn = attr(*g, "copynum");
    for (int k : {0, 1, 2, 3, 4, 7, 8, 1000, 65535, 65536, 99999}) {
        CAPTURE(k);
        CHECK(cn.i[(size_t)k * 25] == k);
        CHECK(cn.i[(size_t)k * 25 + 24] == k);
        CHECK(g->P((size_t)k * 25).y == Approx((float)k));
        CHECK(g->primPoint((size_t)k * 16, 0) / 25 == k);
    }
    // More than 5,000,000 points (or 20,000,000 vertices) is refused with a message that says why.
    t.set(grid, "rows", 7);
    t.set(grid, "columns", 7); // 64 points -> 6.4M
    const std::string err = t.cookError(a);
    CHECK(err.find("6400000 points") != std::string::npos);
    CHECK(err.find("limit is 5,000,000 points") != std::string::npos);
    CHECK(err.find("lower the number of copies") != std::string::npos);
    t.set(a, "count", 78125); // exactly 5,000,000 points, but 78125 x 196 = 15.3M vertices: allowed
    CHECK(t.cookError(a).empty());
    t.set(a, "count", 78126);
    CHECK(!t.cookError(a).empty());
}

TEST_CASE("REQ-GEO-029: geo.array makes linear and radial copies") {
    TestGraph t;
    Node& grid = t.add("geo.grid", {{"rows", 1}, {"columns", 1}});
    Node& a = t.add("geo.array", {{"translate", json::array({2, 0, 0})}});
    t.link(grid, a);
    auto g = t.geo(a);
    CHECK(g->pointCount() == 4 * 5);
    CHECK(g->primCount() == 5);
    const Attribute& cn = attr(*g, "copynum");
    auto centroid = [&](const GeometryPtr& geo, int copy) {
        Vec3 s(0);
        int n = 0;
        for (size_t i = 0; i < geo->pointCount(); ++i)
            if (attr(*geo, "copynum").i[i] == copy) { s += geo->P(i); ++n; }
        return s / (float)n;
    };
    for (int k = 0; k < 5; ++k) CHECK(centroid(g, k).x == Approx(2 * k));
    CHECK(cn.i[19] == 4);
    // Cumulative scale.
    t.set(a, "scale", 0.5);
    t.set(a, "translate", 0);
    g = t.geo(a);
    float maxX = 0;
    for (size_t i = 0; i < g->pointCount(); ++i)
        if (attr(*g, "copynum").i[i] == 2) maxX = std::max(maxX, g->P(i).x);
    CHECK(maxX == Approx(0.25));
    // Radial: equal angles at the given radius.
    t.set(a, "mode", "radial");
    t.set(a, "scale", 1);
    t.set(a, "count", 6);
    t.set(a, "radius", 3);
    g = t.geo(a);
    CHECK(g->pointCount() == 24);
    for (int k = 0; k < 6; ++k) {
        const Vec3 c = centroid(g, k), n = centroid(g, (k + 1) % 6);
        CHECK(length(c) == Approx(3));
        CHECK(std::acos(clampT(dot(c, n) / 9.0f, -1.0f, 1.0f)) * kRadToDeg == Approx(60).epsilon(1e-4));
    }
    t.set(a, "count", 0);
    CHECK(t.geo(a)->pointCount() == 0);
}

TEST_CASE("REQ-GEO-030: geo.mirror reflects with correct winding") {
    TestGraph t;
    Node& box = t.add("geo.box", {{"center", json::array({1, 0, 0})}});
    Node& m = t.add("geo.mirror");
    t.link(box, m);
    auto g = t.geo(m);
    CHECK(g->pointCount() == 48);
    BBox b = g->bounds();
    CHECK(b.min.x == Approx(-1.5));
    CHECK(b.max.x == Approx(1.5));
    // Mirrored copy: winding normals point outward from its centre and match the stored (reflected) N.
    const std::vector<Vec3> wn = windingNormals(g);
    const Attribute& N = attr(*g, "N");
    for (size_t i = 0; i < g->pointCount(); ++i) {
        const Vec3 c = i < 24 ? Vec3(1, 0, 0) : Vec3(-1, 0, 0);
        CHECK(dot(wn[i], g->P(i) - c) > 0);
        CHECK(dot(wn[i], N.getVec3(i)) == Approx(1));
    }
    // Only the mirrored part, across the plane x = 2.
    t.set(m, "keep_original", false);
    t.set(m, "offset", 2);
    g = t.geo(m);
    CHECK(g->pointCount() == 24);
    CHECK(g->bounds().center().x == Approx(3));
    CHECK(countOutward(g, [&](size_t i) { return g->P(i) - Vec3(3, 0, 0); }) == 24);
    t.set(m, "axis", "y");
    t.set(m, "offset", 1);
    CHECK(t.geo(m)->bounds().center().y == Approx(2));
}

TEST_CASE("REQ-GEO-010..031: geo generator/curve node metadata and parameter names") {
    checkNodeMetadata("geo.");
    const std::map<std::string, std::vector<std::string>> expected = {
        {"geo.box", {"size", "center", "divisions"}},
        {"geo.sphere", {"radius", "rows", "columns", "u_range", "v_range", "center"}},
        {"geo.tube", {"radius", "height", "rows", "columns", "arc", "caps", "center"}},
        {"geo.torus", {"radius_major", "radius_minor", "rows", "columns", "arc"}},
        {"geo.disk", {"inner_radius", "outer_radius", "segments", "rings", "arc", "uv_mode", "orientation"}},
        {"geo.circle", {"radius", "segments", "arc", "closed", "orientation"}},
        {"geo.line", {"origin", "direction", "length", "points"}},
        {"geo.spiral", {"radius_start", "radius_end", "height", "turns", "points"}},
        {"geo.curve", {"points", "interpolation", "segments", "closed"}},
        {"geo.resample", {"mode", "segments", "length"}},
        {"geo.curveframe", {"up", "tangent_attribute"}},
        {"geo.sweep", {"mode", "width", "width_ramp", "columns", "twist", "up", "uv_mode", "uv_scale"}},
        {"geo.revolve", {"axis", "segments", "angle"}},
        {"geo.slash", {"radius", "arc_angle", "width", "width_ramp", "segments", "rows", "cone_angle", "alpha_ramp", "orientation"}},
        {"geo.lightning", {"start", "end", "subdivisions", "amplitude", "roughness", "branches", "branch_length", "branch_angle", "seed"}},
        {"geo.crossplanes", {"count", "size", "axis"}},
        {"geo.connectpoints", {"closed", "sort_attribute"}},
        {"geo.carve", {"start", "end"}},
        {"geo.trail", {"length", "step", "id_attribute"}},
        {"geo.array", {"mode", "count", "translate", "rotate", "scale", "radius", "axis"}},
        {"geo.mirror", {"axis", "offset", "keep_original"}},
        {"geo.pointcloud", {"shape", "count", "size", "center", "seed"}},
    };
    for (const auto& [name, params] : expected) {
        CAPTURE(name);
        const NodeTypeDef* d = NodeRegistry::instance().find(name);
        REQUIRE(d != nullptr);
        CHECK(d->params.size() == params.size());
        for (const std::string& p : params) CHECK(d->findParam(p) != nullptr);
        for (const ParamDef& p : d->params) {
            CAPTURE(p.name);
            CHECK(p.help.size() >= 10);
        }
    }
    // Spot-check defaults and menus against the spec.
    auto def = [](const char* node, const char* param) { return NodeRegistry::instance().find(node)->findParam(param); };
    CHECK(def("geo.sphere", "rows")->def[0] == 16);
    CHECK(def("geo.tube", "radius")->def[1] == 1);
    CHECK(def("geo.torus", "radius_minor")->def[0] == Approx(0.25));
    CHECK(def("geo.disk", "segments")->def[0] == 48);
    CHECK(def("geo.curve", "interpolation")->defString == "catmull_rom");
    CHECK(def("geo.curve", "points")->defString == "0 0 0, 0 1 0, 1 1 0");
    CHECK(def("geo.slash", "width")->def[0] == Approx(0.35));
    CHECK(def("geo.slash", "width_ramp")->defRamp.evalFloat(0.5f) == Approx(1));
    CHECK(def("geo.slash", "width_ramp")->defRamp.evalFloat(0.0f) == 0.0f);
    CHECK(def("geo.sweep", "width_ramp")->defRamp.evalFloat(0.3f) == 1.0f);
    CHECK(def("geo.lightning", "roughness")->def[0] == Approx(0.55));
    CHECK(def("geo.pointcloud", "shape")->menu == std::vector<std::string>{"box", "sphere", "sphere_surface", "disk", "ring"});
    CHECK(def("geo.pointcloud", "shape")->defString == "sphere");
    CHECK(def("geo.sweep", "mode")->menu == std::vector<std::string>{"ribbon", "tube", "cross"});
    CHECK(def("geo.trail", "id_attribute")->defString == "id");
    CHECK(def("geo.mirror", "keep_original")->def[0] == 1);
}

TEST_CASE("REQ-GEO-010..031: geo nodes handle empty inputs and extreme parameters") {
    TestGraph t;
    // Modifiers on an empty input return empty geometry.
    Node& empty = t.add("geo.merge");
    for (const char* type : {"geo.resample", "geo.curveframe", "geo.sweep", "geo.revolve", "geo.connectpoints", "geo.carve",
                             "geo.trail", "geo.array", "geo.mirror"}) {
        CAPTURE(type);
        Node& n = t.add(type);
        t.link(empty, n);
        auto g = t.geo(n, 3);
        CHECK(g->pointCount() == 0);
        CHECK(g->primCount() == 0);
    }
    // Generators clamp zero / negative sizes and divisions to valid geometry.
    struct Case { const char* type; std::initializer_list<std::pair<std::string, json>> params; size_t prims; };
    const Case cases[] = {
        {"geo.box", {{"size", json::array({-1, 0, 2})}, {"divisions", 0}}, 6},
        {"geo.sphere", {{"radius", -1}, {"rows", 0}, {"columns", 0}}, 2 * 3},
        {"geo.tube", {{"radius", json::array({0, 0})}, {"height", -2}, {"caps", true}, {"rows", 0}}, 24},
        {"geo.torus", {{"radius_major", 0}, {"radius_minor", 0}, {"rows", 1}}, 3 * 32},
        {"geo.disk", {{"inner_radius", 5}, {"outer_radius", 1}, {"segments", 1}}, 3},
        {"geo.circle", {{"radius", 0}, {"segments", 0}}, 1},
        {"geo.line", {{"length", 0}, {"points", 0}}, 1},
        {"geo.spiral", {{"turns", 0}, {"points", 1}}, 1},
        {"geo.slash", {{"width", 5}, {"arc_angle", 1000}, {"segments", 0}, {"cone_angle", 500}}, 2},
        {"geo.lightning", {{"start", json::array({0, 0, 0})}, {"subdivisions", 99}, {"branches", -3}}, 1},
        {"geo.crossplanes", {{"count", 0}, {"size", json::array({0, 0})}}, 1},
        {"geo.pointcloud", {{"count", -5}, {"size", json::array({-1, -1, -1})}}, 0},
    };
    for (const Case& c : cases) {
        const std::string type = c.type;
        CAPTURE(type);
        Node& n = t.add(c.type, c.params);
        auto g = t.geo(n);
        CHECK(g->primCount() == c.prims);
        for (size_t i = 0; i < g->pointCount(); ++i) CHECK(std::isfinite(length(g->P(i))));
    }
    // Curves with repeated points and zero length still sweep / frame / resample without NaNs.
    Node& c = t.add("geo.curve", {{"points", "0 0 0, 0 0 0, 0 0 0"}, {"interpolation", "polyline"}});
    for (const char* type : {"geo.sweep", "geo.curveframe", "geo.resample", "geo.carve", "geo.revolve"}) {
        CAPTURE(type);
        Node& n = t.add(type);
        t.link(c, n);
        auto g = t.geo(n);
        CHECK(g->pointCount() > 0);
        for (const Attribute& a : g->points.all())
            for (float v : a.f) CHECK(std::isfinite(v));
    }
}

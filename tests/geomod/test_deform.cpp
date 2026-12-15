// Tests for the deform nodes of src/nodes/geomod (docs/spec/06-nodes-geometry.md §A2).
#include "geomod_test_util.h"

using namespace vfxtest;
using namespace geomodtest;

TEST_CASE("REQ-GEO-040: geo.copytopoints copies onto points with pscale, N orientation and transfer") {
    TestGraph t;
    Node& src = t.add("geo.grid", {{"rows", 1}, {"columns", 1}, {"size", json::array({0.2, 0.2})}});
    Node& tg = t.add("geo.grid", {{"rows", 1}, {"columns", 1}, {"size", json::array({4, 4})}});
    Node& w = t.add("geo.wrangle", {{"code", "@pscale = 1 + @ptnum; @Cd = set(@ptnum, 0.5, 0); @N = set(0, 1, 0);"}});
    t.link(tg, w);
    Node& cp = t.add("geo.copytopoints");
    t.link(src, cp, 0);
    t.link(w, cp, 1);
    auto g = t.geo(cp);
    auto tp = t.geo(w);
    CHECK(g->pointCount() == 4 * 4);
    CHECK(g->primCount() == 1 * 4);
    const Attribute* cn = g->points.find("copynum");
    const Attribute* cd = g->points.find("Cd");
    REQUIRE(cn);
    REQUIRE(cd);
    for (int k = 0; k < 4; ++k) {
        BBox b;
        for (size_t p = 0; p < g->pointCount(); ++p)
            if (cn->i[p] == k) {
                b.expand(g->P(p));
                CHECK(cd->getVec3(p).x == doctest::Approx(k)); // transferred from the target point
            }
        CHECK(b.center().x == doctest::Approx(tp->P(k).x)); // copy centre = target position
        CHECK(b.center().z == doctest::Approx(tp->P(k).z));
        CHECK(b.size().x == doctest::Approx(0.2 * (1 + k))); // pscale
    }
    t.set(cp, "use_pscale", false);
    CHECK(t.geo(cp)->bounds().size().x == doctest::Approx(4.2));
    // N = +X: the copy's +Y (its normal) turns to +X, so it lies in a YZ plane.
    t.set(w, "code", "@N = set(1, 0, 0);");
    g = t.geo(cp);
    const Attribute* N = g->points.find("N");
    REQUIRE(N);
    for (size_t p = 0; p < 4; ++p) CHECK(N->getVec3(p).x == doctest::Approx(1));
    BBox b0;
    for (size_t p = 0; p < 4; ++p) b0.expand(g->P(p));
    CHECK(b0.size().x == doctest::Approx(0).epsilon(1e-5));
    CHECK(b0.size().y == doctest::Approx(0.2));
    t.set(cp, "use_orientation", false);
    CHECK(t.geo(cp)->points.find("N")->getVec3(0).y == doctest::Approx(1));
    // Empty point input gives empty output.
    t.set(tg, "size", json::array({0, 0}));
    Node& none = t.add("geo.merge");
    Node& cp2 = t.add("geo.copytopoints");
    t.link(src, cp2, 0);
    t.link(none, cp2, 1);
    CHECK(t.geo(cp2)->pointCount() == 0);
}

TEST_CASE("REQ-GEO-041: geo.scatter places count points on the surface proportional to area") {
    TestGraph t;
    Node& a = t.add("geo.grid", {{"rows", 2}, {"columns", 2}, {"size", json::array({1, 1})}, {"center", json::array({-5, 0, 0})}});
    Node& b = t.add("geo.grid", {{"rows", 2}, {"columns", 2}, {"size", json::array({2, 2})}, {"center", json::array({5, 0, 0})}});
    Node& wa = t.add("geo.wrangle", {{"code", "@dens = 0; @Cd = set(1, 0, 0);"}});
    Node& wb = t.add("geo.wrangle", {{"code", "@dens = 1; @Cd = set(0, 1, 0);"}});
    t.link(a, wa);
    t.link(b, wb);
    Node& m = t.add("geo.merge");
    t.link(wa, m);
    t.link(wb, m);
    Node& sc = t.add("geo.scatter", {{"count", 4000}, {"seed", 1}});
    t.link(m, sc);
    auto g = t.geo(sc);
    REQUIRE(g->pointCount() == 4000);
    CHECK(g->primCount() == 0);
    const Attribute* uv = g->points.find("uv");
    const Attribute* N = g->points.find("N");
    const Attribute* sp = g->points.find("sourceprim");
    const Attribute* cd = g->points.find("Cd");
    REQUIRE(uv);
    REQUIRE(N);
    REQUIRE(sp);
    REQUIRE(cd);
    int onBig = 0;
    for (size_t i = 0; i < g->pointCount(); ++i) {
        const Vec3 p = g->P(i);
        CHECK(p.y == doctest::Approx(0));
        const bool big = p.x > 0;
        onBig += big;
        CHECK(std::abs(p.x - (big ? 5.0f : -5.0f)) <= (big ? 1.0f : 0.5f) + 1e-5f);
        CHECK(std::abs(p.z) <= (big ? 1.0f : 0.5f) + 1e-5f);
        CHECK(N->getVec3(i).y == doctest::Approx(1));
        CHECK(sp->i[i] == (big ? 4 : 0) + sp->i[i] % 4);
        CHECK(cd->getVec3(i).y == doctest::Approx(big ? 1 : 0));
        const float size = big ? 2.0f : 1.0f; // uv interpolates linearly over the grid
        CHECK(uv->getVec2(i).x == doctest::Approx((p.x - (big ? 5 : -5)) / size + 0.5f).epsilon(1e-3));
    }
    CHECK(onBig / 4000.0 == doctest::Approx(0.8).epsilon(0.05)); // areas 1 : 4
    // Reproducible with the same seed, different with another.
    auto again = t.geo(sc);
    CHECK(again->P(123).x == g->P(123).x);
    t.set(sc, "seed", 2);
    CHECK(t.geo(sc)->P(123).x != g->P(123).x);
    // Density attribute: zero density on the small grid.
    t.set(sc, "density_attribute", "dens");
    g = t.geo(sc);
    for (size_t i = 0; i < g->pointCount(); ++i) CHECK(g->P(i).x > 0);
    t.set(sc, "count", 0);
    CHECK(t.geo(sc)->pointCount() == 0);
}

TEST_CASE("REQ-GEO-042: geo.mountain displaces along N within height") {
    TestGraph t;
    Node& grid = t.add("geo.grid", {{"rows", 20}, {"columns", 20}});
    Node& w = t.add("geo.wrangle", {{"code", "@m = @ptnum % 2;"}});
    t.link(grid, w);
    Node& mt = t.add("geo.mountain", {{"height", 0.2}});
    t.link(w, mt);
    auto in = t.geo(w);
    auto g = t.geo(mt);
    REQUIRE(g->pointCount() == in->pointCount());
    float maxD = 0;
    for (size_t i = 0; i < g->pointCount(); ++i) {
        CHECK(g->P(i).x == in->P(i).x); // planar input: only Y changes
        CHECK(g->P(i).z == in->P(i).z);
        maxD = std::max(maxD, std::abs(g->P(i).y));
    }
    CHECK(maxD <= 0.2f + 1e-6f);
    CHECK(maxD > 0.02f);
    float minNy = 1;
    for (size_t i = 0; i < g->pointCount(); ++i) minNy = std::min(minNy, g->points.find("N")->getVec3(i).y);
    CHECK(minNy < 0.999f); // normals recomputed
    // Mask = 0 points do not move.
    t.set(mt, "mask", "m");
    g = t.geo(mt);
    for (size_t i = 0; i < g->pointCount(); i += 2) CHECK(g->P(i).y == 0.0f);
    // height = 0: unchanged.
    t.set(mt, "height", 0);
    g = t.geo(mt);
    for (size_t i = 0; i < g->pointCount(); ++i) CHECK(g->P(i).y == 0.0f);
    // Animated offset changes the surface; same parameters reproduce it.
    t.set(mt, "height", 0.2);
    t.set(mt, "mask", "");
    t.set(mt, "offset", json::array({0, "=$F * 0.1", 0}));
    auto f0 = t.geo(mt, 0), f5 = t.geo(mt, 5);
    double diff = 0;
    for (size_t i = 0; i < f0->pointCount(); ++i) diff += std::abs(f0->P(i).y - f5->P(i).y);
    CHECK(diff > 0.01);
    CHECK(t.geo(mt, 0)->P(17).y == f0->P(17).y);
}

TEST_CASE("REQ-GEO-043: geo.twist rotates linearly along the axis") {
    TestGraph t;
    Node& grid = t.add("geo.grid", {{"rows", 8}, {"columns", 2}, {"size", json::array({1, 2})}, {"orientation", "xy"}});
    Node& tw = t.add("geo.twist", {{"angle", 90}});
    t.link(grid, tw);
    auto in = t.geo(grid);
    auto g = t.geo(tw);
    for (size_t i = 0; i < g->pointCount(); ++i) {
        const Vec3 p = in->P(i), q = g->P(i);
        CHECK(q.y == p.y); // axis coordinate unchanged
        CHECK(length(Vec3(q.x, 0, q.z)) == doctest::Approx(std::abs(p.x)).epsilon(1e-4)); // radius kept
        const float frac = (p.y + 1) / 2, ang = std::atan2(-q.z, q.x) - std::atan2(0.0f, p.x);
        if (p.y == -1.0f) { CHECK(q.x == doctest::Approx(p.x)); CHECK(q.z == doctest::Approx(0)); } // min end fixed
        if (std::abs(p.x) > 0.1f) {
            float a = std::fmod(ang + 3 * kPi, kTwoPi) - kPi;
            CHECK(a == doctest::Approx(frac * kPi / 2).epsilon(1e-3)); // linear in the axis position
        }
    }
    // Max end: (0.5, 1, 0) -> (0, 1, -0.5) (rotation about +Y by 90 degrees).
    for (size_t i = 0; i < g->pointCount(); ++i)
        if (in->P(i).y == 1.0f && in->P(i).x == 0.5f) { CHECK(g->P(i).x == doctest::Approx(0).epsilon(1e-5)); CHECK(g->P(i).z == doctest::Approx(-0.5)); }
    // Normals rotate too: grid N = +Z at the top turns to +X.
    const Attribute* N = g->points.find("N");
    CHECK(N->getVec3(0).x == doctest::Approx(1).epsilon(1e-4)); // point 0 is at v=0 (top, y=+1)
    t.set(tw, "mask", "nonexistent"); // warns and uses 1
    CHECK(t.geo(tw)->pointCount() == in->pointCount());
}

TEST_CASE("REQ-GEO-044: geo.bend keeps the centre line length and rotates the end tangent") {
    TestGraph t;
    Node& grid = t.add("geo.grid", {{"rows", 20}, {"columns", 2}, {"size", json::array({0.2, 2})}, {"orientation", "xy"}});
    Node& bd = t.add("geo.bend", {{"angle", 90}});
    t.link(grid, bd);
    auto in = t.geo(grid);
    auto g = t.geo(bd);
    // Centre line: the x = 0 column, ordered from y = -1 to y = +1.
    std::vector<std::pair<float, Vec3>> line;
    for (size_t i = 0; i < in->pointCount(); ++i)
        if (std::abs(in->P(i).x) < 1e-6f) line.push_back({in->P(i).y, g->P(i)});
    std::sort(line.begin(), line.end(), [](auto& a, auto& b) { return a.first < b.first; });
    REQUIRE(line.size() == 21);
    double len = 0;
    for (size_t k = 1; k < line.size(); ++k) len += length(line[k].second - line[k - 1].second);
    CHECK(len == doctest::Approx(2.0).epsilon(0.01));
    CHECK(line.front().second.y == doctest::Approx(-1)); // start fixed
    CHECK(line.front().second.x == doctest::Approx(0));
    const float R = 2 / (kPi / 2);
    CHECK(line.back().second.x == doctest::Approx(R)); // analytic arc end
    CHECK(line.back().second.y == doctest::Approx(-1 + R));
    const Vec3 tangent = normalize(line.back().second - line[line.size() - 2].second);
    CHECK(tangent.x > std::cos(5 * kDegToRad)); // end tangent turned from +Y to +X
    t.set(bd, "angle", 0);
    g = t.geo(bd);
    for (size_t i = 0; i < g->pointCount(); ++i) CHECK(length(g->P(i) - in->P(i)) == doctest::Approx(0));
    t.set(bd, "direction", "y");
    CHECK(!t.cookError(bd).empty());
}

TEST_CASE("REQ-GEO-045: geo.taper scales cross-sections from start to end") {
    TestGraph t;
    Node& box = t.add("test.box", {{"size", json::array({2, 2, 2})}});
    Node& tp = t.add("geo.taper", {{"scale_end", 0.5}});
    t.link(box, tp);
    auto g = t.geo(tp);
    for (size_t i = 0; i < g->pointCount(); ++i) {
        const Vec3 p = g->P(i);
        const float expect = p.y < 0 ? 1.0f : 0.5f;
        CHECK(std::abs(p.x) == doctest::Approx(expect));
        CHECK(std::abs(p.z) == doctest::Approx(expect));
    }
    CHECK(g->bounds().size().y == doctest::Approx(2));
    t.set(tp, "scale_end", 0); // default: collapses to a point at the top
    g = t.geo(tp);
    for (size_t i = 0; i < g->pointCount(); ++i)
        if (g->P(i).y > 0) CHECK(length(Vec3(g->P(i).x, 0, g->P(i).z)) == doctest::Approx(0));
    t.set(tp, "axis", "x");
    t.set(tp, "scale_start", 2);
    t.set(tp, "scale_end", 1);
    g = t.geo(tp);
    for (size_t i = 0; i < g->pointCount(); ++i) CHECK(std::abs(g->P(i).y) == doctest::Approx(g->P(i).x < 0 ? 2 : 1));
}

TEST_CASE("REQ-GEO-048: geo.smooth reduces noise on a plane") {
    TestGraph t;
    Node& grid = t.add("geo.grid", {{"rows", 20}, {"columns", 20}});
    Node& w = t.add("geo.wrangle", {{"code", "@P.y = rand(@ptnum) - 0.5;"}});
    t.link(grid, w);
    Node& sm = t.add("geo.smooth");
    t.link(w, sm);
    auto variance = [](const Geometry& g) {
        double s = 0, s2 = 0;
        for (size_t i = 0; i < g.pointCount(); ++i) { s += g.P(i).y; s2 += g.P(i).y * g.P(i).y; }
        const double n = (double)g.pointCount();
        return s2 / n - (s / n) * (s / n);
    };
    const double v0 = variance(*t.geo(w));
    CHECK(v0 > 0.03);
    const double v1 = variance(*t.geo(sm));
    CHECK(v1 < v0 * 0.2);
    t.set(sm, "iterations", 0);
    CHECK(variance(*t.geo(sm)) == doctest::Approx(v0));
    // Smoothing another attribute leaves P alone.
    t.set(sm, "iterations", 5);
    t.set(sm, "attribute", "uv");
    auto g = t.geo(sm);
    CHECK(variance(*g) == doctest::Approx(v0));
    t.set(sm, "attribute", "missing");
    CHECK(!t.cookError(sm).empty());
}

TEST_CASE("REQ-GEO-054: geo.peak grows a sphere's radius by distance") {
    TestGraph t;
    Node& sp = t.add("test.sphere", {{"radius", 1}});
    Node& pk = t.add("geo.peak", {{"distance", 0.1}});
    t.link(sp, pk);
    auto g = t.geo(pk);
    for (size_t i = 0; i < g->pointCount(); ++i) CHECK(length(g->P(i)) == doctest::Approx(1.1));
    t.set(pk, "distance", -0.25);
    g = t.geo(pk);
    for (size_t i = 0; i < g->pointCount(); ++i) CHECK(length(g->P(i)) == doctest::Approx(0.75));
    // Without an N attribute the normals are computed: the flat L shape moves along Y only.
    Node& L = t.add("test.lshape");
    Node& w = t.add("geo.wrangle", {{"code", "@m = 1;"}});
    t.link(L, w);
    Node& pk2 = t.add("geo.peak", {{"distance", 0.3}, {"mask", "m"}});
    t.link(w, pk2);
    auto lin = t.geo(L);
    g = t.geo(pk2);
    for (size_t i = 0; i < g->pointCount(); ++i) {
        CHECK(std::abs(g->P(i).y) == doctest::Approx(0.3));
        CHECK(g->P(i).x == lin->P(i).x);
        CHECK(g->P(i).y == g->P(0).y);
    }
}

TEST_CASE("REQ-GEO-059: geo.blend morphs between two inputs") {
    TestGraph t;
    Node& a = t.add("geo.grid", {{"rows", 2}, {"columns", 2}});
    Node& wa = t.add("geo.wrangle", {{"code", "@Cd = set(0, 0, 0);"}});
    Node& xf = t.add("geo.transform", {{"translate", json::array({0, 2, 0})}, {"rotate", json::array({90, 0, 0})}});
    Node& wb = t.add("geo.wrangle", {{"code", "@Cd = set(1, 1, 1);"}});
    t.link(a, wa);
    t.link(wa, xf);
    t.link(xf, wb);
    Node& bl = t.add("geo.blend", {{"blend", 0}});
    t.link(wa, bl, 0);
    t.link(wb, bl, 1);
    auto A = t.geo(wa), B = t.geo(wb);
    auto g = t.geo(bl);
    for (size_t i = 0; i < g->pointCount(); ++i) CHECK(length(g->P(i) - A->P(i)) == doctest::Approx(0));
    t.set(bl, "blend", 1);
    g = t.geo(bl);
    for (size_t i = 0; i < g->pointCount(); ++i) CHECK(length(g->P(i) - B->P(i)) == doctest::Approx(0).epsilon(1e-6));
    t.set(bl, "blend", 0.5);
    g = t.geo(bl);
    for (size_t i = 0; i < g->pointCount(); ++i) {
        CHECK(length(g->P(i) - (A->P(i) + B->P(i)) * 0.5f) == doctest::Approx(0).epsilon(1e-6));
        CHECK(g->points.find("Cd")->getVec3(i).x == doctest::Approx(0.5));
        CHECK(length(g->points.find("N")->getVec3(i)) == doctest::Approx(1)); // re-normalised
    }
    t.set(bl, "attributes", "Cd");
    CHECK(t.geo(bl)->P(4).y == doctest::Approx(0)); // P not blended
    Node& c = t.add("geo.grid", {{"rows", 3}, {"columns", 3}});
    Node& bl2 = t.add("geo.blend");
    t.link(a, bl2, 0);
    t.link(c, bl2, 1);
    CHECK(t.cookError(bl2).find("point counts differ") != std::string::npos);
}

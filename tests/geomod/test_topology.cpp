// Tests for the topology / fracture nodes of src/nodes/geomod (docs/spec/06-nodes-geometry.md §A2).
#include "geomod_test_util.h"

using namespace vfxtest;
using namespace geomodtest;

TEST_CASE("REQ-GEO-046: geo.extrude turns a quad into a closed box with outward sides") {
    TestGraph t;
    Node& grid = t.add("geo.grid", {{"rows", 1}, {"columns", 1}});
    Node& ex = t.add("geo.extrude", {{"distance", 0.5}, {"output_base", true}});
    t.link(grid, ex);
    auto g = t.geo(ex);
    CHECK(g->primCount() == 6);
    CHECK(g->pointCount() == 8);
    CHECK(g->bounds().min.y == doctest::Approx(0));
    CHECK(g->bounds().max.y == doctest::Approx(0.5));
    CHECK(closedSurface(*g));
    CHECK(volume(*g) == doctest::Approx(4 * 0.5));
    const Vec3 c = g->bounds().center();
    for (size_t r = 0; r < g->primCount(); ++r) CHECK(dot(newell(*g, r), centroid(*g, r) - c) > 0); // every face points outward
    CHECK(g->points.has("uv"));
    t.set(ex, "output_base", false);
    CHECK(t.geo(ex)->primCount() == 5);
    // Negative distance: the solid is below and still faces outward.
    t.set(ex, "output_base", true);
    t.set(ex, "distance", -0.25);
    g = t.geo(ex);
    CHECK(g->bounds().min.y == doctest::Approx(-0.25));
    CHECK(volume(*g) == doctest::Approx(1.0));
    // Shared edges stay connected: 2x2 grid -> 4 caps + 8 boundary walls; individual -> 4 caps + 16 walls.
    Node& g2 = t.add("geo.grid", {{"rows", 2}, {"columns", 2}});
    Node& ex2 = t.add("geo.extrude", {{"distance", 0.3}, {"output_base", true}});
    t.link(g2, ex2);
    g = t.geo(ex2);
    CHECK(g->primCount() == 4 + 8 + 4);
    CHECK(closedSurface(*g));
    CHECK(volume(*g) == doctest::Approx(4 * 0.3));
    t.set(ex2, "individual", true);
    g = t.geo(ex2);
    CHECK(g->primCount() == 4 + 16 + 4);
    CHECK(volume(*g) == doctest::Approx(4 * 0.3));
    // Inset shrinks the cap.
    t.set(ex, "distance", 0.5);
    t.set(ex, "inset", 0.25);
    g = t.geo(ex);
    BBox top;
    for (size_t i = 0; i < g->pointCount(); ++i)
        if (g->P(i).y > 0.25f) top.expand(g->P(i));
    CHECK(top.size().x == doctest::Approx(1.5));
    CHECK(top.size().z == doctest::Approx(1.5));
}

TEST_CASE("REQ-GEO-047: geo.subdivide splits quads 4^n and smooths with Catmull-Clark") {
    TestGraph t;
    Node& grid = t.add("geo.grid", {{"rows", 1}, {"columns", 1}});
    Node& sd = t.add("geo.subdivide", {{"iterations", 2}, {"mode", "linear"}});
    t.link(grid, sd);
    auto g = t.geo(sd);
    CHECK(g->primCount() == 16);
    CHECK(g->pointCount() == 25);
    CHECK(totalArea(*g) == doctest::Approx(4));
    CHECK(g->bounds().size().x == doctest::Approx(2));
    const Attribute* uv = g->points.find("uv");
    REQUIRE(uv);
    for (size_t i = 0; i < g->pointCount(); ++i) {
        CHECK(uv->getVec2(i).x == doctest::Approx((g->P(i).x + 1) / 2)); // attributes interpolated
        CHECK(g->points.find("N")->getVec3(i).y == doctest::Approx(1));
    }
    for (size_t r = 0; r < g->primCount(); ++r) CHECK(newell(*g, r).y > 0); // winding kept
    t.set(sd, "iterations", 0);
    CHECK(t.geo(sd)->primCount() == 1);
    // Catmull-Clark rounds a cube: bounds shrink, surface stays closed.
    Node& box = t.add("test.box", {{"size", json::array({2, 2, 2})}});
    Node& cc = t.add("geo.subdivide", {{"iterations", 2}});
    t.link(box, cc);
    g = t.geo(cc);
    CHECK(g->primCount() == 6 * 16);
    CHECK(closedSurface(*g));
    CHECK(g->bounds().max.x < 0.95f);
    CHECK(g->bounds().max.x > 0.5f);
    CHECK(volume(*g) > 0);
    CHECK(volume(*g) < 8);
    // Linear on a cube keeps the shape exactly.
    t.set(cc, "mode", "linear");
    g = t.geo(cc);
    CHECK(g->bounds().max.x == doctest::Approx(1));
    CHECK(volume(*g) == doctest::Approx(8));
}

// Positions rounded to 1e-4 -> one id per place (the points of geo.box are split per face).
static std::vector<int> placeIds(const Geometry& g) {
    std::map<std::array<long, 3>, int> ids;
    std::vector<int> out(g.pointCount());
    for (size_t i = 0; i < g.pointCount(); ++i) {
        const Vec3 p = g.P(i);
        out[i] = ids.try_emplace({std::lround(p.x * 1e4), std::lround(p.y * 1e4), std::lround(p.z * 1e4)}, (int)ids.size()).first->second;
    }
    return out;
}

TEST_CASE("REQ-GEO-047: geo.subdivide catmull_clark rounds the real geo.box (faces do not share points)") {
    TestGraph t;
    Node& box = t.add("geo.box", {{"size", json::array({1, 2, 3})}});
    Node& cc = t.add("geo.subdivide", {{"iterations", 2}, {"mode", "catmull_clark"}});
    t.link(box, cc);
    REQUIRE(t.geo(box)->pointCount() == 24); // four points per face: every face is an open patch on its own
    auto g = t.geo(cc);
    CHECK(g->primCount() == 6 * 16);
    CHECK(g->pointCount() == 6 * 25); // the points stay split per face (uv seams are kept)
    // The bounds shrink exactly like those of a welded cube: +-(0.439, 0.878, 1.318).
    const BBox b = g->bounds();
    CHECK(b.max.x == doctest::Approx(0.4392).epsilon(0.005));
    CHECK(b.max.y == doctest::Approx(0.8785).epsilon(0.005));
    CHECK(b.max.z == doctest::Approx(1.3177).epsilon(0.005));
    CHECK(b.min.x == doctest::Approx(-b.max.x));
    CHECK(b.min.y == doctest::Approx(-b.max.y));
    CHECK(b.min.z == doctest::Approx(-b.max.z));
    Node& wbox = t.add("test.box", {{"size", json::array({1, 2, 3})}});
    Node& wcc = t.add("geo.subdivide", {{"iterations", 2}});
    t.link(wbox, wcc);
    auto wg = t.geo(wcc);
    CHECK(length(b.max - wg->bounds().max) < 1e-5f);
    CHECK(volume(*g) == doctest::Approx(volume(*wg)).epsilon(1e-4));
    CHECK(volume(*g) < 6 * 0.9);
    // Coincident points moved together: by position the surface is closed and consistently oriented.
    const std::vector<int> place = placeIds(*g);
    CHECK(*std::max_element(place.begin(), place.end()) + 1 == (int)wg->pointCount()); // 98 places
    std::map<std::pair<int, int>, int> edges;
    for (size_t r = 0; r < g->primCount(); ++r)
        for (int k = 0; k < 4; ++k) edges[{place[(size_t)g->primPoint(r, k)], place[(size_t)g->primPoint(r, (k + 1) % 4)]}]++;
    for (const auto& [e, n] : edges) {
        CHECK(n == 1);
        CHECK(edges.count({e.second, e.first}) == 1);
    }
    // Attributes: every face keeps its full 0-1 uv square; N is smooth across the split points.
    const Attribute* uv = g->points.find("uv");
    const Attribute* N = g->points.find("N");
    REQUIRE(uv);
    REQUIRE(N);
    Vec2 lo(1e9f, 1e9f), hi(-1e9f, -1e9f);
    std::map<int, Vec3> placeNormal;
    for (size_t i = 0; i < g->pointCount(); ++i) {
        const Vec2 q = uv->getVec2(i);
        lo = Vec2(std::min(lo.x, q.x), std::min(lo.y, q.y));
        hi = Vec2(std::max(hi.x, q.x), std::max(hi.y, q.y));
        const Vec3 n = N->getVec3(i);
        CHECK(length(n) == doctest::Approx(1));
        CHECK(dot(n, g->P(i)) > 0);
        const auto [it, isNew] = placeNormal.try_emplace(place[i], n);
        if (!isNew) CHECK(length(it->second - n) < 1e-5f);
    }
    CHECK(lo.x == doctest::Approx(0));
    CHECK(lo.y == doctest::Approx(0));
    CHECK(hi.x == doctest::Approx(1));
    CHECK(hi.y == doctest::Approx(1));
    // A box away from the origin (corner positions differ by float rounding between faces) rounds the same way.
    t.set(box, "center", json::array({100.3, -50.7, 20.1}));
    const BBox far = t.geo(cc)->bounds();
    CHECK(far.size().x == doctest::Approx(b.size().x).epsilon(1e-3));
    CHECK(far.size().y == doctest::Approx(b.size().y).epsilon(1e-3));
    CHECK(far.size().z == doctest::Approx(b.size().z).epsilon(1e-3));
    // linear never moves a point.
    t.set(box, "center", json::array({0, 0, 0}));
    t.set(cc, "mode", "linear");
    g = t.geo(cc);
    CHECK(g->bounds().max.z == doctest::Approx(1.5));
    CHECK(g->pointCount() == 6 * 25);
}

TEST_CASE("REQ-GEO-049: geo.normal computes flat cusped and smooth point normals") {
    TestGraph t;
    Node& box = t.add("test.box", {{"size", json::array({2, 2, 2})}});
    Node& nm = t.add("geo.normal", {{"mode", "vertex"}});
    t.link(box, nm);
    auto g = t.geo(nm);
    const Attribute* vn = g->vertices.find("N");
    REQUIRE(vn);
    for (size_t r = 0; r < g->primCount(); ++r) {
        const Vec3 fn = normalize(newell(*g, r));
        for (int k = 0; k < 4; ++k) CHECK(dot(vn->getVec3(g->primVertexStart(r) + k), fn) == doctest::Approx(1)); // flat
    }
    t.set(nm, "cusp_angle", 120); // above 90 degrees: the corners are smoothed
    CHECK(std::abs(t.geo(nm)->vertices.find("N")->getVec3(0).x) == doctest::Approx(1 / std::sqrt(3.0f)));
    t.set(nm, "mode", "point");
    g = t.geo(nm);
    const Attribute* pn = g->points.find("N");
    REQUIRE(pn);
    CHECK(!g->vertices.has("N"));
    for (size_t i = 0; i < g->pointCount(); ++i) {
        CHECK(std::abs(pn->getVec3(i).y) == doctest::Approx(1 / std::sqrt(3.0f))); // average of 3 face normals
        CHECK(dot(pn->getVec3(i), g->P(i)) > 0);
    }
    t.set(nm, "reverse", true);
    CHECK(dot(t.geo(nm)->points.find("N")->getVec3(0), g->P(0)) < 0);
}

TEST_CASE("REQ-GEO-050: geo.fuse welds coincident points of two grids") {
    TestGraph t;
    Node& a = t.add("geo.grid", {{"rows", 2}, {"columns", 2}});
    Node& b = t.add("geo.grid", {{"rows", 2}, {"columns", 2}, {"center", json::array({2, 0, 0})}});
    Node& m = t.add("geo.merge");
    t.link(a, m);
    t.link(b, m);
    Node& fu = t.add("geo.fuse");
    t.link(m, fu);
    CHECK(t.geo(m)->pointCount() == 18);
    auto g = t.geo(fu);
    CHECK(g->pointCount() == 15);
    CHECK(g->primCount() == 8);
    CHECK(totalArea(*g) == doctest::Approx(8));
    // Neighbouring quads across the seam now share an edge (the surface is connected).
    std::map<std::pair<int, int>, int> edges;
    for (size_t r = 0; r < g->primCount(); ++r)
        for (int k = 0; k < 4; ++k) {
            int p = g->primPoint(r, k), q = g->primPoint(r, (k + 1) % 4);
            edges[{std::min(p, q), std::max(p, q)}]++;
        }
    int interior = 0;
    for (auto& [e, n] : edges) interior += n == 2;
    CHECK(interior == 4 + 4 + 2); // 4 inside each grid + 2 on the seam
    // Positions are averaged: points within a slightly larger distance fuse at the midpoint.
    t.set(b, "center", json::array({2.01, 0, 0}));
    t.set(fu, "distance", 0.02);
    g = t.geo(fu);
    CHECK(g->pointCount() == 15);
    CHECK(g->bounds().max.x == doctest::Approx(3.01));
    bool mid = false;
    for (size_t i = 0; i < g->pointCount(); ++i) mid |= std::abs(g->P(i).x - 1.005f) < 1e-5f;
    CHECK(mid);
    // Everything fused into one point: all polygons are degenerate and removed.
    t.set(fu, "distance", 100);
    g = t.geo(fu);
    CHECK(g->primCount() == 0);
    CHECK(g->pointCount() == 1);
}

TEST_CASE("REQ-GEO-051: geo.triangulate makes triangles and preserves area") {
    TestGraph t;
    Node& grid = t.add("geo.grid", {{"rows", 3}, {"columns", 3}});
    Node& tr = t.add("geo.triangulate");
    t.link(grid, tr);
    auto g = t.geo(tr);
    CHECK(g->primCount() == 18);
    for (size_t r = 0; r < g->primCount(); ++r) {
        CHECK(g->primVertexCount(r) == 3);
        CHECK(newell(*g, r).y > 0);
    }
    CHECK(totalArea(*g) == doctest::Approx(4));
    // Concave polygon: ear clipping keeps every triangle inside (same orientation, exact area).
    Node& L = t.add("test.lshape");
    Node& tr2 = t.add("geo.triangulate");
    t.link(L, tr2);
    auto in = t.geo(L);
    g = t.geo(tr2);
    CHECK(g->primCount() == 4);
    const Vec3 n0 = newell(*in, 0);
    for (size_t r = 0; r < g->primCount(); ++r) CHECK(dot(newell(*g, r), n0) > 0);
    CHECK(totalArea(*g) == doctest::Approx(3));
}

TEST_CASE("REQ-GEO-052: geo.reverse flips winding and N") {
    TestGraph t;
    Node& grid = t.add("geo.grid", {{"rows", 2}, {"columns", 2}});
    Node& rv = t.add("geo.reverse");
    t.link(grid, rv);
    auto g = t.geo(rv);
    auto copy = cloneGeo(g);
    copy->computePointNormals();
    for (size_t i = 0; i < copy->pointCount(); ++i) {
        CHECK(copy->points.find("N")->getVec3(i).y == doctest::Approx(-1));
        CHECK(g->points.find("N")->getVec3(i).y == doctest::Approx(-1));
    }
    CHECK(t.geo(grid)->points.find("N")->getVec3(0).y == doctest::Approx(1)); // input untouched
}

TEST_CASE("REQ-GEO-053: geo.clip keeps one side and splits crossing polygons") {
    TestGraph t;
    Node& grid = t.add("geo.grid", {{"rows", 3}, {"columns", 3}});
    Node& cl = t.add("geo.clip", {{"direction", json::array({1, 0, 0})}});
    t.link(grid, cl);
    auto g = t.geo(cl);
    CHECK(totalArea(*g) == doctest::Approx(2));
    CHECK(g->bounds().min.x == doctest::Approx(0).epsilon(1e-6));
    for (size_t i = 0; i < g->pointCount(); ++i) {
        CHECK(g->P(i).x >= -1e-6f);
        CHECK(g->points.find("uv")->getVec2(i).x == doctest::Approx((g->P(i).x + 1) / 2)); // interpolated
    }
    for (size_t r = 0; r < g->primCount(); ++r) CHECK(newell(*g, r).y > 0);
    t.set(cl, "keep", "below");
    g = t.geo(cl);
    CHECK(totalArea(*g) == doctest::Approx(2));
    for (size_t i = 0; i < g->pointCount(); ++i) CHECK(g->P(i).x <= 1e-6f);
    // Diagonal plane through a box: half the volume, closed except at the cut.
    Node& box = t.add("test.box", {{"size", json::array({2, 2, 2})}});
    Node& cl2 = t.add("geo.clip", {{"direction", json::array({1, 1, 0})}});
    t.link(box, cl2);
    g = t.geo(cl2);
    for (size_t i = 0; i < g->pointCount(); ++i) CHECK(g->P(i).x + g->P(i).y >= -1e-5f);
    CHECK(totalArea(*g) == doctest::Approx(12).epsilon(0.001)); // 24 surface area / 2 by symmetry
    t.set(cl2, "direction", json::array({0, 0, 0}));
    CHECK(!t.cookError(cl2).empty());
}

TEST_CASE("REQ-GEO-055: geo.facet unshares points and sets flat normals") {
    TestGraph t;
    Node& grid = t.add("geo.grid", {{"rows", 2}, {"columns", 2}});
    Node& fc = t.add("geo.facet");
    t.link(grid, fc);
    auto g = t.geo(fc);
    CHECK(g->pointCount() == g->vertexCount());
    CHECK(g->pointCount() == 16);
    CHECK(totalArea(*g) == doctest::Approx(4));
    Node& box = t.add("test.box");
    Node& fb = t.add("geo.facet");
    t.link(box, fb);
    g = t.geo(fb);
    CHECK(g->pointCount() == 24);
    for (size_t r = 0; r < g->primCount(); ++r)
        for (int k = 0; k < 4; ++k) CHECK(dot(g->points.find("N")->getVec3(g->primPoint(r, k)), normalize(newell(*g, r))) == doctest::Approx(1));
    t.set(fb, "unique_points", false);
    g = t.geo(fb);
    CHECK(g->pointCount() == 8);
    REQUIRE(g->vertices.has("N"));
    CHECK(std::abs(g->vertices.find("N")->getVec3(5).x) + std::abs(g->vertices.find("N")->getVec3(5).y) + std::abs(g->vertices.find("N")->getVec3(5).z) == doctest::Approx(1));
}

TEST_CASE("REQ-GEO-056: geo.sort reorders elements without changing the shape") {
    TestGraph t;
    Node& grid = t.add("geo.grid", {{"rows", 4}, {"columns", 4}, {"orientation", "xy"}});
    Node& w = t.add("geo.wrangle", {{"code", "@P.z = rand(@ptnum) * 0.1;"}});
    t.link(grid, w);
    Node& so = t.add("geo.sort"); // point, axis y
    t.link(w, so);
    auto in = t.geo(w);
    auto g = t.geo(so);
    for (size_t i = 1; i < g->pointCount(); ++i) CHECK(g->P(i).y >= g->P(i - 1).y);
    CHECK(totalArea(*g) == doctest::Approx(totalArea(*in)));
    CHECK(g->bounds().min.y == in->bounds().min.y);
    CHECK(g->bounds().max.z == in->bounds().max.z);
    for (size_t r = 0; r < g->primCount(); ++r) CHECK(length(centroid(*g, r) - centroid(*in, r)) == doctest::Approx(0)); // topology kept
    t.set(so, "mode", "reverse");
    g = t.geo(so);
    CHECK(length(g->P(0) - in->P(in->pointCount() - 1)) == 0.0f);
    t.set(so, "mode", "random");
    g = t.geo(so);
    CHECK(totalArea(*g) == doctest::Approx(totalArea(*in)));
    int moved = 0;
    for (size_t i = 0; i < g->pointCount(); ++i) moved += length(g->P(i) - in->P(i)) > 0;
    CHECK(moved > 10);
    t.set(so, "class", "primitive");
    t.set(so, "mode", "axis");
    t.set(so, "axis", "x");
    g = t.geo(so);
    for (size_t r = 1; r < g->primCount(); ++r) CHECK(centroid(*g, r).x >= centroid(*g, r - 1).x - 1e-6f);
    CHECK(totalArea(*g) == doctest::Approx(totalArea(*in)));
    t.set(so, "mode", "attribute");
    t.set(so, "attribute", "nope");
    CHECK(!t.cookError(so).empty());
}

TEST_CASE("REQ-GEO-057: geo.voronoifracture fills the bounding box with closed convex cells") {
    TestGraph t;
    Node& box = t.add("test.box", {{"size", json::array({2, 1, 0.5})}, {"center", json::array({0.3, 1, 0})}});
    Node& vf = t.add("geo.voronoifracture", {{"seed", 3}});
    t.link(box, vf);
    auto g = t.geo(vf);
    const Attribute* piece = g->prims.find("piece");
    const Attribute* ppiece = g->points.find("piece");
    const Attribute* inside = g->prims.find("inside");
    REQUIRE(piece);
    REQUIRE(ppiece);
    REQUIRE(inside);
    REQUIRE(g->vertices.has("uv"));
    std::set<int> ids(piece->i.begin(), piece->i.end());
    CHECK(ids.size() == 12);
    double total = 0;
    const BBox bb = t.geo(box)->bounds();
    for (int id : ids) {
        CAPTURE(id);
        const double v = volume(*g, id);
        CHECK(v > 0); // faces point outward
        total += v;
        CHECK(closedSurface(*g, id));
        // Convex: every point of the piece is on the inner side of each of its face planes.
        for (size_t r = 0; r < g->primCount(); ++r) {
            if (piece->i[r] != id) continue;
            const Vec3 n = normalize(newell(*g, r)), c = centroid(*g, r);
            for (size_t p = 0; p < g->pointCount(); ++p)
                if (ppiece->i[p] == id) CHECK(dot(g->P(p) - c, n) <= 1e-4f);
        }
    }
    CHECK(total == doctest::Approx(2 * 1 * 0.5).epsilon(0.01));
    for (size_t r = 0; r < g->primCount(); ++r) {
        const Vec3 c = centroid(*g, r);
        const bool onBox = std::abs(c.x - bb.min.x) < 1e-4f || std::abs(c.x - bb.max.x) < 1e-4f || std::abs(c.y - bb.min.y) < 1e-4f ||
                           std::abs(c.y - bb.max.y) < 1e-4f || std::abs(c.z - bb.min.z) < 1e-4f || std::abs(c.z - bb.max.z) < 1e-4f;
        CHECK(inside->i[r] == (onBox ? 0 : 1));
    }
    for (float u : g->vertices.find("uv")->f) { CHECK(u >= 0.0f); CHECK(u <= 1.0f); }
    // Reproducible; another seed differs.
    auto again = t.geo(vf);
    CHECK(again->pointCount() == g->pointCount());
    CHECK(again->P(7).x == g->P(7).x);
    t.set(vf, "seed", 4);
    CHECK(t.geo(vf)->P(7).x != g->P(7).x);
    // Gap removes volume between pieces.
    t.set(vf, "gap", 0.05);
    CHECK(volume(*t.geo(vf)) < 0.9);
    // Explicit sites: two points split the box by their bisector plane (x = 0.3).
    t.set(vf, "gap", 0);
    Node& sites = t.add("geo.grid", {{"rows", 1}, {"columns", 1}, {"size", json::array({1, 0})}, {"center", json::array({0.3, 1, 0})}});
    t.link(sites, vf, 1); // grid with zero depth: points at x = -0.2 and 0.8 (duplicates ignored)
    g = t.geo(vf);
    std::set<int> two(g->prims.find("piece")->i.begin(), g->prims.find("piece")->i.end());
    CHECK(two.size() == 2);
    CHECK(volume(*g, 0) == doctest::Approx(1.0 * 1.0 * 0.5));
    CHECK(volume(*g, 1) == doctest::Approx(1.0 * 1.0 * 0.5));
    // A flat input gets min_thickness.
    Node& flat = t.add("geo.grid");
    Node& vf2 = t.add("geo.voronoifracture", {{"count", 5}});
    t.link(flat, vf2);
    CHECK(volume(*t.geo(vf2)) == doctest::Approx(4 * 0.02).epsilon(0.01));
    // Empty input gives empty output.
    Node& empty = t.add("geo.merge");
    Node& vf3 = t.add("geo.voronoifracture");
    t.link(empty, vf3);
    CHECK(t.geo(vf3)->primCount() == 0);
}

TEST_CASE("REQ-GEO-058: geo.explode moves rigid pieces on parabolas") {
    TestGraph t;
    Node& box = t.add("test.box", {{"size", json::array({2, 1, 1})}, {"center", json::array({0, 2, 0})}});
    Node& vf = t.add("geo.voronoifracture", {{"count", 6}, {"seed", 1}});
    t.link(box, vf);
    Node& ex = t.add("geo.explode", {{"randomness", 0}, {"spin", 0}, {"up_bias", 0}, {"strength", 3}});
    t.link(vf, ex);
    CHECK(t.eval.isTimeDependent(ex.id));
    auto in = t.geo(vf);
    auto g0 = t.geo(ex, 0);
    REQUIRE(g0->pointCount() == in->pointCount());
    for (size_t i = 0; i < in->pointCount(); ++i) CHECK(length(g0->P(i) - in->P(i)) == doctest::Approx(0)); // start frame = input
    // Centroid trajectory: c + v0 t + g t^2 / 2 with v0 = strength * radial direction.
    auto centroids = [](const Geometry& g) {
        std::map<int, std::pair<Vec3, int>> c;
        const Attribute* pp = g.points.find("piece");
        for (size_t i = 0; i < g.pointCount(); ++i) { auto& e = c[pp->i[i]]; e.first += g.P(i); e.second++; }
        std::map<int, Vec3> out;
        for (auto& [k, e] : c) out[k] = e.first / (float)e.second;
        return out;
    };
    const auto c0 = centroids(*in);
    const float tsec = 15 / 30.0f;
    auto c1 = centroids(*t.geo(ex, 15));
    for (auto& [k, c] : c0) {
        const Vec3 expect = c + normalize(c) * 3.0f * tsec + Vec3(0, -9.8f, 0) * (0.5f * tsec * tsec);
        CHECK(length(c1[k] - expect) == doctest::Approx(0).epsilon(1e-4));
    }
    // Spin + randomness: every piece stays rigid (edge lengths preserved).
    t.set(ex, "spin", 360);
    t.set(ex, "randomness", 0.5);
    auto g = t.geo(ex, 20);
    for (size_t r = 0; r < g->primCount(); ++r)
        for (int k = 0; k < g->primVertexCount(r); ++k) {
            const int a = k, b = (k + 1) % g->primVertexCount(r);
            CHECK(distance(g->P(g->primPoint(r, a)), g->P(g->primPoint(r, b))) ==
                  doctest::Approx(distance(in->P(in->primPoint(r, a)), in->P(in->primPoint(r, b)))).epsilon(1e-4));
        }
    CHECK(g->points.has("v"));
    // Delayed start frame: still the input at frame 10.
    t.set(ex, "start_frame", 10);
    CHECK(length(t.geo(ex, 10)->P(3) - in->P(3)) == doctest::Approx(0));
    // Ground: pieces stop on the plane and never go below it.
    t.set(ex, "start_frame", 0);
    t.set(ex, "ground", true);
    t.set(ex, "ground_y", 0);
    g = t.geo(ex, 60);
    CHECK(g->bounds().min.y >= -1e-4f);
    CHECK(g->bounds().min.y < 0.01f);
    auto g61 = t.geo(ex, 61);
    CHECK(length(g61->P(0) - g->P(0)) == doctest::Approx(0)); // resting piece no longer moves
    // Without a piece attribute every primitive is a piece (shared points are split).
    Node& grid = t.add("geo.grid", {{"rows", 2}, {"columns", 2}});
    Node& ex2 = t.add("geo.explode");
    t.link(grid, ex2);
    auto ge = t.geo(ex2, 10);
    CHECK(ge->pointCount() == 16);
    CHECK(ge->primCount() == 4);
    CHECK(totalArea(*ge) == doctest::Approx(4).epsilon(1e-4));
}

TEST_CASE("REQ-NFR-004: every geomod node documents itself") {
    checkNodeMetadata("geo.");
    for (const char* name : {"geo.copytopoints", "geo.scatter", "geo.mountain", "geo.twist", "geo.bend", "geo.taper", "geo.extrude",
                             "geo.subdivide", "geo.smooth", "geo.normal", "geo.fuse", "geo.triangulate", "geo.reverse", "geo.clip",
                             "geo.peak", "geo.facet", "geo.sort", "geo.voronoifracture", "geo.explode", "geo.blend"}) {
        CAPTURE(name);
        const NodeTypeDef* d = NodeRegistry::instance().find(name);
        REQUIRE(d != nullptr);
        CHECK(d->description.size() >= 20);
        for (const ParamDef& p : d->params) {
            CAPTURE(p.name);
            CHECK(!p.help.empty());
        }
    }
    // Spec defaults.
    auto def = [](const char* node, const char* param) { return NodeRegistry::instance().find(node)->findParam(param); };
    CHECK(def("geo.scatter", "count")->def[0] == 1000);
    CHECK(def("geo.subdivide", "mode")->defString == "catmull_clark");
    CHECK(def("geo.bend", "direction")->defString == "x");
    CHECK(def("geo.copytopoints", "transfer")->defString == "Cd Alpha");
    CHECK(def("geo.voronoifracture", "min_thickness")->def[0] == doctest::Approx(0.02));
    CHECK(def("geo.explode", "gravity")->def[0] == doctest::Approx(-9.8));
    CHECK(NodeRegistry::instance().find("geo.explode")->time == TimeBehavior::Dependent);
}

TEST_CASE("REQ-GEO-042: geo.mountain stays finite for extreme frequency and offset") {
    TestGraph t;
    Node& grid = t.add("geo.grid", {{"rows", 8}, {"columns", 8}});
    Node& mt = t.add("geo.mountain", {{"height", 0.5}, {"octaves", 12}, {"frequency", 1e6}, {"offset", json::array({1e6, -1e6, 1e6})}});
    t.link(grid, mt);
    auto g = t.geo(mt); // octaves beyond the noise lattice range are dropped
    for (size_t i = 0; i < g->pointCount(); ++i) {
        const Vec3 p = g->P(i);
        REQUIRE((std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z)));
        CHECK(std::abs(p.y) <= 0.5f + 1e-5f);
    }
    t.set(mt, "frequency", 1e30); // P x frequency leaves the lattice: a clear error instead of NaN positions
    CHECK(t.cookError(mt).find("frequency or offset is too large") != std::string::npos);
    t.set(mt, "frequency", 2);
    t.set(mt, "offset", json::array({0, 1e30, 0}));
    CHECK(t.cookError(mt).find("frequency or offset is too large") != std::string::npos);
    t.set(mt, "offset", json::array({0, 0, 0}));
    CHECK(t.cookError(mt).empty());
}

TEST_CASE("REQ-GEO-040: geo.copytopoints keeps the copy order and limits the output size") {
    TestGraph t;
    Node& src = t.add("geo.grid", {{"rows", 1}, {"columns", 1}, {"size", json::array({0.01, 0.01})}});
    Node& tg = t.add("geo.grid", {{"rows", 99}, {"columns", 99}, {"size", json::array({10, 10})}}); // 10000 points
    Node& cp = t.add("geo.copytopoints");
    t.link(src, cp, 0);
    t.link(tg, cp, 1);
    auto g = t.geo(cp);
    auto targets = t.geo(tg);
    REQUIRE(g->pointCount() == 40000);
    CHECK(g->primCount() == 10000);
    const Attribute* cn = g->points.find("copynum");
    REQUIRE(cn);
    for (size_t i = 0; i < 10000; i += 7) {
        CHECK(cn->i[i * 4] == (int)i);
        CHECK(cn->i[i * 4 + 3] == (int)i);
        CHECK(length(centroid(*g, i) - targets->P(i)) < 1e-4f); // copy i sits on target point i
    }
    // 1119^2 = 1,252,161 target points x 4 = 5,008,644 points: refused (limit 5,000,000 points / 20,000,000 vertices).
    t.set(tg, "rows", 1118);
    t.set(tg, "columns", 1118);
    const std::string err = t.cookError(cp);
    CHECK(err.find("5008644 points") != std::string::npos);
    CHECK(err.find("limit is 5,000,000 points") != std::string::npos);
}

TEST_CASE("REQ-GEO-040..059: geomod nodes handle empty input and extreme parameters") {
    TestGraph t;
    Node& empty = t.add("geo.merge");
    const char* single[] = {"geo.scatter", "geo.mountain", "geo.twist", "geo.bend", "geo.taper", "geo.extrude", "geo.subdivide",
                            "geo.smooth", "geo.normal", "geo.fuse", "geo.triangulate", "geo.reverse", "geo.clip", "geo.peak",
                            "geo.facet", "geo.sort", "geo.voronoifracture", "geo.explode"};
    for (const char* type : single) {
        CAPTURE(type);
        Node& n = t.add(type);
        t.link(empty, n);
        auto g = t.geo(n, 5);
        CHECK(g->pointCount() == 0);
        CHECK(g->primCount() == 0);
    }
    for (const char* type : {"geo.copytopoints", "geo.blend"}) {
        Node& n = t.add(type);
        t.link(empty, n, 0);
        t.link(empty, n, 1);
        CHECK(t.geo(n)->pointCount() == 0);
    }
    // Extreme values are clamped (hard ranges) or handled without blowing up.
    Node& grid = t.add("geo.grid", {{"rows", 1}, {"columns", 1}});
    Node& sd = t.add("geo.subdivide", {{"iterations", 100}, {"mode", "linear"}});
    t.link(grid, sd);
    CHECK(t.geo(sd)->primCount() == 65536); // clamped to 8 iterations
    Node& vf = t.add("geo.voronoifracture", {{"count", 400}});
    Node& box = t.add("test.box");
    t.link(box, vf);
    auto g = t.geo(vf);
    CHECK(volume(*g) == doctest::Approx(1).epsilon(0.01));
    Node& ex = t.add("geo.explode", {{"ground", true}});
    t.link(grid, ex);
    CHECK(t.geo(ex, 1e6)->bounds().min.y >= -1e-4f); // huge frame: pieces rest on the ground
    Node& sm = t.add("geo.smooth", {{"iterations", 100000}, {"strength", 5}});
    t.link(grid, sm);
    CHECK(t.geo(sm)->bounds().valid());
    Node& cp = t.add("geo.copytopoints");
    Node& w = t.add("geo.wrangle", {{"code", "@pscale = 0;"}});
    t.link(grid, w);
    t.link(grid, cp, 0);
    t.link(w, cp, 1);
    auto c = t.geo(cp);
    for (size_t i = 0; i < c->pointCount(); ++i) CHECK(std::isfinite(c->points.find("N")->getVec3(i).y));
}

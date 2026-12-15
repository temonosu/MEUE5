// Tests for the reference nodes in src/nodes/base. These double as the pattern for all node tests.
// Requirement IDs refer to docs/spec/01-requirements.md.
#include "test_util.h"

using namespace vfxtest;

TEST_CASE("REQ-GEO-001: geo.grid builds a UV-mapped quad grid") {
    TestGraph t;
    Node& grid = t.add("geo.grid", {{"rows", 3}, {"columns", 2}, {"size", json::array({4, 6})}});
    auto g = t.geo(grid);
    CHECK(g->pointCount() == 12);
    CHECK(g->primCount() == 6);
    BBox b = g->bounds();
    CHECK(b.min.x == doctest::Approx(-2));
    CHECK(b.max.z == doctest::Approx(3));
    CHECK(b.size().y == doctest::Approx(0));
    const Attribute* uv = g->points.find("uv");
    REQUIRE(uv != nullptr);
    CHECK(uv->tupleSize == 2);
    CHECK(uv->getVec2(0).x == 0.0f);
    CHECK(uv->getVec2(11).y == 1.0f);
    // Winding is counter-clockwise seen from the normal side: recomputed normals match the stored ones.
    auto copy = cloneGeo(g);
    copy->computePointNormals();
    CHECK(copy->points.find("N")->getVec3(5).y == doctest::Approx(1));
    t.set(grid, "orientation", "xy");
    g = t.geo(grid);
    copy = cloneGeo(g);
    copy->computePointNormals();
    CHECK(copy->points.find("N")->getVec3(5).z == doctest::Approx(1));
    CHECK(g->P(0).y > g->P(11).y); // v = 0 (image top) is +Y
    t.set(grid, "orientation", "zy");
    copy = cloneGeo(t.geo(grid));
    copy->computePointNormals();
    CHECK(copy->points.find("N")->getVec3(5).x == doctest::Approx(1));
}

TEST_CASE("REQ-GEO-002: geo.transform moves, rotates and scales around a pivot") {
    TestGraph t;
    Node& grid = t.add("geo.grid", {{"rows", 1}, {"columns", 1}});
    Node& xf = t.add("geo.transform", {{"translate", json::array({1, 2, 3})}, {"uniform_scale", 2}});
    t.link(grid, xf);
    auto g = t.geo(xf);
    CHECK(g->bounds().min.x == doctest::Approx(-1));
    CHECK(g->bounds().max.x == doctest::Approx(3));
    CHECK(g->P(0).y == doctest::Approx(2));
    t.set(xf, "translate", 0);
    t.set(xf, "uniform_scale", 1);
    t.set(xf, "rotate", json::array({0, 0, 90})); // +X -> +Y, normal +Y -> -X
    g = t.geo(xf);
    CHECK(g->bounds().size().x == doctest::Approx(0).epsilon(1e-4));
    CHECK(g->bounds().size().y == doctest::Approx(2));
    CHECK(g->points.find("N")->getVec3(0).x == doctest::Approx(-1));
    t.set(xf, "invert", true);
    CHECK(t.geo(xf)->points.find("N")->getVec3(0).x == doctest::Approx(1));
    // The input is never modified.
    CHECK(t.geo(grid)->bounds().size().y == doctest::Approx(0));
    // Animated parameter.
    t.set(xf, "invert", false);
    t.set(xf, "rotate", 0);
    t.set(xf, "translate", json::array({0, "=$F * 0.5", 0}));
    CHECK(t.geo(xf, 4)->P(0).y == doctest::Approx(2));
    CHECK(t.eval.isTimeDependent(xf.id));
    CHECK(!t.eval.isTimeDependent(grid.id));
}

TEST_CASE("REQ-GEO-003: geo.merge combines any number of inputs") {
    TestGraph t;
    Node& a = t.add("geo.grid", {{"rows", 1}, {"columns", 1}});
    Node& b = t.add("geo.grid", {{"rows", 2}, {"columns", 2}});
    Node& m = t.add("geo.merge");
    CHECK(t.geo(m)->pointCount() == 0); // no inputs: empty geometry, not an error
    t.link(a, m);
    t.link(b, m);
    auto g = t.geo(m);
    CHECK(g->pointCount() == 4 + 9);
    CHECK(g->primCount() == 1 + 4);
}

TEST_CASE("REQ-GEO-004: geo.wrangle edits attributes with a snippet") {
    TestGraph t;
    Node& grid = t.add("geo.grid", {{"rows", 4}, {"columns", 4}});
    Node& w = t.add("geo.wrangle", {{"code", "@P.y = @uv.x * ch(\"a\"); @Cd = chramp(\"color_ramp\", @uv.y).xyz; @Alpha = 1 - @uv.x;"}, {"a", 3}});
    t.link(grid, w);
    auto g = t.geo(w);
    CHECK(g->bounds().max.y == doctest::Approx(3));
    REQUIRE(g->points.has("Cd"));
    CHECK(g->points.find("Cd")->tupleSize == 3);
    CHECK(g->points.find("Cd")->getVec3(g->pointCount() - 1).x == doctest::Approx(1));
    CHECK(g->points.find("Alpha")->getFloat(0) == doctest::Approx(1));
    t.set(w, "run_over", "primitives");
    t.set(w, "code", "i@piece = @primnum; @area = 1;");
    g = t.geo(w);
    CHECK(g->prims.find("piece")->i[5] == 5);
    CHECK(g->prims.find("area")->size() == g->primCount());
    t.set(w, "code", "@P.y = undefined_thing;");
    CHECK(t.cookError(w).find("undefined_thing") != std::string::npos);
}

TEST_CASE("REQ-IMG-001: img.constant fills an image") {
    TestGraph t;
    Node& c = t.add("img.constant", {{"width", 8}, {"height", 4}, {"color", json::array({0.25, 0.5, 0.75, 1})}});
    auto img = t.image(c);
    CHECK(img->width == 8);
    CHECK(img->height == 4);
    CHECK(img->at(7, 3).y == doctest::Approx(0.5));
}

TEST_CASE("REQ-IMG-002: img.noise is normalised, tileable and animatable") {
    TestGraph t;
    Node& n = t.add("img.noise", {{"width", 128}, {"height", 128}, {"scale", 5}});
    auto img = t.image(n);
    Image::Stats s = img->stats();
    CHECK(s.min.x >= 0.0f);
    CHECK(s.max.x <= 1.0f);
    CHECK(s.max.x - s.min.x > 0.3f);
    CHECK(s.min.w == 1.0f);
    CHECK(seamRatio(*img) < 2.5f);
    for (const char* basis : {"value", "worley_f1", "worley_f2f1", "cell"}) {
        t.set(n, "basis", basis);
        CAPTURE(basis);
        if (std::string(basis) != "cell") CHECK(seamRatio(*t.image(n)) < 3.0f);
        CHECK(t.image(n)->stats().max.x <= 1.0f);
    }
    t.set(n, "basis", "perlin");
    t.set(n, "tileable", false);
    t.set(n, "scale", 4.5);
    CHECK(seamRatio(*t.image(n)) > 4.0f); // a non-integer scale without tiling shows a seam
    // Looping evolution: offset.z = frame / N with loop_period = 1 repeats after N frames.
    t.set(n, "tileable", true);
    t.set(n, "loop_period", 1);
    t.set(n, "offset", json::array({0, 0, "=$F / 16"}));
    auto f0 = t.image(n, 0), f8 = t.image(n, 8), f16 = t.image(n, 16);
    CHECK(f0->at(40, 40).x == doctest::Approx(f16->at(40, 40).x).epsilon(1e-3));
    CHECK(std::abs(f0->at(40, 40).x - f8->at(40, 40).x) + std::abs(f0->at(10, 90).x - f8->at(10, 90).x) > 1e-3f);
    t.set(n, "seed", 3);
    CHECK(t.image(n, 0)->at(40, 40).x != f0->at(40, 40).x);
}

TEST_CASE("REQ-IMG-003: img.wrangle generates and filters pixels") {
    TestGraph t;
    Node& w = t.add("img.wrangle", {{"width", 16}, {"height", 16}, {"code", "@C = set(@uv.x, @uv.y, 0, 1);"}});
    auto img = t.image(w);
    CHECK(img->width == 16);
    CHECK(img->at(15, 0).x == doctest::Approx(15.5f / 16));
    Node& c = t.add("img.constant", {{"width", 4}, {"height", 4}, {"color", json::array({0.5, 0.5, 0.5, 1})}});
    Node& f = t.add("img.wrangle", {{"code", "@C.r = @C.r * 2; @C.g = tex(0, @uv).g + ch(\"a\");"}, {"a", 0.25}});
    t.link(c, f);
    img = t.image(f);
    CHECK(img->width == 4); // takes the size of input 0
    CHECK(img->at(1, 1).x == doctest::Approx(1.0));
    CHECK(img->at(1, 1).y == doctest::Approx(0.75));
}

TEST_CASE("REQ-UTIL-001: null, switch and time shift exist for every data type") {
    TestGraph t;
    Node& a = t.add("img.constant", {{"width", 2}, {"height", 2}, {"color", json::array({0.1, 0, 0, 1})}});
    Node& b = t.add("img.constant", {{"width", 2}, {"height", 2}, {"color", json::array({0.9, 0, 0, 1})}});
    Node& sw = t.add("img.switch");
    CHECK(!t.cookError(sw).empty());
    t.link(a, sw);
    t.link(b, sw);
    CHECK(t.image(sw)->at(0, 0).x == doctest::Approx(0.1));
    t.set(sw, "index", 1);
    CHECK(t.image(sw)->at(0, 0).x == doctest::Approx(0.9));
    t.set(sw, "index", 7); // clamped
    CHECK(t.image(sw)->at(0, 0).x == doctest::Approx(0.9));
    t.set(sw, "index", "=$F % 2");
    CHECK(t.image(sw, 2)->at(0, 0).x == doctest::Approx(0.1));
    Node& nul = t.add("img.null");
    t.link(sw, nul);
    CHECK(t.image(nul, 3)->at(0, 0).x == doctest::Approx(0.9));

    Node& grid = t.add("geo.grid", {{"rows", 1}, {"columns", 1}});
    Node& xf = t.add("geo.transform", {{"translate", json::array({"=$F", 0, 0})}});
    Node& ts = t.add("geo.timeshift");
    t.link(grid, xf);
    t.link(xf, ts);
    CHECK(t.geo(ts, 5)->bounds().center().x == doctest::Approx(5)); // default frame expression is $F
    t.set(ts, "frame", "=$F - 2");
    CHECK(t.geo(ts, 5)->bounds().center().x == doctest::Approx(3));
    t.set(ts, "frame", 10);
    CHECK(t.geo(ts, 5)->bounds().center().x == doctest::Approx(10));
    CHECK(!t.eval.isTimeDependent(ts.id));
    for (const char* type : {"geo.null", "geo.switch", "geo.timeshift", "img.null", "img.switch", "img.timeshift", "vol.null", "vol.switch", "vol.timeshift"})
        CHECK(NodeRegistry::instance().find(type) != nullptr);
}

TEST_CASE("REQ-NFR-004: every base node documents itself") {
    checkNodeMetadata("geo.");
    checkNodeMetadata("img.");
    checkNodeMetadata("vol.");
}

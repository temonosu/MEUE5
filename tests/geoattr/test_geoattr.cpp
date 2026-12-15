// Tests for the attribute / UV / colour nodes in src/nodes/geoattr (docs/spec/06-nodes-geometry.md §A3).
#include "test_util.h"

#include <cmath>

using namespace vfxtest;

namespace {

// test.polyline: one open polyline (0,0,0) -> (1,0,0) -> (1,3,0) plus one closed right triangle with legs 3 and 4.
struct RegisterTestNodes {
    RegisterTestNodes() {
        NodeTypeDef d;
        d.name = "test.polyline";
        d.label = "Test Polyline";
        d.category = "Test";
        d.description = "Test-only geometry: an open polyline and a closed triangle.";
        d.outputs = {geoOut()};
        d.cook = [](CookContext& ctx) {
            auto g = std::make_shared<Geometry>();
            int a = g->addPoint({0, 0, 0}), b = g->addPoint({1, 0, 0}), c = g->addPoint({1, 3, 0});
            int line[] = {a, b, c};
            g->addPrim(line, false);
            int p = g->addPoint({0, 0, 5}), q = g->addPoint({3, 0, 5}), r = g->addPoint({0, 4, 5});
            g->addTriangle(p, q, r);
            ctx.setOutput(g);
        };
        NodeRegistry::instance().add(d);
    }
} gRegister;

const json kBlackRed = json::parse(R"({"interp":"linear","keys":[{"pos":0,"value":[0,0,0,1]},{"pos":1,"value":[1,0,0,1]}]})");

std::vector<std::string> warnings(TestGraph& t, const Node& n) {
    const NodeStatus* s = t.eval.status(n.id);
    return s ? s->warnings : std::vector<std::string>{};
}

} // namespace

TEST_CASE("REQ-GEO-070: geo.uvproject planar matches grid UVs, cylindrical u follows the angle") {
    TestGraph t;
    Node& grid = t.add("geo.grid", {{"rows", 4}, {"columns", 5}, {"size", json::array({3, 2})}, {"center", json::array({1, 0, -2})}});
    Node& wipe = t.add("geo.wrangle", {{"code", "@uv = set(0.9, 0.9);"}});
    Node& uvp = t.add("geo.uvproject");
    t.link(grid, wipe);
    t.link(wipe, uvp);
    for (const char* orient : {"xz", "xy", "zy"}) {
        CAPTURE(orient);
        t.set(grid, "orientation", orient);
        t.set(uvp, "axis", std::string(orient) == "xz" ? "y" : std::string(orient) == "xy" ? "z" : "x");
        auto ref = t.geo(grid);
        auto g = t.geo(uvp);
        const Attribute* a = ref->points.find("uv");
        const Attribute* b = g->points.find("uv");
        REQUIRE(b != nullptr);
        for (size_t i = 0; i < g->pointCount(); ++i) {
            CHECK(b->getVec2(i).x == doctest::Approx(a->getVec2(i).x).epsilon(1e-5));
            CHECK(b->getVec2(i).y == doctest::Approx(a->getVec2(i).y).epsilon(1e-5));
        }
    }
    // fit_bounds off: 1 m = 1 UV unit, origin at uv 0.5.
    t.set(grid, "orientation", "xz");
    t.set(uvp, "axis", "y");
    t.set(uvp, "fit_bounds", false);
    auto g = t.geo(uvp);
    CHECK(g->points.find("uv")->getVec2(0).x == doctest::Approx(g->P(0).x + 0.5f));
    CHECK(g->points.find("uv")->getVec2(0).y == doctest::Approx(g->P(0).z + 0.5f));

    // Cylinder wall from a grid: angle a = uv.x * 2pi around Y, height 0..2.
    Node& g2 = t.add("geo.grid", {{"rows", 2}, {"columns", 8}});
    Node& wrap = t.add("geo.wrangle", {{"code", "float a = @uv.x * 6.2831853; @P = set(sin(a), (1 - @uv.y) * 2, cos(a));"}});
    Node& cyl = t.add("geo.uvproject", {{"mode", "cylindrical"}, {"axis", "y"}});
    t.link(g2, wrap);
    t.link(wrap, cyl);
    g = t.geo(cyl);
    const Attribute* uv = g->points.find("uv");
    const Attribute* orig = t.geo(g2)->points.find("uv");
    for (size_t i = 0; i < g->pointCount(); ++i) {
        const float expectU = std::fmod(orig->getVec2(i).x, 1.0f);
        const float u = uv->getVec2(i).x;
        CHECK(std::min(std::abs(u - expectU), 1.0f - std::abs(u - expectU)) < 1e-4f); // proportional to the angle
        CHECK(uv->getVec2(i).y == doctest::Approx(orig->getVec2(i).y).epsilon(1e-5)); // v = 0 at the top
    }
    // Vertex class: no face straddles the seam.
    t.set(cyl, "class", "vertex");
    g = t.geo(cyl);
    const Attribute* vuv = g->vertices.find("uv");
    REQUIRE(vuv != nullptr);
    for (size_t r = 0; r < g->primCount(); ++r) {
        float lo = 10, hi = -10;
        for (int v = g->primStart[r]; v < g->primStart[r + 1]; ++v) { lo = std::min(lo, vuv->getVec2(v).x); hi = std::max(hi, vuv->getVec2(v).x); }
        CHECK(hi - lo == doctest::Approx(0.125f).epsilon(1e-3));
    }
    // Spherical: the +Y pole has v = 0, the equator v = 0.5.
    t.set(cyl, "mode", "spherical");
    t.set(cyl, "class", "point");
    t.set(cyl, "fit_bounds", false);
    t.set(wrap, "code", "@P = set(0, 1, 0); if (@ptnum == 1) @P = set(1, 0, 0); if (@ptnum == 2) @P = set(0, -1, 0);");
    g = t.geo(cyl);
    CHECK(g->points.find("uv")->getVec2(0).y == doctest::Approx(0.0f).epsilon(1e-5));
    CHECK(g->points.find("uv")->getVec2(1).y == doctest::Approx(0.5f));
    CHECK(g->points.find("uv")->getVec2(1).x == doctest::Approx(0.25f));
    CHECK(g->points.find("uv")->getVec2(2).y == doctest::Approx(1.0f));
}

TEST_CASE("REQ-GEO-071: geo.uvtransform translates, rotates and scales around the pivot") {
    TestGraph t;
    Node& grid = t.add("geo.grid", {{"rows", 2}, {"columns", 2}});
    Node& xf = t.add("geo.uvtransform", {{"translate", json::array({0.25, 0.5})}});
    t.link(grid, xf);
    auto ref = t.geo(grid);
    auto g = t.geo(xf);
    const Attribute* a = ref->points.find("uv");
    const Attribute* b = g->points.find("uv");
    for (size_t i = 0; i < g->pointCount(); ++i) {
        CHECK(b->getVec2(i).x == doctest::Approx(a->getVec2(i).x + 0.25f));
        CHECK(b->getVec2(i).y == doctest::Approx(a->getVec2(i).y + 0.5f));
    }
    // Point 5 has uv (1, 0.5). Rotating 90 degrees around (0.5, 0.5) gives (0.5, 1).
    t.set(xf, "translate", json::array({0, 0}));
    t.set(xf, "rotate", 90);
    g = t.geo(xf);
    CHECK(g->points.find("uv")->getVec2(5).x == doctest::Approx(0.5f));
    CHECK(g->points.find("uv")->getVec2(5).y == doctest::Approx(1.0f));
    CHECK(g->points.find("uv")->getVec2(4).x == doctest::Approx(0.5f)); // the pivot itself does not move
    // Scale 2 around the pivot: (1, 0.5) -> (1.5, 0.5).
    t.set(xf, "rotate", 0);
    t.set(xf, "scale", json::array({2, 2}));
    CHECK(t.geo(xf)->points.find("uv")->getVec2(5).x == doctest::Approx(1.5f));
    // Animated scrolling and a missing attribute.
    t.set(xf, "scale", json::array({1, 1}));
    t.set(xf, "translate", json::array({"=$F * 0.1", 0}));
    CHECK(t.geo(xf, 3)->points.find("uv")->getVec2(0).x == doctest::Approx(0.3f));
    t.set(xf, "attribute", "nope");
    CHECK(t.geo(xf)->points.find("uv")->getVec2(0).x == 0.0f);
    CHECK(!warnings(t, xf).empty());
    CHECK(t.geo(grid)->points.find("uv")->getVec2(5).x == 1.0f); // input untouched
}

TEST_CASE("REQ-GEO-072: geo.color writes constant, ramp and random colours") {
    TestGraph t;
    Node& grid = t.add("geo.grid", {{"rows", 2}, {"columns", 2}, {"orientation", "xy"}});
    Node& col = t.add("geo.color", {{"color", json::array({0.2, 0.4, 0.6, 0.8})}});
    t.link(grid, col);
    auto g = t.geo(col);
    const Attribute* cd = g->points.find("Cd");
    REQUIRE(cd != nullptr);
    CHECK(cd->tupleSize == 3);
    CHECK(cd->getVec3(7).y == doctest::Approx(0.4f));
    CHECK(g->points.find("Alpha")->getFloat(7) == doctest::Approx(0.8f));

    // Ramp on uv_x: black at u=0, red at u=1, alpha = u.
    t.set(col, "color", json::array({1, 1, 1, 1}));
    t.set(col, "mode", "ramp");
    t.set(col, "color_ramp", kBlackRed);
    t.set(col, "alpha_ramp", json::parse(R"({"interp":"linear","keys":[{"pos":0,"value":0},{"pos":1,"value":1}]})"));
    g = t.geo(col);
    cd = g->points.find("Cd");
    CHECK(cd->getVec3(0).x == doctest::Approx(0.0f)); // uv (0, 0)
    CHECK(cd->getVec3(1).x == doctest::Approx(0.5f)); // uv (0.5, 0)
    CHECK(cd->getVec3(2).x == doctest::Approx(1.0f)); // uv (1, 0)
    CHECK(cd->getVec3(2).y == doctest::Approx(0.0f));
    CHECK(g->points.find("Alpha")->getFloat(1) == doctest::Approx(0.5f));
    // bbox_y follows the height: the top row (y max) is red, the bottom row black.
    t.set(col, "source", "bbox_y");
    g = t.geo(col);
    for (size_t i = 0; i < g->pointCount(); ++i) CHECK(g->points.find("Cd")->getVec3(i).x == doctest::Approx((g->P(i).y + 1.0f) / 2.0f));
    // Vertex class writes vertex Cd; curveu source without curveu fails clearly.
    t.set(col, "class", "vertex");
    CHECK(t.geo(col)->vertices.find("Cd")->size() == 16);
    t.set(col, "source", "curveu");
    CHECK(t.cookError(col).find("curveu") != std::string::npos);
    // Random: reproducible, seed-dependent, in 0-1.
    t.set(col, "class", "point");
    t.set(col, "mode", "random");
    auto r1 = t.geo(col);
    t.set(col, "seed", 5);
    auto r2 = t.geo(col);
    t.set(col, "seed", 0);
    auto r3 = t.geo(col);
    int diff = 0;
    for (size_t i = 0; i < r1->pointCount(); ++i) {
        const Vec3 a = r1->points.find("Cd")->getVec3(i);
        CHECK(a.x >= 0.0f);
        CHECK(a.x < 1.0f);
        CHECK(a.z == r3->points.find("Cd")->getVec3(i).z);
        diff += a.x != r2->points.find("Cd")->getVec3(i).x;
    }
    CHECK(diff > 5);
}

TEST_CASE("REQ-GEO-073: geo.attribcreate creates typed constant attributes") {
    TestGraph t;
    Node& grid = t.add("geo.grid", {{"rows", 1}, {"columns", 1}});
    Node& ac = t.add("geo.attribcreate", {{"value", json::array({1.5, 2, 3, 4})}});
    t.link(grid, ac);
    auto g = t.geo(ac);
    const Attribute* a = g->points.find("attrib");
    REQUIRE(a != nullptr);
    CHECK(a->type == AttribType::Float);
    CHECK(a->tupleSize == 1);
    CHECK(a->getFloat(3) == 1.5f);
    struct Case { const char* type; int tuple; };
    for (Case c : {Case{"vector2", 2}, Case{"vector", 3}, Case{"vector4", 4}}) {
        t.set(ac, "type", c.type);
        a = t.geo(ac)->points.find("attrib");
        CHECK(a->tupleSize == c.tuple);
        CHECK(a->getVec4(2)[c.tuple - 1] == doctest::Approx((float)c.tuple));
    }
    t.set(ac, "type", "int");
    t.set(ac, "class", "primitive");
    t.set(ac, "name", "piece");
    t.set(ac, "value", json::array({"=$F + 0.4", 0, 0, 0}));
    g = t.geo(ac, 7);
    a = g->prims.find("piece");
    REQUIRE(a != nullptr);
    CHECK(a->type == AttribType::Int);
    CHECK(a->i[0] == 7);
    CHECK(!g->points.has("piece"));
    t.set(ac, "type", "string");
    t.set(ac, "class", "detail");
    t.set(ac, "string_value", "hello");
    a = t.geo(ac)->detail.find("piece");
    CHECK(a->type == AttribType::String);
    CHECK(a->s[0] == "hello");
    t.set(ac, "class", "vertex");
    CHECK(t.geo(ac)->vertices.find("piece")->s.size() == 4);
    // Overwriting Cd with a vector; P stays a point vector; bad names fail.
    t.set(ac, "name", "P");
    CHECK(!t.cookError(ac).empty());
    t.set(ac, "name", "3bad");
    CHECK(!t.cookError(ac).empty());
}

TEST_CASE("REQ-GEO-074: geo.attribdelete removes only matching attributes") {
    TestGraph t;
    Node& grid = t.add("geo.grid", {{"rows", 1}, {"columns", 1}});
    Node& w = t.add("geo.wrangle", {{"code", "f@tmp_a = 1; f@tmp_b = 2; @Cd = {1, 0, 0};"}});
    Node& wp = t.add("geo.wrangle", {{"run_over", "primitives"}, {"code", "f@tmp_p = 3;"}});
    Node& del = t.add("geo.attribdelete", {{"names", "tmp_* P"}});
    t.link(grid, w);
    t.link(w, wp);
    t.link(wp, del);
    auto g = t.geo(del);
    CHECK(!g->points.has("tmp_a"));
    CHECK(!g->points.has("tmp_b"));
    CHECK(!g->prims.has("tmp_p"));
    CHECK(g->points.has("Cd"));
    CHECK(g->points.has("P"));
    CHECK(g->points.has("uv"));
    t.set(del, "class", "primitive");
    g = t.geo(del);
    CHECK(g->points.has("tmp_a"));
    CHECK(!g->prims.has("tmp_p"));
    // invert: keep only Cd (and P).
    t.set(del, "class", "any");
    t.set(del, "names", "Cd");
    t.set(del, "invert", true);
    g = t.geo(del);
    CHECK(g->points.all().size() == 2);
    CHECK(g->points.has("Cd"));
    CHECK(g->bounds().size().x == doctest::Approx(2)); // positions intact
    CHECK(g->prims.all().empty());
    CHECK(t.geo(wp)->points.has("tmp_a")); // input untouched
}

TEST_CASE("REQ-GEO-075: geo.attribrename keeps values") {
    TestGraph t;
    Node& grid = t.add("geo.grid", {{"rows", 2}, {"columns", 3}});
    Node& rn = t.add("geo.attribrename", {{"from", "uv"}, {"to", "st"}});
    t.link(grid, rn);
    auto ref = t.geo(grid);
    auto g = t.geo(rn);
    REQUIRE(g->points.has("st"));
    CHECK(!g->points.has("uv"));
    for (size_t i = 0; i < g->pointCount(); ++i) CHECK(g->points.find("st")->getVec2(i).x == ref->points.find("uv")->getVec2(i).x);
    t.set(rn, "from", "missing");
    g = t.geo(rn);
    CHECK(g->points.has("uv"));
    CHECK(!warnings(t, rn).empty());
    t.set(rn, "from", "P");
    CHECK(t.cookError(rn).find("'P'") != std::string::npos);
    t.set(rn, "from", "uv");
    t.set(rn, "to", "P");
    CHECK(!t.cookError(rn).empty());
}

TEST_CASE("REQ-GEO-076: geo.attribpromote averages and aggregates between classes") {
    TestGraph t;
    // 2x1 quads, 6 points: prim 0 uses points {0,3,4,1}, prim 1 uses {1,4,5,2}.
    Node& grid = t.add("geo.grid", {{"rows", 1}, {"columns", 2}});
    Node& w = t.add("geo.wrangle", {{"code", "f@val = @ptnum;"}});
    Node& pr = t.add("geo.attribpromote", {{"name", "val"}, {"from", "point"}, {"to", "primitive"}});
    t.link(grid, w);
    t.link(w, pr);
    auto g = t.geo(pr);
    REQUIRE(g->prims.has("val"));
    CHECK(g->prims.find("val")->getFloat(0) == doctest::Approx(2.0f));
    CHECK(g->prims.find("val")->getFloat(1) == doctest::Approx(3.0f));
    CHECK(!g->points.has("val")); // keep_original off
    t.set(pr, "keep_original", true);
    CHECK(t.geo(pr)->points.has("val"));
    t.set(pr, "to", "detail");
    for (auto [method, expect] : {std::pair{"sum", 15.0f}, {"min", 0.0f}, {"max", 5.0f}, {"average", 2.5f}, {"first", 0.0f}}) {
        CAPTURE(method);
        t.set(pr, "method", method);
        CHECK(t.geo(pr)->detail.find("val")->getFloat(0) == doctest::Approx(expect));
    }
    // primitive -> point: shared points average the prims around them.
    t.set(w, "run_over", "primitives");
    t.set(w, "code", "f@val = @primnum * 2 + 1;");
    t.set(pr, "from", "primitive");
    t.set(pr, "to", "point");
    t.set(pr, "method", "average");
    g = t.geo(pr);
    CHECK(g->points.find("val")->getFloat(0) == doctest::Approx(1.0f));
    CHECK(g->points.find("val")->getFloat(1) == doctest::Approx(2.0f));
    CHECK(g->points.find("val")->getFloat(5) == doctest::Approx(3.0f));
    // vertex via point, detail broadcast.
    t.set(pr, "to", "vertex");
    CHECK(t.geo(pr)->vertices.find("val")->getFloat(5) == doctest::Approx(3.0f));
    t.set(pr, "name", "nope");
    CHECK(t.cookError(pr).find("nope") != std::string::npos);
}

TEST_CASE("REQ-GEO-077: geo.attribnoise stays finite for extreme frequency and offset") {
    TestGraph t;
    Node& grid = t.add("geo.grid", {{"rows", 8}, {"columns", 8}});
    Node& nz = t.add("geo.attribnoise", {{"octaves", 12}, {"frequency", 1e6}, {"offset", json::array({1e6, 1e6, -1e6})}});
    t.link(grid, nz);
    for (const char* type : {"float", "vector"}) {
        CAPTURE(type);
        t.set(nz, "type", type);
        auto g = t.geo(nz); // octaves beyond the noise lattice range are dropped
        const Attribute* a = g->points.find("noise");
        REQUIRE(a != nullptr);
        for (float v : a->f) {
            REQUIRE(std::isfinite(v));
            CHECK(std::abs(v) <= 1.0f + 1e-5f);
        }
    }
    t.set(nz, "frequency", 1e30); // P x frequency leaves the lattice: a clear error instead of NaN
    CHECK(t.cookError(nz).find("frequency or offset is too large") != std::string::npos);
    t.set(nz, "frequency", 2);
    t.set(nz, "offset", json::array({1e30, 0, 0}));
    CHECK(t.cookError(nz).find("frequency or offset is too large") != std::string::npos);
    t.set(nz, "offset", json::array({0, 0, 0}));
    CHECK(t.cookError(nz).empty());
}

TEST_CASE("REQ-GEO-077: geo.attribnoise writes reproducible noise in range") {
    TestGraph t;
    Node& grid = t.add("geo.grid", {{"rows", 20}, {"columns", 20}, {"size", json::array({4, 4})}});
    Node& nz = t.add("geo.attribnoise", {{"range", json::array({2, 3})}});
    t.link(grid, nz);
    auto g = t.geo(nz);
    const Attribute* a = g->points.find("noise");
    REQUIRE(a != nullptr);
    float lo = 1e9f, hi = -1e9f;
    for (float v : a->f) { lo = std::min(lo, v); hi = std::max(hi, v); }
    CHECK(lo >= 2.0f);
    CHECK(hi <= 3.0f);
    CHECK(hi - lo > 0.1f);
    CHECK(t.geo(nz)->points.find("noise")->f == a->f); // reproducible
    auto differs = [&](const std::string& p, const json& v) {
        TestGraph t2;
        Node& g2 = t2.add("geo.grid", {{"rows", 20}, {"columns", 20}, {"size", json::array({4, 4})}});
        Node& n2 = t2.add("geo.attribnoise", {{"range", json::array({2, 3})}, {p, v}});
        t2.link(g2, n2);
        return t2.geo(n2)->points.find("noise")->f != a->f;
    };
    CHECK(differs("seed", 3));
    CHECK(differs("offset", json::array({0.37, 0, 0})));
    // Vector noise lies within +/- amplitude; add to P displaces positions.
    t.set(nz, "type", "vector");
    t.set(nz, "amplitude", 0.25);
    t.set(nz, "name", "P");
    t.set(nz, "operation", "add");
    g = t.geo(nz);
    auto ref = t.geo(grid);
    float maxd = 0;
    for (size_t i = 0; i < g->pointCount(); ++i) {
        const Vec3 d = g->P(i) - ref->P(i);
        maxd = std::max({maxd, std::abs(d.x), std::abs(d.y), std::abs(d.z)});
    }
    CHECK(maxd <= 0.25f + 1e-6f);
    CHECK(maxd > 0.01f);
    // multiply on a constant attribute scales it.
    t.set(nz, "name", "noise");
    t.set(nz, "type", "float");
    t.set(nz, "operation", "multiply");
    t.set(nz, "range", json::array({2, 2}));
    CHECK(t.geo(nz)->points.find("noise")->getFloat(10) == doctest::Approx(2.0f)); // created as 1, times 2
}

TEST_CASE("REQ-GEO-078: geo.attribremap fits the attribute range through a ramp") {
    TestGraph t;
    // 5 columns of points with x in {-2,-1,0,1,2}.
    Node& grid = t.add("geo.grid", {{"rows", 1}, {"columns", 4}, {"size", json::array({4, 1})}});
    Node& w = t.add("geo.wrangle", {{"code", "f@h = @P.x;"}});
    Node& rm = t.add("geo.attribremap", {{"name", "h"}, {"output_range", json::array({10, 20})}});
    t.link(grid, w);
    t.link(w, rm);
    auto g = t.geo(rm);
    const Attribute* h = g->points.find("h");
    CHECK(h->getFloat(0) == doctest::Approx(10.0f)); // min -> lower bound
    CHECK(h->getFloat(4) == doctest::Approx(20.0f)); // max -> upper bound
    CHECK(h->getFloat(1) == doctest::Approx(12.5f));
    // Ramp shaping: 0 -> 0, 0.5 -> 1, 1 -> 1.
    t.set(rm, "ramp", json::parse(R"({"interp":"linear","keys":[{"pos":0,"value":0},{"pos":0.5,"value":1},{"pos":1,"value":1}]})"));
    t.set(rm, "output_range", json::array({0, 1}));
    h = t.geo(rm)->points.find("h");
    CHECK(h->getFloat(0) == doctest::Approx(0.0f));
    CHECK(h->getFloat(1) == doctest::Approx(0.5f));
    CHECK(h->getFloat(3) == doctest::Approx(1.0f));
    // Manual range with and without clamping.
    t.set(rm, "ramp", json::parse(R"({"interp":"linear","keys":[{"pos":0,"value":0},{"pos":1,"value":1}]})"));
    t.set(rm, "auto_range", false);
    t.set(rm, "input_range", json::array({-1, 1}));
    h = t.geo(rm)->points.find("h");
    CHECK(h->getFloat(0) == doctest::Approx(0.0f));
    CHECK(h->getFloat(4) == doctest::Approx(1.0f));
    t.set(rm, "clamp", false);
    h = t.geo(rm)->points.find("h");
    CHECK(h->getFloat(4) == doctest::Approx(1.5f));
    CHECK(h->getFloat(0) == doctest::Approx(-0.5f));
    t.set(rm, "name", "nope");
    CHECK(t.cookError(rm).find("nope") != std::string::npos);
}

TEST_CASE("REQ-GEO-079: geo.attribtransfer copies from the nearest point within max_distance") {
    TestGraph t;
    // Destination: 3x3 points at x,z in {-1,0,1} with Cd blue. Source: 4 corners with Cd = (ptnum/3, 1, 0).
    Node& dst = t.add("geo.grid", {{"rows", 2}, {"columns", 2}});
    Node& blue = t.add("geo.wrangle", {{"code", "@Cd = {0, 0, 1};"}});
    Node& src = t.add("geo.grid", {{"rows", 1}, {"columns", 1}});
    Node& paint = t.add("geo.wrangle", {{"code", "@Cd = set(@ptnum / 3.0, 1, 0); f@extra = 5;"}});
    Node& tr = t.add("geo.attribtransfer");
    t.link(dst, blue);
    t.link(src, paint);
    t.link(blue, tr, 0);
    t.link(paint, tr, 1);
    auto g = t.geo(tr);
    const Attribute* cd = g->points.find("Cd");
    // Corners coincide with source points 0,1,2,3.
    CHECK(cd->getVec3(0).x == doctest::Approx(0.0f));
    CHECK(cd->getVec3(2).x == doctest::Approx(1.0f / 3));
    CHECK(cd->getVec3(6).x == doctest::Approx(2.0f / 3));
    CHECK(cd->getVec3(8).x == doctest::Approx(1.0f));
    CHECK(cd->getVec3(4).y == doctest::Approx(1.0f)); // unlimited distance: every point receives
    CHECK(!g->points.has("extra"));                  // only the listed names
    // max_distance: edge midpoints (distance 1) keep their own colour.
    t.set(tr, "max_distance", 0.5);
    g = t.geo(tr);
    cd = g->points.find("Cd");
    CHECK(cd->getVec3(8).y == doctest::Approx(1.0f));
    CHECK(cd->getVec3(1).z == doctest::Approx(1.0f));
    CHECK(cd->getVec3(1).y == doctest::Approx(0.0f));
    // blend_width: weight (2 - 1) / 2 = 0.5 at the edge midpoints.
    t.set(tr, "max_distance", 2);
    t.set(tr, "blend_width", 2);
    cd = t.geo(tr)->points.find("Cd");
    CHECK(cd->getVec3(1).y == doctest::Approx(0.5f));
    CHECK(cd->getVec3(1).z == doctest::Approx(0.5f));
    CHECK(cd->getVec3(0).y == doctest::Approx(1.0f));
    // Wildcards.
    t.set(tr, "names", "ex*");
    CHECK(t.geo(tr)->points.find("extra")->getFloat(0) == doctest::Approx(5.0f));
}

TEST_CASE("REQ-GEO-080: geo.attribfromimage samples known pixels at known UVs") {
    TestGraph t;
    Node& img = t.add("img.wrangle", {{"width", 8}, {"height", 8}, {"code", "@C = set(@uv.x, @uv.y, 0.25, 0.5);"}});
    Node& grid = t.add("geo.grid", {{"rows", 4}, {"columns", 4}});
    Node& fi = t.add("geo.attribfromimage");
    t.link(grid, fi, 0);
    t.link(img, fi, 1);
    auto g = t.geo(fi);
    const Attribute* cd = g->points.find("Cd");
    const Attribute* al = g->points.find("Alpha");
    REQUIRE(cd != nullptr);
    REQUIRE(al != nullptr);
    // Interior point (column 1, row 2): uv (0.25, 0.5) -> bilinear of a linear ramp is exact.
    const size_t p = 2 * 5 + 1;
    CHECK(cd->getVec3(p).x == doctest::Approx(0.25f));
    CHECK(cd->getVec3(p).y == doctest::Approx(0.5f));
    CHECK(cd->getVec3(p).z == doctest::Approx(0.25f));
    CHECK(al->getFloat(p) == doctest::Approx(0.5f));
    // u = 0 lies between the last and first pixel column: repeat averages them, clamp takes the first.
    CHECK(cd->getVec3(5).x == doctest::Approx(0.5f));
    t.set(fi, "wrap", "clamp");
    CHECK(t.geo(fi)->points.find("Cd")->getVec3(5).x == doctest::Approx(0.0625f));
    // Alpha disabled, custom name, vertex UVs, missing UVs.
    t.set(fi, "alpha_attribute", "");
    t.set(fi, "name", "tex");
    g = t.geo(fi);
    CHECK(g->points.has("tex"));
    CHECK(!g->points.has("Alpha"));
    Node& vuv = t.add("geo.uvproject", {{"class", "vertex"}});
    t.link(grid, vuv);
    t.link(vuv, fi, 0);
    g = t.geo(fi);
    CHECK(g->vertices.has("tex"));
    t.set(fi, "uv_attribute", "nope");
    CHECK(t.cookError(fi).find("nope") != std::string::npos);
}

TEST_CASE("REQ-GEO-081: geo.delete by expression, range and random") {
    TestGraph t;
    // 11x11 points with x in steps of 0.2 from -1 to 1; 100 quads.
    Node& grid = t.add("geo.grid", {{"rows", 10}, {"columns", 10}});
    Node& del = t.add("geo.delete", {{"expression", "@P.x < 0"}});
    t.link(grid, del);
    auto g = t.geo(del);
    CHECK(g->pointCount() == 66);
    CHECK(g->primCount() == 50);
    for (size_t i = 0; i < g->pointCount(); ++i) CHECK(g->P(i).x >= 0.0f);
    t.set(del, "invert", true);
    g = t.geo(del);
    CHECK(g->pointCount() == 55);
    CHECK(g->primCount() == 40);
    // Range: every second point (0, 2, ..., 120), then a block of prims.
    t.set(del, "invert", false);
    t.set(del, "mode", "range");
    CHECK(t.geo(del)->pointCount() == 60);
    t.set(del, "class", "primitive");
    t.set(del, "range", json::array({10, 19, 1}));
    g = t.geo(del);
    CHECK(g->primCount() == 90);
    CHECK(g->pointCount() == 121); // every point is still used by a neighbouring row
    t.set(del, "range", json::array({0, 9, 1}));
    g = t.geo(del);
    CHECK(g->primCount() == 90);
    CHECK(g->pointCount() == 110); // the first point row was only used by the deleted prims
    // Random fraction: about 30 % of 2601 points, reproducible, invert is the complement.
    t.set(grid, "rows", 50);
    t.set(grid, "columns", 50);
    t.set(del, "class", "point");
    t.set(del, "mode", "random");
    t.set(del, "fraction", 0.3);
    const size_t kept = t.geo(del)->pointCount();
    CHECK(std::abs((double)(2601 - kept) - 780.3) < 100.0);
    CHECK(t.geo(del)->pointCount() == kept);
    t.set(del, "invert", true);
    CHECK(t.geo(del)->pointCount() == 2601 - kept);
    t.set(del, "invert", false);
    auto s0 = t.geo(del);
    t.set(del, "seed", 9);
    auto s9 = t.geo(del);
    bool differ = s0->pointCount() != s9->pointCount();
    for (size_t i = 0; !differ && i < s0->pointCount(); ++i) differ = s0->P(i).x != s9->P(i).x || s0->P(i).z != s9->P(i).z;
    CHECK(differ);
    t.set(del, "mode", "expression");
    t.set(del, "expression", "@P.y < ");
    CHECK(!t.cookError(del).empty());
}

TEST_CASE("REQ-GEO-082: geo.measure computes area, perimeter and curveu") {
    TestGraph t;
    Node& grid = t.add("geo.grid", {{"rows", 1}, {"columns", 1}, {"size", json::array({2, 3})}});
    Node& m = t.add("geo.measure");
    t.link(grid, m);
    auto g = t.geo(m);
    CHECK(g->prims.find("area")->getFloat(0) == doctest::Approx(6.0f));
    CHECK(g->prims.find("perimeter")->getFloat(0) == doctest::Approx(10.0f));
    CHECK(!g->points.has("curveu"));

    Node& pl = t.add("test.polyline");
    Node& m2 = t.add("geo.measure", {{"curveu", true}});
    t.link(pl, m2);
    g = t.geo(m2);
    const Attribute* area = g->prims.find("area");
    const Attribute* per = g->prims.find("perimeter");
    CHECK(area->getFloat(0) == 0.0f);                       // open polyline
    CHECK(per->getFloat(0) == doctest::Approx(4.0f));       // its length
    CHECK(area->getFloat(1) == doctest::Approx(6.0f));      // 3-4-5 triangle
    CHECK(per->getFloat(1) == doctest::Approx(12.0f));
    const Attribute* cu = g->points.find("curveu");
    REQUIRE(cu != nullptr);
    CHECK(cu->getFloat(0) == 0.0f);
    CHECK(cu->getFloat(1) == doctest::Approx(0.25f));
    CHECK(cu->getFloat(2) == doctest::Approx(1.0f));
    t.set(m2, "area", false);
    CHECK(!t.geo(m2)->prims.has("area"));
}

TEST_CASE("REQ-GEO-070..082: every geoattr node handles empty input and keeps its input immutable") {
    TestGraph t;
    Node& grid = t.add("geo.grid", {{"rows", 2}, {"columns", 2}});
    Node& empty = t.add("geo.delete", {{"expression", "1"}});
    t.link(grid, empty);
    REQUIRE(t.geo(empty)->pointCount() == 0);
    const std::vector<std::pair<std::string, std::vector<std::pair<std::string, json>>>> nodes = {
        {"geo.uvproject", {{"mode", "spherical"}}}, {"geo.uvtransform", {}}, {"geo.color", {{"mode", "ramp"}, {"source", "bbox_y"}}},
        {"geo.attribcreate", {}}, {"geo.attribdelete", {{"names", "*"}}}, {"geo.attribrename", {{"from", "uv"}, {"to", "st"}}},
        {"geo.attribnoise", {}}, {"geo.measure", {{"curveu", true}}}, {"geo.delete", {{"mode", "random"}}},
    };
    for (const auto& [type, params] : nodes) {
        CAPTURE(type);
        Node& n = t.add(type);
        for (const auto& [k, v] : params) t.set(n, k, v);
        t.link(empty, n);
        CHECK(t.geo(n)->pointCount() == 0);
        Node& n2 = t.add(type);
        for (const auto& [k, v] : params) t.set(n2, k, v);
        t.link(grid, n2);
        t.geo(n2);
        auto in = t.geo(grid); // still the pristine grid
        CHECK(in->points.all().size() == 3);
        CHECK(in->pointCount() == 9);
        CHECK(in->points.find("uv")->getVec2(8).x == 1.0f);
    }
    // Extreme parameters are clamped rather than crashing.
    Node& d = t.add("geo.delete", {{"mode", "range"}, {"range", json::array({-5, 1e9, -3})}});
    t.link(grid, d);
    CHECK(t.geo(d)->pointCount() == 0);
    Node& nz = t.add("geo.attribnoise", {{"octaves", 1000}, {"frequency", 1e6}});
    t.link(grid, nz);
    CHECK(t.geo(nz)->points.has("noise"));
}

TEST_CASE("REQ-NFR-004: every geoattr node documents itself") {
    checkNodeMetadata("geo.");
    for (const char* name : {"geo.uvproject", "geo.uvtransform", "geo.color", "geo.attribcreate", "geo.attribdelete", "geo.attribrename",
                             "geo.attribpromote", "geo.attribnoise", "geo.attribremap", "geo.attribtransfer", "geo.attribfromimage",
                             "geo.delete", "geo.measure"}) {
        CAPTURE(name);
        const NodeTypeDef* d = NodeRegistry::instance().find(name);
        REQUIRE(d != nullptr);
        CHECK(d->description.size() >= 20);
        for (const ParamDef& p : d->params) {
            CAPTURE(p.name);
            CHECK(!p.help.empty());
        }
    }
    // Spec parameter names and defaults.
    const NodeTypeDef* del = NodeRegistry::instance().find("geo.delete");
    CHECK(del->findParam("expression")->defString == "@P.y < 0");
    CHECK(del->findParam("range")->def[2] == 2);
    const NodeTypeDef* col = NodeRegistry::instance().find("geo.color");
    CHECK(col->findParam("source")->menu.size() == 7);
    CHECK(NodeRegistry::instance().find("geo.attribtransfer")->inputs.size() == 2);
}

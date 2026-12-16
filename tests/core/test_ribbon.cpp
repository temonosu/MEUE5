// Ribbon expansion (core/ribbon.h). Spec: docs/spec/23-ribbons.md §3.1 (REQ-RIB-002).
#include <doctest.h>

#include "core/ribbon.h"

#include <cmath>
#include <cstring>
#include <limits>

using namespace vfx;

namespace {

// One polyline through `pts` with optional per-point width / twist / N / side.
SceneItem ribbonItem(std::initializer_list<Vec3> pts, float width = 0.2f, bool closed = false) {
    auto g = std::make_shared<Geometry>();
    Attribute& w = g->points.addFloat("width", 1, width);
    std::vector<int> ids;
    for (Vec3 p : pts) {
        const int i = g->addPoint(p);
        w.setFloat((size_t)i, width);
        ids.push_back(i);
    }
    g->addPrim(ids, closed);
    SceneItem it;
    it.kind = SceneItemKind::Ribbons;
    it.geometry = g;
    return it;
}
Geometry& geo(SceneItem& it) { return const_cast<Geometry&>(*it.geometry); }

const RibbonView kFront{Vec3(0, 0, 10), Vec3(0, 0, -1), true}; // orthographic, looking down -z

bool near3(Vec3 a, Vec3 b, float eps = 1e-5f) { return length(a - b) < eps; }

} // namespace

TEST_CASE("REQ-RIB-002: straight camera ribbon corners, normal and uv") {
    SceneItem it = ribbonItem({{0, 0, 0}, {1, 0, 0}, {2, 0, 0}}, 0.5f);
    std::vector<RibbonStrip> s;
    buildRibbonStrips(it, kFront, s);
    REQUIRE(s.size() == 1);
    REQUIRE(s[0].a.size() == 3);
    for (int i = 0; i < 3; ++i) {
        const Vec3 P((float)i, 0, 0);
        CHECK(near3(s[0].a[i].p, P + Vec3(0, 0.25f, 0)));
        CHECK(near3(s[0].b[i].p, P - Vec3(0, 0.25f, 0)));
        CHECK(near3(s[0].a[i].n, Vec3(0, 0, 1)));
        CHECK(s[0].a[i].uv.x == doctest::Approx(0.5f * i));
        CHECK(s[0].a[i].uv.y == 0.0f);
        CHECK(s[0].b[i].uv.y == 1.0f);
    }
    // ribbonu overrides the default u = i / (n - 1).
    Attribute& u = geo(it).points.addFloat("ribbonu");
    for (size_t i = 0; i < 3; ++i) u.setFloat(i, 3.0f * (float)i);
    buildRibbonStrips(it, kFront, s);
    CHECK(s[0].b[2].uv.x == doctest::Approx(6.0f));
}

TEST_CASE("REQ-RIB-002: normal, side and twist facing") {
    SceneItem it = ribbonItem({{0, 0, 0}, {1, 0, 0}}, 1.0f);
    std::vector<RibbonStrip> s;
    // Normal facing with N = +Y: R = T x N = +Z.
    it.ribbonFacing = RibbonFacing::Normal;
    geo(it).points.addFloat("N", 3).setVec3(0, Vec3(0, 1, 0));
    geo(it).points.find("N")->setVec3(1, Vec3(0, 1, 0));
    buildRibbonStrips(it, kFront, s);
    CHECK(near3(s[0].b[0].p, Vec3(0, 0, 0.5f)));
    CHECK(near3(s[0].a[0].n, Vec3(0, 1, 0)));
    // Side facing: R = -side, not orthogonalised.
    it.ribbonFacing = RibbonFacing::Side;
    Attribute& side = geo(it).points.addFloat("side", 3);
    side.setVec3(0, Vec3(1, 1, 0));
    side.setVec3(1, Vec3(1, 1, 0));
    buildRibbonStrips(it, kFront, s);
    const Vec3 r = -normalize(Vec3(1, 1, 0));
    CHECK(near3(s[0].b[0].p, r * 0.5f));
    CHECK(near3(s[0].a[0].p, -r * 0.5f));
    // Twist 90 degrees on a camera ribbon turns it edge-on: both corners on the view axis line.
    it.ribbonFacing = RibbonFacing::Camera;
    Attribute& tw = geo(it).points.addFloat("twist");
    tw.setFloat(0, 90);
    tw.setFloat(1, 90);
    buildRibbonStrips(it, kFront, s);
    for (int i = 0; i < 2; ++i) {
        CHECK(std::abs(s[0].a[i].p.y) < 1e-5f);
        CHECK(std::abs(s[0].b[i].p.y) < 1e-5f);
        CHECK(std::abs(s[0].a[i].p.z - s[0].b[i].p.z) == doctest::Approx(1.0f));
    }
}

TEST_CASE("REQ-RIB-002: perspective facing, transform scale, merging, closed and degenerate input") {
    std::vector<RibbonStrip> s;
    {   // Perspective: the facing is the direction to the camera per point (an arc around the view axis).
        const float c60 = 0.5f, s60 = std::sqrt(3.0f) * 0.5f;
        SceneItem it = ribbonItem({{1, 0, 0}, {c60, s60, 0}, {-c60, s60, 0}}, 1.0f);
        buildRibbonStrips(it, RibbonView{Vec3(0, 0, 2), Vec3(0, 0, -1), false}, s);
        CHECK(near3(s[0].a[1].n, normalize(Vec3(-c60, -s60, 2)), 1e-4f));
        buildRibbonStrips(it, kFront, s);
        CHECK(near3(s[0].a[1].n, Vec3(0, 0, 1), 1e-4f));
    }
    {   // A uniform scale of 2 doubles the width (cube root of |det|).
        SceneItem it = ribbonItem({{0, 0, 0}, {1, 0, 0}}, 0.5f);
        it.transform = Mat4::scale(Vec3(2));
        buildRibbonStrips(it, kFront, s);
        CHECK(length(s[0].b[0].p - s[0].a[0].p) == doctest::Approx(1.0f));
        CHECK(near3(s[0].a[1].p, Vec3(2, 0.5f, 0)));
    }
    {   // Duplicates merged, non-finite points skipped, < 2 points -> nothing.
        const float nan = std::numeric_limits<float>::quiet_NaN();
        SceneItem it = ribbonItem({{0, 0, 0}, {0, 0, 0}, {nan, 0, 0}, {1, 0, 0}});
        buildRibbonStrips(it, kFront, s);
        REQUIRE(s.size() == 1);
        CHECK(s[0].a.size() == 2);
        SceneItem one = ribbonItem({{0, 0, 0}, {0, 0, 0}});
        buildRibbonStrips(one, kFront, s);
        CHECK(s.empty());
        // The bake path keeps coincident points.
        buildRibbonStrips(one, kFront, s, false);
        REQUIRE(s.size() == 1);
        CHECK(s[0].a.size() == 2);
    }
    {   // Closed primitive: n + 1 points.
        SceneItem it = ribbonItem({{0, 0, 0}, {1, 0, 0}, {1, 1, 0}}, 0.1f, true);
        buildRibbonStrips(it, kFront, s);
        CHECK(s[0].a.size() == 4);
    }
    {   // A tangent along the view direction reuses the previous side vector.
        SceneItem it = ribbonItem({{0, 0, 0}, {1, 0, 0}, {1, 0, -1}, {2, 0, -1}}, 0.2f);
        buildRibbonStrips(it, kFront, s);
        REQUIRE(s[0].a.size() == 4);
        for (const RibbonVertex& v : s[0].a) CHECK(std::isfinite(v.p.x + v.p.y + v.p.z));
        CHECK(length(s[0].b[2].p - s[0].a[2].p) == doctest::Approx(0.2f));
    }
}

TEST_CASE("REQ-RIB-002: quads are counter-clockwise from the normal, bounds and determinism") {
    SceneItem it = ribbonItem({{0, 0, 0}, {1, 0.2f, 0}, {2, 0, 0.3f}}, 0.4f);
    std::vector<RibbonQuad> q, q2;
    buildRibbonQuads(it, kFront, q);
    REQUIRE(q.size() == 2);
    for (const RibbonQuad& quad : q) {
        const Vec3 fn = cross(quad.v[1].p - quad.v[0].p, quad.v[2].p - quad.v[0].p);
        CHECK(dot(fn, quad.v[0].n) > 0);
        const Vec3 c = (quad.v[0].p + quad.v[1].p + quad.v[2].p + quad.v[3].p) * 0.25f;
        CHECK(quad.depth == doctest::Approx(dot(c - kFront.pos, kFront.fwd)));
    }
    buildRibbonQuads(it, kFront, q2);
    REQUIRE(q2.size() == q.size());
    CHECK(std::memcmp(q.data(), q2.data(), q.size() * sizeof(RibbonQuad)) == 0);
    const BBox b = ribbonBounds(it);
    CHECK(b.min.x == doctest::Approx(-0.2f));
    CHECK(b.max.x == doctest::Approx(2.2f));
    CHECK(b.max.z == doctest::Approx(0.5f));
    // Zero-width segments produce no quads.
    SceneItem z = ribbonItem({{0, 0, 0}, {1, 0, 0}}, 0.0f);
    buildRibbonQuads(z, kFront, q);
    CHECK(q.empty());
}

TEST_CASE("REQ-RIB-002: path helpers (merge, trim, Catmull-Rom, resample)") {
    RibbonPath p;
    for (int i = 0; i < 5; ++i) {
        RibbonPathPoint q;
        q.p = Vec3((float)i, 0, 0);
        q.age = (float)i;
        p.push_back(q);
    }
    RibbonPath c = p;
    catmullRomSubdivide(c, 2);
    CHECK(c.size() == (5 - 1) * 3 + 1);
    for (int i = 0; i < 5; ++i) CHECK(near3(c[(size_t)i * 3].p, p[(size_t)i].p));
    RibbonPath t = p;
    trimToLength(t, 2.5f);
    CHECK(pathArcLengths(t).back() == doctest::Approx(2.5f).epsilon(1e-4));
    CHECK(t.back().age == doctest::Approx(2.5f));
    RibbonPath r = p;
    resampleByArcLength(r, 9);
    REQUIRE(r.size() == 9);
    for (size_t i = 0; i < 9; ++i) CHECK(r[i].p.x == doctest::Approx(0.5f * (float)i));
    RibbonPath one(1);
    resampleByArcLength(one, 4);
    CHECK(one.size() == 4);
    RibbonPath m = p;
    m.insert(m.begin() + 1, p[0]);
    mergeClosePoints(m, 0.01f);
    CHECK(m.size() == 5);
}

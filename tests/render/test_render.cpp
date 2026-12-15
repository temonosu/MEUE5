// Tests for the software renderer and the render nodes. Spec: docs/spec/09-render-preview.md
#include "test_util.h"

#include "core/parallel.h"
#include "render/render.h"

#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>

using namespace vfxtest;

namespace {

// test.density: sphere (or uniform box) density volume for node tests; vector = true gives a 3-component volume.
struct RegisterRenderTestNodes {
    RegisterRenderTestNodes() {
        NodeTypeDef d;
        d.name = "test.density";
        d.outputs = {volumeOut()};
        d.params = {P::Int("res", 24).hardRange(2, 64), P::Bool("vector", false), P::Float("value", 1)};
        d.cook = [](CookContext& ctx) {
            const int n = ctx.i("res");
            auto v = std::make_shared<Volume>(n, n, n, ctx.b("vector") ? 3 : 1, Vec3(-1), Vec3(1));
            for (int z = 0; z < n; ++z)
                for (int y = 0; y < n; ++y)
                    for (int x = 0; x < n; ++x) {
                        const float r = length(v->cellCenter(x, y, z));
                        v->setVector(x, y, z, Vec3(r < 0.8f ? ctx.f("value") : 0.0f));
                    }
            ctx.setOutput(v);
        };
        NodeRegistry::instance().add(d);
    }
} registerRenderTestNodes;

// Quad facing +Z (counter-clockwise seen from +Z) centred at c; uv (0,0) at the top-left (-x, +y) corner.
void addQuadZ(Geometry& g, Vec3 c, float half, Vec3 color, float alpha = 1.0f) {
    const int base = g.addPoints(4);
    const Vec3 p[4] = {c + Vec3(-half, -half, 0), c + Vec3(half, -half, 0), c + Vec3(half, half, 0), c + Vec3(-half, half, 0)};
    const Vec2 uvs[4] = {{0, 1}, {1, 1}, {1, 0}, {0, 0}};
    Attribute& cd = g.points.addFloat("Cd", 3, 1.0f);
    Attribute& al = g.points.addFloat("Alpha", 1, 1.0f);
    Attribute& uv = g.points.addFloat("uv", 2);
    for (int i = 0; i < 4; ++i) {
        g.setP(base + i, p[i]);
        cd.setVec3(base + i, color);
        al.setFloat(base + i, alpha);
        uv.setVec2(base + i, uvs[i]);
    }
    g.addQuad(base, base + 1, base + 2, base + 3);
}

Camera frontCamera(bool ortho = false, float orthoHeight = 2.0f, float distance = 3.0f) {
    Camera c;
    c.yaw = 0;
    c.pitch = 0;
    c.distance = distance;
    c.ortho = ortho;
    c.orthoHeight = orthoHeight;
    return c;
}

GeoRenderOptions frontOptions(int size = 64, bool ortho = false) {
    GeoRenderOptions o;
    o.width = o.height = size;
    o.camera = frontCamera(ortho);
    o.autoFrame = false;
    o.shading = ShadeMode::Unlit;
    o.supersample = 1;
    return o;
}

bool near3(Vec4 a, Vec3 b, float eps = 1e-3f) {
    return std::abs(a.x - b.x) < eps && std::abs(a.y - b.y) < eps && std::abs(a.z - b.z) < eps;
}

Vec3 toNdc(const Camera& c, float aspect, Vec3 p) {
    const Vec4 h = (c.projection(aspect) * c.view()).transform(Vec4(p, 1));
    return Vec3(h.x / h.w, h.y / h.w, h.z / h.w);
}

struct Coverage {
    double sum = 0, cx = 0, cy = 0;
    int count = 0; // pixels with alpha > 0.5
};
Coverage coverage(const Image& img) {
    Coverage c;
    for (int y = 0; y < img.height; ++y)
        for (int x = 0; x < img.width; ++x) {
            const float a = img.at(x, y).w;
            c.sum += a;
            c.cx += a * (x + 0.5);
            c.cy += a * (y + 0.5);
            if (a > 0.5f) ++c.count;
        }
    if (c.sum > 0) { c.cx /= c.sum; c.cy /= c.sum; }
    return c;
}

bool sameBits(const Image& a, const Image& b) {
    return a.width == b.width && a.height == b.height && a.data.size() == b.data.size() &&
           std::memcmp(a.data.data(), b.data.data(), a.data.size() * sizeof(float)) == 0;
}

// Uniform-ish sphere density of radius 0.8 in [-1, 1]^3.
Volume sphereVolume(int n = 32, float value = 1.0f) {
    Volume v(n, n, n, 1, Vec3(-1), Vec3(1));
    for (int z = 0; z < n; ++z)
        for (int y = 0; y < n; ++y)
            for (int x = 0; x < n; ++x) v.data[v.index(x, y, z)] = length(v.cellCenter(x, y, z)) < 0.8f ? value : 0.0f;
    return v;
}

// Sum of channel c over the left / right (or top / bottom) halves.
double halfSum(const Image& img, int c, bool horizontal, bool second) {
    double s = 0;
    for (int y = 0; y < img.height; ++y)
        for (int x = 0; x < img.width; ++x) {
            const bool inSecond = horizontal ? (x >= img.width / 2) : (y >= img.height / 2);
            if (inSecond == second) s += img.at(x, y)[c];
        }
    return s;
}

} // namespace

TEST_CASE("REQ-RENDER-001: Camera orientation, projection and framing") {
    Camera c = frontCamera(false, 2.0f, 5.0f);
    CHECK(c.position().z == doctest::Approx(5));
    CHECK(std::abs(c.position().x) < 1e-5f);
    Vec3 o = toNdc(c, 1.0f, Vec3(0));
    CHECK(std::abs(o.x) < 1e-5f);
    CHECK(std::abs(o.y) < 1e-5f);
    CHECK(toNdc(c, 1.0f, Vec3(1, 0, 0)).x > 0.1f);  // +X is right
    CHECK(toNdc(c, 1.0f, Vec3(0, 1, 0)).y > 0.1f);  // +Y is up
    CHECK(toNdc(c, 1.0f, Vec3(0, 0, -1)).z > toNdc(c, 1.0f, Vec3(0, 0, 1)).z); // farther = larger depth
    c.yaw = 90;
    CHECK(c.position().x == doctest::Approx(5)); // positive yaw moves toward +X
    c.yaw = 0;
    c.pitch = 30;
    CHECK(c.position().y > 0);
    CHECK(toNdc(c, 1.0f, Vec3(0)).y == doctest::Approx(0).epsilon(1e-5)); // still looks at the target
    c.pitch = 120; // clamped to 89
    CHECK(c.position().y < 5.0f);
    CHECK(std::isfinite(c.view().m[0]));

    BBox b;
    b.min = Vec3(-1, -2, -3);
    b.max = Vec3(4, 1, 2);
    for (bool ortho : {false, true})
        for (float aspect : {1.0f, 1.6f, 0.5f}) {
            CAPTURE(ortho);
            CAPTURE(aspect);
            Camera base;
            base.ortho = ortho;
            const Camera f = Camera::framing(b, base, aspect);
            CHECK(f.yaw == base.yaw);
            CHECK(f.pitch == base.pitch);
            float minx = 9, maxx = -9, miny = 9, maxy = -9;
            for (int i = 0; i < 8; ++i) {
                const Vec3 p((i & 1) ? b.max.x : b.min.x, (i & 2) ? b.max.y : b.min.y, (i & 4) ? b.max.z : b.min.z);
                const Vec3 n = toNdc(f, aspect, p);
                CHECK(std::abs(n.x) <= 1.0f);
                CHECK(std::abs(n.y) <= 1.0f);
                CHECK(std::abs(n.z) <= 1.0f);
                minx = std::min(minx, n.x); maxx = std::max(maxx, n.x);
                miny = std::min(miny, n.y); maxy = std::max(maxy, n.y);
            }
            CHECK(std::max(maxx - minx, maxy - miny) >= 2.0f * 0.6f); // fills at least 60% of the view
        }
    // Empty bounds frame a unit box at the origin.
    const Camera e = Camera::framing(BBox{}, Camera{}, 1.0f);
    CHECK(length(e.target) < 1e-5f);
    CHECK(std::isfinite(e.distance));
    CHECK(e.distance > 0.5f);
    CHECK(std::abs(toNdc(e, 1.0f, Vec3(0.5f, 0.5f, 0.5f)).x) <= 1.0f);
}

TEST_CASE("REQ-RENDER-002: polygons, depth, shading modes and textures") {
    GeoRenderOptions o = frontOptions();
    o.background = Vec4(0, 0, 1, 1);
    SUBCASE("facing red plate: centre red, outside background, orientation") {
        Geometry g;
        addQuadZ(g, Vec3(0), 0.5f, Vec3(1, 0, 0));
        auto img = renderGeometry(g, o);
        REQUIRE(img->width == 64);
        CHECK(near3(img->at(32, 32), Vec3(1, 0, 0)));
        CHECK(img->at(32, 32).w == 1.0f);
        CHECK(near3(img->at(1, 1), Vec3(0, 0, 1)));
        CHECK(near3(img->at(62, 62), Vec3(0, 0, 1)));
        // A plate moved to +X appears on the right, one moved to +Y at the top.
        Geometry gx;
        addQuadZ(gx, Vec3(0.6f, 0, 0), 0.2f, Vec3(1, 0, 0));
        Coverage cx = coverage(*renderGeometry(gx, [&] { GeoRenderOptions t = o; t.background.w = 0; return t; }()));
        CHECK(cx.cx > 40);
        CHECK(cx.cy == doctest::Approx(32).epsilon(0.03));
        Geometry gy;
        addQuadZ(gy, Vec3(0, 0.6f, 0), 0.2f, Vec3(1, 0, 0));
        Coverage cy = coverage(*renderGeometry(gy, [&] { GeoRenderOptions t = o; t.background.w = 0; return t; }()));
        CHECK(cy.cy < 24);
        // Back-face culling: seen from behind the plate disappears.
        GeoRenderOptions back = o;
        back.camera.yaw = 180;
        CHECK(near3(renderGeometry(g, back)->at(32, 32), Vec3(1, 0, 0)));
        back.doubleSided = false;
        CHECK(near3(renderGeometry(g, back)->at(32, 32), Vec3(0, 0, 1)));
    }
    SUBCASE("nearer plate hides the farther one regardless of order") {
        for (int order = 0; order < 2; ++order) {
            Geometry g;
            if (order == 0) {
                addQuadZ(g, Vec3(0, 0, 0), 0.6f, Vec3(1, 0, 0));
                addQuadZ(g, Vec3(0, 0, 0.5f), 0.3f, Vec3(0, 1, 0));
            } else {
                addQuadZ(g, Vec3(0, 0, 0.5f), 0.3f, Vec3(0, 1, 0));
                addQuadZ(g, Vec3(0, 0, 0), 0.6f, Vec3(1, 0, 0));
            }
            auto img = renderGeometry(g, o);
            CHECK(near3(img->at(32, 32), Vec3(0, 1, 0)));
            CHECK(near3(img->at(32, 12), Vec3(1, 0, 0))); // big plate visible around the small one
        }
    }
    SUBCASE("texture uv (0,0) is the top-left corner; UV mode orientation") {
        Image tex(2, 2);
        tex.set(0, 0, Vec4(1, 0, 0, 1)); // top-left
        tex.set(1, 0, Vec4(0, 1, 0, 1)); // top-right
        tex.set(0, 1, Vec4(0, 0, 1, 1)); // bottom-left
        tex.set(1, 1, Vec4(1, 1, 1, 1)); // bottom-right
        Geometry g;
        addQuadZ(g, Vec3(0), 1.0f, Vec3(1));
        GeoRenderOptions t = frontOptions(64, true); // orthographic: the plate fills the image exactly
        t.texture = &tex;
        auto img = renderGeometry(g, t);
        CHECK(near3(img->at(16, 16), Vec3(1, 0, 0), 0.05f));
        CHECK(near3(img->at(47, 16), Vec3(0, 1, 0), 0.05f));
        CHECK(near3(img->at(16, 47), Vec3(0, 0, 1), 0.05f));
        CHECK(near3(img->at(47, 47), Vec3(1, 1, 1), 0.05f));
        // Perspective-correct texturing: on a strongly slanted plate the u = 0.5 colour boundary lands on the
        // projection of the plate's middle line (affine interpolation would miss it by several pixels).
        GeoRenderOptions p = t;
        p.camera = frontCamera(false, 2.0f, 2.2f);
        p.camera.yaw = 60;
        auto pimg = renderGeometry(g, p);
        const float expectX = (toNdc(p.camera, 1.0f, Vec3(0)).x + 1.0f) * 32.0f;
        float boundary = -1;
        for (int x = 1; x < 64; ++x) {
            const Vec4 a = pimg->at(x - 1, 32), b = pimg->at(x, 32);
            if (a.x - a.y > 0 && b.x - b.y <= 0) boundary = x - 0.5f + (a.x - a.y) / ((a.x - a.y) - (b.x - b.y)) - 0.5f;
        }
        CHECK(boundary == doctest::Approx(expectX).epsilon(0.03));
        // UV checker: the gradient grows toward +u (right) and +v (down).
        t.texture = nullptr;
        t.shading = ShadeMode::UV;
        auto uv = renderGeometry(g, t);
        const Vec4 tl = uv->at(2, 2), br = uv->at(61, 61), tr = uv->at(61, 2);
        CHECK(tr.x > tl.x);
        CHECK(br.y > tr.y);
    }
    SUBCASE("lit: the face toward the light is brighter; normals mode") {
        Geometry g;
        addQuadZ(g, Vec3(0), 0.5f, Vec3(1));
        GeoRenderOptions l = o;
        l.shading = ShadeMode::Lit;
        l.lightDir = Vec3(0, 0, -1); // travels toward -Z: lights the +Z face
        const float lit = renderGeometry(g, l)->at(32, 32).x;
        l.lightDir = Vec3(0, 0, 1);
        const float unlit = renderGeometry(g, l)->at(32, 32).x;
        CHECK(lit == doctest::Approx(1.0f).epsilon(0.01));
        CHECK(unlit == doctest::Approx(l.ambient).epsilon(0.01));
        CHECK(lit > unlit);
        l.shading = ShadeMode::Normals;
        CHECK(near3(renderGeometry(g, l)->at(32, 32), Vec3(0.5f, 0.5f, 1.0f), 0.01f));
        // Lit with a grid from geo-like data without N: computed normals still light the facing side.
        Geometry cube;
        addQuadZ(cube, Vec3(0, 0, 0.5f), 0.5f, Vec3(1));
        cube.points.remove("uv");
        GeoRenderOptions lc = o;
        lc.shading = ShadeMode::Lit;
        lc.lightDir = Vec3(0, 0, -1);
        CHECK(renderGeometry(cube, lc)->at(32, 32).x > 0.95f);
    }
    SUBCASE("degenerate input: empty, NaN vertices, zero-area triangles, near-plane crossing") {
        Geometry empty;
        auto img = renderGeometry(empty, o);
        CHECK(near3(img->at(10, 10), Vec3(0, 0, 1)));
        GeoRenderOptions autoO = o;
        autoO.autoFrame = true;
        CHECK(near3(renderGeometry(empty, autoO)->at(32, 32), Vec3(0, 0, 1)));
        Geometry g;
        addQuadZ(g, Vec3(0), 0.5f, Vec3(1, 0, 0));
        const auto ref = renderGeometry(g, o);
        const int a = g.addPoint(Vec3(NAN, 0, 0)), b = g.addPoint(Vec3(0, 0, 0)), c = g.addPoint(Vec3(1, 1, 0));
        g.addTriangle(a, b, c);              // NaN vertex: ignored
        g.addTriangle(b, b, c);              // zero area
        g.addTriangle(b, g.addPoint(Vec3(INFINITY)), c);
        CHECK(sameBits(*renderGeometry(g, o), *ref));
        autoO.background = Vec4(0, 0, 1, 1);
        CHECK(near3(renderGeometry(g, autoO)->at(32, 32), Vec3(1, 0, 0))); // NaN points do not break auto framing
        // A huge ground plane passes under and behind the camera (near-plane clipping).
        Geometry ground;
        const int p0 = ground.addPoint(Vec3(-100, 0, 100)), p1 = ground.addPoint(Vec3(100, 0, 100));
        const int p2 = ground.addPoint(Vec3(100, 0, -100)), p3 = ground.addPoint(Vec3(-100, 0, -100));
        ground.addQuad(p0, p1, p2, p3);
        GeoRenderOptions go = o;
        go.camera = Camera{};
        go.camera.pitch = 5; // the horizon is inside the view
        auto gimg = renderGeometry(ground, go);
        CHECK(near3(gimg->at(32, 63), Vec3(1, 1, 1)));
        CHECK(near3(gimg->at(32, 0), Vec3(0, 0, 1)));
        // Zero-size requests are clamped.
        GeoRenderOptions z = o;
        z.width = 0;
        z.height = -5;
        auto zi = renderGeometry(g, z);
        CHECK(zi->width == 1);
        CHECK(zi->height == 1);
    }
}

TEST_CASE("REQ-RENDER-003: alpha and additive blending, coverage alpha") {
    GeoRenderOptions o = frontOptions();
    SUBCASE("50% red over blue gives the midpoint") {
        Geometry g;
        addQuadZ(g, Vec3(0), 0.5f, Vec3(1, 0, 0), 0.5f);
        o.blend = BlendMode::Alpha;
        o.background = Vec4(0, 0, 1, 1);
        auto img = renderGeometry(g, o);
        CHECK(near3(img->at(32, 32), Vec3(0.5f, 0, 0.5f)));
        CHECK(img->at(32, 32).w == 1.0f);
    }
    SUBCASE("alpha sorts back to front independent of submission order") {
        for (int order = 0; order < 2; ++order) {
            Geometry g;
            if (order == 0) {
                addQuadZ(g, Vec3(0, 0, 0.5f), 0.4f, Vec3(0, 1, 0), 0.5f); // near
                addQuadZ(g, Vec3(0, 0, 0), 0.4f, Vec3(1, 0, 0), 0.5f);    // far
            } else {
                addQuadZ(g, Vec3(0, 0, 0), 0.4f, Vec3(1, 0, 0), 0.5f);
                addQuadZ(g, Vec3(0, 0, 0.5f), 0.4f, Vec3(0, 1, 0), 0.5f);
            }
            o.blend = BlendMode::Alpha;
            o.background = Vec4(0, 0, 0, 1);
            auto img = renderGeometry(g, o);
            CHECK(near3(img->at(32, 32), Vec3(0.25f, 0.5f, 0)));
        }
    }
    SUBCASE("additive overlap is the sum of the single contributions") {
        o.blend = BlendMode::Additive;
        o.background = Vec4(0, 0, 0, 1);
        Geometry one;
        addQuadZ(one, Vec3(0), 0.5f, Vec3(0.2f, 0.1f, 0.05f), 0.5f);
        const Vec4 single = renderGeometry(one, o)->at(32, 32);
        CHECK(near3(single, Vec3(0.1f, 0.05f, 0.025f)));
        for (int order = 0; order < 2; ++order) {
            Geometry two;
            addQuadZ(two, Vec3(0, 0, order ? 0.3f : 0.0f), 0.5f, Vec3(0.2f, 0.1f, 0.05f), 0.5f);
            addQuadZ(two, Vec3(0, 0, order ? 0.0f : 0.3f), 0.5f, Vec3(0.2f, 0.1f, 0.05f), 0.5f);
            const Vec4 sum = renderGeometry(two, o)->at(32, 32);
            CHECK(near3(sum, Vec3(single.x * 2, single.y * 2, single.z * 2)));
        }
    }
    SUBCASE("transparent background: coverage alpha, straight colour") {
        o.background = Vec4(0, 0, 0, 0);
        Geometry g;
        addQuadZ(g, Vec3(0), 0.5f, Vec3(1, 0, 0));
        for (BlendMode m : {BlendMode::Opaque, BlendMode::Alpha, BlendMode::Additive}) {
            o.blend = m;
            auto img = renderGeometry(g, o);
            CHECK(img->at(1, 1).w == 0.0f);
            CHECK(img->at(32, 32).w == doctest::Approx(1.0f));
            CHECK(near3(img->at(32, 32), Vec3(1, 0, 0)));
        }
        Geometry half;
        addQuadZ(half, Vec3(0), 0.5f, Vec3(1, 0, 0), 0.5f);
        o.blend = BlendMode::Alpha;
        auto img = renderGeometry(half, o);
        CHECK(img->at(32, 32).w == doctest::Approx(0.5f));
        CHECK(near3(img->at(32, 32), Vec3(1, 0, 0))); // straight (not premultiplied)
    }
}

TEST_CASE("REQ-RENDER-004: loose points as sprites or dots, polylines as lines") {
    GeoRenderOptions o = frontOptions(64, true); // ortho height 2: 32 px per metre, origin at the centre
    o.background = Vec4(0, 0, 0, 0);
    SUBCASE("a sprite is centred on its projection and scales with pscale") {
        Geometry g;
        g.addPoint(Vec3(0));
        g.points.addFloat("pscale", 1, 0.2f);
        g.points.addFloat("Cd", 3, 0.0f).setVec3(0, Vec3(0, 1, 0));
        auto img = renderGeometry(g, o);
        Coverage c = coverage(*img);
        CHECK(c.cx == doctest::Approx(32).epsilon(0.01));
        CHECK(c.cy == doctest::Approx(32).epsilon(0.01));
        CHECK(near3(img->at(32, 32), Vec3(0, 1, 0)));
        CHECK(img->at(32, 32).w > 0.9f);
        CHECK(img->at(32, 32 + 10).w == 0.0f); // radius 0.2 m = 6.4 px
        g.points.find("pscale")->setFloat(0, 0.4f);
        Coverage c2 = coverage(*renderGeometry(g, o));
        CHECK(c2.sum / c.sum == doctest::Approx(4.0).epsilon(0.1));
        // Off-centre points: +X right, +Y up; Alpha is applied.
        g.setP(0, Vec3(0.5f, 0.5f, 0));
        g.points.addFloat("Alpha", 1, 0.5f);
        auto img3 = renderGeometry(g, o);
        Coverage c3 = coverage(*img3);
        CHECK(c3.cx == doctest::Approx(48).epsilon(0.01));
        CHECK(c3.cy == doctest::Approx(16).epsilon(0.01));
        CHECK(img3->at(48, 16).w == doctest::Approx(0.5f).epsilon(0.02));
        // Default pscale 0.05 is used when the attribute is missing.
        g.points.remove("pscale");
        Coverage c4 = coverage(*renderGeometry(g, o));
        CHECK(c4.sum > 0);
        CHECK(c4.sum < c3.sum);
    }
    SUBCASE("pixel dots") {
        Geometry g;
        g.addPoint(Vec3(0));
        o.sprites = false;
        o.pointSize = 3;
        auto img = renderGeometry(g, o);
        CHECK(img->at(32, 32).w == 1.0f);
        CHECK(img->at(32, 32 + 6).w == 0.0f);
        Coverage c = coverage(*img);
        CHECK(c.sum == doctest::Approx(kPi * 9).epsilon(0.15));
    }
    SUBCASE("polyline end points and width attribute") {
        Geometry g;
        const int a = g.addPoint(Vec3(-0.5f, 0, 0)), b = g.addPoint(Vec3(0.5f, 0.5f, 0));
        const int pts[2] = {a, b};
        g.addPrim(pts, false);
        o.lineWidth = 2;
        auto img = renderGeometry(g, o);
        // (-0.5, 0) -> pixel (16, 32); (0.5, 0.5) -> pixel (48, 16).
        CHECK(img->at(16, 32).w > 0.4f);
        CHECK(img->at(47, 16).w > 0.4f);
        CHECK(img->at(12, 34).w == 0.0f);
        CHECK(img->at(52, 14).w == 0.0f);
        CHECK(img->at(31, 24).w > 0.9f); // middle of the line
        const double thin = coverage(*img).sum;
        g.points.addFloat("width", 1, 3.0f);
        const double thick = coverage(*renderGeometry(g, o)).sum;
        CHECK(thick / thin == doctest::Approx(3.0).epsilon(0.15));
    }
}

TEST_CASE("REQ-RENDER-005: wireframe, grid overlay and supersampling") {
    GeoRenderOptions o = frontOptions();
    o.background = Vec4(0, 0, 0, 1);
    SUBCASE("wireframe changes edge pixels") {
        TestGraph t;
        Node& grid = t.add("geo.grid", {{"rows", 4}, {"columns", 4}, {"orientation", "xy"}, {"size", json::array({1, 1})}});
        auto g = t.geo(grid);
        o.shading = ShadeMode::Lit;
        o.lightDir = Vec3(0, 0, -1);
        auto plain = renderGeometry(*g, o);
        o.wireframe = true;
        auto wire = renderGeometry(*g, o);
        int changed = 0;
        for (size_t i = 0; i < plain->data.size(); i += 4)
            if (std::abs(plain->data[i + 2] - wire->data[i + 2]) > 0.05f) ++changed;
        CHECK(changed > 50);
        // The x = 0 edge (image column 32) is drawn, the cell centre between edges is not.
        CHECK(std::abs(wire->at(32, 38).z - plain->at(32, 38).z) > 0.1f);
        CHECK(wire->at(36, 36).z == doctest::Approx(plain->at(36, 36).z));
    }
    SUBCASE("ground grid with coloured axes") {
        Geometry empty;
        GeoRenderOptions go = o;
        go.camera = Camera{};
        go.showGrid = true;
        auto img = renderGeometry(empty, go);
        int grey = 0, red = 0, blue = 0;
        for (int y = 0; y < img->height; ++y)
            for (int x = 0; x < img->width; ++x) {
                const Vec4 c = img->at(x, y);
                if (c.x > 0.3f && c.x > c.z * 2) ++red;
                if (c.z > 0.3f && c.z > c.x * 2) ++blue;
                if (c.x > 0.1f && std::abs(c.x - c.y) < 0.02f) ++grey;
            }
        CHECK(red > 10);
        CHECK(blue > 10);
        CHECK(grey > 50);
        // The grid is on y = 0: nothing is drawn above the horizon (top rows with pitch 20).
        for (int x = 0; x < img->width; ++x) CHECK(img->at(x, 0).x == doctest::Approx(0));
    }
    SUBCASE("supersample=2 gives fractional coverage at edges") {
        Geometry g;
        const int a = g.addPoint(Vec3(-0.6f, -0.5f, 0)), b = g.addPoint(Vec3(0.7f, -0.4f, 0)), c = g.addPoint(Vec3(-0.1f, 0.6f, 0));
        g.addTriangle(a, b, c);
        o.background = Vec4(0, 0, 0, 0);
        auto countPartial = [](const Image& img) {
            int n = 0;
            for (int y = 0; y < img.height; ++y)
                for (int x = 0; x < img.width; ++x) {
                    const float al = img.at(x, y).w;
                    if (al > 0.01f && al < 0.99f) ++n;
                }
            return n;
        };
        o.supersample = 1;
        CHECK(countPartial(*renderGeometry(g, o)) == 0);
        o.supersample = 2;
        auto img = renderGeometry(g, o);
        CHECK(countPartial(*img) > 20);
        CHECK(img->width == 64);
        CHECK(img->at(32, 32).w == 1.0f);
    }
}

TEST_CASE("REQ-RENDER-006: a non-finite voxel counts as 0 on its own (same rule as the GPU upload)") {
    // NaN / Inf voxels in density or temperature render exactly like the same voxels set to 0: the
    // neighbouring samples keep interpolating instead of dropping to 0 (docs/spec/09 §1 error handling).
    VolumeRenderOptions o;
    o.width = o.height = 64;
    o.camera = frontCamera(true, 2.2f, 5.0f);
    o.autoFrame = false;
    o.background = Vec4(0, 0, 0, 0);
    Volume den = sphereVolume(24), temp = sphereVolume(16, 0.8f);
    Volume denBad = den, tempBad = temp, denZero = den, tempZero = temp;
    const float bad[3] = {std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity(), -std::numeric_limits<float>::infinity()};
    int k = 0;
    for (size_t i = 7; i < den.data.size(); i += 97, ++k) {
        denBad.data[i] = bad[k % 3];
        denZero.data[i] = 0.0f;
    }
    for (size_t i = 5; i < temp.data.size(); i += 41, ++k) {
        tempBad.data[i] = bad[k % 3];
        tempZero.data[i] = 0.0f;
    }
    o.temperature = &tempBad;
    const auto withBad = renderVolumeCpu(denBad, o);
    o.temperature = &tempZero;
    const auto withZero = renderVolumeCpu(denZero, o);
    REQUIRE(withBad->data.size() == withZero->data.size());
    size_t differ = 0;
    for (size_t i = 0; i < withBad->data.size(); ++i) differ += withBad->data[i] != withZero->data[i];
    CHECK(differ == 0);
}

TEST_CASE("REQ-RENDER-006: volume beauty and alpha") {
    VolumeRenderOptions o;
    o.width = o.height = 64;
    o.camera = frontCamera(true, 1.0f, 5.0f);
    o.autoFrame = false;
    SUBCASE("empty volume keeps the background") {
        Volume v(8, 8, 8, 1, Vec3(-1), Vec3(1));
        o.background = Vec4(0.2f, 0.3f, 0.4f, 1);
        auto img = renderVolume(v, o);
        CHECK(near3(img->at(32, 32), Vec3(0.2f, 0.3f, 0.4f)));
        CHECK(img->at(32, 32).w == 1.0f);
        Volume none;
        CHECK(near3(renderVolume(none, o)->at(3, 3), Vec3(0.2f, 0.3f, 0.4f)));
    }
    SUBCASE("uniform slab opacity matches Beer-Lambert") {
        Volume v(8, 8, 4, 1, Vec3(-1, -1, -0.1f), Vec3(1, 1, 0.1f));
        std::fill(v.data.begin(), v.data.end(), 1.0f);
        o.output = VolumeOutput::Alpha;
        for (float sigma : {2.0f, 8.0f, 20.0f}) {
            o.densityScale = sigma;
            const float expected = 1.0f - std::exp(-sigma * 0.2f);
            auto img = renderVolume(v, o);
            CAPTURE(sigma);
            CHECK(img->at(32, 32).w == doctest::Approx(expected).epsilon(0.05));
            CHECK(img->at(32, 32).x == img->at(32, 32).w);
        }
        // Perspective view through the centre gives the same thickness.
        o.camera = frontCamera(false, 1.0f, 5.0f);
        o.densityScale = 8;
        CHECK(renderVolume(v, o)->at(32, 32).w == doctest::Approx(1.0f - std::exp(-1.6f)).epsilon(0.05));
    }
    SUBCASE("opacity grows monotonically with density scale") {
        Volume v = sphereVolume(24, 0.3f);
        o.camera = frontCamera(true, 2.2f, 5.0f);
        o.output = VolumeOutput::Alpha;
        float prev = -1;
        for (float s : {0.5f, 1.0f, 2.0f, 4.0f, 8.0f}) {
            o.densityScale = s;
            const float a = renderVolume(v, o)->at(32, 32).w;
            CHECK(a > prev);
            prev = a;
        }
    }
    SUBCASE("the side facing the light is brighter; temperature adds emission") {
        Volume v = sphereVolume(32);
        o.camera = frontCamera(true, 2.2f, 5.0f);
        o.output = VolumeOutput::Beauty;
        o.background = Vec4(0, 0, 0, 0);
        o.lightDir = Vec3(-1, 0, 0); // travels toward -X: lit from +X (screen right)
        auto img = renderVolume(v, o);
        CHECK(img->at(32, 32).w > 0.99f);
        CHECK(img->at(1, 1).w == 0.0f);
        CHECK(img->at(52, 32).x > img->at(12, 32).x * 1.5f);
        Volume temp = sphereVolume(16, 0.8f);
        o.temperature = &temp;
        auto fire = renderVolume(v, o);
        CHECK(luminance(fire->at(32, 32)) > luminance(img->at(32, 32)) + 0.1f);
        CHECK(fire->at(32, 32).x > fire->at(32, 32).z); // warm emission colour
    }
}

TEST_CASE("REQ-RENDER-007: six-way lighting outputs") {
    Volume v = sphereVolume(32);
    VolumeRenderOptions o;
    o.width = o.height = 64;
    o.camera = frontCamera(true, 2.2f, 5.0f);
    o.camera.yaw = 30; // directions are camera relative, not world axes
    o.autoFrame = false;
    o.output = VolumeOutput::SixWayPositive;
    auto pos = renderVolume(v, o);
    o.output = VolumeOutput::SixWayNegative;
    auto neg = renderVolume(v, o);
    o.output = VolumeOutput::Alpha;
    auto alpha = renderVolume(v, o);
    // R+ (from the right): right half brighter; R- (from the left): left half brighter.
    CHECK(halfSum(*pos, 0, true, true) > halfSum(*pos, 0, true, false) * 1.3);
    CHECK(halfSum(*neg, 0, true, false) > halfSum(*neg, 0, true, true) * 1.3);
    // G+ (from above): top half brighter; G- (from below): bottom half brighter.
    CHECK(halfSum(*pos, 1, false, false) > halfSum(*pos, 1, false, true) * 1.3);
    CHECK(halfSum(*neg, 1, false, true) > halfSum(*neg, 1, false, false) * 1.3);
    // B- (front light) is brighter than B+ (back light) at the centre of a dense sphere.
    CHECK(neg->at(32, 32).z > pos->at(32, 32).z);
    // A+ equals the alpha output; A- is emission (none without temperature).
    bool sameA = true;
    for (int y = 0; y < 64; ++y)
        for (int x = 0; x < 64; ++x) sameA = sameA && pos->at(x, y).w == alpha->at(x, y).w;
    CHECK(sameA);
    CHECK(neg->at(32, 32).w == 0.0f);
    CHECK(pos->at(1, 1).w == 0.0f);
    for (int c = 0; c < 3; ++c) {
        CHECK(pos->stats().max[c] <= 1.0f);
        CHECK(neg->stats().min[c] >= 0.0f);
    }
    Volume temp = sphereVolume(16, 1.0f);
    o.temperature = &temp;
    o.output = VolumeOutput::SixWayNegative;
    CHECK(renderVolume(v, o)->at(32, 32).w > 0.1f);
}

TEST_CASE("REQ-RENDER-008: image preview channels, tiling, checker and size") {
    Image img(4, 4);
    for (int y = 0; y < 4; ++y)
        for (int x = 0; x < 4; ++x) img.set(x, y, Vec4(x * 0.25f, y * 0.25f, 0.5f, x < 2 ? 1.0f : 0.0f));
    ImageViewOptions o;
    o.channels = ChannelView::R;
    auto r = renderImagePreview(img, o);
    REQUIRE(r->width == 4);
    for (int x = 0; x < 4; ++x) {
        const Vec4 c = r->at(x, 1);
        CHECK(c.x == doctest::Approx(x * 0.25f));
        CHECK(c.y == c.x);
        CHECK(c.z == c.x);
        CHECK(c.w == 1.0f);
    }
    o.channels = ChannelView::A;
    CHECK(renderImagePreview(img, o)->at(3, 0).x == 0.0f);
    CHECK(renderImagePreview(img, o)->at(0, 0).x == 1.0f);
    o.channels = ChannelView::G;
    o.tile = 2;
    auto t = renderImagePreview(img, o);
    REQUIRE(t->width == 8);
    REQUIRE(t->height == 8);
    for (int y = 0; y < 4; ++y)
        for (int x = 0; x < 4; ++x) {
            CHECK(t->at(x, y).x == t->at(x + 4, y).x);
            CHECK(t->at(x, y).x == t->at(x, y + 4).x);
            CHECK(t->at(x, y).x == t->at(x + 4, y + 4).x);
        }
    // RGBA over a checkerboard: transparent pixels show the two checker shades, opaque ones the colour.
    Image clear(32, 32, Vec4(1, 0, 0, 0));
    clear.set(0, 0, Vec4(1, 0, 0, 1));
    ImageViewOptions ro;
    auto ck = renderImagePreview(clear, ro);
    CHECK(near3(ck->at(0, 0), Vec3(1, 0, 0)));
    CHECK(ck->at(4, 4).x != ck->at(12, 4).x);
    CHECK(ck->at(12, 4).x == ck->at(12, 4).y);
    CHECK(ck->at(20, 20).w == 1.0f);
    // maxSize: long edge reduced, aspect kept, box filtered.
    Image big(200, 100, Vec4(0.5f, 0.5f, 0.5f, 1));
    ImageViewOptions so;
    so.maxSize = 50;
    auto s = renderImagePreview(big, so);
    CHECK(std::max(s->width, s->height) <= 50);
    CHECK(s->width == 50);
    CHECK(s->height == 25);
    CHECK(s->at(10, 10).x == doctest::Approx(0.5f));
    so.tile = 3;
    auto st = renderImagePreview(big, so);
    CHECK(std::max(st->width, st->height) <= 50);
    // Exposure, empty input.
    so.tile = 1;
    so.exposure = 1;
    CHECK(renderImagePreview(big, so)->at(0, 0).x == doctest::Approx(1.0f));
    auto e = renderImagePreview(Image(), so);
    CHECK(e->width >= 1);
    CHECK(e->at(0, 0).w == 1.0f);
}

TEST_CASE("REQ-RENDER-009: contact sheet layout and bitmap text") {
    std::vector<ImagePtr> frames;
    std::vector<std::string> labels;
    for (int i = 0; i < 5; ++i) {
        frames.push_back(std::make_shared<Image>(8, 8, Vec4(0.1f * (i + 1), 0, 0, 1)));
        labels.push_back(std::to_string(i));
    }
    auto sheet = makeContactSheet(frames, 3, 16);
    REQUIRE(sheet->width == 48);
    REQUIRE(sheet->height == 32);
    for (int i = 0; i < 5; ++i) {
        const int cx = (i % 3) * 16 + 8, cy = (i / 3) * 16 + 8; // row-major
        CHECK(sheet->at(cx, cy).x == doctest::Approx(0.1f * (i + 1)));
    }
    CHECK(sheet->at(40, 24).w == 0.0f); // empty sixth cell
    // Non-square frames keep their aspect inside the cell.
    std::vector<ImagePtr> wide = {std::make_shared<Image>(32, 8, Vec4(1))};
    auto ws = makeContactSheet(wide, 1, 16);
    CHECK(ws->at(8, 8).w == 1.0f);
    CHECK(ws->at(8, 1).w == 0.0f);
    // Labels are drawn in the cell's top-left corner.
    auto labelled = makeContactSheet(frames, 3, 64, labels);
    int white = 0;
    for (int y = 0; y < 12; ++y)
        for (int x = 64; x < 76; ++x)
            if (near3(labelled->at(x, y), Vec3(1, 1, 1))) ++white;
    CHECK(white > 5);
    // drawText writes the requested colour; glyph 'A' has an empty top-left corner and a filled column 0.
    Image canvas(32, 16, Vec4(0, 0, 0, 1));
    drawText(canvas, 2, 2, "A", Vec4(1, 0, 0, 1));
    CHECK(near3(canvas.at(2, 3), Vec3(1, 0, 0)));
    CHECK(near3(canvas.at(2, 2), Vec3(0, 0, 0)));
    CHECK(near3(canvas.at(4, 2), Vec3(1, 0, 0)));
    int red = 0;
    for (int y = 0; y < 16; ++y)
        for (int x = 0; x < 32; ++x) red += canvas.at(x, y).x > 0.5f;
    CHECK(red >= 12);
    CHECK(textWidth("AB") == 11);
    CHECK(textWidth("AB", 2) == 22);
    CHECK(textWidth("") == 0);
    CHECK(textWidth("ab\nabcd") == textWidth("abcd"));
    // Out of range positions and odd characters do not crash.
    drawText(canvas, -100, -100, "clip", Vec4(1));
    drawText(canvas, 30, 14, "edge\x01\xff", Vec4(1), 3);
    drawText(canvas, 1000, 1000, "far", Vec4(1));
    Image empty;
    drawText(empty, 0, 0, "x", Vec4(1));
    auto none = makeContactSheet({}, 0, 0);
    CHECK(none->width >= 1);
}

TEST_CASE("REQ-RENDER-010: deterministic across thread counts and fast") {
    // A mesh crossing the near plane, alpha-blended sprites and lines, with overlays and supersampling.
    TestGraph t;
    Node& grid = t.add("geo.grid", {{"rows", 60}, {"columns", 60}, {"size", json::array({6, 6})}});
    Node& w = t.add("geo.wrangle", {{"code", "@P.y = sin(@P.x * 3) * cos(@P.z * 2) * 0.5; @Cd = set(@uv.x, @uv.y, 0.5); @Alpha = 0.6;"}});
    t.link(grid, w);
    Geometry g = *t.geo(w);
    for (int i = 0; i < 300; ++i) {
        const float a = i * 0.37f;
        g.addPoint(Vec3(std::cos(a) * 2, 0.5f + 0.003f * i, std::sin(a) * 2));
    }
    GeoRenderOptions o;
    o.width = 160;
    o.height = 120;
    o.supersample = 2;
    o.showGrid = true;
    o.wireframe = true;
    for (BlendMode m : {BlendMode::Opaque, BlendMode::Alpha, BlendMode::Additive}) {
        o.blend = m;
        setParallelThreadLimit(1);
        auto a = renderGeometry(g, o);
        setParallelThreadLimit(0);
        auto b = renderGeometry(g, o);
        CHECK(sameBits(*a, *b));
    }
    Volume v = sphereVolume(32);
    VolumeRenderOptions vo;
    vo.width = vo.height = 64;
    setParallelThreadLimit(1);
    auto va = renderVolume(v, vo);
    setParallelThreadLimit(0);
    auto vb = renderVolume(v, vo);
    CHECK(sameBits(*va, *vb));

    // ~50k triangles at 1024x768 (loose bound; the target is 100 ms on 8+ cores in release builds).
    t.set(grid, "rows", 158);
    t.set(grid, "columns", 158);
    auto big = t.geo(w);
    CHECK(big->triangleCount() >= 49000);
    GeoRenderOptions bo;
    bo.width = 1024;
    bo.height = 768;
    bo.supersample = 1;
    renderGeometry(*big, bo); // warm up the thread pool
    auto t0 = std::chrono::steady_clock::now();
    auto bigImg = renderGeometry(*big, bo);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    MESSAGE("50k triangles at 1024x768: " << ms << " ms on " << parallelThreadCount() << " threads");
    CHECK(ms < 3000.0);
    CHECK(coverage(*bigImg).count > 1000);
    Volume v64 = sphereVolume(64);
    VolumeRenderOptions vo2;
    vo2.width = vo2.height = 512;
    t0 = std::chrono::steady_clock::now();
    renderVolume(v64, vo2);
    const double vms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    MESSAGE("64^3 volume at 512x512: " << vms << " ms");
    CHECK(vms < 10000.0);
}

TEST_CASE("REQ-RENDER-011: img.render node") {
    TestGraph t;
    Node& grid = t.add("geo.grid", {{"rows", 2}, {"columns", 2}, {"orientation", "xy"}});
    Node& xf = t.add("geo.transform");
    Node& r = t.add("img.render", {{"width", 64}, {"height", 48}, {"supersample", 1}});
    t.link(grid, xf);
    t.link(xf, r);
    auto img = t.image(r);
    CHECK(img->width == 64);
    CHECK(img->height == 48);
    CHECK(img->at(0, 0).w == 0.0f); // default background is transparent
    CHECK(img->at(32, 24).w == 1.0f);
    // Auto camera: the object is inside the frame and not touching the border.
    auto inside = [](const Image& im) {
        int minx = im.width, maxx = -1, miny = im.height, maxy = -1;
        for (int y = 0; y < im.height; ++y)
            for (int x = 0; x < im.width; ++x)
                if (im.at(x, y).w > 0.01f) { minx = std::min(minx, x); maxx = std::max(maxx, x); miny = std::min(miny, y); maxy = std::max(maxy, y); }
        return maxx >= 0 && minx > 0 && miny > 0 && maxx < im.width - 1 && maxy < im.height - 1 && (maxx - minx) > im.width / 3;
    };
    CHECK(inside(*img));
    t.set(xf, "translate", json::array({"=$F", 0, 0}));
    t.set(xf, "uniform_scale", 3);
    CHECK(inside(*t.image(r, 20)));
    CHECK(t.eval.isTimeDependent(r.id));
    // Manual camera: the moving object leaves the frame.
    t.set(r, "camera", "manual");
    t.set(r, "distance", 8);
    CHECK(t.image(r, 0)->at(32, 24).w == 1.0f);
    CHECK(t.image(r, 40)->stats().max.w == 0.0f);
    // Shading / texture input / blend options are honoured.
    t.set(r, "camera", "auto");
    t.set(xf, "translate", 0);
    t.set(r, "shading", "unlit");
    t.set(r, "yaw", 0);
    t.set(r, "pitch", 0);
    Node& tex = t.add("img.constant", {{"width", 4}, {"height", 4}, {"color", json::array({0.0, 0.5, 1.0, 1})}});
    t.link(tex, r, 1);
    CHECK(near3(t.image(r)->at(32, 24), Vec3(0, 0.5f, 1)));
    t.set(r, "background", json::array({1, 0, 0, 1}));
    t.set(r, "projection", "orthographic");
    auto o = t.image(r);
    CHECK(near3(o->at(0, 0), Vec3(1, 0, 0)));
    CHECK(o->at(0, 0).w == 1.0f);
}

TEST_CASE("REQ-RENDER-011: img.render stays finite for any exposure") {
    TestGraph t;
    Node& grid = t.add("geo.grid", {{"rows", 2}, {"columns", 2}, {"orientation", "xy"}});
    Node& r = t.add("img.render", {{"width", 32}, {"height", 24}, {"supersample", 1}, {"shading", "unlit"}});
    t.link(grid, r);
    Node& tex = t.add("img.constant", {{"width", 4}, {"height", 4}, {"color", json::array({0.0, 0.25, 1.0, 1})}});
    t.link(tex, r, 1);
    const Vec4 base = t.image(r)->at(16, 12);
    for (double stops : {1e6, 1e30, -1e6, 33.0, -33.0}) { // 2^1e6 = inf; inf x 0 (black, transparent background) was NaN
        CAPTURE(stops);
        t.set(r, "exposure", stops);
        auto img = t.image(r);
        for (float v : img->data) REQUIRE(std::isfinite(v));
        CHECK(img->at(0, 0).x == 0.0f);         // the background stays black
        CHECK(img->at(16, 12).x == 0.0f);       // a zero channel stays zero
        CHECK(img->at(16, 12).w == base.w);     // alpha is not exposed
        // Limited to +-32 stops.
        CHECK(img->at(16, 12).z == doctest::Approx(base.z * std::exp2(stops > 0 ? 32.0f : -32.0f)));
    }
    t.set(r, "exposure", 2);
    CHECK(t.image(r)->at(16, 12).z == doctest::Approx(base.z * 4));
}

TEST_CASE("REQ-RENDER-012: img.rendervolume node") {
    TestGraph t;
    Node& dens = t.add("test.density");
    Node& r = t.add("img.rendervolume", {{"width", 48}, {"height", 32}, {"steps", 48}});
    t.link(dens, r);
    auto beauty = t.image(r);
    CHECK(beauty->width == 48);
    CHECK(beauty->height == 32);
    CHECK(beauty->at(24, 16).w > 0.9f);
    CHECK(beauty->at(0, 0).w == 0.0f);
    t.set(r, "output", "alpha");
    auto alpha = t.image(r);
    t.set(r, "output", "sixway_positive");
    auto pos = t.image(r);
    t.set(r, "output", "sixway_negative");
    auto neg = t.image(r);
    CHECK(!sameBits(*beauty, *alpha));
    CHECK(!sameBits(*alpha, *pos));
    CHECK(!sameBits(*pos, *neg));
    CHECK(pos->at(24, 16).w == alpha->at(24, 16).w);
    // Temperature drives emission (sixway_negative alpha).
    Node& temp = t.add("test.density", {{"value", 0.9}});
    t.link(temp, r, 1);
    CHECK(t.image(r)->at(24, 16).w > 0.05f);
    // Vector volumes are rejected with a clear error.
    t.set(dens, "vector", true);
    CHECK(t.cookError(r).find("vector") != std::string::npos);
}

TEST_CASE("REQ-RENDER-011/012: render nodes document themselves") {
    checkNodeMetadata("img.render");
    for (const char* name : {"img.render", "img.rendervolume"}) {
        const NodeTypeDef* d = NodeRegistry::instance().find(name);
        REQUIRE(d != nullptr);
        CAPTURE(name);
        CHECK(d->category == "Image/Render");
        CHECK(d->description.size() >= 20);
        for (const ParamDef& p : d->params) {
            CAPTURE(p.name);
            CHECK(!p.help.empty());
        }
        for (const char* p : {"width", "height", "camera", "yaw", "pitch", "distance", "target", "fov", "projection", "ortho_height", "margin"})
            CHECK(d->findParam(p) != nullptr);
        CHECK(d->findParam("width")->def[0] == 512);
        CHECK(d->findParam("yaw")->def[0] == 35);
        CHECK(d->findParam("pitch")->def[0] == 20);
        CHECK(d->findParam("margin")->def[0] == doctest::Approx(1.15));
    }
    const NodeTypeDef* r = NodeRegistry::instance().find("img.render");
    CHECK(r->findParam("shading")->menu == std::vector<std::string>{"lit", "unlit", "uv", "normals"});
    CHECK(r->findParam("blend")->menu == std::vector<std::string>{"opaque", "alpha", "additive"});
    CHECK(r->findParam("points")->menu == std::vector<std::string>{"sprites", "pixels"});
    CHECK(r->findParam("supersample")->def[0] == 2);
    CHECK(r->findParam("background")->def[3] == 0);
    CHECK(r->findParam("ambient")->def[0] == doctest::Approx(0.35));
    CHECK(r->findParam("light_dir")->def[1] == doctest::Approx(-0.8));
    for (const char* p : {"double_sided", "wireframe", "point_size", "line_width", "exposure"}) CHECK(r->findParam(p) != nullptr);
    CHECK(r->inputs.size() == 2);
    CHECK(r->inputs[1].optional);
    const NodeTypeDef* v = NodeRegistry::instance().find("img.rendervolume");
    CHECK(v->findParam("output")->menu == std::vector<std::string>{"beauty", "alpha", "sixway_positive", "sixway_negative"});
    CHECK(v->findParam("density_scale")->def[0] == 8);
    CHECK(v->findParam("steps")->def[0] == 96);
    CHECK(v->findParam("shadow_steps")->def[0] == 24);
    CHECK(v->findParam("emission_ramp")->type == ParamType::ColorRamp);
    CHECK(v->findParam("emission_ramp")->defRamp.keys.size() >= 3);
    for (const char* p : {"shadow_density", "light_dir", "light_color", "ambient", "albedo", "emission_scale", "background"}) CHECK(v->findParam(p) != nullptr);
    CHECK(v->inputs.size() == 2);
    CHECK(v->inputs[1].optional);
    // Parsers.
    ShadeMode sm;
    BlendMode bm;
    VolumeOutput vm;
    ChannelView cv;
    CHECK((parseShadeMode("normals", sm) && sm == ShadeMode::Normals));
    CHECK(!parseShadeMode("x", sm));
    CHECK((parseBlendMode("additive", bm) && bm == BlendMode::Additive));
    CHECK((parseVolumeOutput("sixway_negative", vm) && vm == VolumeOutput::SixWayNegative));
    CHECK((parseChannelView("a", cv) && cv == ChannelView::A));
    CHECK(!parseChannelView("rgbx", cv));
}

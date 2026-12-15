// Analytic tests of renderSceneCpu (docs/spec/19-effect-preview.md §2, §4).
// Most tests use an orthographic front camera (yaw 0, pitch 0, height 2 m) on a 64 x 64 image, so
// world x maps to pixel 32 + 32 x and world y to pixel 32 - 32 y.
#include "test_util.h"
#include "core/parallel.h"
#include "core/scene.h"
#include "render/render.h"

#include <chrono>
#include <cmath>
#include <cstdio>

using namespace vfxtest;

namespace {

// Quad facing +Z centred at c; uv (0,0) at the top-left corner.
GeometryPtr quadZ(Vec3 c, float half) {
    auto g = std::make_shared<Geometry>();
    const int base = g->addPoints(4);
    const Vec3 p[4] = {c + Vec3(-half, -half, 0), c + Vec3(half, -half, 0), c + Vec3(half, half, 0), c + Vec3(-half, half, 0)};
    const Vec2 uvs[4] = {{0, 1}, {1, 1}, {1, 0}, {0, 0}};
    Attribute& uv = g->points.addFloat("uv", 2);
    for (int i = 0; i < 4; ++i) {
        g->setP(base + i, p[i]);
        uv.setVec2((size_t)(base + i), uvs[i]);
    }
    g->addQuad(base, base + 1, base + 2, base + 3);
    return g;
}

SceneItem quadItem(Vec3 c, float half, SceneBlend blend, Vec4 tint, const char* name = "q") {
    SceneItem it;
    it.name = name;
    it.kind = SceneItemKind::Mesh;
    it.geometry = quadZ(c, half);
    it.material.blend = blend;
    it.material.tint = tint;
    return it;
}

// Point sprites at the given positions with pscale r.
SceneItem spriteItem(std::initializer_list<Vec3> pts, float r, SceneBlend blend, Vec4 tint) {
    SceneItem it;
    it.name = "s";
    it.kind = SceneItemKind::Sprites;
    auto g = std::make_shared<Geometry>();
    Attribute& ps = g->points.addFloat("pscale", 1, r);
    for (Vec3 p : pts) ps.setFloat((size_t)g->addPoint(p), r);
    it.geometry = g;
    it.material.blend = blend;
    it.material.tint = tint;
    return it;
}

Camera frontOrtho(float height = 2.0f) {
    Camera c;
    c.yaw = 0;
    c.pitch = 0;
    c.distance = 5;
    c.ortho = true;
    c.orthoHeight = height;
    return c;
}

SceneRenderOptions opts(int size = 64, Vec4 bg = Vec4(0, 0, 0, 1)) {
    SceneRenderOptions o;
    o.width = o.height = size;
    o.camera = frontOrtho();
    o.autoFrame = false;
    o.applyPost = false;
    o.overrideBackground = true;
    o.background = bg;
    return o;
}

std::shared_ptr<Image> render(const Scene& s, const SceneRenderOptions& o) { return renderSceneCpu(s, o); }

ImagePtr solid(int w, int h, Vec4 c) { return std::make_shared<Image>(w, h, c); }

void checkRgb(Vec4 got, Vec3 want, float eps = 2e-3f) {
    CAPTURE(got.x);
    CAPTURE(got.y);
    CAPTURE(got.z);
    CHECK(std::abs(got.x - want.x) <= eps);
    CHECK(std::abs(got.y - want.y) <= eps);
    CHECK(std::abs(got.z - want.z) <= eps);
}

double sumRgb(const Image& img) {
    double s = 0;
    for (size_t i = 0; i < img.pixelCount(); ++i) s += (double)img.data[i * 4] + img.data[i * 4 + 1] + img.data[i * 4 + 2];
    return s;
}

} // namespace

TEST_CASE("REQ-FX-001: pass structure, scene camera and straight alpha output") {
    Scene empty;
    SUBCASE("empty scene is the background") {
        auto img = render(empty, opts(32, Vec4(0.2f, 0.3f, 0.4f, 1)));
        REQUIRE(img->width == 32);
        checkRgb(img->at(5, 7), {0.2f, 0.3f, 0.4f});
        CHECK(img->at(5, 7).w == doctest::Approx(1.0f));
        auto t = render(empty, opts(32, Vec4(0, 0, 0, 0)));
        CHECK(t->at(3, 3).w == 0.0f);
    }
    SUBCASE("scene camera is used instead of framing") {
        Scene a;
        a.items.push_back(quadItem(Vec3(0), 0.2f, SceneBlend::Opaque, Vec4(1)));
        a.camera.valid = true;
        a.camera.target = Vec3(0);
        a.camera.yaw = 0;
        a.camera.pitch = 0;
        a.camera.distance = 5;
        a.camera.fovY = 30;
        SceneRenderOptions o = opts(64, Vec4(0, 0, 0, 0));
        o.autoFrame = true;
        o.camera.ortho = false;
        Scene b = a;
        b.items[0].geometry = quadZ(Vec3(-3, 0, 0), 0.2f); // far to the left
        auto ia = render(a, o), ib = render(b, o);
        CHECK(ia->at(32, 32).w == 1.0f);
        CHECK(ib->at(32, 32).w == 0.0f); // not re-framed onto the moved content
        o.useSceneCamera = false;        // auto framing centres the content again
        auto ic = render(b, o);
        CHECK(ic->at(32, 32).w == 1.0f);
    }
}

TEST_CASE("REQ-FX-002: blend equations") {
    Scene s;
    SUBCASE("additive is the sum of the layers and order independent") {
        s.items.push_back(quadItem(Vec3(0, 0, 0), 0.5f, SceneBlend::Additive, Vec4(0.5f, 0.1f, 0, 0.5f), "a"));
        s.items.push_back(quadItem(Vec3(0.3f, 0, 0.1f), 0.5f, SceneBlend::Additive, Vec4(0.2f, 0.4f, 0.6f, 1.0f), "b"));
        auto img = render(s, opts());
        checkRgb(img->at(40, 32), {0.25f + 0.2f, 0.05f + 0.4f, 0.6f});
        Scene r = s;
        std::swap(r.items[0], r.items[1]);
        r.items[0].sortPriority = 0;
        r.items[1].sortPriority = 5;
        r.items[0].sortPriority = -5;
        auto img2 = render(r, opts());
        CHECK(img2->data == img->data);
    }
    SUBCASE("alpha over") {
        s.items.push_back(quadItem(Vec3(0), 0.5f, SceneBlend::Alpha, Vec4(1, 0, 0, 0.5f)));
        auto img = render(s, opts(64, Vec4(0, 0, 1, 1)));
        checkRgb(img->at(32, 32), {0.5f, 0, 0.5f});
        CHECK(img->at(32, 32).w == doctest::Approx(1.0f));
    }
    SUBCASE("premultiplied colour is not scaled by alpha") {
        s.items.push_back(quadItem(Vec3(0), 0.5f, SceneBlend::Premultiplied, Vec4(0.3f, 0.3f, 0.3f, 0.5f)));
        auto img = render(s, opts(64, Vec4(0, 0, 1, 1)));
        // tint scales colour and alpha: c = 0.3, a = 0.5 -> 0.3 + C * 0.5
        checkRgb(img->at(32, 32), {0.3f, 0.3f, 0.3f + 0.5f});
    }
    SUBCASE("opaque alpha test at 0.5") {
        s.items.push_back(quadItem(Vec3(-0.5f, 0, 0), 0.25f, SceneBlend::Opaque, Vec4(1, 1, 1, 0.4f), "low"));
        s.items.push_back(quadItem(Vec3(0.5f, 0, 0), 0.25f, SceneBlend::Opaque, Vec4(1, 1, 1, 0.6f), "high"));
        auto img = render(s, opts());
        checkRgb(img->at(16, 32), {0, 0, 0});
        checkRgb(img->at(48, 32), {1, 1, 1});
    }
}

TEST_CASE("REQ-FX-003: translucent ordering and depth test") {
    Scene s;
    // Front (z = 0.5) green, back (z = 0) red; both alpha 0.8.
    s.items.push_back(quadItem(Vec3(0, 0, 0.5f), 0.5f, SceneBlend::Alpha, Vec4(0, 1, 0, 0.8f), "front"));
    s.items.push_back(quadItem(Vec3(0, 0, 0.0f), 0.5f, SceneBlend::Alpha, Vec4(1, 0, 0, 0.8f), "back"));
    const Vec3 want(0.8f * 0.2f, 0.8f, 0); // red first, green over it
    auto img = render(s, opts());
    checkRgb(img->at(32, 32), want);
    std::swap(s.items[0], s.items[1]);
    checkRgb(render(s, opts())->at(32, 32), want);
    SUBCASE("sort priority wins over depth") {
        s.items[0].sortPriority = 1; // "back" (red) now drawn last
        checkRgb(render(s, opts())->at(32, 32), Vec3(0.8f, 0.8f * 0.2f, 0));
    }
    SUBCASE("hidden behind opaque") {
        s.items.push_back(quadItem(Vec3(0, 0, 1.0f), 0.25f, SceneBlend::Opaque, Vec4(0, 0, 1, 1), "wall"));
        checkRgb(render(s, opts())->at(32, 32), {0, 0, 1});
        checkRgb(render(s, opts())->at(45, 32), want); // outside the wall (x = 0.42)
    }
}

TEST_CASE("REQ-FX-004: sprite facing and size") {
    SUBCASE("camera facing covers 2r") {
        Scene s;
        s.items.push_back(spriteItem({Vec3(0)}, 0.25f, SceneBlend::Alpha, Vec4(1)));
        auto img = render(s, opts(64, Vec4(0, 0, 0, 0)));
        CHECK(img->at(32, 32).w > 0.99f);
        CHECK(img->at(32 + 9, 32).w == 0.0f); // r = 0.25 m = 8 px
        CHECK(img->at(32, 32 - 9).w == 0.0f);
        s.items[0].sizeScale = 2.0f;
        CHECK(render(s, opts(64, Vec4(0, 0, 0, 0)))->at(32 + 9, 32).w > 0.9f);
    }
    SUBCASE("velocity stretches along the screen-space velocity") {
        Scene s;
        s.items.push_back(spriteItem({Vec3(0)}, 0.25f, SceneBlend::Alpha, Vec4(1)));
        auto g = std::make_shared<Geometry>(*s.items[0].geometry);
        g->points.addFloat("v", 3).setVec3(0, Vec3(5, 0, 0));
        s.items[0].geometry = g;
        s.items[0].facing = SpriteFacing::Velocity;
        s.items[0].stretch = 0.1f; // half length 0.25 + 0.5 * 0.1 * 5 = 0.5 m = 16 px
        auto img = render(s, opts(64, Vec4(0, 0, 0, 0)));
        CHECK(img->at(32 + 11, 32).w > 0.3f);
        CHECK(img->at(32 - 11, 32).w > 0.3f);
        CHECK(img->at(32 + 17, 32).w == 0.0f);
        CHECK(img->at(32, 32 - 10).w == 0.0f);
    }
    SUBCASE("horizontal lies on the ground") {
        Scene s;
        s.items.push_back(spriteItem({Vec3(0)}, 0.5f, SceneBlend::Alpha, Vec4(1)));
        s.items[0].facing = SpriteFacing::Horizontal;
        SceneRenderOptions o = opts(64, Vec4(0, 0, 0, 0));
        auto side = render(s, o);
        double cov = 0;
        for (size_t i = 0; i < side->pixelCount(); ++i) cov += side->data[i * 4 + 3];
        CHECK(cov < 40); // edge-on: a line at most
        o.camera.pitch = 89.0f;
        auto top = render(s, o);
        CHECK(top->at(32, 32).w > 0.99f);
        CHECK(top->at(32 + 10, 32).w > 0.5f);
        CHECK(top->at(32 + 17, 32).w == 0.0f);
    }
}

TEST_CASE("REQ-FX-005: flipbook cells, frame blending and motion vectors") {
    // 4 x 2 atlas of 8 x 8 cells; cell k has colour (k / 8, 1 - k / 8, 0.5).
    auto atlas = std::make_shared<Image>(32, 16);
    auto cellColor = [](int k) { return Vec4(k / 8.0f, 1 - k / 8.0f, 0.5f, 1); };
    for (int y = 0; y < 16; ++y)
        for (int x = 0; x < 32; ++x) atlas->set(x, y, cellColor((y / 8) * 4 + x / 8));
    Scene s;
    s.items.push_back(quadItem(Vec3(0), 0.5f, SceneBlend::Opaque, Vec4(1)));
    SceneMaterial& m = s.items[0].material;
    m.texture = atlas;
    m.subUVColumns = 4;
    m.subUVRows = 2;
    for (int k : {0, 3, 5, 7}) {
        m.frame = (float)k;
        CAPTURE(k);
        checkRgb(render(s, opts())->at(32, 32), cellColor(k).xyz());
    }
    m.frame = 5.25f;
    checkRgb(render(s, opts())->at(32, 32), (cellColor(5) * 0.75f + cellColor(6) * 0.25f).xyz());
    m.frame = 7.5f; // wraps to cell 0
    checkRgb(render(s, opts())->at(32, 32), ((cellColor(7) + cellColor(0)) * 0.5f).xyz());
    m.frameBlend = false;
    m.frame = 5.75f;
    checkRgb(render(s, opts())->at(32, 32), cellColor(5).xyz());

    SUBCASE("motion vectors shift the sampled image") {
        // 2 x 1 atlas: each cell a horizontal ramp; MV pointing +u by 0.25 cell.
        auto ramp = std::make_shared<Image>(64, 32);
        for (int y = 0; y < 32; ++y)
            for (int x = 0; x < 64; ++x) ramp->set(x, y, Vec4(((x % 32) + 0.5f) / 32.0f, 0, 0, 1));
        auto mv = solid(64, 32, Vec4(0.5f + 0.5f * 0.5f, 0.5f, 0, 1)); // (rg - 0.5) * 2 * scale = 0.5 * scale
        Scene t;
        t.items.push_back(quadItem(Vec3(0), 0.5f, SceneBlend::Opaque, Vec4(1)));
        SceneMaterial& mm = t.items[0].material;
        mm.texture = ramp;
        mm.subUVColumns = 2;
        mm.frame = 0.5f;
        const float plain = render(t, opts())->at(32, 32).x;
        mm.motionVectors = mv;
        mm.motionVectorScale = 0.5f; // displacement 0.25 cell uv
        const float warped = render(t, opts())->at(32, 32).x;
        // A at u - 0.25 * 0.5, B at u + 0.25 * 0.5; mean of the two ramp samples equals the plain value.
        CHECK(warped == doctest::Approx(plain).epsilon(0.03));
        // Away from the centre the shift is visible on a frame with t = 0.25 (A at u - 0.0625, B at u + 0.1875).
        mm.frame = 0.25f;
        const float w25 = render(t, opts())->at(32, 32).x;
        const float expected = 0.75f * (0.5f - 0.0625f) + 0.25f * (0.5f + 0.1875f);
        CHECK(w25 == doctest::Approx(expected).epsilon(0.04));
    }
}

TEST_CASE("REQ-FX-006: erosion threshold, softness and edge") {
    auto ero = std::make_shared<Image>(4, 1);
    const float vals[4] = {0.2f, 0.2f, 0.8f, 0.8f};
    for (int x = 0; x < 4; ++x) ero->set(x, 0, Vec4(vals[x], 0, 0, 1));
    Scene s;
    s.items.push_back(quadItem(Vec3(0), 0.5f, SceneBlend::Additive, Vec4(1)));
    SceneMaterial& m = s.items[0].material;
    m.erosionTexture = ero;
    m.erosionThreshold = 0.5f;
    m.erosionSoftness = 0.0f;
    auto img = render(s, opts());
    checkRgb(img->at(25, 32), {0, 0, 0}); // u = 0.3 -> e = 0.2 < 0.5
    checkRgb(img->at(38, 32), {1, 1, 1}); // u = 0.7 -> e = 0.8
    m.erosionSoftness = 0.6f; // smoothstep(0.5, 1.1, 0.8) = 0.5
    checkRgb(render(s, opts())->at(38, 32), {0.5f, 0.5f, 0.5f}, 4e-3f);
    m.erosionSoftness = 0.0f;
    m.edgeColor = Vec4(1, 0, 0, 1);
    m.edgeWidth = 0.5f; // 1 - saturate(0.3 / 0.5) = 0.4
    checkRgb(render(s, opts())->at(38, 32), {1.4f, 1, 1}, 4e-3f);
    m.erosionThreshold = 0.0f; // disabled
    checkRgb(render(s, opts())->at(25, 32), {1, 1, 1});
}

TEST_CASE("REQ-FX-007: UV scale, offset and distortion") {
    auto tex = std::make_shared<Image>(2, 1);
    tex->set(0, 0, Vec4(0, 0, 0, 1));
    tex->set(1, 0, Vec4(1, 1, 1, 1));
    Scene s;
    s.items.push_back(quadItem(Vec3(0), 0.5f, SceneBlend::Opaque, Vec4(1)));
    SceneMaterial& m = s.items[0].material;
    m.texture = tex;
    const int px = 24; // u = 0.265 -> close to texel 0
    const float plain = render(s, opts())->at(px, 32).x;
    CHECK(plain < 0.1f);
    m.uvOffset = Vec2(0.5f, 0);
    CHECK(render(s, opts())->at(px, 32).x > 0.9f);
    m.uvOffset = Vec2(0, 0);
    m.distortionTexture = solid(4, 4, Vec4(1, 0.5f, 0, 1)); // d = (0.5 * 2 * strength, 0)
    m.distortionStrength = 0.5f;
    CHECK(render(s, opts())->at(px, 32).x > 0.9f);
}

TEST_CASE("REQ-FX-008: lighting") {
    Scene s;
    s.environment.ambient = Vec3(0.1f);
    s.items.push_back(quadItem(Vec3(0), 0.5f, SceneBlend::Opaque, Vec4(1)));
    s.items[0].material.lit = true;
    SceneLight sun;
    sun.type = SceneLight::Type::Directional;
    sun.direction = Vec3(0, 0, -1); // travels towards -Z: lights the +Z face fully
    sun.intensity = 0.5f;
    s.lights.push_back(sun);
    checkRgb(render(s, opts())->at(32, 32), Vec3(0.6f));
    s.lights[0].direction = Vec3(0, 0, 1); // from behind
    checkRgb(render(s, opts())->at(32, 32), Vec3(0.1f));
    s.lights[0].direction = Vec3(0, 0, -1);
    s.lights[0].intensity = 100.0f;
    s.items[0].material.lit = false;
    checkRgb(render(s, opts())->at(32, 32), Vec3(1.0f)); // unlit ignores lights
    s.items[0].material.lit = true;
    SceneLight pt;
    pt.type = SceneLight::Type::Point;
    pt.position = Vec3(0, 0, 0.5f);
    pt.radius = 1.0f;
    pt.intensity = 2.0f;
    s.lights = {pt};
    auto img = render(s, opts());
    // centre: d = 0.5 -> (1 - 0.5)^2 = 0.25, N.L = 1 -> 0.1 + 0.5
    checkRgb(img->at(32, 32), Vec3(0.6f), 0.02f);
    CHECK(img->at(32, 32).x > img->at(18, 32).x);
    s.lights[0].radius = 0.4f; // the quad is out of range
    checkRgb(render(s, opts())->at(32, 32), Vec3(0.1f));
}

TEST_CASE("REQ-FX-009: six-way lighting") {
    Scene s;
    s.environment.ambient = Vec3(0);
    SceneLight l;
    l.type = SceneLight::Type::Directional;
    l.direction = Vec3(-1, 0, 0); // travels to -X: comes from the right (+X)
    l.intensity = 1.0f;
    s.lights.push_back(l);
    s.items.push_back(quadItem(Vec3(0), 0.5f, SceneBlend::Alpha, Vec4(1)));
    SceneMaterial& m = s.items[0].material;
    m.sixWayPositive = solid(4, 4, Vec4(1, 0, 0, 1));
    m.sixWayNegative = solid(4, 4, Vec4(0, 0, 0, 0));
    checkRgb(render(s, opts())->at(32, 32), Vec3(1.0f));
    m.sixWayPositive = solid(4, 4, Vec4(0, 0, 0, 1));
    m.sixWayNegative = solid(4, 4, Vec4(1, 0, 0, 0));
    checkRgb(render(s, opts())->at(32, 32), Vec3(0.0f));
    m.sixWayNegative = solid(4, 4, Vec4(0, 0, 0, 0.5f));
    m.emissionColor = Vec3(2, 1, 0); // + emissionColor * N.a * emissive
    checkRgb(render(s, opts())->at(32, 32), Vec3(1.0f, 0.5f, 0));
}

TEST_CASE("REQ-FX-010: fresnel") {
    Scene s;
    s.items.push_back(quadItem(Vec3(0), 0.5f, SceneBlend::Additive, Vec4(1)));
    SceneMaterial& m = s.items[0].material;
    m.fresnelPower = 1.0f;
    m.fresnelStrength = 1.0f;
    checkRgb(render(s, opts())->at(32, 32), Vec3(0)); // facing the camera: f = 0
    m.fresnelStrength = -1.0f;
    checkRgb(render(s, opts())->at(32, 32), Vec3(1));
    m.fresnelStrength = 1.0f;
    s.items[0].transform = Mat4::rotateAxis(Vec3(0, 1, 0), 60.0f * kDegToRad); // |N.V| = 0.5
    checkRgb(render(s, opts())->at(32, 32), Vec3(0.5f), 4e-3f);
    m.fresnelStrength = 0.5f; // lerp(1, 0.5, 0.5)
    checkRgb(render(s, opts())->at(32, 32), Vec3(0.75f), 4e-3f);
}

TEST_CASE("REQ-FX-011: depth fade") {
    Scene s;
    s.items.push_back(quadItem(Vec3(0, 0, 0), 1.0f, SceneBlend::Opaque, Vec4(0, 0, 0, 1), "wall"));
    s.items.push_back(quadItem(Vec3(0, 0, 0.05f), 0.5f, SceneBlend::Additive, Vec4(1), "glow"));
    s.items[1].material.depthFade = 0.1f;
    checkRgb(render(s, opts())->at(32, 32), Vec3(0.5f), 4e-3f);
    s.items[1].material.depthFade = 0.04f;
    checkRgb(render(s, opts())->at(32, 32), Vec3(1.0f));
    s.items[1].material.depthFade = 0.0f;
    checkRgb(render(s, opts())->at(32, 32), Vec3(1.0f));
}

TEST_CASE("REQ-FX-012: refraction") {
    auto stripes = std::make_shared<Image>(32, 1);
    for (int x = 0; x < 32; ++x) stripes->set(x, 0, (x % 2) ? Vec4(1, 1, 1, 1) : Vec4(0, 0, 0, 1));
    Scene base;
    base.items.push_back(quadItem(Vec3(0), 1.0f, SceneBlend::Opaque, Vec4(1), "bg"));
    base.items[0].material.texture = stripes;
    auto ref = render(base, opts());
    Scene s = base;
    s.items.push_back(spriteItem({Vec3(0, 0, 0.5f)}, 0.5f, SceneBlend::Additive, Vec4(0, 0, 0, 1)));
    CHECK(render(s, opts())->data == ref->data); // adds black, no refraction
    s.items[1].material.refraction = 0.5f;
    auto img = render(s, opts());
    double diff = 0;
    for (size_t i = 0; i < img->data.size(); ++i) diff += std::abs(img->data[i] - ref->data[i]);
    CHECK(diff > 20.0);
    // Far outside the sprite nothing changes.
    checkRgb(img->at(2, 2), ref->at(2, 2).xyz());
}

TEST_CASE("REQ-FX-013: exposure, bloom and tone mapping") {
    Scene s;
    s.items.push_back(quadItem(Vec3(0), 0.5f, SceneBlend::Opaque, Vec4(0.25f, 0.25f, 0.25f, 1)));
    SceneRenderOptions o = opts();
    o.applyPost = true;
    s.post.exposure = 1.0f;
    checkRgb(render(s, o)->at(32, 32), Vec3(0.5f));
    s.post.exposure = 0.0f;
    o.exposure = 1.0f; // viewer exposure: same result
    checkRgb(render(s, o)->at(32, 32), Vec3(0.5f));
    s.post.exposure = 1.0f; // they add up
    checkRgb(render(s, o)->at(32, 32), Vec3(1.0f));
    o.applyPost = false; // viewer exposure still applies, post exposure does not
    checkRgb(render(s, o)->at(32, 32), Vec3(0.5f));
    o.exposure = 0;
    o.applyPost = true;
    s.post.exposure = 0;

    s.items[0].material.tint = Vec4(1, 1, 1, 1);
    s.post.tonemap = ScenePost::Tonemap::Aces;
    checkRgb(render(s, o)->at(32, 32), Vec3(0.80377f), 1e-3f);
    checkRgb(render(s, o)->at(2, 2), Vec3(0.0f), 1e-3f);
    s.post.tonemap = ScenePost::Tonemap::Reinhard;
    checkRgb(render(s, o)->at(32, 32), Vec3(0.5f), 1e-3f);

    SUBCASE("bloom adds intensity x the energy above the threshold") {
        Scene b;
        b.items.push_back(quadItem(Vec3(0), 0.05f, SceneBlend::Opaque, Vec4(10, 6, 2, 1)));
        SceneRenderOptions ob = opts(128);
        ob.applyPost = true;
        auto plain = render(b, ob);
        double expected = 0;
        for (size_t i = 0; i < plain->pixelCount(); ++i) {
            const Vec4 c = plain->at((int)(i % 128), (int)(i / 128));
            const float L = luminance(c);
            if (L > 1.0f) expected += (double)(c.x + c.y + c.z) * (L - 1.0f) / L;
        }
        REQUIRE(expected > 1.0);
        b.post.bloomIntensity = 0.5f;
        b.post.bloomThreshold = 1.0f;
        b.post.bloomRadius = 0.03f;
        auto bloomed = render(b, ob);
        const double added = sumRgb(*bloomed) - sumRgb(*plain);
        CHECK(added == doctest::Approx(0.5 * expected).epsilon(0.03));
        // Below the threshold nothing changes.
        Scene d = b;
        d.items[0].material.tint = Vec4(0.5f, 0.5f, 0.5f, 1);
        Scene dn = d;
        dn.post.bloomIntensity = 0;
        CHECK(render(d, ob)->data == render(dn, ob)->data);
    }
}

TEST_CASE("REQ-FX-014: background gradient and transparent output") {
    Scene s;
    s.environment.backgroundGradient = true;
    s.environment.backgroundTop = Vec4(1, 0, 0, 1);
    s.environment.background = Vec4(0, 0, 1, 1);
    SceneRenderOptions o = opts();
    o.overrideBackground = false;
    auto img = render(s, o);
    const float t0 = 0.5f / 64, t1 = 63.5f / 64;
    checkRgb(img->at(10, 0), {1 - t0, 0, t0});
    checkRgb(img->at(10, 63), {1 - t1, 0, t1});
    Scene a;
    a.items.push_back(quadItem(Vec3(0), 0.5f, SceneBlend::Additive, Vec4(0.6f, 0.4f, 0.2f, 0.5f)));
    auto t = render(a, opts(64, Vec4(0, 0, 0, 0)));
    CHECK(t->at(2, 2).w == 0.0f);
    const Vec4 c = t->at(32, 32);
    CHECK(c.w == doctest::Approx(0.5f));
    checkRgb(Vec4(c.x * c.w, c.y * c.w, c.z * c.w, 1), {0.3f, 0.2f, 0.1f});
}

namespace {
Scene perfScene(int sprites) {
    Scene s;
    s.hasEnvironment = true;
    s.environment.ground = true;
    s.post.bloomIntensity = 0.6f;
    s.post.tonemap = ScenePost::Tonemap::Aces;
    SceneLight l;
    l.type = SceneLight::Type::Point;
    l.position = Vec3(0, 1, 0);
    l.intensity = 4;
    s.lights.push_back(l);
    SceneItem sp;
    sp.name = "sparks";
    sp.kind = SceneItemKind::Sprites;
    auto g = std::make_shared<Geometry>();
    Attribute& ps = g->points.addFloat("pscale");
    Attribute& cd = g->points.addFloat("Cd", 3);
    for (int i = 0; i < sprites; ++i) {
        const float a = i * 2.39996f, r = 0.02f * std::sqrt((float)i);
        const int p = g->addPoint(Vec3(r * std::cos(a), 1.0f + 0.3f * std::sin(i * 0.37f), r * std::sin(a)));
        ps.setFloat((size_t)p, 0.03f + 0.02f * (i % 7) / 7.0f);
        cd.setVec3((size_t)p, Vec3(1, 0.5f + 0.5f * (i % 3) / 3.0f, 0.2f));
    }
    sp.geometry = g;
    sp.material.blend = SceneBlend::Additive;
    sp.material.emissive = 3;
    s.items.push_back(sp);
    SceneItem smoke = sp;
    smoke.name = "smoke";
    smoke.material.blend = SceneBlend::Alpha;
    smoke.material.tint = Vec4(0.3f, 0.3f, 0.3f, 0.3f);
    smoke.sizeScale = 4;
    auto g2 = std::make_shared<Geometry>();
    Attribute& ps2 = g2->points.addFloat("pscale", 1, 0.1f);
    for (int i = 0; i < 60; ++i) ps2.setFloat((size_t)g2->addPoint(Vec3(std::sin(i * 1.3f), 1.0f + 0.02f * i, std::cos(i * 0.7f))), 0.1f);
    smoke.geometry = g2;
    s.items.push_back(smoke);
    SceneItem ring = quadItem(Vec3(0, 1, 0), 1.5f, SceneBlend::Additive, Vec4(0.2f, 0.4f, 1, 0.5f), "ring");
    ring.material.erosionTexture = std::make_shared<Image>(64, 64, Vec4(0.7f));
    ring.material.erosionThreshold = 0.3f;
    ring.material.depthFade = 0.2f;
    s.items.push_back(ring);
    s.camera.valid = true;
    s.camera.target = Vec3(0, 1, 0);
    s.camera.distance = 4;
    return s;
}
} // namespace

TEST_CASE("REQ-FX-015: determinism and performance") {
    const Scene s = perfScene(5000);
    SceneRenderOptions o;
    o.width = o.height = 512;
    o.supersample = 1;
    SceneRenderStats st;
    o.stats = &st;
    renderSceneCpu(s, o); // warm up (mip cache, thread pool)
    const auto t0 = std::chrono::steady_clock::now();
    auto a = renderSceneCpu(s, o);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    std::printf("[REQ-FX-015] 512^2, 5000 sprites + ground + ring + 60 smoke, ss1: %.1f ms (setup %.1f, opaque %.1f, translucent %.1f, post %.1f; %zu prims, %zu fragments)\n",
                ms, st.setupMs, st.opaqueMs, st.translucentMs, st.postMs, st.primitives, st.fragments);
    CHECK(st.sprites == 5060);
    CHECK(st.totalMs > 0);
    CHECK(ms < 2500.0); // spec target: well under 1 s in Release; loose guard for slow CI machines
    o.supersample = 2;
    const auto t1 = std::chrono::steady_clock::now();
    renderSceneCpu(s, o);
    std::printf("[REQ-FX-015] same at ss2: %.1f ms\n", std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t1).count());
    o.supersample = 1;
    setParallelThreadLimit(1);
    auto b = renderSceneCpu(s, o);
    setParallelThreadLimit(0);
    CHECK(a->data == b->data);
    CHECK(renderSceneCpu(s, o)->data == a->data);
}

TEST_CASE("REQ-FX-016: texture LOD and render bounds") {
    auto checker = std::make_shared<Image>(64, 64);
    for (int y = 0; y < 64; ++y)
        for (int x = 0; x < 64; ++x) checker->set(x, y, ((x + y) & 1) ? Vec4(1) : Vec4(0, 0, 0, 1));
    Scene s;
    s.items.push_back(quadItem(Vec3(0), 1.0f, SceneBlend::Opaque, Vec4(1)));
    s.items[0].material.texture = checker;
    auto big = render(s, opts());
    const float a = big->at(10, 10).x, b = big->at(11, 10).x;
    CHECK(std::abs(a - b) > 0.8f);
    s.items[0].geometry = quadZ(Vec3(0), 0.0625f); // 4 px wide
    auto small = render(s, opts());
    CHECK(small->at(32, 32).x == doctest::Approx(0.5f).epsilon(0.1));
    CHECK(small->at(31, 31).x == doctest::Approx(0.5f).epsilon(0.1));

    Scene sp;
    sp.items.push_back(spriteItem({Vec3(1, 2, 3)}, 0.5f, SceneBlend::Alpha, Vec4(1)));
    BBox bb = sceneRenderBounds(sp);
    REQUIRE(bb.valid());
    CHECK(bb.min.x == doctest::Approx(0.5f));
    CHECK(bb.max.y == doctest::Approx(2.5f));
    sp.items[0].aspect = 2.0f;
    CHECK(sceneRenderBounds(sp).max.y == doctest::Approx(3.0f));
    sp.items[0].transform = Mat4::translate(Vec3(10, 0, 0));
    CHECK(sceneRenderBounds(sp).min.x == doctest::Approx(10.0f));
    CHECK(!sceneRenderBounds(Scene()).valid());
}

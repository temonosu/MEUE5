// Decal rendering on the CPU (docs/spec/24-decals.md §4): REQ-DECAL-011..015.
// Front orthographic camera (yaw 0, pitch 0, height 2 m) on a 64 x 64 image: world x maps to pixel
// 32 + 32 x and world y to pixel 32 - 32 y. Receivers are quads facing +Z; decals face +Z (u = +X,
// v = -Y, i.e. image down = screen down) and project along -Z.
#include "test_util.h"
#include "core/parallel.h"
#include "core/scene.h"
#include "render/render.h"

#include <cmath>

using namespace vfxtest;

namespace {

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

SceneItem receiver(float z = 0, bool lit = true, Vec4 tint = Vec4(1), SceneBlend blend = SceneBlend::Opaque, float half = 0.9f) {
    SceneItem it;
    it.name = "recv";
    it.kind = SceneItemKind::Mesh;
    it.geometry = quadZ(Vec3(0, 0, z), half);
    it.material.blend = blend;
    it.material.lit = lit;
    it.material.tint = tint;
    return it;
}

// Decal facing +Z at `pos` (the same transform fx.decal builds for normal = +Z, rotation 0).
SceneItem decal(Vec3 pos, float size = 1, float depth = 1, ImagePtr tex = nullptr, Vec4 tint = Vec4(1), const char* name = "d") {
    SceneItem it;
    it.name = name;
    it.layerType = "decal";
    it.kind = SceneItemKind::Decal;
    Mat4 basis;
    const Vec3 X(1, 0, 0), N(0, 0, 1), Z(0, -1, 0);
    basis.m[0] = X.x; basis.m[1] = X.y; basis.m[2] = X.z;
    basis.m[4] = N.x; basis.m[5] = N.y; basis.m[6] = N.z;
    basis.m[8] = Z.x; basis.m[9] = Z.y; basis.m[10] = Z.z;
    it.transform = Mat4::translate(pos) * basis * Mat4::scale(Vec3(size, depth, size));
    it.material.texture = tex;
    it.material.tint = tint;
    it.material.blend = SceneBlend::Alpha;
    it.material.lit = true;
    return it;
}

Camera frontOrtho() {
    Camera c;
    c.yaw = 0;
    c.pitch = 0;
    c.distance = 5;
    c.ortho = true;
    c.orthoHeight = 2;
    return c;
}

SceneRenderOptions opts(int size = 64) {
    SceneRenderOptions o;
    o.width = o.height = size;
    o.camera = frontOrtho();
    o.autoFrame = false;
    o.applyPost = false;
    o.overrideBackground = true;
    o.background = Vec4(0, 0, 0, 1);
    return o;
}

Scene baseScene(Vec3 ambient = Vec3(0.5f)) {
    Scene s;
    s.environment.ground = false;
    s.environment.ambient = ambient;
    return s;
}

std::shared_ptr<Image> render(const Scene& s, const SceneRenderOptions& o = opts()) { return renderSceneCpu(s, o); }
ImagePtr solid(int w, int h, Vec4 c) { return std::make_shared<Image>(w, h, c); }

void checkRgbImpl(Vec4 got, Vec3 want, float eps = 2e-3f) {
    CAPTURE(got.x);
    CAPTURE(got.y);
    CAPTURE(got.z);
    CAPTURE(want.x);
    CAPTURE(want.y);
    CAPTURE(want.z);
    CHECK(std::abs(got.x - want.x) <= eps);
    CHECK(std::abs(got.y - want.y) <= eps);
    CHECK(std::abs(got.z - want.z) <= eps);
}

#define checkRgb(...)                \
    do {                             \
        INFO("line " << __LINE__);   \
        checkRgbImpl(__VA_ARGS__);   \
    } while (0)

bool bitEqual(const Image& a, const Image& b) { return a.width == b.width && a.height == b.height && a.data == b.data; }

float maxDiff(const Image& a, const Image& b) {
    float m = 0;
    for (size_t i = 0; i < a.data.size(); ++i) m = std::max(m, std::abs(a.data[i] - b.data[i]));
    return m;
}

int countAbove(const Image& img, int channel, float t) {
    int n = 0;
    for (size_t i = 0; i < img.pixelCount(); ++i) n += img.data[i * 4 + (size_t)channel] > t ? 1 : 0;
    return n;
}

} // namespace

TEST_CASE("REQ-DECAL-011: projection onto opaque receivers") {
    const ImagePtr red = solid(4, 4, Vec4(1, 0, 0, 1));
    Scene plain = baseScene();
    plain.items.push_back(receiver());
    auto ref = render(plain);

    SUBCASE("colour inside, untouched outside") {
        Scene s = plain;
        s.items.push_back(decal(Vec3(0), 1, 1, red));
        auto img = render(s);
        checkRgb(img->at(32, 32), {0.5f, 0, 0});
        checkRgb(img->at(20, 44), {0.5f, 0, 0});
        CHECK(img->at(32, 32).w == 1.0f);
        for (auto [x, y] : {std::pair{5, 5}, {10, 32}, {58, 58}, {32, 12}, {1, 1}}) {
            CAPTURE(x);
            CAPTURE(y);
            CHECK(img->at(x, y).x == ref->at(x, y).x);
            CHECK(img->at(x, y).y == ref->at(x, y).y);
            CHECK(img->at(x, y).z == ref->at(x, y).z);
        }
    }
    SUBCASE("opacity 0.5 gives the midpoint") {
        Scene s = plain;
        s.items.push_back(decal(Vec3(0), 1, 1, red, Vec4(1, 1, 1, 0.5f)));
        checkRgb(render(s)->at(32, 32), {0.5f, 0.25f, 0.25f});
    }
    SUBCASE("depth: outside the box unchanged, UE depth fade inside") {
        Scene out = baseScene();
        out.items.push_back(receiver(0.6f));
        Scene outD = out;
        outD.items.push_back(decal(Vec3(0), 1, 1, red));
        CHECK(bitEqual(*render(out), *render(outD)));
        // Receiver at z = -0.45: box q.y = -0.45, projection depth z = 0.95 -> fade 4 - 4 * 0.9 = 0.4.
        Scene far = baseScene();
        far.items.push_back(receiver(-0.45f));
        far.items.push_back(decal(Vec3(0), 1, 1, red));
        checkRgb(render(far)->at(32, 32), {0.5f, 0.3f, 0.3f});
        // z = 0.9 -> fade 0.8.
        Scene mid = baseScene();
        mid.items.push_back(receiver(-0.4f));
        mid.items.push_back(decal(Vec3(0), 1, 1, red));
        checkRgb(render(mid)->at(32, 32), {0.5f, 0.1f, 0.1f});
    }
    SUBCASE("uv orientation: u along +X (image left = -U), v = image down (top rows = -V)") {
        auto left = std::make_shared<Image>(8, 8, Vec4(0, 1, 0, 1));
        auto top = std::make_shared<Image>(8, 8, Vec4(0, 1, 0, 1));
        for (int y = 0; y < 8; ++y)
            for (int x = 0; x < 4; ++x) {
                left->set(x, y, Vec4(1, 0, 0, 1));
                top->set(y, x, Vec4(1, 0, 0, 1));
            }
        Scene a = plain;
        a.items.push_back(decal(Vec3(0), 1, 1, left));
        auto ia = render(a);
        checkRgb(ia->at(20, 32), {0.5f, 0, 0});
        checkRgb(ia->at(44, 32), {0, 0.5f, 0});
        Scene b = plain;
        b.items.push_back(decal(Vec3(0), 1, 1, top));
        auto ib = render(b);
        checkRgb(ib->at(32, 20), {0.5f, 0, 0});
        checkRgb(ib->at(32, 44), {0, 0.5f, 0});
    }
    SUBCASE("translucent items and the background are never affected") {
        Scene s = baseScene();
        s.items.push_back(receiver(0, false, Vec4(0.2f, 0.4f, 0.6f, 0.5f), SceneBlend::Additive));
        Scene d = s;
        SceneItem dc = decal(Vec3(0), 1.5f, 1, red);
        dc.material.emissive = 3;
        d.items.push_back(dc);
        CHECK(bitEqual(*render(s), *render(d)));
    }
    SUBCASE("unlit opaque receiver: emissive only") {
        Scene s = baseScene();
        SceneItem r = receiver(0, false);
        r.material.emissive = 1;
        s.items.push_back(r);
        SceneItem dc = decal(Vec3(0), 1, 1, red);
        dc.material.emissionColor = Vec3(1, 0.5f, 0);
        dc.material.emissive = 2;
        s.items.push_back(dc);
        checkRgb(render(s)->at(32, 32), {3, 2, 1});
    }
}

TEST_CASE("REQ-DECAL-012: normal blending and relight") {
    Scene plain = baseScene(Vec3(0));
    plain.items.push_back(receiver());
    SceneLight l;
    l.type = SceneLight::Type::Directional;
    l.direction = normalize(Vec3(0, 1, -1)); // comes from -Y (= +V of the decal) and the front
    plain.lights.push_back(l);
    auto withNormal = [&](Vec4 nrm, float strength, float alpha = 1) {
        Scene s = plain;
        SceneItem d = decal(Vec3(0), 1, 1, nullptr, Vec4(1, 1, 1, alpha));
        d.material.texture = solid(4, 4, Vec4(1, 1, 1, 1));
        d.decal.normal = solid(4, 4, nrm);
        d.decal.normalStrength = strength;
        s.items.push_back(d);
        return render(s);
    };
    Scene noMap = plain;
    noMap.items.push_back(decal(Vec3(0), 1, 1, solid(4, 4, Vec4(1, 1, 1, 1))));
    auto flatRef = render(noMap);
    SUBCASE("flat normal map = no normal map") {
        CHECK(maxDiff(*withNormal(Vec4(0.5f, 0.5f, 1, 1), 1), *flatRef) <= 1e-5f);
        CHECK(maxDiff(*withNormal(Vec4(0.9f, 0.8f, 0.7f, 1), 0), *flatRef) <= 1e-5f); // strength 0 = flat
    }
    SUBCASE("a map tilted toward +V turns the surface toward a light from +V") {
        auto tilted = withNormal(Vec4(0.5f, 0.75f, 1, 1), 1);
        const float flat = flatRef->at(32, 32).x, lit = tilted->at(32, 32).x;
        CHECK(flat == doctest::Approx(std::sqrt(0.5f)).epsilon(1e-3));
        // nd = normalize(0.5 V + Z) = normalize(0, -0.5, 1); L = (0, -1, 1) / sqrt 2.
        CHECK(lit == doctest::Approx(1.5f / (std::sqrt(1.25f) * std::sqrt(2.0f))).epsilon(1e-3));
        CHECK(lit > flat);
        auto away = withNormal(Vec4(0.5f, 0.25f, 1, 1), 1);
        CHECK(away->at(32, 32).x < flat);
    }
    SUBCASE("two decals: unnormalised lerp of the normals, normalised once") {
        Scene s = plain;
        SceneItem a = decal(Vec3(0), 1, 1, nullptr, Vec4(1, 1, 1, 0.6f), "a");
        a.decal.affectColor = false;
        a.decal.normal = solid(4, 4, Vec4(0.75f, 0.5f, 1, 1));
        SceneItem b = decal(Vec3(0), 1, 1, nullptr, Vec4(1, 1, 1, 0.5f), "b");
        b.decal.affectColor = false;
        b.decal.normal = solid(4, 4, Vec4(0.5f, 0.25f, 1, 1));
        a.material.texture = b.material.texture = solid(4, 4, Vec4(1));
        s.items.push_back(a);
        s.items.push_back(b);
        const Vec3 n(0, 0, 1), U(1, 0, 0), V(0, -1, 0);
        const Vec3 ndA = normalize(U * 0.5f + n), ndB = normalize(V * -0.5f + n);
        const Vec3 rgb = ndB * 0.5f + ndA * (0.6f * 0.5f);
        const float w = 0.4f * 0.5f;
        const Vec3 n2 = normalize(n * w + rgb);
        const float want = std::max(0.0f, dot(n2, normalize(Vec3(0, -1, 1))));
        CHECK(render(s)->at(32, 32).x == doctest::Approx(want).epsilon(1e-3));
    }
}

TEST_CASE("REQ-DECAL-013: emissive and erosion") {
    Scene black = baseScene();
    black.items.push_back(receiver(0, false, Vec4(0, 0, 0, 1)));
    auto glowDecal = [](float glow) {
        SceneItem d = decal(Vec3(0), 1, 1);
        d.material.emissionColor = Vec3(1, 0.5f, 0.25f);
        d.material.emissive = glow;
        return d;
    };
    SUBCASE("glow on an unlit black receiver, multiplied by the emissive texture") {
        Scene s = black;
        s.items.push_back(glowDecal(3));
        checkRgb(render(s)->at(32, 32), {3, 1.5f, 0.75f});
        Scene e = black;
        SceneItem d = glowDecal(3);
        d.decal.emissive = solid(4, 4, Vec4(0.5f, 1, 0.2f, 1));
        e.items.push_back(d);
        checkRgb(render(e)->at(32, 32), {1.5f, 1.5f, 0.15f});
    }
    SUBCASE("grow: the lit area increases as the threshold falls") {
        auto growth = std::make_shared<Image>(64, 64);
        for (int y = 0; y < 64; ++y)
            for (int x = 0; x < 64; ++x) {
                const float r = std::sqrt(std::pow((x + 0.5f) / 64 - 0.5f, 2.0f) + std::pow((y + 0.5f) / 64 - 0.5f, 2.0f));
                const float g = std::max(0.0f, 1.0f - 2.0f * r);
                growth->set(x, y, Vec4(g, g, g, 1));
            }
        int last = -1;
        for (float ramp : {0.2f, 0.5f, 0.8f}) {
            Scene s = black;
            SceneItem d = glowDecal(2);
            d.material.erosionTexture = growth;
            d.material.erosionThreshold = 1.0f - ramp;
            d.material.erosionSoftness = 0;
            d.decal.grow = true;
            s.items.push_back(d);
            const int lit = countAbove(*render(s), 0, 0.5f);
            CAPTURE(ramp);
            CAPTURE(lit);
            CHECK(lit > last);
            last = lit;
        }
        CHECK(last > 0);
    }
    SUBCASE("edge band adds edge_color at the front") {
        Scene s = black;
        SceneItem d = glowDecal(0);
        d.material.erosionTexture = solid(4, 4, Vec4(0.35f, 0.35f, 0.35f, 1));
        d.material.erosionThreshold = 0.3f;
        d.material.erosionSoftness = 0;
        d.material.edgeWidth = 0.2f;
        d.material.edgeColor = Vec4(0, 4, 0, 1);
        s.items.push_back(d);
        checkRgb(render(s)->at(32, 32), {0, 3, 0});
    }
}

TEST_CASE("REQ-DECAL-014: drawing order") {
    Scene plain = baseScene(Vec3(1));
    plain.items.push_back(receiver());
    SceneItem red = decal(Vec3(0), 1, 1, solid(4, 4, Vec4(1, 0, 0, 1)), Vec4(1), "red");
    SceneItem blue = decal(Vec3(0), 1, 1, solid(4, 4, Vec4(0, 0, 1, 1)), Vec4(1), "blue");
    SUBCASE("higher sort_priority wins, equal priority: the later item") {
        Scene s = plain;
        red.sortPriority = 1;
        s.items.push_back(red);
        s.items.push_back(blue);
        checkRgb(render(s)->at(32, 32), {1, 0, 0});
        s.items[1].sortPriority = 0;
        s.items[2].sortPriority = 2;
        checkRgb(render(s)->at(32, 32), {0, 0, 1});
        s.items[1].sortPriority = s.items[2].sortPriority = 0;
        checkRgb(render(s)->at(32, 32), {0, 0, 1});
        std::swap(s.items[1], s.items[2]);
        checkRgb(render(s)->at(32, 32), {1, 0, 0});
    }
    SUBCASE("translucent layers draw over decals") {
        Scene s = plain;
        s.items.push_back(red);
        SceneItem glass = receiver(0.2f, false, Vec4(0, 1, 0, 1), SceneBlend::Alpha, 0.3f);
        glass.material.emissive = 1;
        s.items.push_back(glass);
        checkRgb(render(s)->at(32, 32), {0, 1, 0});
        checkRgb(render(s)->at(20, 20), {1, 0, 0}); // decal outside the glass
    }
}

TEST_CASE("REQ-DECAL-015: invariance, determinism and bounds") {
    Scene plain = baseScene();
    plain.items.push_back(receiver());
    SUBCASE("an invisible decal changes nothing") {
        Scene s = plain;
        s.items.push_back(decal(Vec3(0), 1, 1, solid(4, 4, Vec4(1, 0, 0, 1)), Vec4(1, 1, 1, 0)));
        CHECK(bitEqual(*render(plain), *render(s)));
    }
    SUBCASE("thread count invariant") {
        Scene s = plain;
        SceneLight pl;
        pl.type = SceneLight::Type::Point;
        pl.position = Vec3(0.3f, 0.2f, 0.8f);
        s.lights.push_back(pl);
        auto noise = std::make_shared<Image>(32, 32);
        for (int y = 0; y < 32; ++y)
            for (int x = 0; x < 32; ++x) {
                const float v = 0.5f + 0.5f * std::sin((float)x * 0.7f) * std::cos((float)y * 0.45f);
                noise->set(x, y, Vec4(v, 1 - v, 0.5f * v + 0.25f, v));
            }
        SceneItem a = decal(Vec3(0.1f, 0, 0), 1.2f, 1, noise);
        a.decal.normal = noise;
        a.material.erosionTexture = noise;
        a.material.erosionThreshold = 0.3f;
        a.material.edgeWidth = 0.1f;
        a.material.edgeColor = Vec4(2, 1, 0, 1);
        SceneItem b = decal(Vec3(-0.2f, 0.1f, 0), 0.8f, 0.5f, nullptr, Vec4(0.2f, 0.3f, 1, 0.7f));
        b.material.emissive = 1;
        s.items.push_back(a);
        s.items.push_back(b);
        SceneRenderOptions o = opts(96);
        o.supersample = 2;
        setParallelThreadLimit(1);
        auto one = render(s, o);
        setParallelThreadLimit(0);
        auto many = render(s, o);
        CHECK(bitEqual(*one, *many));
    }
    SUBCASE("bounds contain the footprint") {
        Scene s;
        s.items.push_back(decal(Vec3(3, 1, 0), 2, 0.5f));
        const BBox b = sceneRenderBounds(s);
        REQUIRE(b.valid());
        CHECK(b.min.x == doctest::Approx(2.0f));
        CHECK(b.max.x == doctest::Approx(4.0f));
        CHECK(b.min.y == doctest::Approx(0.0f));
        CHECK(b.max.y == doctest::Approx(2.0f));
    }
}

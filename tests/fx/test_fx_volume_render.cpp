// fx.volume in the CPU scene renderer (docs/spec/26-fx-volume.md §4): REQ-FXVOL-010..019 and the CPU part of 022.
// Most scenes use a front orthographic camera (yaw 0, pitch 0, rays along -Z) on a 64 x 64 image, constant-density
// boxes and emission-only shading so the expected pixels follow from Beer-Lambert in closed form. Lc / Tc of a pixel
// are measured with an unlit opaque wall behind everything: black gives Lc, white gives Lc + Tc.
#include "test_util.h"
#include "core/parallel.h"
#include "core/scene.h"
#include "render/render.h"
#include "render/volume_march.h"

#include <chrono>
#include <cmath>
#include <cstring>
#include <functional>
#include <set>
#include <tuple>

using namespace vfxtest;

namespace {

constexpr int kN = 64;

std::shared_ptr<Volume> constBox(float value, Vec3 bmin = Vec3(-1), Vec3 bmax = Vec3(1), int n = 8) {
    auto v = std::make_shared<Volume>(n, n, n, 1, bmin, bmax);
    std::fill(v->data.begin(), v->data.end(), value);
    return v;
}

// Smooth, lumpy blob in [-1, 1]^3 (deterministic).
std::shared_ptr<Volume> blob(int n = 32, Vec3 offset = Vec3(0)) {
    auto v = std::make_shared<Volume>(n, n, n, 1, Vec3(-1) + offset, Vec3(1) + offset);
    for (int z = 0; z < n; ++z)
        for (int y = 0; y < n; ++y)
            for (int x = 0; x < n; ++x) {
                const Vec3 p = v->cellCenter(x, y, z) - offset;
                const float r = length(p - Vec3(0.15f, 0.1f, 0)) / 0.8f;
                float d = std::max(0.0f, 1.0f - r * r);
                d *= 0.65f + 0.35f * std::sin(p.x * 7.0f + p.y * 5.0f) * std::cos(p.z * 6.0f - p.y * 3.0f);
                v->data[v->index(x, y, z)] = std::max(0.0f, d) * 1.5f;
            }
    return v;
}

struct VolSpec {
    VolumePtr density, temperature, flame;
    Mat4 transform = Mat4::identity();
    float sigma = 1.0f;
    Vec3 albedo{0, 0, 0};
    float ambientScale = 0.0f;
    int steps = 96;
};

SceneItem volItem(const VolSpec& s, const char* name = "vol") {
    SceneItem it;
    it.name = name;
    it.layerType = "volume";
    it.kind = SceneItemKind::Volume;
    it.transform = s.transform;
    it.material.blend = SceneBlend::Premultiplied;
    auto v = std::make_shared<SceneVolume>();
    v->density = s.density;
    v->temperature = s.temperature;
    v->flame = s.flame;
    v->shading.densityScale = s.sigma;
    v->shading.albedo = s.albedo;
    v->shading.ambientScale = s.ambientScale;
    v->shading.steps = s.steps;
    it.volume = v;
    return it;
}
SceneVolume& mutableVolume(SceneItem& it) { return const_cast<SceneVolume&>(*it.volume); }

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
SceneItem wall(float z, Vec4 tint, float half = 10, const char* name = "wall") {
    SceneItem it;
    it.name = name;
    it.kind = SceneItemKind::Mesh;
    it.geometry = quadZ(Vec3(0, 0, z), half);
    it.material.blend = SceneBlend::Opaque;
    it.material.lit = false;
    it.material.tint = tint;
    return it;
}
SceneItem card(float z, Vec3 color, float alpha, SceneBlend blend, float half = 10, const char* name = "card") {
    SceneItem it;
    it.name = name;
    it.kind = SceneItemKind::Mesh;
    it.geometry = quadZ(Vec3(0, 0, z), half);
    it.material.blend = blend;
    it.material.lit = false;
    it.material.tint = Vec4(color, alpha);
    return it;
}

Scene baseScene() {
    Scene s;
    s.environment.background = Vec4(0, 0, 0, 0);
    s.environment.ambient = Vec3(0);
    s.environment.ground = false;
    s.environment.volumeBehindTranslucency = false; // per_pixel unless a test says otherwise
    return s;
}
Camera frontOrtho(float height = 4) {
    Camera c;
    c.yaw = 0;
    c.pitch = 0;
    c.distance = 6;
    c.ortho = true;
    c.orthoHeight = height;
    return c;
}
SceneRenderOptions opts(Camera cam = frontOrtho(), int size = kN) {
    SceneRenderOptions o;
    o.width = o.height = size;
    o.camera = cam;
    o.autoFrame = false;
    o.applyPost = false;
    return o;
}
std::shared_ptr<Image> render(const Scene& s, const SceneRenderOptions& o = opts()) { return renderSceneCpu(s, o); }

bool sameBits(const Image& a, const Image& b) {
    return a.width == b.width && a.height == b.height && a.data.size() == b.data.size() &&
           std::memcmp(a.data.data(), b.data.data(), a.data.size() * sizeof(float)) == 0;
}
double mad(const Image& a, const Image& b, double* maxAbs = nullptr) {
    double s = 0, m = 0;
    for (size_t i = 0; i < a.data.size(); ++i) {
        const double e = std::abs((double)a.data[i] - b.data[i]);
        s += e;
        m = std::max(m, e);
    }
    if (maxAbs) *maxAbs = m;
    return s / (double)a.data.size();
}
float lum(Vec4 c) { return 0.2126f * c.x + 0.7152f * c.y + 0.0722f * c.z; }

// Lc and Tc (red channel) of every pixel: the scene over an unlit black wall, then a white wall, at z = -5.
struct LT {
    std::shared_ptr<Image> black, white;
    float L(int x, int y) const { return black->at(x, y).x; }
    Vec3 Lrgb(int x, int y) const { const Vec4 c = black->at(x, y); return {c.x, c.y, c.z}; }
    float T(int x, int y) const { return white->at(x, y).x - black->at(x, y).x; }
};
LT measure(Scene s, const SceneRenderOptions& o = opts(), float z = -5, float half = 10) {
    LT r;
    s.items.push_back(wall(z, Vec4(0, 0, 0, 1), half));
    r.black = render(s, o);
    s.items.back() = wall(z, Vec4(1, 1, 1, 1), half);
    r.white = render(s, o);
    return r;
}

// Constant temperature and a constant white emission ramp: emission per metre = emission_scale x density_scale.
void constantEmission(SceneItem& it, float temperature, Vec3 color = Vec3(1)) {
    SceneVolume& v = mutableVolume(it);
    v.temperature = constBox(temperature, v.density->bmin, v.density->bmax);
    v.shading.emissionRamp = Ramp::colorKeys({{0.0f, Vec4(color, 1)}, {1.0f, Vec4(color, 1)}});
    v.shading.emissionScale = 1.0f;
}

// Beer-Lambert emission of a constant slab: e (1 - exp(-sigma l)) / sigma. The marcher integrates emission with the
// transmittance at the start of each step (as img.rendervolume), so it is within ~sigma ds / 2 of this.
double slabEmission(double e, double sigma, double l) { return e * (1.0 - std::exp(-sigma * l)) / sigma; }

} // namespace

TEST_CASE("REQ-FXVOL-010: shading identical to img.rendervolume") {
    const auto den = blob(32);
    const auto temp = blob(24, Vec3(0.05f, -0.05f, 0));
    VolumeRenderOptions ro;
    ro.width = ro.height = 72;
    ro.camera.target = Vec3(0, 0.05f, 0);
    ro.camera.yaw = 30;
    ro.camera.pitch = 15;
    ro.camera.distance = 5;
    ro.autoFrame = false;
    ro.densityScale = 6;
    ro.lightDir = Vec3(-0.4f, -0.8f, -0.45f);
    ro.lightColor = Vec3(1, 0.9f, 0.8f);
    ro.ambient = Vec3(0.15f, 0.17f, 0.2f);
    ro.albedo = Vec3(0.9f, 0.9f, 0.95f);
    ro.light2Color = Vec3(0);
    ro.background = Vec4(0, 0, 0, 0);

    auto compareCase = [&](const std::string& name, const std::function<void(VolumeRenderOptions&, SceneVolume&)>& setup, bool withTemp) {
        CAPTURE(name);
        VolumeRenderOptions o = ro;
        Scene s = baseScene();
        s.environment.ambient = ro.ambient;
        SceneLight sun;
        sun.type = SceneLight::Type::Directional;
        sun.direction = ro.lightDir;
        sun.color = ro.lightColor;
        sun.intensity = 1;
        s.lights.push_back(sun);
        VolSpec vs;
        vs.density = den;
        vs.sigma = ro.densityScale;
        vs.albedo = ro.albedo;
        vs.ambientScale = 1;
        SceneItem it = volItem(vs);
        SceneVolume& v = mutableVolume(it);
        if (withTemp) {
            o.temperature = temp.get();
            v.temperature = temp;
        }
        setup(o, v);
        s.items.push_back(it);
        const auto ref = renderVolumeCpu(*den, o);
        SceneRenderOptions so = opts(ro.camera, 72);
        const auto got = render(s, so);
        double mx = 0;
        const double m = mad(*ref, *got, &mx);
        MESSAGE(name << ": MAD " << m << ", max " << mx);
        CHECK(m <= 1e-4);
        CHECK(mx <= 2e-3);
    };
    compareCase("plain", [](VolumeRenderOptions&, SceneVolume&) {}, false);
    compareCase("multi_scatter + anisotropy + shadow_tint", [](VolumeRenderOptions& o, SceneVolume& v) {
        o.multiScatter = v.shading.multiScatter = 0.6f;
        o.anisotropy = v.shading.anisotropy = 0.4f;
        o.shadowTint = v.shading.shadowTint = Vec3(1.4f, 1.0f, 0.7f);
    }, false);
    compareCase("blackbody + fire_light", [](VolumeRenderOptions& o, SceneVolume& v) {
        o.blackbody = v.shading.blackbody = true;
        o.blackbodyKelvin = v.shading.blackbodyKelvin = 1800;
        o.blackbodyIntensity = v.shading.blackbodyIntensity = 2;
        o.fireLight = v.shading.fireLight = 1.5f;
        o.fireLightRadius = v.shading.fireLightRadius = 0.4f;
    }, true);
    compareCase("ramp emission", [](VolumeRenderOptions& o, SceneVolume& v) { o.emissionScale = v.shading.emissionScale = 0.7f; }, true);
    compareCase("sky_ground", [](VolumeRenderOptions& o, SceneVolume& v) {
        o.skyAmbient = v.shading.skyAmbient = true;
        o.groundColor = v.shading.groundColor = Vec3(0.3f, 0.2f, 0.1f);
        o.ambientOcclusion = v.shading.ambientOcclusion = 0.7f;
    }, false);
    compareCase("detail + jitter + adaptive", [](VolumeRenderOptions& o, SceneVolume& v) {
        o.detailAmount = v.shading.detailAmount = 0.5f;
        o.detailScale = v.shading.detailScale = 0.2f;
        o.jitter = v.shading.jitter = true;
        o.jitterSeed = v.shading.jitterSeed = 7;
        o.adaptive = v.shading.adaptive = true;
        o.adaptiveThreshold = v.shading.adaptiveThreshold = 0.03f;
    }, false);
}

TEST_CASE("REQ-FXVOL-011: opaque hold-out") {
    const float sigma = 1.0f, e = 0.8f;
    VolSpec vs;
    vs.density = constBox(1);
    vs.sigma = sigma;
    vs.steps = 1024;
    SceneItem vol = volItem(vs);
    constantEmission(vol, 1.0f);
    mutableVolume(vol).shading.emissionScale = e;
    const int cx = kN / 2, cy = kN / 2;

    SUBCASE("wall inside the box: analytic T and L") {
        for (float zw : {0.6f, 0.0f, -0.7f}) {
            CAPTURE(zw);
            Scene s = baseScene();
            s.items.push_back(vol);
            const LT m = measure(s, opts(), zw, 0.5f); // the wall covers the centre pixels only
            const double l = 1.0 - zw;
            CHECK(m.T(cx, cy) == doctest::Approx(std::exp(-sigma * l)).epsilon(1e-4));
            const double want = slabEmission(e * sigma, sigma, l);
            CHECK(std::abs(m.L(cx, cy) - want) <= 0.01 * want);
        }
        Scene s = baseScene();
        s.items.push_back(vol);
        const LT full = measure(s);
        CHECK(full.T(cx, cy) == doctest::Approx(std::exp(-2.0 * sigma)).epsilon(1e-4));
        CHECK(std::abs(full.L(cx, cy) - slabEmission(e * sigma, sigma, 2.0)) <= 0.01 * slabEmission(e * sigma, sigma, 2.0));
    }
    SUBCASE("a wall in front of the whole box hides it bit-identically") {
        Scene with = baseScene(), without = baseScene();
        with.items.push_back(vol);
        with.items.push_back(wall(1.5f, Vec4(0.2f, 0.4f, 0.6f, 1)));
        without.items.push_back(wall(1.5f, Vec4(0.2f, 0.4f, 0.6f, 1)));
        CHECK(sameBits(*render(with), *render(without)));
    }
    SUBCASE("moving a wall beyond the box exit changes nothing") {
        Scene a = baseScene(), b = baseScene();
        a.items = {vol, wall(-1.5f, Vec4(0.5f, 0.5f, 0.5f, 1))};
        b.items = {vol, wall(-3.0f, Vec4(0.5f, 0.5f, 0.5f, 1))};
        CHECK(sameBits(*render(a), *render(b)));
    }
}

TEST_CASE("REQ-FXVOL-012: transform semantics") {
    SUBCASE("extinction is per local metre: scale keeps the opacity") {
        VolSpec vs;
        vs.density = constBox(1);
        vs.sigma = 0.8f;
        Scene a = baseScene();
        a.items.push_back(volItem(vs));
        vs.transform = Mat4::scale(Vec3(2));
        Scene b = baseScene();
        b.items.push_back(volItem(vs));
        const auto ia = render(a, opts(frontOrtho(4)));
        const auto ib = render(b, opts(frontOrtho(8)));
        CHECK(ia->at(kN / 2, kN / 2).w == doctest::Approx(1.0 - std::exp(-1.6)).epsilon(1e-4));
        CHECK(std::abs(ia->at(kN / 2, kN / 2).w - ib->at(kN / 2, kN / 2).w) <= 1e-5);
    }
    SUBCASE("rotating the volume = rotating the camera the other way") {
        VolSpec vs;
        vs.density = blob(32);
        vs.sigma = 4;
        vs.albedo = Vec3(0.9f);
        vs.ambientScale = 1;
        Scene a = baseScene(), b = baseScene();
        a.environment.ambient = b.environment.ambient = Vec3(0.6f, 0.5f, 0.4f); // isotropic lighting only
        vs.transform = Mat4::trs(Vec3(0), Vec3(0, 90, 0), Vec3(1));
        a.items.push_back(volItem(vs));
        vs.transform = Mat4::identity();
        b.items.push_back(volItem(vs));
        Camera cb = frontOrtho();
        cb.yaw = -90;
        double mx = 0;
        const double m = mad(*render(a), *render(b, opts(cb)), &mx);
        MESSAGE("rotated volume vs rotated camera: MAD " << m << ", max " << mx);
        CHECK(m <= 2e-3);
    }
    SUBCASE("translate moves the image") {
        VolSpec vs;
        vs.density = constBox(1, Vec3(-0.5f), Vec3(0.5f));
        vs.sigma = 3;
        auto centroid = [](const Image& img) {
            double sx = 0, sw = 0;
            for (int y = 0; y < img.height; ++y)
                for (int x = 0; x < img.width; ++x) {
                    sx += img.at(x, y).w * (x + 0.5);
                    sw += img.at(x, y).w;
                }
            return sx / std::max(sw, 1e-9);
        };
        Scene a = baseScene(), b = baseScene();
        a.items.push_back(volItem(vs));
        vs.transform = Mat4::translate(Vec3(0.5f, 0, 0));
        b.items.push_back(volItem(vs));
        const double ca = centroid(*render(a)), cb = centroid(*render(b));
        CHECK(ca == doctest::Approx(kN / 2.0).epsilon(0.01));
        CHECK(cb - ca == doctest::Approx(0.5 * kN / 4.0).epsilon(0.02)); // 0.5 m at 16 px / m
    }
    SUBCASE("point-light falloff is in world metres") {
        VolSpec vs;
        vs.density = constBox(1);
        vs.sigma = 0.5f;
        vs.albedo = Vec3(1);
        vs.transform = Mat4::scale(Vec3(4)); // world box [-4, 4]^3
        Scene none = baseScene();
        none.items.push_back(volItem(vs));
        SceneLight p;
        p.type = SceneLight::Type::Point;
        p.radius = 1.5f;
        p.intensity = 5;
        p.position = Vec3(6, 0, 0); // 2 m from the box in the world (0.5 local units)
        Scene far = none;
        far.lights.push_back(p);
        const auto o = opts(frontOrtho(10));
        CHECK(sameBits(*render(none, o), *render(far, o)));
        p.position = Vec3(5, 0, 0); // 1 m: inside the radius
        Scene near = none;
        near.lights.push_back(p);
        CHECK_FALSE(sameBits(*render(none, o), *render(near, o)));
    }
}

TEST_CASE("REQ-FXVOL-013: lights and ambient") {
    VolSpec vs;
    vs.density = constBox(1);
    vs.sigma = 1.5f;
    vs.albedo = Vec3(1);
    SceneLight sun;
    sun.type = SceneLight::Type::Directional;
    sun.direction = Vec3(-1, 0, 0); // from +X
    sun.intensity = 2;

    SUBCASE("the lit side is brighter") {
        Scene s = baseScene();
        s.items.push_back(volItem(vs));
        s.lights.push_back(sun);
        const LT m = measure(s);
        CHECK(m.L(kN / 2 + 12, kN / 2) > 1.5f * m.L(kN / 2 - 12, kN / 2));
    }
    SUBCASE("a point light inside brightens the voxels near it") {
        Scene s = baseScene();
        s.items.push_back(volItem(vs));
        const LT dark = measure(s);
        SceneLight p;
        p.type = SceneLight::Type::Point;
        p.position = Vec3(0.5f, 0.5f, 0.5f);
        p.radius = 1.0f;
        p.intensity = 3;
        s.lights.push_back(p);
        const LT lit = measure(s);
        const int px = kN / 2 + 8, py = kN / 2 - 8; // (0.5, 0.5) on screen
        CHECK(lit.L(px, py) > dark.L(px, py) + 0.05f);
        CHECK(lit.L(kN / 2 - 14, kN / 2 + 14) == doctest::Approx(dark.L(kN / 2 - 14, kN / 2 + 14)).epsilon(1e-6)); // out of its radius
    }
    SUBCASE("a dense slab shadows the smoke behind it (self-shadow grid)") {
        auto thin = constBox(0.3f, Vec3(-1), Vec3(1), 16);
        auto slab = std::make_shared<Volume>(*thin);
        for (int z = 0; z < 16; ++z)
            for (int y = 0; y < 16; ++y)
                for (int x = 12; x < 16; ++x) slab->data[slab->index(x, y, z)] = 5.0f; // x in [0.5, 1]
        Scene a = baseScene(), b = baseScene();
        a.lights = b.lights = {sun};
        vs.density = thin;
        a.items.push_back(volItem(vs));
        vs.density = slab;
        b.items.push_back(volItem(vs));
        const int px = kN / 2 - 8; // x = -0.5: the view ray sees the same density in both
        CHECK(measure(b).L(px, kN / 2) < 0.5f * measure(a).L(px, kN / 2));
    }
    SUBCASE("at most four lights: the most important ones") {
        Scene six = baseScene(), four = baseScene();
        six.items.push_back(volItem(vs));
        four.items.push_back(volItem(vs));
        const Vec3 dirs[6] = {{-1, 0, 0}, {1, 0, 0}, {0, -1, 0}, {0, 1, 0}, {0, 0, -1}, {-1, -1, -1}};
        const float inten[6] = {0.5f, 2.0f, 0.25f, 1.5f, 3.0f, 1.0f};
        for (int i = 0; i < 6; ++i) {
            SceneLight l;
            l.type = SceneLight::Type::Directional;
            l.direction = dirs[i];
            l.intensity = inten[i];
            six.lights.push_back(l);
            if (inten[i] >= 1.0f) four.lights.push_back(l);
        }
        REQUIRE(four.lights.size() == 4);
        SceneRenderStats st;
        SceneRenderOptions o = opts();
        o.stats = &st;
        const auto a = render(six, o);
        CHECK(st.volumes == 1);
        CHECK(st.droppedVolumeLights == 2);
        CHECK(sameBits(*a, *render(four)));
    }
    SUBCASE("no ambient and no lights: emission only") {
        Scene s = baseScene();
        s.environment.ambient = Vec3(0.5f);
        VolSpec q = vs;
        q.ambientScale = 0;
        s.items.push_back(volItem(q));
        const auto img = render(s);
        float mx = 0;
        for (int i = 0; i < kN * kN; ++i) mx = std::max({mx, img->data[i * 4], img->data[i * 4 + 1], img->data[i * 4 + 2]});
        CHECK(mx == 0.0f);
        CHECK(img->at(kN / 2, kN / 2).w > 0.9f);
    }
    SUBCASE("sky_ground: ground colour from below, sky from above") {
        Scene s = baseScene();
        s.environment.ambient = Vec3(0, 0, 1); // sky
        VolSpec q = vs;
        q.ambientScale = 1;
        SceneItem it = volItem(q);
        mutableVolume(it).shading.skyAmbient = true;
        mutableVolume(it).shading.groundColor = Vec3(1, 0, 0);
        s.items.push_back(it);
        const LT m = measure(s);
        const Vec3 top = m.Lrgb(kN / 2, kN / 2 - 14), bottom = m.Lrgb(kN / 2, kN / 2 + 14);
        CHECK(top.y == 0.0f);
        CHECK(bottom.x > top.x);  // red ground light is stronger near the bottom
        CHECK(top.z > bottom.z);  // blue sky light is stronger near the top
    }
}

TEST_CASE("REQ-FXVOL-014: emission") {
    const float sigma = 1.2f;
    VolSpec vs;
    vs.density = constBox(1);
    vs.sigma = sigma;
    vs.steps = 1024;
    const int cx = kN / 2, cy = kN / 2;
    const double l = 2.0, att = (1.0 - std::exp(-sigma * l)) / sigma;

    SUBCASE("ramp: ramp(t) x emission_scale x density_scale") {
        Scene s = baseScene();
        SceneItem it = volItem(vs);
        constantEmission(it, 0.6f, Vec3(1, 0.5f, 0.25f));
        mutableVolume(it).shading.emissionScale = 0.7f;
        s.items.push_back(it);
        const Vec3 L = measure(s).Lrgb(cx, cy);
        const Vec3 want = Vec3(1, 0.5f, 0.25f) * (float)(0.7 * sigma * att);
        for (int c = 0; c < 3; ++c) CHECK(std::abs(L[c] - want[c]) <= 0.01 * want[c]);
    }
    SUBCASE("blackbody: chroma(t K) x I x t^4") {
        Scene s = baseScene();
        SceneItem it = volItem(vs);
        constantEmission(it, 0.8f);
        SceneVolumeShading& sh = mutableVolume(it).shading;
        sh.blackbody = true;
        sh.blackbodyKelvin = 2000;
        sh.blackbodyIntensity = 3;
        s.items.push_back(it);
        const Vec3 L = measure(s).Lrgb(cx, cy);
        const Vec3 want = volq::blackbodyChroma(0.8f * 2000) * (float)(3 * std::pow(0.8, 4) * sigma * att);
        for (int c = 0; c < 3; ++c) CHECK(std::abs(L[c] - want[c]) <= 0.01 * want[c] + 1e-6);
    }
    SUBCASE("flame: flame_color x flame_intensity x flame, and emissiveMul") {
        Scene s = baseScene();
        SceneItem it = volItem(vs);
        mutableVolume(it).flame = constBox(0.5f);
        mutableVolume(it).shading.flameColor = Vec3(1, 0.4f, 0.1f);
        mutableVolume(it).shading.flameIntensity = 2;
        s.items.push_back(it);
        const Vec3 L = measure(s).Lrgb(cx, cy);
        const Vec3 want = Vec3(1, 0.4f, 0.1f) * (float)(2 * 0.5 * att);
        for (int c = 0; c < 3; ++c) CHECK(std::abs(L[c] - want[c]) <= 0.01 * want[c]);
        // emissiveMul scales temperature and flame emission alike.
        constantEmission(it, 0.6f);
        s.items = {it};
        const Vec3 full = measure(s).Lrgb(cx, cy);
        mutableVolume(it).emissiveMul = 0.5f;
        s.items = {it};
        const Vec3 half = measure(s).Lrgb(cx, cy);
        for (int c = 0; c < 3; ++c) CHECK(half[c] == doctest::Approx(full[c] * 0.5).epsilon(1e-5));
    }
    SUBCASE("coverage of thin bright emission over a transparent background") {
        Scene s = baseScene();
        VolSpec q = vs;
        q.sigma = 0.01f;
        SceneItem it = volItem(q);
        constantEmission(it, 1.0f);
        mutableVolume(it).shading.emissionScale = 100; // e = 1 per metre, opacity ~2%
        s.items.push_back(it);
        const Vec4 p = render(s)->at(cx, cy);
        CHECK(p.w > 0.5f);
        CHECK(p.w >= std::min(1.0f, lum(p) * p.w) - 1e-5f); // Av >= lum(Ec) (p is straight colour)
    }
}

TEST_CASE("REQ-FXVOL-015: several volumes") {
    VolSpec a;
    a.density = constBox(1, Vec3(-1, -1, 0.5f), Vec3(1, 1, 1.5f));
    a.sigma = 0.7f;
    VolSpec b = a;
    b.density = constBox(1, Vec3(-1, -1, -1.5f), Vec3(1, 1, -0.5f));
    b.sigma = 1.3f;
    SceneItem A = volItem(a, "near"), B = volItem(b, "far");
    constantEmission(A, 1, Vec3(1, 0.2f, 0.2f));
    constantEmission(B, 1, Vec3(0.2f, 1, 0.2f));
    const int cx = kN / 2, cy = kN / 2;

    Scene sa = baseScene(), sb = baseScene(), sab = baseScene(), sba = baseScene();
    sa.items = {A};
    sb.items = {B};
    sab.items = {A, B};
    sba.items = {B, A};
    const LT ma = measure(sa), mb = measure(sb), mab = measure(sab);
    const Vec3 want = ma.Lrgb(cx, cy) + mb.Lrgb(cx, cy) * ma.T(cx, cy);
    for (int c = 0; c < 3; ++c) CHECK(mab.Lrgb(cx, cy)[c] == doctest::Approx(want[c]).epsilon(1e-5));
    CHECK(mab.T(cx, cy) == doctest::Approx(ma.T(cx, cy) * mb.T(cx, cy)).epsilon(1e-5));
    CHECK(sameBits(*render(sab), *render(sba)));

    // Same box centre: item order decides (the later item is composited in front).
    SceneItem A2 = A, B2 = A;
    B2.volume = std::make_shared<SceneVolume>(*A.volume); // own copy (constantEmission edits it)
    constantEmission(B2, 1, Vec3(0.2f, 1, 0.2f));
    Scene s12 = baseScene(), s21 = baseScene();
    s12.items = {A2, B2};
    s21.items = {B2, A2};
    const LT m12 = measure(s12), m21 = measure(s21);
    CHECK(m12.Lrgb(cx, cy).y > m21.Lrgb(cx, cy).y); // B2 (green) in front in s12
    CHECK(m21.Lrgb(cx, cy).x > m12.Lrgb(cx, cy).x);
}

TEST_CASE("REQ-FXVOL-016: translucency ordering") {
    VolSpec vs;
    vs.density = constBox(1);
    vs.sigma = 0.6f;
    SceneItem vol = volItem(vs);
    constantEmission(vol, 1, Vec3(0.3f, 0.6f, 0.9f));
    const int cx = kN / 2, cy = kN / 2;
    Scene base = baseScene();
    base.items = {vol};
    const LT m = measure(base);
    const Vec3 Lc = m.Lrgb(cx, cy);
    const float Tc = m.T(cx, cy);
    const Vec3 c(1, 0.5f, 0.2f);
    const float a = 0.6f;
    const Vec3 B(0.25f, 0.25f, 0.25f); // grey opaque backdrop

    auto pixelWith = [&](float z, SceneBlend blend, bool behindMode, Vec3 color, float alpha) {
        Scene s = base;
        s.environment.volumeBehindTranslucency = behindMode;
        s.items.push_back(wall(-5, Vec4(B, 1)));
        s.items.push_back(card(z, color, alpha, blend));
        const Vec4 p = render(s)->at(cx, cy);
        return Vec3(p.x, p.y, p.z);
    };
    auto near = [](Vec3 got, Vec3 want, double eps = 1e-5) {
        for (int k = 0; k < 3; ++k) CHECK(got[k] == doctest::Approx(want[k]).epsilon(eps));
    };
    const Vec3 over = c * a + (Lc + B * Tc) * (1 - a);
    SUBCASE("per_pixel") {
        near(pixelWith(1.5f, SceneBlend::Alpha, false, c, a), over);                        // in front: unchanged
        near(pixelWith(-1.5f, SceneBlend::Alpha, false, c, a), Lc + (c * a + B * (1 - a)) * Tc); // behind
        near(pixelWith(-1.5f, SceneBlend::Additive, false, c, a), Lc + B * Tc + c * (a * Tc));
        // Premultiplied: the card's colour (tint rgb) is taken as premultiplied.
        near(pixelWith(-1.5f, SceneBlend::Premultiplied, false, c, a), Lc + (c + B * (1 - a)) * Tc);
        near(pixelWith(1.5f, SceneBlend::Premultiplied, false, c, a), c + (Lc + B * Tc) * (1 - a));
        // Inside: between the two, monotonic in depth.
        float prev = pixelWith(1.5f, SceneBlend::Alpha, false, c, a).x;
        for (float z : {0.9f, 0.4f, -0.2f, -0.8f, -1.5f}) {
            const float v = pixelWith(z, SceneBlend::Alpha, false, c, a).x;
            CAPTURE(z);
            CHECK(v <= prev + 1e-6f);
            prev = v;
        }
    }
    SUBCASE("behind_translucency: over the volume at any depth") {
        for (float z : {1.5f, 0.0f, -1.5f}) {
            CAPTURE(z);
            near(pixelWith(z, SceneBlend::Alpha, true, c, a), over);
        }
    }
    SUBCASE("fx.scene volume_translucency") {
        TestGraph t;
        Node& sc = t.add("fx.scene", {}, "env");
        auto env = [&]() { return std::static_pointer_cast<const Scene>(t.eval.cook(sc.id, 0, 0))->environment; };
        CHECK(env().volumeBehindTranslucency);
        t.set(sc, "volume_translucency", "per_pixel");
        CHECK_FALSE(env().volumeBehindTranslucency);
    }
}

// per_pixel with volumes that emit but barely attenuate (the review repro): an emission-only box (density 0, a
// constant temperature, red emission, sigma 2) over [-1, 1]^3 in front of an opaque black wall. The emission must not
// be dimmed by a translucent card behind the volume, and a card inside gets the emission in front of it.
namespace {
SceneItem redEmitter(float density) {
    VolSpec vs;
    vs.density = constBox(density);
    vs.sigma = 2;
    SceneItem it = volItem(vs);
    constantEmission(it, 1, Vec3(1, 0, 0));
    return it;
}
} // namespace

TEST_CASE("REQ-FXVOL-016: per_pixel keeps the emission of volumes that barely attenuate") {
    const int cx = kN / 2, cy = kN / 2;
    auto scene = [&](float density) {
        Scene s = baseScene();
        s.items = {wall(-5, Vec4(0, 0, 0, 1)), redEmitter(density)};
        return s;
    };
    for (float density : {0.0f, 1e-7f, 0.05f}) {
        CAPTURE(density);
        const Scene alone = scene(density);
        const Vec4 v = render(alone)->at(cx, cy);
        const float Tc = measure([&] { Scene q = baseScene(); q.items = {redEmitter(density)}; return q; }()).T(cx, cy);
        auto with = [&](SceneItem c) {
            Scene s = alone;
            s.items.push_back(c);
            return render(s)->at(cx, cy);
        };
        // Alpha card behind the volume: red = the emission, blue = the card seen through the volume.
        const Vec4 b = with(card(-3, Vec3(0, 0, 1), 0.8f, SceneBlend::Alpha));
        MESSAGE("density " << density << ": volume alone R " << v.x << ", alpha card behind R " << b.x << " B " << b.z);
        CHECK(b.x == doctest::Approx(v.x).epsilon(1e-5));
        CHECK(b.z == doctest::Approx(0.8 * Tc).epsilon(1e-4));
        // Premultiplied opaque card behind.
        const Vec4 p = with(card(-3, Vec3(0, 0, 1), 1.0f, SceneBlend::Premultiplied));
        MESSAGE("density " << density << ": premultiplied card behind R " << p.x);
        CHECK(p.x == doctest::Approx(v.x).epsilon(1e-5));
        // In front: a plain over.
        CHECK(with(card(1.5f, Vec3(0, 0, 1), 0.8f, SceneBlend::Alpha)).x == doctest::Approx(0.2 * v.x).epsilon(1e-5));
        // Additive behind: the emission plus the card through the volume.
        const Vec4 ad = with(card(-3, Vec3(0, 0, 1), 0.8f, SceneBlend::Additive));
        CHECK(ad.x == doctest::Approx(v.x).epsilon(1e-5));
        CHECK(ad.z == doctest::Approx(0.8 * Tc).epsilon(1e-4));
    }
    // Inside an emission-only slab (Beer span = view depth 5 .. 7): at the middle half of the emission is in front.
    const Scene alone = scene(0);
    const float L = render(alone)->at(cx, cy).x;
    Scene mid = alone;
    mid.items.push_back(card(0, Vec3(0, 0, 1), 0.8f, SceneBlend::Alpha));
    const float m = render(mid)->at(cx, cy).x;
    MESSAGE("emission-only slab, alpha 0.8 card at the middle: R " << m << " (expected " << 0.6f * L << ")");
    CHECK(m == doctest::Approx(0.5 * L + 0.2 * 0.5 * L).epsilon(1e-3));
    // Continuous in the density at the middle (density 1e-7 behaves as 0; 0.05 close to it).
    Scene midThin = scene(1e-7f);
    midThin.items.push_back(card(0, Vec3(0, 0, 1), 0.8f, SceneBlend::Alpha));
    CHECK(render(midThin)->at(cx, cy).x == doctest::Approx(m).epsilon(1e-5));
    Scene midThick = scene(0.05f);
    midThick.items.push_back(card(0, Vec3(0, 0, 1), 0.8f, SceneBlend::Alpha));
    const float mt = render(midThick)->at(cx, cy).x;
    CHECK(std::abs(mt / render(scene(0.05f))->at(cx, cy).x - 0.6f) < 0.02f);
}

// Emission in front of the first attenuating step: a thin dense slab at the back of an emitting box. The Beer span
// starts at the first emitting step, so a card between the emission and the slab keeps the emission in front.
TEST_CASE("REQ-FXVOL-016: emission in front of the first attenuating step") {
    const int cx = kN / 2, cy = kN / 2;
    auto v = std::make_shared<Volume>(8, 8, 8, 1, Vec3(-1), Vec3(1));
    for (int z = 0; z < 8; ++z)
        for (int y = 0; y < 8; ++y)
            for (int x = 0; x < 8; ++x) v->data[v->index(x, y, z)] = z == 0 ? 2.0f : 0.0f; // dense at the back (z < -0.75)
    VolSpec vs;
    vs.density = v;
    vs.sigma = 2;
    vs.steps = 256;
    SceneItem it = volItem(vs);
    constantEmission(it, 1, Vec3(1, 0, 0));
    Scene s = baseScene();
    s.items = {wall(-5, Vec4(0, 0, 0, 1)), it};
    const float alone = render(s)->at(cx, cy).x;
    s.items.push_back(card(-0.5f, Vec3(0, 0, 1), 0.8f, SceneBlend::Alpha)); // in front of the dense part, behind 1.5 m of emission
    const float withCard = render(s)->at(cx, cy).x;
    MESSAGE("emission in front of the dense slab: alone R " << alone << ", alpha card in between R " << withCard);
    // Before the fix the Beer span started at the dense slab, so the card (in front of it) dimmed all emission by 0.2.
    CHECK(withCard > 0.6f * alone);
    CHECK(withCard < alone);
}

TEST_CASE("REQ-FXVOL-017: post and refraction") {
    VolSpec vs;
    vs.density = constBox(1, Vec3(-0.5f), Vec3(0.5f));
    vs.sigma = 2;
    SceneItem vol = volItem(vs);
    constantEmission(vol, 1, Vec3(4, 3, 2)); // bright: above the bloom threshold
    const int cx = kN / 2, cy = kN / 2;

    SUBCASE("bloom and tone mapping see the volume") {
        Scene s = baseScene();
        s.environment.background = Vec4(0, 0, 0, 1);
        s.items = {vol};
        SceneRenderOptions o = opts();
        o.applyPost = true;
        const auto plain = render(s, o);
        s.post.bloomIntensity = 1;
        s.post.bloomThreshold = 1;
        s.post.bloomRadius = 0.05f;
        const auto bloom = render(s, o);
        CHECK(lum(bloom->at(cx + 14, cy)) > lum(plain->at(cx + 14, cy)) + 1e-3f); // outside the box footprint
        s.post.bloomIntensity = 0;
        s.post.tonemap = ScenePost::Tonemap::Aces;
        const auto aces = render(s, o);
        CHECK(aces->at(cx, cy).x < plain->at(cx, cy).x);
        CHECK(aces->at(cx, cy).x <= 1.0f);
    }
    SUBCASE("a refractive card samples a scene colour that contains the volume") {
        // Two volumes beside the centre pixel (not on it); a tilted refractive card over the centre shifts the
        // lookup sideways onto one of them.
        VolSpec side = vs;
        side.density = constBox(1, Vec3(0.45f, -0.5f, -0.5f), Vec3(1.2f, 0.5f, 0.5f));
        SceneItem right = volItem(side, "right");
        constantEmission(right, 1, Vec3(4, 3, 2));
        side.density = constBox(1, Vec3(-1.2f, -0.5f, -0.5f), Vec3(-0.45f, 0.5f, 0.5f));
        SceneItem left = volItem(side, "left");
        constantEmission(left, 1, Vec3(4, 3, 2));
        Scene s = baseScene();
        s.environment.volumeBehindTranslucency = true;
        SceneItem glass = card(0, Vec3(1), 0.5f, SceneBlend::Alpha, 0.3f, "glass");
        glass.transform = Mat4::trs(Vec3(0, 0, 1.5f), Vec3(0, 45, 0), Vec3(1));
        s.items = {wall(-5, Vec4(0.1f, 0.1f, 0.1f, 1)), glass};
        Scene withVol = s;
        withVol.items.push_back(right);
        withVol.items.push_back(left);
        CHECK(render(s)->at(cx, cy).x == doctest::Approx(render(withVol)->at(cx, cy).x).epsilon(1e-6)); // no refraction
        s.items[1].material.refraction = withVol.items[1].material.refraction = 5;
        const Vec4 without = render(s)->at(cx, cy), with = render(withVol)->at(cx, cy);
        CHECK(with.x > without.x + 0.05f);
    }
    SUBCASE("depth fade uses the opaque depth only") {
        Scene s = baseScene();
        s.environment.volumeBehindTranslucency = true;
        s.items = {wall(-5, Vec4(0, 0, 0, 1))};
        Scene withVol = s;
        withVol.items.push_back(vol);
        const Vec3 Lc = measure([&] { Scene q = baseScene(); q.items = {vol}; return q; }()).Lrgb(cx, cy);
        SceneItem soft = card(-4.7f, Vec3(1, 1, 1), 1.0f, SceneBlend::Alpha);
        soft.material.depthFade = 1.0f;
        s.items.push_back(soft);
        withVol.items.push_back(soft);
        const float aSoft = render(s)->at(cx, cy).x; // white x faded alpha over black
        REQUIRE(aSoft > 0.05f);
        REQUIRE(aSoft < 0.95f);
        const Vec4 p = render(withVol)->at(cx, cy);
        CHECK(p.x == doctest::Approx(aSoft + (1 - aSoft) * Lc.x).epsilon(1e-5));
    }
}

TEST_CASE("REQ-FXVOL-018: invariance and determinism") {
    Scene s = baseScene();
    s.environment.background = Vec4(0.05f, 0.06f, 0.07f, 1);
    s.items = {wall(-3, Vec4(0.3f, 0.3f, 0.35f, 1)), card(0.5f, Vec3(1, 0.4f, 0.1f), 0.5f, SceneBlend::Alpha, 0.6f, "a"),
               card(-0.5f, Vec3(0.1f, 0.4f, 1), 0.7f, SceneBlend::Additive, 0.8f, "b")};
    SUBCASE("no volumes: no volume pass") {
        SceneRenderStats st;
        SceneRenderOptions o = opts();
        o.stats = &st;
        render(s, o);
        CHECK(st.volumes == 0);
        CHECK(st.volumeMs == 0);
        CHECK(st.droppedVolumeLights == 0);
    }
    SUBCASE("inert volumes are bit-identical") {
        for (bool behind : {false, true}) {
            CAPTURE(behind);
            s.environment.volumeBehindTranslucency = behind;
            const auto ref = render(s);
            VolSpec zero;
            zero.density = constBox(0);
            zero.sigma = 5;
            VolSpec off;
            off.density = constBox(1);
            off.sigma = 5;
            off.transform = Mat4::translate(Vec3(30, 0, 0));
            VolSpec hidden;
            hidden.density = constBox(1, Vec3(-1, -1, -6), Vec3(1, 1, -4)); // behind the opaque wall
            hidden.sigma = 5;
            for (const VolSpec* v : {&zero, &off, &hidden}) {
                Scene q = s;
                SceneItem it = volItem(*v);
                if (v != &zero) constantEmission(it, 1); // emission does not need density: the zero box has none
                q.items.insert(q.items.begin() + 1, it);
                CHECK(sameBits(*ref, *render(q)));
            }
        }
    }
    SUBCASE("threads 1 vs default") {
        VolSpec vs;
        vs.density = blob(24);
        vs.sigma = 5;
        vs.albedo = Vec3(0.8f);
        vs.ambientScale = 1;
        SceneItem it = volItem(vs);
        mutableVolume(it).shading.jitter = true;
        s.items.push_back(it);
        SceneLight p;
        p.type = SceneLight::Type::Point;
        p.position = Vec3(0.5f, 0.5f, 1);
        s.lights.push_back(p);
        const auto a = render(s);
        setParallelThreadLimit(1);
        const auto b = render(s);
        setParallelThreadLimit(0);
        CHECK(sameBits(*a, *b));
    }
    SUBCASE("sceneRenderBounds covers the transformed box and follows fx.transform") {
        VolSpec vs;
        vs.density = constBox(1, Vec3(0, 0, 0), Vec3(2, 1, 1));
        vs.transform = Mat4::trs(Vec3(1, 2, 3), Vec3(0, 45, 0), Vec3(1));
        Scene q;
        q.items.push_back(volItem(vs));
        const BBox bb = sceneRenderBounds(q);
        for (int i = 0; i < 8; ++i) {
            const Vec3 c = vs.transform.transformPoint(Vec3((i & 1) ? 2 : 0, (i & 2) ? 1 : 0, (i & 4) ? 1 : 0));
            CHECK(c.x >= bb.min.x - 1e-4f);
            CHECK(c.x <= bb.max.x + 1e-4f);
            CHECK(c.y >= bb.min.y - 1e-4f);
            CHECK(c.y <= bb.max.y + 1e-4f);
            CHECK(c.z >= bb.min.z - 1e-4f);
            CHECK(c.z <= bb.max.z + 1e-4f);
        }
        TestGraph t;
        Node& den = t.add("sim.smoke3d", {{"resolution", 8}, {"pressure_iterations", 4}}, "puff");
        Node& v = t.add("fx.volume", {{"duration", 10}}, "v");
        Node& xf = t.add("fx.transform", {{"translate", json::array({5, 0, 0})}}, "xf");
        t.link(den, "density", v, "density");
        t.link(v, xf, 0);
        const BBox b0 = sceneRenderBounds(*std::static_pointer_cast<const Scene>(t.eval.cook(v.id, 0, 1)));
        const BBox b1 = sceneRenderBounds(*std::static_pointer_cast<const Scene>(t.eval.cook(xf.id, 0, 1)));
        CHECK(b1.min.x == doctest::Approx(b0.min.x + 5).epsilon(1e-5));
        CHECK(b1.max.x == doctest::Approx(b0.max.x + 5).epsilon(1e-5));
    }
}

// The far clipping plane (Camera::farZ, raised by the renderer to distance + 2 ground_size) clips volumes like meshes.
TEST_CASE("REQ-FXVOL-018: volumes are clipped at the far plane like meshes") {
    const int cx = kN / 2, cy = kN / 2;
    Scene s = baseScene();
    s.environment.groundSize = 0.01f;
    SceneRenderOptions o = opts();
    o.camera.farZ = 10; // view depth 10: the plane z = -4
    VolSpec vs;
    vs.density = constBox(1, Vec3(-1, -1, -11), Vec3(1, 1, -9)); // view depth 15 .. 17: beyond
    vs.sigma = 2;
    SceneItem far = volItem(vs);
    constantEmission(far, 1, Vec3(1, 0, 0));
    const auto none = render(s, o);
    Scene withFar = s;
    withFar.items.push_back(far);
    CHECK(sameBits(*none, *render(withFar, o)));
    Scene withMesh = s;
    withMesh.items.push_back(wall(-10, Vec4(1, 1, 1, 1))); // a mesh at the same depth is clipped as well
    CHECK(sameBits(*none, *render(withMesh, o)));
    // Straddling the plane: the march stops at it, as at an opaque wall there.
    vs.density = constBox(1, Vec3(-1, -1, -5), Vec3(1, 1, -3)); // view depth 9 .. 11
    SceneItem half = volItem(vs);
    constantEmission(half, 1, Vec3(1, 0, 0));
    Scene straddle = s;
    straddle.items.push_back(half);
    auto premul = [&](const Scene& q, const SceneRenderOptions& qo) { const Vec4 c = render(q, qo)->at(cx, cy); return c.x * c.w; };
    const float clipped = premul(straddle, o); // transparent background: compare premultiplied red
    SceneRenderOptions wide = o;
    wide.camera.farZ = 1000;
    const float full = premul(straddle, wide);
    Scene walled = straddle;
    walled.items.push_back(wall(-4, Vec4(0, 0, 0, 1)));
    const float atWall = premul(walled, wide); // opaque black wall at the plane: alpha 1
    MESSAGE("straddling the far plane: clipped R " << clipped << ", unclipped " << full << ", held out by a wall at the plane " << atWall);
    CHECK(clipped == doctest::Approx(atWall).epsilon(1e-3));
    CHECK(clipped < 0.95f * full);
}

TEST_CASE("REQ-FXVOL-019: toon volumes in the scene") {
    VolSpec vs;
    vs.density = blob(32);
    vs.sigma = 6;
    vs.albedo = Vec3(1);
    SceneItem it = volItem(vs);
    SceneVolumeToon& toon = mutableVolume(it).shading.toon;
    toon.enabled = true;
    toon.bands = 3;
    toon.outlineWidth = 0; // bands only first
    toon.innerLineWidth = 0;
    toon.lineColor = Vec4(0.08f, 0.05f, 0.12f, 1);
    SceneLight sun;
    sun.type = SceneLight::Type::Directional;
    sun.direction = Vec3(-0.5f, -0.7f, -0.5f);
    Scene s = baseScene();
    s.lights = {sun};
    s.items = {it};

    auto stats = [&](const Image& img, size_t& inside, size_t& line, std::set<std::tuple<float, float, float>>& colours) {
        bool binary = true;
        inside = line = 0;
        for (int y = 0; y < kN; ++y)
            for (int x = 0; x < kN; ++x) {
                const Vec4 p = img.at(x, y);
                binary = binary && (p.w == 0.0f || p.w == 1.0f);
                if (p.w < 1.0f) continue;
                ++inside;
                if (std::abs(p.x - 0.08f) < 1e-4f && std::abs(p.y - 0.05f) < 1e-4f && std::abs(p.z - 0.12f) < 1e-4f) ++line;
                else colours.insert({std::round(p.x * 1e4f), std::round(p.y * 1e4f), std::round(p.z * 1e4f)});
            }
        return binary;
    };
    const auto img = render(s);
    std::set<std::tuple<float, float, float>> colours;
    size_t line = 0, inside = 0;
    CHECK(stats(*img, inside, line, colours));
    CHECK(inside > 200);
    CHECK(line == 0);
    MESSAGE("toon: " << colours.size() << " distinct lit colours");
    CHECK(colours.size() >= 2);
    CHECK(colours.size() <= 3);
    // With the outline: line-coloured pixels on the silhouette, alpha still binary.
    toon.outlineWidth = 1.5f;
    toon.innerLineWidth = 1;
    s.items = {it};
    std::set<std::tuple<float, float, float>> withLines;
    size_t inside2 = 0;
    CHECK(stats(*render(s), inside2, line, withLines));
    CHECK(line > 10);

    SUBCASE("a wall in front hides it") {
        Scene a = s, b = baseScene();
        a.items.push_back(wall(1.5f, Vec4(0.4f, 0.4f, 0.4f, 1)));
        b.lights = s.lights;
        b.items = {wall(1.5f, Vec4(0.4f, 0.4f, 0.4f, 1))};
        CHECK(sameBits(*render(a), *render(b)));
    }
    SUBCASE("a translucent card behind is hidden where the toon alpha is 1 (per_pixel)") {
        Scene a = s, b = s;
        a.items.push_back(wall(-5, Vec4(0.2f, 0.2f, 0.2f, 1)));
        b.items = a.items;
        b.items.push_back(card(-1.5f, Vec3(1, 0, 0), 0.8f, SceneBlend::Alpha));
        const auto ia = render(a), ib = render(b);
        size_t checked = 0;
        for (int y = 0; y < kN; ++y)
            for (int x = 0; x < kN; ++x)
                if (img->at(x, y).w == 1.0f) {
                    ++checked;
                    for (int c = 0; c < 3; ++c) CHECK(std::abs(ia->at(x, y)[c] - ib->at(x, y)[c]) <= 1e-5f);
                }
        CHECK(checked == inside);
    }
}

TEST_CASE("REQ-FXVOL-022: CPU performance budget") {
    for (int n : {64, 128}) {
        CAPTURE(n);
        VolSpec vs;
        vs.density = blob(n);
        vs.sigma = 4;
        vs.albedo = Vec3(0.9f);
        vs.ambientScale = 1;
        Scene s = baseScene();
        s.environment.ambient = Vec3(0.2f);
        SceneLight sun, p;
        sun.type = SceneLight::Type::Directional;
        p.type = SceneLight::Type::Point;
        p.position = Vec3(0.5f, 0.5f, 0.5f);
        s.lights = {sun, p};
        s.items = {volItem(vs)};
        SceneRenderStats st;
        SceneRenderOptions o = opts(frontOrtho(2.4f), 512);
        o.stats = &st;
        render(s, o);
        MESSAGE(n << "^3 at 512^2: CPU volume pass " << st.volumeMs << " ms (total " << st.totalMs << " ms)");
#ifdef NDEBUG
        CHECK(st.volumeMs <= (n == 64 ? 700.0 : 1400.0));
#endif
    }
}

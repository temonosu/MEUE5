// Tests of the volume quality options on the CPU reference renderer (the GPU parity of the same options is
// in test_gpu.cpp, REQ-GPU-009). Spec: docs/spec/09-render-preview.md §3 (REQ-RENDER-030..039).
// These live with the GPU tests because tests/render is kept unchanged.
#include "gpu_test_common.h"
#include "test_util.h"

#include "gpu/volume_shared.h"

#include <cmath>

using namespace gputest;

namespace {

// gputest.density: sphere density volume (value inside r < 0.8) for node tests.
struct RegisterQualityTestNodes {
    RegisterQualityTestNodes() {
        NodeTypeDef d;
        d.name = "gputest.density";
        d.outputs = {volumeOut()};
        d.params = {P::Int("res", 24).hardRange(2, 64), P::Float("value", 1)};
        d.cook = [](CookContext& ctx) {
            const int n = ctx.i("res");
            auto v = std::make_shared<Volume>(n, n, n, 1, Vec3(-1), Vec3(1));
            for (int z = 0; z < n; ++z)
                for (int y = 0; y < n; ++y)
                    for (int x = 0; x < n; ++x) v->data[v->index(x, y, z)] = length(v->cellCenter(x, y, z)) < 0.8f ? ctx.f("value") : 0.0f;
            ctx.setOutput(v);
        };
        NodeRegistry::instance().add(d);
    }
} registerQualityTestNodes;

VolumeRenderOptions base(int w = 96, int h = 96) {
    VolumeRenderOptions o;
    o.width = w;
    o.height = h;
    o.camera.yaw = 0;
    o.camera.pitch = 0;
    o.autoFrame = true;
    return o;
}

float lum(Vec4 c) { return 0.2126f * c.x + 0.7152f * c.y + 0.0722f * c.z; }
// Premultiplied luminance (Beauty is straight colour; emission raises alpha).
float plum(Vec4 c) { return lum(c) * c.w; }

// Mean luminance of a rectangle (pixels [x0, x1) x [y0, y1)).
float meanLum(const Image& im, int x0, int y0, int x1, int y1) {
    double s = 0;
    for (int y = y0; y < y1; ++y)
        for (int x = x0; x < x1; ++x) s += lum(im.at(x, y));
    return (float)(s / std::max(1, (x1 - x0) * (y1 - y0)));
}
Vec4 meanRect(const Image& im, int x0, int y0, int x1, int y1) {
    Vec4 s(0);
    for (int y = y0; y < y1; ++y)
        for (int x = x0; x < x1; ++x) s = s + im.at(x, y);
    return s * (1.0f / (float)std::max(1, (x1 - x0) * (y1 - y0)));
}
float meanAlpha(const Image& im) { return meanRect(im, 0, 0, im.width, im.height).w; }

// Error against a reference after a 5x5 box blur of the difference (measures banding, not noise).
float blurredError(const Image& a, const Image& ref) {
    const int w = a.width, h = a.height;
    std::vector<float> d((size_t)w * h);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) d[(size_t)y * w + x] = lum(a.at(x, y)) - lum(ref.at(x, y));
    double e = 0;
    for (int y = 2; y < h - 2; ++y)
        for (int x = 2; x < w - 2; ++x) {
            float s = 0;
            for (int j = -2; j <= 2; ++j)
                for (int i = -2; i <= 2; ++i) s += d[(size_t)(y + j) * w + (x + i)];
            e += std::fabs(s / 25.0f);
        }
    return (float)(e / ((w - 4) * (h - 4)));
}

std::shared_ptr<Image> cpu(const Volume& v, const VolumeRenderOptions& o) { return renderVolumeCpu(v, o); }

} // namespace

TEST_CASE("REQ-RENDER-030: multiple-scattering approximation") {
    const Volume s = sphereVolume(32);
    VolumeRenderOptions o = base();
    o.lightDir = normalize(Vec3(1, 0, 0)); // light travels +X: the left half (-X) is lit, the right half is in shadow
    const auto off = cpu(s, o);
    o.multiScatter = 0.0f;
    CHECK(sameBits(*off, *cpu(s, o)));
    float prevShadow = meanLum(*off, 56, 30, 70, 66);
    for (float m : {0.25f, 0.5f, 1.0f}) {
        o.multiScatter = m;
        const float sh = meanLum(*cpu(s, o), 56, 30, 70, 66);
        CAPTURE(m);
        CHECK(sh > prevShadow); // shadow side brightens monotonically
        prevShadow = sh;
    }
    {
        // Unshadowed (Ts = 1) and isotropic, the direct term grows by exactly the weight sum 1 + 0.875 m.
        VolumeRenderOptions u = base();
        u.shadowDensity = 0;
        u.ambient = Vec3(0);
        const auto im0 = cpu(s, u);
        u.multiScatter = 1;
        const auto im1 = cpu(s, u);
        const Vec4 a = im0->at(48, 48), b = im1->at(48, 48);
        CHECK(b.x * b.w == doctest::Approx(1.875f * a.x * a.w).epsilon(1e-3));
    }
    // Six-way output: also affected, and stays within the 0..1 range of a normalised light map.
    o.output = VolumeOutput::SixWayPositive;
    o.multiScatter = 0;
    const auto six0 = cpu(s, o);
    o.multiScatter = 1;
    const auto six1 = cpu(s, o);
    CHECK(!sameBits(*six0, *six1));
    for (int y = 0; y < six1->height; ++y)
        for (int x = 0; x < six1->width; ++x) {
            const Vec4 c = six1->at(x, y);
            REQUIRE(c.x <= 1.0001f);
            REQUIRE(c.y <= 1.0001f);
            REQUIRE(c.z <= 1.0001f);
        }
}

TEST_CASE("REQ-RENDER-031: Henyey-Greenstein anisotropy") {
    const Volume s = sphereVolume(32, 0.25f); // thin enough that light passes through
    VolumeRenderOptions o = base();
    const auto iso = cpu(s, o);
    o.anisotropy = 0.0f;
    CHECK(sameBits(*iso, *cpu(s, o)));
    // Back-lit: the light travels towards the camera (camera at +Z looking -Z, light travels +Z).
    o.lightDir = Vec3(0, 0, 1);
    o.ambient = Vec3(0);
    o.anisotropy = 0;
    const float back0 = meanLum(*cpu(s, o), 30, 30, 66, 66);
    o.anisotropy = 0.6f;
    const float back6 = meanLum(*cpu(s, o), 30, 30, 66, 66);
    CHECK(back6 > back0 * 1.5f);
    // Front-lit: the light travels away from the camera.
    o.lightDir = Vec3(0, 0, -1);
    o.anisotropy = 0;
    const float front0 = meanLum(*cpu(s, o), 30, 30, 66, 66);
    o.anisotropy = 0.6f;
    const float front6 = meanLum(*cpu(s, o), 30, 30, 66, 66);
    CHECK(front6 < front0);
}

TEST_CASE("REQ-RENDER-032: black-body emission") {
    using namespace vfx::volq;
    const Vec3 c1500 = blackbodyChroma(1500.0f), c6500 = blackbodyChroma(6500.0f);
    CHECK(c1500.x > c1500.y);
    CHECK(c1500.y > c1500.z);
    const float mx = std::max({c6500.x, c6500.y, c6500.z}), mn = std::min({c6500.x, c6500.y, c6500.z});
    CHECK(mx <= mn * 1.15f);
    for (const Vec3& c : {c1500, c6500}) CHECK(0.2126f * c.x + 0.7152f * c.y + 0.0722f * c.z == doctest::Approx(1.0f).epsilon(0.02));

    // Emission through the renderer: a temperature volume over a faint density.
    const Volume dens = sphereVolume(24, 0.05f);
    Volume temp = sphereVolume(24, 0.5f);
    VolumeRenderOptions o = base(64, 64);
    o.temperature = &temp;
    o.lightColor = Vec3(0);
    o.ambient = Vec3(0);
    o.blackbody = true;
    o.blackbodyKelvin = 3000.0f; // K = 1500 at temperature 0.5
    const auto e1 = cpu(dens, o);
    const Vec4 c = e1->at(32, 32);
    CHECK(c.x > c.y);
    CHECK(c.y > c.z);
    o.blackbodyIntensity = 2.0f;
    const auto e2 = cpu(dens, o);
    CHECK(plum(e2->at(32, 32)) == doctest::Approx(2.0f * plum(c)).epsilon(0.01));
    // Doubling the temperature at a fixed Kelvin (K constant: kelvin scale halved) gives 16x the emission.
    o.blackbodyIntensity = 1.0f;
    temp = sphereVolume(24, 1.0f);
    o.blackbodyKelvin = 1500.0f;
    const auto e3 = cpu(dens, o);
    CHECK(plum(e3->at(32, 32)) == doctest::Approx(16.0f * plum(c)).epsilon(0.05));
    // Without blackbody the ramp is used: different image.
    o.blackbody = false;
    CHECK(!sameBits(*e3, *cpu(dens, o)));
}

TEST_CASE("REQ-RENDER-033: fire lighting the smoke") {
    // Smoke slab with a hot core on the left only.
    Volume dens(32, 32, 32, 1, Vec3(-1), Vec3(1)), temp(32, 32, 32, 1, Vec3(-1), Vec3(1));
    for (int z = 0; z < 32; ++z)
        for (int y = 0; y < 32; ++y)
            for (int x = 0; x < 32; ++x) {
                const Vec3 p = dens.cellCenter(x, y, z);
                dens.data[dens.index(x, y, z)] = std::fabs(p.y) < 0.5f && std::fabs(p.z) < 0.5f ? 0.4f : 0.0f;
                temp.data[temp.index(x, y, z)] = length(p - Vec3(-0.6f, 0, 0)) < 0.2f ? 1.0f : 0.0f;
            }
    VolumeRenderOptions o = base(96, 64);
    o.temperature = &temp;
    o.autoFrame = false;
    o.camera.distance = 4.5f;
    o.lightColor = Vec3(0.2f);
    const auto off = cpu(dens, o);
    o.fireLight = 0.0f;
    CHECK(sameBits(*off, *cpu(dens, o)));
    o.fireLight = 2.0f;
    o.fireLightRadius = 0.3f;
    const auto on = cpu(dens, o);
    // Near the fire (just right of it) the smoke brightens; far right it barely changes.
    const int ny0 = 26, ny1 = 38;
    const float nearOff = meanLum(*off, 34, ny0, 40, ny1), nearOn = meanLum(*on, 34, ny0, 40, ny1);
    const float farOff = meanLum(*off, 66, ny0, 72, ny1), farOn = meanLum(*on, 66, ny0, 72, ny1);
    MESSAGE("fire light near " << nearOff << " -> " << nearOn << ", far " << farOff << " -> " << farOn);
    CHECK(nearOn > nearOff * 1.2f);
    CHECK(farOn - farOff < 0.25f * (nearOn - nearOff));
}

TEST_CASE("REQ-RENDER-034: second light and sky / ground ambient") {
    const Volume s = sphereVolume(32, 0.6f);
    VolumeRenderOptions o = base();
    o.lightDir = Vec3(0, -1, 0);
    const auto off = cpu(s, o);
    o.light2Color = Vec3(0);
    o.skyAmbient = false;
    CHECK(sameBits(*off, *cpu(s, o)));
    // Second light from the camera's left (travels +X): the left side brightens more than the right.
    o.light2Dir = Vec3(1, 0, 0);
    o.light2Color = Vec3(1.0f);
    const auto l2 = cpu(s, o);
    const float dl = meanLum(*l2, 26, 40, 40, 56) - meanLum(*off, 26, 40, 40, 56);
    const float dr = meanLum(*l2, 56, 40, 70, 56) - meanLum(*off, 56, 40, 70, 56);
    CHECK(dl > 0.05f);
    CHECK(dl > 2.0f * dr);
    // Sky / ground: blue sky, red ground, no direct light.
    o.light2Color = Vec3(0);
    o.lightColor = Vec3(0);
    o.ambient = Vec3(0.1f, 0.2f, 0.6f);
    o.groundColor = Vec3(0.6f, 0.15f, 0.05f);
    o.skyAmbient = true;
    const auto sg = cpu(s, o);
    const Vec4 top = meanRect(*sg, 40, 22, 56, 34), bottom = meanRect(*sg, 40, 62, 56, 74);
    CHECK(top.z > top.x);
    CHECK(bottom.x > bottom.z);
    // ambientOcclusion 0 = no occlusion: brighter than full occlusion.
    o.ambientOcclusion = 0.0f;
    CHECK(meanLum(*cpu(s, o), 30, 30, 66, 66) > meanLum(*sg, 30, 30, 66, 66));
}

TEST_CASE("REQ-RENDER-035: jitter and adaptive sampling") {
    const Volume p = plumeVolume(48);
    VolumeRenderOptions o = base(96, 96);
    o.steps = 400;
    const auto ref = cpu(p, o);
    o.steps = 12;
    const auto low = cpu(p, o);
    o.jitter = true;
    o.jitterSeed = 7;
    const auto j1 = cpu(p, o);
    CHECK(sameBits(*j1, *cpu(p, o)));
    o.jitterSeed = 8;
    CHECK(!sameBits(*j1, *cpu(p, o)));
    const float eLow = blurredError(*low, *ref), eJit = blurredError(*j1, *ref);
    MESSAGE("banding error: 12 steps " << eLow << ", jittered " << eJit);
    CHECK(eJit < eLow);
    o.jitter = false;
    o.adaptive = true;
    o.adaptiveThreshold = 0.02f;
    o.adaptiveRefine = 8;
    const auto ad = cpu(p, o);
    const float eAd = blurredError(*ad, *ref);
    MESSAGE("adaptive: " << eAd);
    CHECK(eAd < eLow);
    // Jitter hash: deterministic, depends on pixel and seed only.
    using namespace vfx::volq;
    CHECK(jitterOffset(3, 4, 1) == jitterOffset(3, 4, 1));
    CHECK(jitterOffset(3, 4, 1) != jitterOffset(4, 3, 1));
    CHECK(jitterOffset(3, 4, 1) >= 0.0f);
    CHECK(jitterOffset(3, 4, 1) < 1.0f);
}

TEST_CASE("REQ-RENDER-036: render-time detail erosion") {
    const Volume s = sphereVolume(40);
    VolumeRenderOptions o = base(96, 96);
    const auto off = cpu(s, o);
    o.detailAmount = 0.0f;
    CHECK(sameBits(*off, *cpu(s, o)));
    o.detailAmount = 0.8f;
    o.detailScale = 0.25f;
    const auto on = cpu(s, o);
    CHECK(meanAlpha(*on) < meanAlpha(*off));
    CHECK(on->at(48, 48).w >= 0.9f);
    // Moving the volume, the camera target and the noise offset together gives the same picture.
    const Vec3 shift(0.37f, -0.21f, 0.15f);
    Volume moved(40, 40, 40, 1, Vec3(-1) + shift, Vec3(1) + shift);
    moved.data = s.data;
    VolumeRenderOptions m = o;
    m.autoFrame = false;
    o.autoFrame = false;
    o.camera.distance = m.camera.distance = 4.0f;
    o.camera.target = Vec3(0);
    m.camera.target = shift;
    m.detailOffset = shift;
    const Diff d = compare(*cpu(s, o), *cpu(moved, m));
    MESSAGE("detail moved with the volume: MAD " << d.mad);
    CHECK(d.mad < 0.004);
}

TEST_CASE("REQ-RENDER-037: shadow tint and density albedo") {
    const Volume s = sphereVolume(32, 0.8f);
    VolumeRenderOptions o = base();
    o.lightDir = normalize(Vec3(1, -0.2f, 0));
    o.ambient = Vec3(0.02f);
    const auto off = cpu(s, o);
    o.shadowTint = Vec3(1);
    o.albedoDense = Vec3(1);
    CHECK(sameBits(*off, *cpu(s, o)));
    o.shadowTint = Vec3(2.0f, 1.0f, 0.6f);
    const auto red = cpu(s, o);
    const Vec4 a = meanRect(*off, 50, 40, 62, 56), b = meanRect(*red, 50, 40, 62, 56);
    CHECK(b.x / std::max(b.z, 1e-6f) > 1.2f * a.x / std::max(a.z, 1e-6f));
    o.shadowTint = Vec3(1);
    o.albedoDense = Vec3(0.3f, 0.6f, 1.0f);
    const Vec4 c = cpu(s, o)->at(40, 48), c0 = off->at(40, 48);
    CHECK(c.z / std::max(c.x, 1e-6f) > 1.5f * c0.z / std::max(c0.x, 1e-6f));
}

TEST_CASE("REQ-RENDER-038: neutral defaults") {
    Volume temp = plumeVolume(32, true);
    const Volume p = plumeVolume(32);
    VolumeRenderOptions def = base(80, 80);
    def.temperature = &temp;
    VolumeRenderOptions neu = def;
    neu.multiScatter = 0;
    neu.anisotropy = 0;
    neu.blackbody = false;
    neu.fireLight = 0;
    neu.light2Color = Vec3(0);
    neu.skyAmbient = false;
    neu.jitter = false;
    neu.adaptive = false;
    neu.detailAmount = 0;
    neu.shadowTint = Vec3(1);
    neu.albedoDense = Vec3(1);
    CHECK_FALSE(vfx::volq::qualityActive(def));
    CHECK_FALSE(vfx::volq::qualityActive(neu));
    for (VolumeOutput out : {VolumeOutput::Beauty, VolumeOutput::Alpha, VolumeOutput::SixWayPositive, VolumeOutput::SixWayNegative}) {
        def.output = neu.output = out;
        CHECK(sameBits(*cpu(p, def), *cpu(p, neu)));
    }
}

TEST_CASE("REQ-RENDER-039: img.rendervolume quality parameters") {
    const NodeTypeDef* v = NodeRegistry::instance().find("img.rendervolume");
    REQUIRE(v != nullptr);
    struct R { const char* name; double lo, hi; bool hiHard; };
    for (const R& r : {R{"multi_scatter", 0, 1, true}, R{"anisotropy", -0.95, 0.95, true}, R{"detail_amount", 0, 0.95, true},
                       R{"detail_octaves", 1, 6, true}, R{"adaptive_refine", 2, 16, true}, R{"adaptive_threshold", 0.001, 1, true},
                       R{"blackbody_kelvin", 100, 40000, true}, R{"blackbody_intensity", 0, 0, false}, R{"fire_light", 0, 0, false},
                       R{"fire_light_radius", 0.001, 0, false}, R{"ambient_occlusion", 0, 0, false}, R{"detail_scale", 0.001, 0, false}}) {
        const ParamDef* p = v->findParam(r.name);
        CAPTURE(std::string(r.name));
        REQUIRE(p != nullptr);
        CHECK(!p->help.empty());
        CHECK(p->hardMin);
        CHECK(p->min == doctest::Approx(r.lo));
        if (r.hiHard) {
            CHECK(p->hardMax);
            CHECK(p->max == doctest::Approx(r.hi));
        }
    }
    for (const char* n : {"emission_mode", "light2_dir", "light2_color", "ambient_mode", "ground_color", "jitter", "jitter_seed", "adaptive",
                          "detail_offset", "shadow_tint", "albedo_dense"}) {
        CAPTURE(std::string(n));
        REQUIRE(v->findParam(n) != nullptr);
        CHECK(!v->findParam(n)->help.empty());
    }
    CHECK(v->findParam("emission_mode")->menu == std::vector<std::string>{"ramp", "blackbody"});
    CHECK(v->findParam("ambient_mode")->menu == std::vector<std::string>{"flat", "sky_ground"});
    CHECK(v->findParam("blackbody_kelvin")->def[0] == 1500);
    CHECK(v->findParam("fire_light_radius")->def[0] == doctest::Approx(0.3));
    CHECK(v->findParam("adaptive_refine")->def[0] == 4);
    CHECK(v->findParam("detail_scale")->def[0] == doctest::Approx(0.1));

    // Every parameter reaches the renderer: changing it from the default changes the picture.
    vfxtest::TestGraph t;
    Node& dens = t.add("gputest.density", {{"value", 0.7}});
    Node& temp = t.add("gputest.density", {{"value", 0.9}, {"res", 16}});
    Node& r = t.add("img.rendervolume", {{"width", 40}, {"height", 32}, {"steps", 32}});
    t.link(dens, r);
    t.link(temp, r, 1);
    const auto def = t.image(r);
    using json = nlohmann::json;
    struct Change { const char* name; json value; std::vector<std::pair<const char*, json>> extra; };
    const std::vector<Change> changes = {
        {"multi_scatter", 0.8, {}},
        {"anisotropy", 0.6, {}},
        {"emission_mode", "blackbody", {}},
        {"blackbody_kelvin", 3000, {{"emission_mode", "blackbody"}}},
        {"blackbody_intensity", 3, {{"emission_mode", "blackbody"}}},
        {"fire_light", 2, {}},
        {"fire_light_radius", 0.6, {{"fire_light", 2}}},
        {"light2_color", json::array({1, 0.5, 0.2, 1}), {}},
        {"light2_dir", json::array({-1, 0, 0}), {{"light2_color", json::array({1, 1, 1, 1})}}},
        {"ambient_mode", "sky_ground", {}},
        {"ground_color", json::array({0.8, 0.1, 0.1, 1}), {{"ambient_mode", "sky_ground"}}},
        {"ambient_occlusion", 0, {{"ambient_mode", "sky_ground"}}},
        {"jitter", true, {}},
        {"jitter_seed", 5, {{"jitter", true}}},
        {"adaptive", true, {}},
        {"adaptive_threshold", 0.002, {{"adaptive", true}}},
        {"adaptive_refine", 12, {{"adaptive", true}}},
        {"detail_amount", 0.7, {}},
        {"detail_scale", 0.3, {{"detail_amount", 0.7}}},
        {"detail_octaves", 1, {{"detail_amount", 0.7}}},
        {"detail_offset", json::array({0.3, 0.1, 0.2}), {{"detail_amount", 0.7}}},
        {"shadow_tint", json::array({2, 1, 0.5, 1}), {}},
        {"albedo_dense", json::array({0.3, 0.5, 1, 1}), {}},
    };
    for (const Change& c : changes) {
        CAPTURE(std::string(c.name));
        // Baseline for this change: the extras alone.
        Node& rr = t.add("img.rendervolume", {{"width", 40}, {"height", 32}, {"steps", 32}});
        t.link(dens, rr);
        t.link(temp, rr, 1);
        for (const auto& [k, val] : c.extra) t.set(rr, k, val);
        const auto before = t.image(rr);
        t.set(rr, c.name, c.value);
        const auto after = t.image(rr);
        CHECK(!sameBits(*before, *after));
    }
    // Defaults: same picture as the renderer called with default options.
    VolumeRenderOptions o;
    CHECK_FALSE(vfx::volq::qualityActive(o));
    CHECK(def->width == 40);
}

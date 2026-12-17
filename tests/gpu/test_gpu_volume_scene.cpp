// GPU fx.volume pass against renderSceneCpu (docs/spec/26-fx-volume.md §4.8): REQ-FXVOL-020..022. Both renderers take
// the volume setup (order, screen rectangles, the four most important lights, shading constants) from
// render/scene_volume_pass.h; the GPU marches in GLSL (src/gpu/gpu_scene_volume.cpp). Without a GPU every case
// requires the CPU fallback to be bit-identical to renderSceneCpu.
#include "gpu_test_common.h"

#include "core/image_io.h"
#include "core/scene.h"
#include "gpu/gpu_scene_volume.h"

#include <chrono>
#include <cmath>
#include <cstdlib>

using namespace gputest;

namespace {

bool haveGpu() {
    static const bool ok = gpuInfo().available;
    return ok;
}

constexpr double kMad = 0.01, kCoverage = 0.99;          // REQ-FXVOL-020
constexpr double kMadToon = 0.02, kCoverageToon = 0.98;

void dump(const std::string& name, const Image& cpu, const Image& gpu) {
    const char* dir = std::getenv("VFX_GPU_DUMP");
    if (!dir) return;
    std::string file = "fxvol_";
    for (char c : name) file += std::isalnum((unsigned char)c) ? c : '_';
    ImageWriteOptions w;
    w.srgbEncode = true;
    writeImageFile(std::string(dir) + "/" + file + "_cpu.png", cpu, w);
    writeImageFile(std::string(dir) + "/" + file + "_gpu.png", gpu, w);
}

std::shared_ptr<Image> gpuScene(const Scene& s, const SceneRenderOptions& o, std::string* reason = nullptr) {
    BackendScope b(RenderBackend::Gpu);
    auto img = renderScene(s, o);
    if (reason) *reason = renderFallbackReason();
    return img;
}

Diff parity(const std::string& name, const Scene& s, const SceneRenderOptions& o, double mad = kMad, double cov = kCoverage) {
    const auto cpu = renderSceneCpu(s, o);
    std::string reason;
    const auto gpu = gpuScene(s, o, &reason);
    if (!haveGpu()) {
        CHECK_MESSAGE(sameBits(*cpu, *gpu), name);
        return {};
    }
    CHECK_MESSAGE(reason.empty(), name << ": fell back: " << reason);
    const Diff d = compare(*cpu, *gpu);
    dump(name, *cpu, *gpu);
    MESSAGE(name << ": " << d.str());
    CHECK_MESSAGE(d.mad <= mad, name << ": " << d.str());
    CHECK_MESSAGE(d.coverage >= cov, name << ": " << d.str());
    return d;
}

std::shared_ptr<Volume> blob(int n = 32, Vec3 offset = Vec3(0), float scale = 1.5f) {
    auto v = std::make_shared<Volume>(n, n, n, 1, Vec3(-1) + offset, Vec3(1) + offset);
    for (int z = 0; z < n; ++z)
        for (int y = 0; y < n; ++y)
            for (int x = 0; x < n; ++x) {
                const Vec3 p = v->cellCenter(x, y, z) - offset;
                const float r = length(p - Vec3(0.15f, 0.1f, 0)) / 0.8f;
                float d = std::max(0.0f, 1.0f - r * r);
                d *= 0.65f + 0.35f * std::sin(p.x * 7.0f + p.y * 5.0f) * std::cos(p.z * 6.0f - p.y * 3.0f);
                v->data[v->index(x, y, z)] = std::max(0.0f, d) * scale;
            }
    return v;
}
std::shared_ptr<Volume> constBox(float value, Vec3 bmin, Vec3 bmax, int n = 8) {
    auto v = std::make_shared<Volume>(n, n, n, 1, bmin, bmax);
    std::fill(v->data.begin(), v->data.end(), value);
    return v;
}

SceneItem volItem(VolumePtr density, float sigma = 6, Vec3 albedo = Vec3(0.9f), const char* name = "vol") {
    SceneItem it;
    it.name = name;
    it.layerType = "volume";
    it.kind = SceneItemKind::Volume;
    it.material.blend = SceneBlend::Premultiplied;
    auto v = std::make_shared<SceneVolume>();
    v->density = density;
    v->shading.densityScale = sigma;
    v->shading.albedo = albedo;
    it.volume = v;
    return it;
}
SceneVolume& sv(SceneItem& it) { return const_cast<SceneVolume&>(*it.volume); }

std::shared_ptr<Geometry> quadZ(Vec3 c, float half) {
    auto g = std::make_shared<Geometry>();
    addQuad(*g, c, Vec3(half, 0, 0), Vec3(0, half, 0), Vec3(1), 1.0f);
    return g;
}
SceneItem mesh(Vec3 c, float half, Vec4 tint, SceneBlend blend, bool lit, const char* name) {
    SceneItem it;
    it.name = name;
    it.kind = SceneItemKind::Mesh;
    it.geometry = quadZ(c, half);
    it.material.blend = blend;
    it.material.lit = lit;
    it.material.tint = tint;
    return it;
}

Scene baseScene() {
    Scene s;
    s.environment.background = Vec4(0.05f, 0.06f, 0.08f, 1);
    s.environment.ambient = Vec3(0.2f, 0.22f, 0.26f);
    s.environment.ground = true;
    s.environment.groundHeight = -1.2f;
    s.post.tonemap = ScenePost::Tonemap::Aces;
    SceneLight sun;
    sun.type = SceneLight::Type::Directional;
    sun.direction = Vec3(-0.4f, -0.8f, -0.45f);
    sun.intensity = 1.5f;
    s.lights.push_back(sun);
    return s;
}
SceneRenderOptions opts(int size = 160, int ss = 1) {
    SceneRenderOptions o;
    o.width = o.height = size;
    o.supersample = ss;
    o.autoFrame = false;
    o.applyPost = true;
    o.camera.target = Vec3(0, 0, 0);
    o.camera.yaw = 25;
    o.camera.pitch = 12;
    o.camera.distance = 5;
    o.camera.fovY = 40;
    return o;
}

} // namespace

TEST_CASE("REQ-FXVOL-020: GPU parity of volume layers") {
    if (!haveGpu()) MESSAGE("no GPU: checking that the fallback equals the CPU renderer");
    SUBCASE("single lit volume") {
        Scene s = baseScene();
        s.items.push_back(volItem(blob()));
        parity("single lit volume", s, opts());
    }
    SUBCASE("point light inside") {
        Scene s = baseScene();
        s.items.push_back(volItem(blob(), 4));
        SceneLight p;
        p.type = SceneLight::Type::Point;
        p.position = Vec3(0.2f, 0.1f, 0.1f);
        p.color = Vec3(1, 0.6f, 0.3f);
        p.intensity = 4;
        p.radius = 1.5f;
        s.lights.push_back(p);
        parity("point light inside", s, opts());
    }
    SUBCASE("opaque hold-out") {
        Scene s = baseScene();
        s.items.push_back(volItem(blob()));
        s.items.push_back(mesh(Vec3(0.3f, 0, 0.1f), 0.5f, Vec4(0.6f, 0.4f, 0.3f, 1), SceneBlend::Opaque, true, "wall"));
        parity("opaque hold-out", s, opts());
    }
    SUBCASE("two volumes") {
        Scene s = baseScene();
        s.items.push_back(volItem(blob(24, Vec3(-0.6f, 0, -0.5f)), 5, Vec3(0.9f, 0.7f, 0.6f), "a"));
        s.items.push_back(volItem(blob(24, Vec3(0.6f, 0.2f, 0.5f)), 5, Vec3(0.6f, 0.7f, 0.9f), "b"));
        parity("two volumes", s, opts());
    }
    SUBCASE("translucent layers per_pixel and behind") {
        for (bool behind : {false, true}) {
            Scene s = baseScene();
            s.environment.volumeBehindTranslucency = behind;
            s.items.push_back(volItem(blob()));
            s.items.push_back(mesh(Vec3(0, 0.2f, 1.2f), 0.6f, Vec4(1, 0.5f, 0.2f, 0.5f), SceneBlend::Alpha, false, "front"));
            s.items.push_back(mesh(Vec3(0.2f, 0, 0.0f), 0.5f, Vec4(0.2f, 0.6f, 1, 0.7f), SceneBlend::Alpha, false, "inside"));
            s.items.push_back(mesh(Vec3(-0.3f, 0.1f, -1.3f), 0.7f, Vec4(0.3f, 1, 0.4f, 0.8f), SceneBlend::Additive, false, "behind"));
            s.items.push_back(mesh(Vec3(0.4f, -0.3f, -0.6f), 0.4f, Vec4(0.5f, 0.3f, 0.8f, 0.6f), SceneBlend::Premultiplied, false, "premul"));
            parity(behind ? "translucent, behind_translucency" : "translucent, per_pixel", s, opts());
        }
    }
    SUBCASE("quality options") {
        Scene s = baseScene();
        SceneItem it = volItem(blob());
        SceneVolumeShading& sh = sv(it).shading;
        sh.multiScatter = 0.5f;
        sh.anisotropy = 0.4f;
        sh.shadowTint = Vec3(1.3f, 1, 0.8f);
        sh.skyAmbient = true;
        sh.groundColor = Vec3(0.3f, 0.2f, 0.1f);
        sh.detailAmount = 0.4f;
        sh.adaptive = true;
        sh.jitter = true;
        sh.albedoDense = Vec3(0.6f, 0.6f, 0.7f);
        s.items.push_back(it);
        parity("quality options", s, opts());
    }
    SUBCASE("blackbody + flame + fire light") {
        Scene s = baseScene();
        SceneItem it = volItem(blob(), 4, Vec3(0.5f));
        sv(it).temperature = blob(24, Vec3(0.05f, -0.1f, 0), 1.0f);
        sv(it).flame = blob(16, Vec3(0, -0.2f, 0), 0.6f);
        SceneVolumeShading& sh = sv(it).shading;
        sh.blackbody = true;
        sh.blackbodyKelvin = 1800;
        sh.blackbodyIntensity = 1.5f;
        sh.flameIntensity = 3;
        sh.fireLight = 1.0f;
        s.items.push_back(it);
        parity("blackbody + flame + fire light", s, opts());
        sh.blackbody = false;
        sh.fireLight = 0;
        parity("ramp emission + flame", s, opts());
    }
    SUBCASE("supersample 2") {
        Scene s = baseScene();
        s.items.push_back(volItem(blob()));
        s.items.push_back(mesh(Vec3(0.3f, 0, 0.1f), 0.5f, Vec4(0.6f, 0.4f, 0.3f, 1), SceneBlend::Opaque, true, "wall"));
        parity("supersample 2", s, opts(128, 2));
    }
    SUBCASE("rotated and scaled") {
        Scene s = baseScene();
        SceneItem it = volItem(blob());
        it.transform = Mat4::trs(Vec3(0.2f, -0.1f, 0.1f), Vec3(20, 35, -10), Vec3(1.2f, 0.7f, 0.9f), Vec3(0, -1, 0));
        s.items.push_back(it);
        parity("rotated and scaled", s, opts());
    }
    SUBCASE("five lights (four used)") {
        Scene s = baseScene();
        s.items.push_back(volItem(blob()));
        for (int i = 0; i < 4; ++i) {
            SceneLight p;
            p.type = SceneLight::Type::Point;
            p.position = Vec3(std::cos(i * 1.6f) * 1.2f, 0.3f * i - 0.4f, std::sin(i * 1.6f) * 1.2f);
            p.intensity = 1.0f + i;
            p.radius = 2.5f;
            s.lights.push_back(p);
        }
        parity("five lights", s, opts());
    }
    SUBCASE("toon") {
        Scene s = baseScene();
        SceneItem it = volItem(blob(), 6, Vec3(1));
        sv(it).shading.toon.enabled = true;
        s.items.push_back(it);
        s.items.push_back(mesh(Vec3(-0.3f, 0.1f, -1.3f), 0.7f, Vec4(0.3f, 1, 0.4f, 0.8f), SceneBlend::Alpha, false, "behind"));
        s.environment.volumeBehindTranslucency = false;
        parity("toon", s, opts(), kMadToon, kCoverageToon);
    }
}

TEST_CASE("REQ-FXVOL-021: GPU invariance and fallback") {
    if (!haveGpu()) {
        MESSAGE("no GPU: nothing to check beyond REQ-FXVOL-020's fallback identity");
        return;
    }
    Scene s = baseScene();
    s.environment.volumeBehindTranslucency = false;
    s.environment.ground = false; // the ground is centred under the content bounds, which a volume item extends
    s.items.push_back(mesh(Vec3(0, 0, -0.5f), 1.5f, Vec4(0.4f, 0.4f, 0.45f, 1), SceneBlend::Opaque, true, "wall"));
    s.items.push_back(mesh(Vec3(0, 0.2f, 0.5f), 0.6f, Vec4(1, 0.5f, 0.2f, 0.5f), SceneBlend::Alpha, false, "card"));
    const SceneRenderOptions o = opts();
    const int fog0 = gpu::testSceneVolumeFogPasses();
    std::string reason;
    const auto ref = gpuScene(s, o, &reason);
    REQUIRE(reason.empty());
    CHECK(gpu::testSceneVolumeFogPasses() == fog0); // no volumes: the plain translucent program, no fog pass

    SUBCASE("inert volumes are bit-identical") {
        for (int k = 0; k < 3; ++k) {
            CAPTURE(k);
            Scene q = s;
            SceneItem it = k == 0 ? volItem(constBox(0, Vec3(-1), Vec3(1)))                        // zero density
                         : k == 1 ? volItem(constBox(1, Vec3(30, 0, 0), Vec3(32, 2, 2)))           // off screen
                                  : volItem(constBox(1, Vec3(-1, -1, -3), Vec3(1, 1, -2)));        // behind the wall
            q.items.push_back(it);
            CHECK(sameBits(*ref, *gpuScene(q, o)));
        }
    }
    SUBCASE("a visible per_pixel volume uses the fog variant") {
        Scene q = s;
        q.items.push_back(volItem(blob()));
        gpuScene(q, o);
        CHECK(gpu::testSceneVolumeFogPasses() == fog0 + 1);
        q.environment.volumeBehindTranslucency = true;
        gpuScene(q, o);
        CHECK(gpu::testSceneVolumeFogPasses() == fog0 + 1);
    }
    SUBCASE("a volume above the GPU limits falls back to the CPU") {
        Scene q = s;
        auto big = std::make_shared<Volume>(1100, 4, 4, 1, Vec3(-1), Vec3(1)); // more than 1024 voxels on an axis
        std::fill(big->data.begin(), big->data.end(), 0.5f);
        q.items.push_back(volItem(big));
        std::string why;
        const auto img = gpuScene(q, o, &why);
        CHECK_FALSE(why.empty());
        CHECK(sameBits(*img, *renderSceneCpu(q, o)));
        std::string after;
        gpuScene(s, o, &after);
        CHECK(after.empty()); // the GPU stays available
        CHECK(gpuInfo().available);
    }
}

// per_pixel with volumes that emit but barely attenuate (review repro, docs/spec/26 §4.5): an emission-only box in
// front of translucent cards, on CPU and GPU. Front orthographic camera, no post: the red channel is linear radiance.
TEST_CASE("REQ-FXVOL-020: per_pixel emission of volumes that barely attenuate, CPU and GPU") {
    auto emitter = [](float density) {
        SceneItem it = volItem(constBox(density, Vec3(-1), Vec3(1)), 2, Vec3(0));
        sv(it).temperature = constBox(1, Vec3(-1), Vec3(1));
        sv(it).shading.emissionRamp = Ramp::colorKeys({{0.0f, Vec4(1, 0, 0, 1)}, {1.0f, Vec4(1, 0, 0, 1)}});
        sv(it).shading.emissionScale = 1;
        sv(it).shading.ambientScale = 0;
        return it;
    };
    SceneRenderOptions o;
    o.width = o.height = 32;
    o.autoFrame = false;
    o.applyPost = false;
    o.camera.yaw = 0;
    o.camera.pitch = 0;
    o.camera.distance = 6;
    o.camera.ortho = true;
    o.camera.orthoHeight = 4;
    auto scene = [&](float density) {
        Scene s;
        s.environment.background = Vec4(0, 0, 0, 0);
        s.environment.ambient = Vec3(0);
        s.environment.ground = false;
        s.environment.volumeBehindTranslucency = false;
        s.items.push_back(mesh(Vec3(0, 0, -5), 10, Vec4(0, 0, 0, 1), SceneBlend::Opaque, false, "wall"));
        s.items.push_back(emitter(density));
        return s;
    };
    for (float density : {0.0f, 1e-7f, 0.05f}) {
        CAPTURE(density);
        const Scene alone = scene(density);
        const float L = renderSceneCpu(alone, o)->at(16, 16).x;
        struct Case {
            const char* name;
            float z, alpha;
            SceneBlend blend;
            float expect; // red, as a fraction of the volume alone
        };
        const Case cases[] = {{"alpha card behind", -3, 0.8f, SceneBlend::Alpha, 1.0f},
                              {"premultiplied card behind", -3, 1.0f, SceneBlend::Premultiplied, 1.0f},
                              {"additive card behind", -3, 0.8f, SceneBlend::Additive, 1.0f},
                              {"alpha card in front", 1.5f, 0.8f, SceneBlend::Alpha, 0.2f},
                              {"alpha card in the middle", 0, 0.8f, SceneBlend::Alpha, density == 0.05f ? -1.0f : 0.6f}};
        for (const Case& c : cases) {
            const std::string caseName = c.name;
            CAPTURE(caseName);
            Scene s = alone;
            s.items.push_back(mesh(Vec3(0, 0, c.z), 10, Vec4(0, 0, 1, c.alpha), c.blend, false, "card"));
            const float cpu = renderSceneCpu(s, o)->at(16, 16).x;
            const float gpu = gpuScene(s, o)->at(16, 16).x;
            MESSAGE("density " << density << ", " << std::string(c.name) << ": volume alone R " << L << ", CPU R " << cpu << ", GPU R " << gpu);
            if (c.expect > 0) CHECK(cpu == doctest::Approx(c.expect * L).epsilon(2e-3));
            CHECK(gpu == doctest::Approx(cpu).epsilon(2e-3));
        }
        Scene s = alone;
        s.items.push_back(mesh(Vec3(0, 0, -3), 10, Vec4(0, 0, 1, 0.8f), SceneBlend::Alpha, false, "card"));
        s.items.push_back(mesh(Vec3(0.4f, 0.2f, 0.3f), 0.6f, Vec4(0.2f, 1, 0.3f, 0.6f), SceneBlend::Premultiplied, false, "inside"));
        parity(std::string("emission-only per_pixel, density ") + (density == 0 ? "0" : density < 1e-3f ? "1e-7" : "0.05"), s, o);
    }
}

TEST_CASE("REQ-FXVOL-021: a volume beyond the far plane is clipped on the GPU too") {
    if (!haveGpu()) {
        MESSAGE("no GPU: skipped");
        return;
    }
    Scene s;
    s.environment.background = Vec4(0, 0, 0, 0);
    s.environment.ambient = Vec3(0);
    s.environment.ground = false;
    s.environment.groundSize = 0.01f;
    SceneRenderOptions o;
    o.width = o.height = 32;
    o.autoFrame = false;
    o.applyPost = false;
    o.camera.yaw = 0;
    o.camera.pitch = 0;
    o.camera.distance = 6;
    o.camera.ortho = true;
    o.camera.orthoHeight = 4;
    o.camera.farZ = 10; // the plane z = -4
    const auto ref = gpuScene(s, o);
    Scene beyond = s;
    beyond.items.push_back(volItem(constBox(1, Vec3(-1, -1, -11), Vec3(1, 1, -9)), 2, Vec3(0.8f)));
    CHECK(sameBits(*ref, *gpuScene(beyond, o)));
    Scene straddle = s;
    SceneItem it = volItem(constBox(1, Vec3(-1, -1, -5), Vec3(1, 1, -3)), 2, Vec3(0));
    sv(it).temperature = constBox(1, Vec3(-1, -1, -5), Vec3(1, 1, -3));
    straddle.items.push_back(it);
    const Vec4 c = renderSceneCpu(straddle, o)->at(16, 16), g = gpuScene(straddle, o)->at(16, 16);
    MESSAGE("straddling the far plane: CPU premultiplied R " << c.x * c.w << ", GPU " << g.x * g.w);
    CHECK(g.x * g.w == doctest::Approx(c.x * c.w).epsilon(2e-3));
    CHECK(g.w == doctest::Approx(c.w).epsilon(2e-3));
}

TEST_CASE("REQ-FXVOL-022: GPU performance budget") {
    if (!haveGpu()) {
        MESSAGE("no GPU: skipped");
        return;
    }
    for (int n : {64, 128}) {
        CAPTURE(n);
        Scene s = baseScene();
        s.environment.ground = false;
        s.post.tonemap = ScenePost::Tonemap::None;
        s.items.push_back(volItem(blob(n), 4));
        SceneLight p;
        p.type = SceneLight::Type::Point;
        p.position = Vec3(0.5f, 0.5f, 0.5f);
        s.lights.push_back(p);
        SceneRenderOptions o = opts(512);
        o.applyPost = false;
        SceneRenderStats st;
        o.stats = &st;
        gpuScene(s, o); // warm-up: programs, uploads
        const auto t0 = std::chrono::steady_clock::now();
        gpuScene(s, o);
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        const auto t1 = std::chrono::steady_clock::now();
        SceneRenderStats cs;
        o.stats = &cs;
        renderSceneCpu(s, o);
        const double cpuMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t1).count();
        MESSAGE(n << "^3 at 512^2: GPU frame " << ms << " ms (volume pass " << st.volumeMs << " ms); CPU frame " << cpuMs << " ms (volume pass "
                  << cs.volumeMs << " ms)");
#ifdef NDEBUG
        CHECK(ms <= (n == 64 ? 80.0 : 160.0));
#endif
    }
}

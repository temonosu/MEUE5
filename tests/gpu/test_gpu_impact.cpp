// fx.impact on the GPU renderer against renderSceneCpu (docs/spec/29-impact.md §4, REQ-IMP-020): camera shake and fov punch
// go through both renderers' cameras, the screen effects are one shared CPU pass on the final picture.
#include "gpu_test_common.h"

#include "core/image_io.h"
#include "core/impact.h"
#include "core/scene.h"

#include <cmath>
#include <cstdlib>

using namespace gputest;

namespace {

Scene hitScene() {
    Scene s;
    auto glow = std::make_shared<Image>(64, 64);
    for (int y = 0; y < 64; ++y)
        for (int x = 0; x < 64; ++x) {
            const float u = (x + 0.5f) / 32 - 1, v = (y + 0.5f) / 32 - 1, g = std::max(0.0f, 1.0f - std::sqrt(u * u + v * v));
            glow->set(x, y, Vec4(g, g * g, 0.4f * g * g, g));
        }
    for (int i = 0; i < 5; ++i) {
        SceneItem it;
        it.kind = SceneItemKind::Decal;
        it.name = "glow" + std::to_string(i);
        it.transform = Mat4::translate(Vec3(-1.6f + 0.8f * i, 0, 0.5f * (i % 2))) * Mat4::scale(Vec3(0.9f, 0.5f, 0.9f));
        it.material.blend = i % 2 ? SceneBlend::Additive : SceneBlend::Alpha;
        it.material.texture = glow;
        it.material.emissive = 3;
        s.items.push_back(it);
    }
    SceneLight l;
    l.type = SceneLight::Type::Point;
    l.position = Vec3(0.5f, 0.8f, 0.4f);
    l.color = Vec3(1, 0.6f, 0.3f);
    l.intensity = 6;
    l.radius = 4;
    s.lights.push_back(l);
    s.environment.ground = true;
    s.environment.groundColor = Vec3(0.3f, 0.3f, 0.35f);
    s.environment.ambient = Vec3(0.15f, 0.16f, 0.2f);
    s.environment.background = Vec4(0.03f, 0.04f, 0.09f, 1);
    s.post.bloomIntensity = 0.6f;
    s.post.tonemap = ScenePost::Tonemap::Aces;
    s.camera.valid = true;
    s.hasEnvironment = true;
    return s;
}

SceneImpactEvent hit() {
    SceneImpactEvent e;
    e.name = "hit";
    e.center = Vec3(0.5f, 0.2f, 0);
    e.shakeOffset = 0.08f;
    e.shakeRotation = 1.2f;
    e.shakeDuration = 16;
    e.fovPunch = -5;
    e.fovDuration = 10;
    e.frameCount = 2;
    e.frameAmount = 1;
    e.frameThreshold = 0.6f;
    e.flashAmount = 0.8f;
    e.flashDuration = 6;
    e.flashFalloff = 0.85f;
    e.blurAmount = 0.12f;
    e.blurDuration = 10;
    e.chromaAmount = 0.012f;
    e.chromaDuration = 12;
    e.linesAmount = 0.8f;
    e.linesDuration = 8;
    e.lineInner = 0.45f;
    return e;
}

} // namespace

TEST_CASE("REQ-IMP-020: GPU and CPU agree with an active impact") {
    SceneRenderOptions o;
    o.width = 320;
    o.height = 180;
    o.autoFrame = false;
    o.camera.target = Vec3(0, 0.2f, 0);
    o.camera.yaw = 25;
    o.camera.pitch = 25;
    o.camera.distance = 5;
    o.camera.fovY = 40;
    struct Moment { std::string name; double age; double limit; };
    for (const Moment& m : {Moment{"impact", 0, 0.02}, Moment{"hold", 3, 0.01}, Moment{"recovery", 9, 0.01}}) {
        Scene s = hitScene();
        const Scene still = s;
        SceneImpactEvent e = hit();
        e.age = m.age;
        s.impact = evaluateImpactEvents({e}, 30);
        REQUIRE(s.impact.active);
        const auto cpu = renderSceneCpu(s, o);
        std::shared_ptr<Image> gpu, gpuStill, gpuIdle;
        std::string reason;
        {
            BackendScope b(RenderBackend::Gpu);
            gpu = renderScene(s, o);
            reason = renderFallbackReason();
            gpuStill = renderScene(still, o);
            Scene idle = still;
            e.age = -5;
            idle.impact = evaluateImpactEvents({e}, 30);
            gpuIdle = renderScene(idle, o);
        }
        CHECK(sameBits(*gpuStill, *gpuIdle)); // inactive = bit-identical on this backend, too
        if (!gpuInfo().available) {
            CHECK(sameBits(*cpu, *gpu));
            continue;
        }
        CHECK_MESSAGE(reason.empty(), m.name << ": fell back: " << reason);
        const Diff d = compare(*cpu, *gpu);
        MESSAGE(m.name << ": " << d.str());
        CHECK_MESSAGE(d.mad <= m.limit, m.name << ": " << d.str());
        CHECK(compare(*gpu, *gpuStill).mad > 0.002); // the effect is there at all
        if (const char* dir = std::getenv("VFX_GPU_DUMP")) {
            ImageWriteOptions w;
            w.srgbEncode = true;
            writeImageFile(std::string(dir) + "/impact_" + m.name + "_cpu.png", *cpu, w);
            writeImageFile(std::string(dir) + "/impact_" + m.name + "_gpu.png", *gpu, w);
        }
    }
}

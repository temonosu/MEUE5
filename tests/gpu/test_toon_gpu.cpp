// GPU parity of the volume toon shading: the ToonData G-buffer (the GPU marches it) and the toon images
// (the shared CPU resolve on top of the GPU G-buffer). Spec: docs/spec/25-toon.md §3.5 / §4 (REQ-TOON-013).
// Without a usable GPU every case checks the CPU fallback instead and says so.
#include "gpu_test_common.h"

#include <string>

using namespace gputest;

namespace {

bool toonHaveGpu() {
    static const bool ok = [] {
        const GpuInfo i = gpuInfo();
        if (!i.available) MESSAGE("GPU renderer unavailable (" << i.reason << "): checking the CPU fallback path only");
        return i.available;
    }();
    return ok;
}

struct Tol {
    double mad, coverage, big;
};
constexpr Tol kTolData{0.004, 0.995, 0.005};  // the G-buffer: same as the volume tolerances (REQ-GPU-008)
constexpr Tol kTolToon{0.004, 0.995, 0.005};  // the resolved toon image (measured worst case: big 0.04%, docs/spec/25-toon.md §4)

void toonParity(const char* name, const Volume& v, const VolumeRenderOptions& o, Tol tol) {
    const auto cpu = renderVolumeCpu(v, o);
    std::string reason;
    const auto gpu = gpuVolume(v, o, &reason);
    if (!toonHaveGpu()) {
        CHECK_MESSAGE(sameBits(*cpu, *gpu), name);
        CHECK_MESSAGE(!reason.empty(), name);
        return;
    }
    CHECK_MESSAGE(reason.empty(), std::string(name) << ": fell back: " << reason);
    const Diff d = compare(*cpu, *gpu);
    MESSAGE(std::string(name) << ": " << d.str());
    CHECK_MESSAGE(d.mad <= tol.mad, std::string(name) << ": " << d.str());
    CHECK_MESSAGE(d.coverage >= tol.coverage, std::string(name) << ": " << d.str());
    CHECK_MESSAGE(d.big <= tol.big, std::string(name) << ": " << d.str());
}

VolumeRenderOptions toonBase(int w = 128, int h = 112) {
    VolumeRenderOptions o;
    o.width = w;
    o.height = h;
    o.camera.yaw = 25;
    o.camera.pitch = 10;
    o.densityScale = 14;
    o.lightDir = Vec3(0.6f, -0.7f, -0.2f);
    return o;
}

} // namespace

TEST_CASE("REQ-TOON-013: the toon G-buffer and toon images match the CPU on the GPU") {
    const Volume s = sphereVolume(32), p = plumeVolume(40), temp = plumeVolume(40, true);
    VolumeRenderOptions o = toonBase();
    o.output = VolumeOutput::ToonData;
    toonParity("toon data, sphere", s, o, kTolData);
    toonParity("toon data, plume", p, o, kTolData);
    o.temperature = &temp;
    o.emissionScale = 2;
    toonParity("toon data, plume + heat", p, o, kTolData);
    o.jitter = true;
    o.adaptive = true;
    o.detailAmount = 0.3f;
    o.multiScatter = 0.5f;
    toonParity("toon data, jitter + adaptive + detail + multi-scatter", p, o, kTolData);
    o.camera.ortho = true;
    o.toon.alphaThreshold = 0.3f;
    toonParity("toon data, ortho, threshold 0.3", p, o, kTolData);

    VolumeRenderOptions t = toonBase();
    t.toon.enabled = true;
    toonParity("toon beauty, defaults (3 bands, outline 1.5, inner 1)", p, t, kTolToon);
    t.output = VolumeOutput::Alpha;
    toonParity("toon alpha", p, t, kTolToon);
    t.output = VolumeOutput::Beauty;
    t.toon.bands = 2;
    t.toon.outlineWidth = 3;
    t.toon.outlineOutside = true;
    t.toon.innerLineWidth = 2;
    t.toon.rimWidth = 2;
    t.toon.smoothing = 2;
    t.background = Vec4(0.2f, 0.25f, 0.3f, 1);
    toonParity("toon beauty, outside outline, inner 2, rim, smoothing, opaque bg", p, t, kTolToon);
    t.background = Vec4(0, 0, 0, 0);
    t.temperature = &temp;
    t.emissionScale = 3;
    t.toon.emissionBands = 4;
    t.toon.bandSoftness = 0.2f;
    t.toon.hardAlpha = false;
    toonParity("toon fire, soft opacity, band softness", p, t, kTolToon);
    t.jitter = true;
    t.detailAmount = 0.25f;
    t.toon.hardAlpha = true;
    t.toon.alphaSoftness = 0.1f;
    toonParity("toon fire, jitter + detail, alpha softness", p, t, kTolToon);
}

TEST_CASE("REQ-TOON-013: repeated GPU toon renders are bit-identical") {
    const Volume p = plumeVolume(32), temp = plumeVolume(32, true);
    VolumeRenderOptions t = toonBase(96, 96);
    t.toon.enabled = true;
    t.temperature = &temp;
    t.jitter = true;
    t.toon.rimWidth = 1.5f;
    std::string reason;
    const auto a = gpuVolume(p, t, &reason);
    if (toonHaveGpu()) CHECK(reason.empty());
    for (int i = 0; i < 2; ++i) CHECK(sameBits(*gpuVolume(p, t), *a));
}

// Toon dissolve (REQ-TOON-040): the hard erosion edge band of scene layers and decals on the GPU, with the
// scene tolerances of REQ-GPU-013 (hard thresholds: big <= 1%, as "erosion hard" there).
TEST_CASE("REQ-TOON-040: hard erosion edge band matches the CPU on the GPU") {
    auto noise = [](int n, float seed) {
        auto img = std::make_shared<Image>(n, n);
        for (int y = 0; y < n; ++y)
            for (int x = 0; x < n; ++x) {
                const float fx = 6.2831853f * x / n, fy = 6.2831853f * y / n;
                const float a = 0.5f + 0.25f * std::sin(fx * 2 + seed) * std::cos(fy * 3) + 0.25f * std::sin(fx * 5 + fy * 4 + seed * 0.3f);
                img->set(x, y, Vec4(a, a, a, 1));
            }
        return img;
    };
    Scene s;
    s.hasEnvironment = true;
    s.environment.ground = true;
    s.environment.groundSize = 6;
    s.environment.background = Vec4(0.05f, 0.06f, 0.08f, 1);
    SceneLight sun;
    sun.type = SceneLight::Type::Directional;
    sun.direction = Vec3(-0.3f, -0.8f, -0.5f);
    sun.intensity = 0.8f;
    s.lights.push_back(sun);
    // Alpha torus with a solid (hard) edge band, and an additive quad with a soft mask but a hard band.
    SceneItem t;
    t.name = "torus";
    t.kind = SceneItemKind::Mesh;
    t.geometry = std::make_shared<Geometry>(torus(16, 32, 0.8f, 0.3f));
    t.transform = Mat4::translate(Vec3(0, 0.45f, 0));
    t.material.blend = SceneBlend::Alpha;
    t.material.tint = Vec4(0.6f, 0.8f, 1.0f, 0.9f);
    t.material.erosionTexture = noise(64, 1);
    t.material.erosionThreshold = 0.45f;
    t.material.erosionSoftness = 0;
    t.material.edgeColor = Vec4(3, 1, 0.2f, 1);
    t.material.edgeWidth = 0.1f;
    t.material.edgeHard = true;
    s.items.push_back(t);
    SceneItem q;
    q.name = "quad";
    q.kind = SceneItemKind::Mesh;
    auto qg = std::make_shared<Geometry>();
    addQuad(*qg, Vec3(0, 0.6f, -0.6f), Vec3(1.1f, 0, 0), Vec3(0, 0.6f, 0), Vec3(1, 0.7f, 0.4f), 1.0f);
    q.geometry = qg;
    q.material.blend = SceneBlend::Additive;
    q.material.erosionTexture = noise(64, 3);
    q.material.erosionThreshold = 0.4f;
    q.material.erosionSoftness = 0.08f;
    q.material.edgeColor = Vec4(0.2f, 1.5f, 3, 1);
    q.material.edgeWidth = 0.12f;
    q.material.edgeHard = true;
    s.items.push_back(q);
    // A decal on the ground with a hard band (its own CPU / GPU code path).
    SceneItem d;
    d.name = "decal";
    d.layerType = "decal";
    d.kind = SceneItemKind::Decal;
    Mat4 basis; // u = +X, normal = +Y, v = +Z
    basis.m[0] = 1; basis.m[1] = 0; basis.m[2] = 0;
    basis.m[4] = 0; basis.m[5] = 1; basis.m[6] = 0;
    basis.m[8] = 0; basis.m[9] = 0; basis.m[10] = 1;
    d.transform = Mat4::translate(Vec3(0.2f, 0, 0.3f)) * basis * Mat4::scale(Vec3(2, 1, 2));
    d.material.blend = SceneBlend::Alpha;
    d.material.lit = true;
    d.material.tint = Vec4(0.1f, 0.08f, 0.06f, 1);
    d.material.emissionColor = Vec3(1, 0.35f, 0.08f);
    d.material.emissive = 1;
    d.material.erosionTexture = noise(64, 5);
    d.material.erosionThreshold = 0.4f;
    d.material.erosionSoftness = 0;
    d.material.edgeColor = Vec4(4, 1.2f, 0.2f, 1);
    d.material.edgeWidth = 0.1f;
    d.material.edgeHard = true;
    s.items.push_back(d);

    SceneRenderOptions o;
    o.width = 160;
    o.height = 120;
    o.applyPost = false;
    o.camera.yaw = 25;
    o.camera.pitch = 28;
    const auto cpu = renderSceneCpu(s, o);
    // The hard band must actually change the image (against the soft band).
    Scene soft = s;
    for (SceneItem& it : soft.items) it.material.edgeHard = false;
    const auto cpuSoft = renderSceneCpu(soft, o);
    CHECK_FALSE(sameBits(*cpu, *cpuSoft));
    std::shared_ptr<Image> gpu;
    std::string reason;
    {
        BackendScope b(RenderBackend::Gpu);
        gpu = renderScene(s, o);
        reason = renderFallbackReason();
    }
    if (!toonHaveGpu()) {
        CHECK(sameBits(*cpu, *gpu));
        CHECK(!reason.empty());
        return;
    }
    CHECK_MESSAGE(reason.empty(), "fell back: " << reason);
    const Diff dd = compare(*cpu, *gpu);
    MESSAGE("hard erosion edge: " << dd.str());
    CHECK(dd.mad <= 0.004);
    CHECK(dd.coverage >= 0.995);
    CHECK(dd.big <= 0.01);
}

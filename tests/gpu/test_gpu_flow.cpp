// GPU scene renderer against renderSceneCpu for flow-mapped layers (docs/spec/27-flowmap.md §4, REQ-FLOW-010).
#include "gpu_test_common.h"

#include "core/image_io.h"
#include "core/scene.h"

#include <cmath>
#include <cstdlib>

using namespace gputest;

namespace {

bool haveGpu() {
    static const bool ok = gpuInfo().available;
    return ok;
}

struct FTol {
    double mad, coverage, big;
};
constexpr FTol kTolFlow{0.004, 0.995, 0.01}; // the scene tolerances of docs/spec/18 §5 (REQ-GPU-013)

void dump(const std::string& name, const Image& cpu, const Image& gpu) {
    const char* dir = std::getenv("VFX_GPU_DUMP");
    if (!dir) return;
    std::string file = "flow_";
    for (char c : name) file += std::isalnum((unsigned char)c) ? c : '_';
    ImageWriteOptions w;
    w.srgbEncode = true;
    writeImageFile(std::string(dir) + "/" + file + "_cpu.png", cpu, w);
    writeImageFile(std::string(dir) + "/" + file + "_gpu.png", gpu, w);
}

void parity(const std::string& name, const Scene& s, const SceneRenderOptions& o) {
    const auto cpu = renderSceneCpu(s, o);
    std::shared_ptr<Image> gpu;
    std::string reason;
    {
        BackendScope b(RenderBackend::Gpu);
        gpu = renderScene(s, o);
        reason = renderFallbackReason();
    }
    if (!haveGpu()) {
        CHECK_MESSAGE(sameBits(*cpu, *gpu), name);
        return;
    }
    CHECK_MESSAGE(reason.empty(), name << ": fell back: " << reason);
    const Diff d = compare(*cpu, *gpu);
    dump(name, *cpu, *gpu);
    MESSAGE(name << ": " << d.str());
    CHECK_MESSAGE(d.mad <= kTolFlow.mad, name << ": " << d.str());
    CHECK_MESSAGE(d.coverage >= kTolFlow.coverage, name << ": " << d.str());
    CHECK_MESSAGE(d.big <= kTolFlow.big, name << ": " << d.str());
}

// Smooth tileable field (RG) with a phase-noise channel (B).
ImagePtr curlyFlow(int n) {
    auto img = std::make_shared<Image>(n, n);
    for (int y = 0; y < n; ++y)
        for (int x = 0; x < n; ++x) {
            const float fx = 6.2831853f * (float)x / (float)n, fy = 6.2831853f * (float)y / (float)n;
            const float vx = 0.7f * std::cos(fy * 2) + 0.3f * std::sin(fx + fy);
            const float vy = 0.6f * std::sin(fx * 2) - 0.3f * std::cos(fx - fy);
            const float b = 0.5f + 0.5f * std::sin(fx * 3 + 1.0f) * std::cos(fy * 2);
            img->set(x, y, Vec4(0.5f + 0.5f * vx, 0.5f + 0.5f * vy, b, 1));
        }
    return img;
}
// Rotational field around the centre.
ImagePtr vortexFlow(int n) {
    auto img = std::make_shared<Image>(n, n);
    for (int y = 0; y < n; ++y)
        for (int x = 0; x < n; ++x) {
            const float px = ((float)x + 0.5f) / (float)n - 0.5f, py = ((float)y + 0.5f) / (float)n - 0.5f;
            const float r = std::sqrt(px * px + py * py);
            const float k = r > 1e-4f ? std::min(1.0f, r * 4.0f) / r : 0.0f;
            img->set(x, y, Vec4(0.5f - 0.5f * py * k, 0.5f + 0.5f * px * k, 0, 1));
        }
    return img;
}
std::shared_ptr<Image> plasma(int n) {
    auto img = std::make_shared<Image>(n, n);
    for (int y = 0; y < n; ++y)
        for (int x = 0; x < n; ++x) {
            const float fx = 6.2831853f * (float)x / (float)n, fy = 6.2831853f * (float)y / (float)n;
            const float a = 0.5f + 0.3f * std::sin(fx * 3 + std::cos(fy * 2) * 2) + 0.2f * std::sin(fy * 5 - fx);
            img->set(x, y, Vec4(0.3f + 0.7f * a, 0.4f + 0.4f * a, 1.0f - 0.5f * a, 1));
        }
    return img;
}
// Plasma inside a disc with a transparent border (sprites clamp their lookups).
ImagePtr orb(int n) {
    auto img = plasma(n);
    for (int y = 0; y < n; ++y)
        for (int x = 0; x < n; ++x) {
            const float px = ((float)x + 0.5f) / (float)n - 0.5f, py = ((float)y + 0.5f) / (float)n - 0.5f;
            const float a = std::max(0.0f, 1.0f - std::sqrt(px * px + py * py) * 2.6f);
            Vec4 c = img->at(x, y);
            c.w = a;
            img->set(x, y, c);
        }
    return img;
}
ImagePtr erosionNoise(int n) {
    auto img = std::make_shared<Image>(n, n);
    for (int y = 0; y < n; ++y)
        for (int x = 0; x < n; ++x) {
            const float fx = 6.2831853f * (float)x / (float)n, fy = 6.2831853f * (float)y / (float)n;
            const float v = 0.5f + 0.3f * std::sin(fx * 2 + fy) * std::cos(fy * 3) + 0.2f * std::sin(fx * 5);
            img->set(x, y, Vec4(v, v, v, 1));
        }
    return img;
}

GeometryPtr beamRibbon(int n) {
    auto g = std::make_shared<Geometry>();
    Attribute& w = g->points.addFloat("width", 1, 0.3f);
    Attribute& u = g->points.addFloat("ribbonu");
    std::vector<int> ids;
    for (int i = 0; i < n; ++i) {
        const float t = (float)i / (float)(n - 1);
        const int k = g->addPoint(Vec3(-1.3f + 2.6f * t, 0.6f + 0.08f * std::sin(t * 9.0f), 0.2f * std::cos(t * 4.0f)));
        w.setFloat((size_t)k, 0.45f);
        u.setFloat((size_t)k, t * 2.0f);
        ids.push_back(k);
    }
    g->addPrim(ids, false);
    return g;
}

SceneRenderOptions opts(int w = 160, int h = 120) {
    SceneRenderOptions o;
    o.width = w;
    o.height = h;
    o.applyPost = false;
    o.camera.yaw = 20;
    o.camera.pitch = 15;
    return o;
}

Scene env() {
    Scene s;
    s.hasEnvironment = true;
    s.environment.ground = true;
    s.environment.groundSize = 6;
    s.environment.background = Vec4(0.05f, 0.06f, 0.08f, 1);
    SceneLight sun;
    sun.direction = Vec3(-0.3f, -0.8f, -0.5f);
    sun.intensity = 0.7f;
    s.lights.push_back(sun);
    return s;
}

} // namespace

TEST_CASE("REQ-FLOW-010: GPU flow maps match the CPU renderer") {
    for (float phase : {0.1f, 0.5f, 0.95f}) {
        CAPTURE(phase);
        const std::string ph = " phase " + std::to_string(phase).substr(0, 4);
        SUBCASE("mesh: base flow, phase noise, uv scroll and distortion") {
            Scene s = env();
            auto g = std::make_shared<Geometry>(torus(24, 48, 0.9f, 0.35f));
            SceneItem it;
            it.name = "torus";
            it.kind = SceneItemKind::Mesh;
            it.geometry = g;
            it.transform = Mat4::translate(Vec3(0, 0.6f, 0));
            it.material.blend = SceneBlend::Opaque;
            it.material.texture = plasma(64);
            it.material.uvOffset = Vec2(0.3f, -0.1f);
            it.material.distortionTexture = curlyFlow(32);
            it.material.distortionStrength = 0.03f;
            it.material.flowTexture = curlyFlow(32);
            it.material.flowStrength = 0.15f;
            it.material.flowPhase = phase;
            it.material.flowPhaseNoise = 0.7f;
            it.material.flowUvScale = Vec2(2, 1);
            it.material.flowUvOffset = Vec2(0.25f, 0.1f);
            s.items.push_back(it);
            parity("mesh base flow" + ph, s, opts());
        }
        SUBCASE("sprite: vortex flow") {
            Scene s = env();
            SceneItem it;
            it.name = "orb";
            it.kind = SceneItemKind::Sprites;
            auto g = std::make_shared<Geometry>();
            Attribute& ps = g->points.addFloat("pscale", 1, 0.5f);
            ps.setFloat((size_t)g->addPoint(Vec3(-0.5f, 0.7f, 0)), 0.55f);
            ps.setFloat((size_t)g->addPoint(Vec3(0.6f, 0.9f, 0.2f)), 0.4f);
            it.geometry = g;
            it.material.blend = SceneBlend::Additive;
            it.material.texture = orb(64);
            it.material.emissive = 1.5f;
            it.material.flowTexture = vortexFlow(64);
            it.material.flowStrength = 0.3f;
            it.material.flowPhase = phase;
            s.items.push_back(it);
            parity("sprite vortex flow" + ph, s, opts());
        }
        SUBCASE("beam: flow_target both with an erosion edge") {
            Scene s = env();
            SceneItem it;
            it.name = "beam";
            it.layerType = "beam";
            it.kind = SceneItemKind::Ribbons;
            it.geometry = beamRibbon(48);
            it.ribbonFacing = RibbonFacing::Camera;
            it.material.blend = SceneBlend::Alpha;
            it.material.doubleSided = true;
            it.material.texture = plasma(64);
            it.material.uvOffset = Vec2(-0.6f, 0);
            it.material.erosionTexture = erosionNoise(64);
            it.material.erosionThreshold = 0.4f;
            it.material.erosionSoftness = 0.12f;
            it.material.edgeColor = Vec4(0.3f, 1.5f, 3, 1);
            it.material.edgeWidth = 0.08f;
            it.material.flowTexture = curlyFlow(64);
            it.material.flowStrength = 0.25f;
            it.material.flowPhase = phase;
            it.material.flowPhaseNoise = 1.0f;
            it.material.flowBase = true;
            it.material.flowErosion = true;
            s.items.push_back(it);
            parity("beam both erosion" + ph, s, opts());
        }
    }
}

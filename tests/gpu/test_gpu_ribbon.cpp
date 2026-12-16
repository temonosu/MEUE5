// GPU scene renderer against renderSceneCpu for ribbon items (docs/spec/23-ribbons.md §3, REQ-RIB-004).
// Both renderers expand the ribbons with core/ribbon.h, so the geometry is identical by construction; the
// scenes cover the facing modes, textures and the material terms that differ for ribbons.
#include "gpu_test_common.h"

#include "core/image_io.h"
#include "core/ribbon.h"
#include "core/scene.h"

#include <cmath>
#include <cstdlib>

using namespace gputest;

namespace {

bool haveGpu() {
    static const bool ok = gpuInfo().available;
    return ok;
}

struct RTol {
    double mad, coverage, big;
};
constexpr RTol kTolRibbon{0.004, 0.995, 0.01}; // the scene tolerances of docs/spec/18 §5

void dump(const std::string& name, const Image& cpu, const Image& gpu) {
    const char* dir = std::getenv("VFX_GPU_DUMP");
    if (!dir) return;
    std::string file = "ribbon_";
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
    CHECK_MESSAGE(d.mad <= kTolRibbon.mad, name << ": " << d.str());
    CHECK_MESSAGE(d.coverage >= kTolRibbon.coverage, name << ": " << d.str());
    CHECK_MESSAGE(d.big <= kTolRibbon.big, name << ": " << d.str());
}

// `count` wavy ribbons of `n` points each with width / ribbonu / Cd / Alpha / N / side / twist.
GeometryPtr wavyRibbons(int count, int n, float width, float twistOverLength = 0, bool tileU = false) {
    auto g = std::make_shared<Geometry>();
    Attribute& w = g->points.addFloat("width", 1, 0.1f);
    Attribute& u = g->points.addFloat("ribbonu");
    Attribute& cd = g->points.addFloat("Cd", 3, 1.0f);
    Attribute& al = g->points.addFloat("Alpha", 1, 1.0f);
    Attribute& nn = g->points.addFloat("N", 3);
    Attribute& sd = g->points.addFloat("side", 3);
    Attribute& tw = g->points.addFloat("twist");
    for (int r = 0; r < count; ++r) {
        std::vector<int> ids;
        float s = 0;
        Vec3 prev;
        for (int i = 0; i < n; ++i) {
            const float t = (float)i / (float)(n - 1);
            const Vec3 p(-1.2f + 2.4f * t, 0.4f + 0.35f * (float)r + 0.15f * std::sin(t * 7.0f + (float)r), 0.3f * std::cos(t * 5.0f + (float)r));
            if (i > 0) s += length(p - prev);
            prev = p;
            const int k = g->addPoint(p);
            w.setFloat((size_t)k, width * (1.0f - 0.6f * t));
            u.setFloat((size_t)k, tileU ? s / 0.5f : t);
            cd.setVec3((size_t)k, Vec3(1.0f - 0.5f * t, 0.4f + 0.5f * t, 0.3f + 0.2f * (float)r));
            al.setFloat((size_t)k, 1.0f - 0.8f * t);
            nn.setVec3((size_t)k, normalize(Vec3(0.2f * std::sin(t * 3.0f), 1, 0.3f)));
            sd.setVec3((size_t)k, Vec3(0, 1, 0.4f * t));
            tw.setFloat((size_t)k, twistOverLength * t);
            ids.push_back(k);
        }
        g->addPrim(ids, false);
    }
    return g;
}

SceneItem ribbonItem(GeometryPtr g, SceneBlend blend, RibbonFacing facing = RibbonFacing::Camera) {
    SceneItem it;
    it.name = "ribbon";
    it.layerType = "ribbon";
    it.kind = SceneItemKind::Ribbons;
    it.geometry = std::move(g);
    it.ribbonFacing = facing;
    it.material.blend = blend;
    it.material.doubleSided = true;
    return it;
}

ImagePtr stripes(int n) {
    auto img = std::make_shared<Image>(n, n);
    for (int y = 0; y < n; ++y)
        for (int x = 0; x < n; ++x) {
            const float a = 0.5f + 0.5f * std::sin(6.2831853f * 2.0f * (float)x / (float)n);
            img->set(x, y, Vec4(0.3f + 0.7f * a, 0.5f, 1.0f - 0.6f * a, 0.4f + 0.6f * a));
        }
    return img;
}
ImagePtr noise(int n, uint32_t seed) {
    auto img = std::make_shared<Image>(n, n);
    for (int y = 0; y < n; ++y)
        for (int x = 0; x < n; ++x) {
            const float fx = 6.2831853f * (float)x / (float)n, fy = 6.2831853f * (float)y / (float)n;
            const float a = 0.5f + 0.25f * std::sin(fx * 2 + (float)seed) * std::cos(fy * 3) + 0.25f * std::sin(fx * 5 + fy * 4);
            const float b = 0.5f + 0.3f * std::cos(fx * 3 - fy * 2 + (float)seed) + 0.2f * std::sin(fy * 7);
            img->set(x, y, Vec4(a, b, 0.5f * (a + b), 1.0f));
        }
    return img;
}

SceneRenderOptions opts(int w = 160, int h = 120) {
    SceneRenderOptions o;
    o.width = w;
    o.height = h;
    o.applyPost = false;
    o.camera.yaw = 25;
    o.camera.pitch = 18;
    return o;
}

Scene env(bool ground = true) {
    Scene s;
    s.hasEnvironment = true;
    s.environment.ground = ground;
    s.environment.groundSize = 6;
    s.environment.background = Vec4(0.05f, 0.06f, 0.08f, 1);
    SceneLight sun;
    sun.direction = Vec3(-0.3f, -0.8f, -0.5f);
    sun.intensity = 0.7f;
    s.lights.push_back(sun);
    return s;
}

} // namespace

TEST_CASE("REQ-RIB-004: GPU ribbons match the CPU renderer") {
    SUBCASE("camera ribbon, textured, tiled and scrolled, alpha over the ground") {
        Scene s = env(true);
        SceneItem it = ribbonItem(wavyRibbons(2, 40, 0.3f, 0, true), SceneBlend::Alpha);
        it.material.texture = stripes(32);
        it.material.uvOffset = Vec2(0.37f, 0);
        s.items.push_back(it);
        parity("camera textured tile scroll", s, opts());
    }
    SUBCASE("normal-facing lit ribbon with a point light") {
        Scene s = env(true);
        SceneLight pt;
        pt.type = SceneLight::Type::Point;
        pt.position = Vec3(0.2f, 1.2f, 0.6f);
        pt.color = Vec3(1, 0.6f, 0.3f);
        pt.intensity = 6;
        pt.radius = 3;
        s.lights.push_back(pt);
        SceneItem it = ribbonItem(wavyRibbons(2, 48, 0.4f), SceneBlend::Opaque, RibbonFacing::Normal);
        it.material.lit = true;
        s.items.push_back(it);
        parity("normal lit", s, opts());
    }
    SUBCASE("side ribbon with twist over length") {
        Scene s = env(false);
        s.items.push_back(ribbonItem(wavyRibbons(3, 48, 0.35f, 180.0f), SceneBlend::Alpha, RibbonFacing::Side));
        SceneItem cam = ribbonItem(wavyRibbons(1, 32, 0.2f, 90.0f), SceneBlend::Alpha, RibbonFacing::Camera);
        cam.transform = Mat4::translate(Vec3(0, -0.3f, 0.4f));
        s.items.push_back(cam);
        parity("side + twist", s, opts());
    }
    SUBCASE("soft-band additive ribbons crossing sprites") {
        Scene s = env(false);
        SceneItem it = ribbonItem(wavyRibbons(3, 40, 0.3f), SceneBlend::Additive);
        it.material.emissive = 2.0f;
        s.items.push_back(it);
        auto g = std::make_shared<Geometry>(particles(60, 3, 0.1f));
        SceneItem sp;
        sp.name = "sprites";
        sp.kind = SceneItemKind::Sprites;
        sp.geometry = g;
        sp.material.blend = SceneBlend::Alpha;
        sp.transform = Mat4::translate(Vec3(0, 0.8f, 0));
        s.items.push_back(sp);
        parity("soft band additive + sprites", s, opts());
    }
    SUBCASE("erosion, edge, distortion and refraction") {
        Scene s = env(true);
        s.items.push_back(ribbonItem(wavyRibbons(1, 32, 0.6f), SceneBlend::Opaque, RibbonFacing::Normal));
        SceneItem it = ribbonItem(wavyRibbons(2, 40, 0.4f), SceneBlend::Alpha);
        it.transform = Mat4::translate(Vec3(0, 0.1f, 0.5f));
        it.material.texture = stripes(32);
        it.material.erosionTexture = noise(32, 1);
        it.material.erosionThreshold = 0.35f;
        it.material.erosionSoftness = 0.1f;
        it.material.edgeColor = Vec4(3, 1, 0.2f, 1);
        it.material.edgeWidth = 0.08f;
        it.material.distortionTexture = noise(32, 5);
        it.material.distortionStrength = 0.05f;
        it.material.refraction = 0.04f;
        s.items.push_back(it);
        parity("erosion edge distortion refraction", s, opts());
    }
    SUBCASE("orthographic camera") {
        Scene s = env(true);
        s.items.push_back(ribbonItem(wavyRibbons(3, 40, 0.3f), SceneBlend::Alpha));
        SceneRenderOptions o = opts();
        o.camera.ortho = true;
        parity("orthographic", s, o);
    }
    SUBCASE("perspective, ribbon through the near plane") {
        Scene s = env(true);
        SceneItem it = ribbonItem(wavyRibbons(2, 64, 0.3f), SceneBlend::Alpha);
        it.transform = Mat4::scale(Vec3(4, 1, 1));
        s.items.push_back(it);
        SceneRenderOptions o = opts();
        o.autoFrame = false;
        o.useSceneCamera = false;
        o.camera.target = Vec3(0, 0.6f, 0);
        o.camera.yaw = 80;
        o.camera.pitch = 5;
        o.camera.distance = 2.5f;
        o.camera.nearZ = 0.3f;
        parity("near plane clipping", s, o);
    }
}

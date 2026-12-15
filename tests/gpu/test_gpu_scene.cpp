// GPU scene renderer (renderScene) against the CPU reference renderSceneCpu: one scene per feature of
// docs/spec/19-effect-preview.md §4 (passes, blends, sorting, sprites, flipbooks, mips, every material term,
// grid, post). Spec: docs/spec/18-gpu-renderer.md REQ-GPU-013 and §5. The shipped complete-effect recipes
// are compared by the CLI-driven check described there (this test binary does not link the fx nodes).
#include "gpu_test_common.h"

#include "core/image_io.h"
#include "core/scene.h"

#include <cmath>
#include <cstdlib>

using namespace gputest;

namespace {

bool haveGpuScene() {
    static const bool ok = gpuInfo().available;
    return ok;
}

struct STol {
    double mad, coverage, big;
};
constexpr STol kTolScene{0.004, 0.995, 0.01};

void dumpScene(const std::string& name, const Image& cpu, const Image& gpu) {
    const char* dir = std::getenv("VFX_GPU_DUMP");
    if (!dir) return;
    std::string file = "scene_";
    for (char c : name) file += std::isalnum((unsigned char)c) ? c : '_';
    ImageWriteOptions w;
    w.srgbEncode = true;
    writeImageFile(std::string(dir) + "/" + file + "_cpu.png", cpu, w);
    writeImageFile(std::string(dir) + "/" + file + "_gpu.png", gpu, w);
}

double energy(const Image& im) {
    double s = 0;
    for (size_t i = 0; i < im.pixelCount(); ++i) s += (double)im.data[i * 4] * im.data[i * 4 + 3] + im.data[i * 4 + 1] * im.data[i * 4 + 3] + im.data[i * 4 + 2] * im.data[i * 4 + 3];
    return s;
}

Diff sceneParity(const std::string& name, const Scene& s, const SceneRenderOptions& o, STol tol = kTolScene) {
    const auto cpu = renderSceneCpu(s, o);
    std::shared_ptr<Image> gpu;
    std::string reason;
    {
        BackendScope b(RenderBackend::Gpu);
        gpu = renderScene(s, o);
        reason = renderFallbackReason();
    }
    if (!haveGpuScene()) {
        CHECK_MESSAGE(sameBits(*cpu, *gpu), name);
        CHECK_MESSAGE(!reason.empty(), name);
        return {};
    }
    CHECK_MESSAGE(reason.empty(), name << ": fell back: " << reason);
    const Diff d = compare(*cpu, *gpu);
    dumpScene(name, *cpu, *gpu);
    MESSAGE(name << ": " << d.str() << ", energy CPU " << energy(*cpu) << " GPU " << energy(*gpu));
    CHECK_MESSAGE(d.mad <= tol.mad, name << ": " << d.str());
    CHECK_MESSAGE(d.coverage >= tol.coverage, name << ": " << d.str());
    CHECK_MESSAGE(d.big <= tol.big, name << ": " << d.str());
    return d;
}

// ---------------------------------------------------------------- building blocks

GeometryPtr quadGeo(Vec3 c, Vec3 ax, Vec3 ay, Vec3 color = Vec3(1), float alpha = 1.0f) {
    auto g = std::make_shared<Geometry>();
    addQuad(*g, c, ax, ay, color, alpha);
    return g;
}

SceneItem meshItem(GeometryPtr g, SceneBlend blend, Vec4 tint = Vec4(1), const char* name = "mesh") {
    SceneItem it;
    it.name = name;
    it.kind = SceneItemKind::Mesh;
    it.geometry = std::move(g);
    it.material.blend = blend;
    it.material.tint = tint;
    return it;
}

SceneItem torusItem(SceneBlend blend, Vec4 tint, bool lit) {
    auto g = std::make_shared<Geometry>(torus(16, 32, 0.8f, 0.3f));
    SceneItem it = meshItem(g, blend, tint, "torus");
    it.material.lit = lit;
    return it;
}

// Particles with pscale, Cd, Alpha, v, spriterot and frame.
SceneItem spritesItem(int n, uint32_t seed, SceneBlend blend, float size = 0.12f) {
    auto g = std::make_shared<Geometry>();
    Attribute& ps = g->points.addFloat("pscale", 1);
    Attribute& cd = g->points.addFloat("Cd", 3, 1.0f);
    Attribute& al = g->points.addFloat("Alpha", 1, 1.0f);
    Attribute& v = g->points.addFloat("v", 3);
    Attribute& rot = g->points.addFloat("spriterot", 1);
    Attribute& fr = g->points.addFloat("frame", 1);
    uint32_t h = seed * 2654435761u + 1;
    auto rnd = [&] {
        h ^= h << 13;
        h ^= h >> 17;
        h ^= h << 5;
        return (float)(h & 0xffffff) / (float)0xffffff;
    };
    for (int i = 0; i < n; ++i) {
        const int p = g->addPoint(Vec3(rnd() * 2 - 1, rnd() * 1.6f - 0.2f, rnd() * 2 - 1));
        ps.setFloat((size_t)p, size * (0.4f + rnd()));
        cd.setVec3((size_t)p, Vec3(0.3f + rnd() * 0.7f, 0.3f + rnd() * 0.7f, 0.3f + rnd() * 0.7f));
        al.setFloat((size_t)p, 0.3f + 0.7f * rnd());
        v.setVec3((size_t)p, Vec3(rnd() * 4 - 2, rnd() * 4 - 1, rnd() * 4 - 2));
        rot.setFloat((size_t)p, rnd() * 360.0f);
        fr.setFloat((size_t)p, rnd() * 15.0f);
    }
    SceneItem it;
    it.name = "sprites";
    it.kind = SceneItemKind::Sprites;
    it.geometry = g;
    it.material.blend = blend;
    return it;
}

ImagePtr checker(int n, int cell, Vec4 a, Vec4 b) {
    auto img = std::make_shared<Image>(n, n);
    for (int y = 0; y < n; ++y)
        for (int x = 0; x < n; ++x) img->set(x, y, (((x / cell) + (y / cell)) & 1) ? a : b);
    return img;
}
// cols x rows atlas, every cell a different colour with a soft radial alpha.
ImagePtr atlas(int cols, int rows, int cellPx) {
    auto img = std::make_shared<Image>(cols * cellPx, rows * cellPx);
    for (int y = 0; y < img->height; ++y)
        for (int x = 0; x < img->width; ++x) {
            const int c = x / cellPx, r = y / cellPx, k = r * cols + c;
            const float u = ((x % cellPx) + 0.5f) / cellPx - 0.5f, v = ((y % cellPx) + 0.5f) / cellPx - 0.5f;
            const float a = std::max(0.0f, 1.0f - 2.2f * std::sqrt(u * u + v * v));
            img->set(x, y, Vec4(0.2f + 0.8f * (k % 3) / 2.0f, 0.2f + 0.8f * ((k / 3) % 3) / 2.0f, 0.2f + 0.8f * (float)k / (cols * rows), a));
        }
    return img;
}
// Smooth pseudo-random field in [0, 1] (RGBA all set), tileable.
ImagePtr noiseTex(int n, uint32_t seed) {
    auto img = std::make_shared<Image>(n, n);
    for (int y = 0; y < n; ++y)
        for (int x = 0; x < n; ++x) {
            const float fx = 6.2831853f * x / n, fy = 6.2831853f * y / n;
            const float a = 0.5f + 0.25f * std::sin(fx * 2 + seed) * std::cos(fy * 3) + 0.25f * std::sin(fx * 5 + fy * 4 + seed * 0.3f);
            const float b = 0.5f + 0.3f * std::cos(fx * 3 - fy * 2 + seed) + 0.2f * std::sin(fy * 7);
            img->set(x, y, Vec4(a, b, 0.5f * (a + b), 1.0f));
        }
    return img;
}

SceneRenderOptions baseOpts(int w = 160, int h = 120) {
    SceneRenderOptions o;
    o.width = w;
    o.height = h;
    o.applyPost = false;
    o.camera.yaw = 25;
    o.camera.pitch = 18;
    return o;
}

Scene withEnv(bool ground = true) {
    Scene s;
    s.hasEnvironment = true;
    s.environment.ground = ground;
    s.environment.groundSize = 6;
    s.environment.backgroundGradient = true;
    s.environment.background = Vec4(0.05f, 0.06f, 0.08f, 1);
    s.environment.backgroundTop = Vec4(0.2f, 0.25f, 0.35f, 1);
    SceneLight sun;
    sun.type = SceneLight::Type::Directional;
    sun.direction = Vec3(-0.3f, -0.8f, -0.5f);
    sun.intensity = 0.7f;
    s.lights.push_back(sun);
    SceneLight pt;
    pt.type = SceneLight::Type::Point;
    pt.position = Vec3(0.3f, 0.6f, 0.4f);
    pt.color = Vec3(1, 0.6f, 0.3f);
    pt.intensity = 6;
    pt.radius = 3;
    s.lights.push_back(pt);
    return s;
}

} // namespace

TEST_CASE("REQ-GPU-013: renderScene passes, camera, background and blends") {
    SUBCASE("empty scene, transparent and opaque backgrounds") {
        Scene s;
        SceneRenderOptions o = baseOpts(48, 32);
        sceneParity("empty", s, o);
        o.overrideBackground = true;
        o.background = Vec4(0.2f, 0.3f, 0.4f, 0.5f);
        sceneParity("empty, half-transparent override", s, o);
    }
    SUBCASE("lit ground with directional + point light, gradient background, scene camera") {
        Scene s = withEnv(true);
        s.items.push_back(torusItem(SceneBlend::Opaque, Vec4(0.8f, 0.7f, 0.6f, 1), true));
        sceneParity("ground + lights + lit torus", s, baseOpts());
        s.camera.valid = true;
        s.camera.target = Vec3(0, 0.3f, 0);
        s.camera.yaw = -40;
        s.camera.pitch = 30;
        s.camera.distance = 4;
        s.camera.fovY = 45;
        sceneParity("scene camera", s, baseOpts());
        SceneRenderOptions o = baseOpts();
        o.camera.ortho = true;
        o.useSceneCamera = false;
        sceneParity("orthographic", s, o);
    }
    SUBCASE("blend modes, sorting and sort priority") {
        Scene s = withEnv(true);
        s.items.push_back(meshItem(quadGeo(Vec3(0, 0.5f, -0.5f), Vec3(0.8f, 0, 0), Vec3(0, 0.5f, 0), Vec3(0.2f, 0.4f, 0.9f)), SceneBlend::Opaque));
        SceneItem a = meshItem(quadGeo(Vec3(-0.3f, 0.6f, 0.1f), Vec3(0.5f, 0, 0), Vec3(0, 0.4f, 0), Vec3(1, 0.2f, 0.1f), 0.5f), SceneBlend::Alpha);
        SceneItem b = meshItem(quadGeo(Vec3(0.3f, 0.5f, 0.3f), Vec3(0.5f, 0, 0), Vec3(0, 0.4f, 0), Vec3(0.1f, 1, 0.2f), 0.6f), SceneBlend::Additive);
        SceneItem c = meshItem(quadGeo(Vec3(0.0f, 0.4f, -0.8f), Vec3(0.4f, 0, 0), Vec3(0, 0.6f, 0), Vec3(0.5f, 0.3f, 0.9f), 0.4f), SceneBlend::Premultiplied);
        c.sortPriority = 2; // behind, but drawn last
        s.items.push_back(a);
        s.items.push_back(b);
        s.items.push_back(c);
        s.items.push_back(torusItem(SceneBlend::Alpha, Vec4(0.9f, 0.8f, 0.3f, 0.35f), false));
        sceneParity("opaque / alpha / additive / premultiplied + priority", s, baseOpts());
        SceneRenderOptions o = baseOpts();
        o.supersample = 2;
        o.overrideBackground = true;
        o.background = Vec4(0, 0, 0, 0);
        s.environment.ground = false;
        sceneParity("transparent background, supersample 2", s, o);
    }
    SUBCASE("grid") {
        Scene s = withEnv(false);
        s.items.push_back(torusItem(SceneBlend::Opaque, Vec4(0.6f, 0.6f, 0.6f, 1), true));
        SceneRenderOptions o = baseOpts();
        o.showGrid = true;
        sceneParity("grid", s, o);
        s.environment.ground = true;
        sceneParity("grid over ground", s, o);
    }
}

TEST_CASE("REQ-GPU-013: renderScene sprites, flipbooks and textures") {
    Scene s = withEnv(true);
    SUBCASE("facings: camera (rotated), velocity (stretched), horizontal; soft disc") {
        for (SpriteFacing f : {SpriteFacing::Camera, SpriteFacing::Velocity, SpriteFacing::Horizontal}) {
            Scene t = s;
            SceneItem it = spritesItem(300, 3, SceneBlend::Alpha);
            it.facing = f;
            it.stretch = 0.08f;
            it.aspect = f == SpriteFacing::Velocity ? 0.5f : 1.3f;
            t.items.push_back(it);
            sceneParity(f == SpriteFacing::Camera ? "sprites camera" : f == SpriteFacing::Velocity ? "sprites velocity" : "sprites horizontal", t, baseOpts());
        }
        Scene t = s;
        t.items.push_back(spritesItem(2000, 5, SceneBlend::Additive, 0.05f));
        sceneParity("2000 additive sprites", t, baseOpts(), STol{0.004, 0.995, 0.01});
    }
    SUBCASE("flipbook with frame blend and motion vectors, per-point frame") {
        SceneItem it = spritesItem(120, 7, SceneBlend::Alpha, 0.2f);
        it.material.texture = atlas(4, 4, 32);
        it.material.subUVColumns = 4;
        it.material.subUVRows = 4;
        Scene t = s;
        t.items.push_back(it);
        sceneParity("flipbook blend", t, baseOpts());
        t.items.back().material.frameBlend = false;
        sceneParity("flipbook no blend", t, baseOpts());
        t.items.back().material.frameBlend = true;
        auto mv = std::make_shared<Image>(128, 128, Vec4(0.7f, 0.35f, 0, 1));
        t.items.back().material.motionVectors = mv;
        t.items.back().material.motionVectorScale = 0.1f;
        sceneParity("flipbook motion vectors", t, baseOpts());
    }
    SUBCASE("mesh texture: repeat, uv scale / offset, mip selection, flipbook on a mesh") {
        Scene t = s;
        SceneItem q = meshItem(quadGeo(Vec3(0, 0.5f, 0), Vec3(0.9f, 0, 0), Vec3(0, 0.5f, 0.4f)), SceneBlend::Opaque);
        q.material.texture = checker(256, 2, Vec4(1, 1, 1, 1), Vec4(0, 0, 0, 1));
        q.material.uvScale = Vec2(3, 2);
        q.material.uvOffset = Vec2(0.25f, 0.1f);
        t.items.push_back(q);
        sceneParity("mesh checker repeat + mips", t, baseOpts());
        t.items.back().material.texture = atlas(2, 2, 64);
        t.items.back().material.subUVColumns = 2;
        t.items.back().material.subUVRows = 2;
        t.items.back().material.frame = 1.4f;
        t.items.back().material.blend = SceneBlend::Alpha;
        sceneParity("mesh flipbook", t, baseOpts());
    }
    SUBCASE("six-way lighting") {
        SceneItem it = spritesItem(80, 9, SceneBlend::Alpha, 0.25f);
        auto pos = std::make_shared<Image>(64, 64), neg = std::make_shared<Image>(64, 64);
        for (int y = 0; y < 64; ++y)
            for (int x = 0; x < 64; ++x) {
                const float u = (x + 0.5f) / 64, v = (y + 0.5f) / 64;
                const float a = std::max(0.0f, 1.0f - 2.0f * std::hypot(u - 0.5f, v - 0.5f));
                pos->set(x, y, Vec4(u, 1 - v, 0.5f, a));
                neg->set(x, y, Vec4(1 - u, v, 0.3f, 0.4f * a));
            }
        it.material.sixWayPositive = pos;
        it.material.sixWayNegative = neg;
        it.material.emissionColor = Vec3(2, 0.8f, 0.2f);
        Scene t = s;
        t.items.push_back(it);
        sceneParity("six-way", t, baseOpts());
    }
}

TEST_CASE("REQ-GPU-013: renderScene material terms") {
    Scene s = withEnv(true);
    SceneItem dome = torusItem(SceneBlend::Alpha, Vec4(0.6f, 0.8f, 1.0f, 0.8f), false);
    dome.transform = Mat4::translate(Vec3(0, 0.45f, 0));
    SUBCASE("erosion with soft edge and edge colour; hard erosion") {
        Scene t = s;
        SceneItem it = dome;
        it.material.erosionTexture = noiseTex(64, 1);
        it.material.erosionThreshold = 0.45f;
        it.material.erosionSoftness = 0.08f;
        it.material.edgeColor = Vec4(3, 1, 0.2f, 1);
        it.material.edgeWidth = 0.1f;
        it.material.erosionUvScale = Vec2(2, 1);
        it.material.erosionUvOffset = Vec2(0.1f, 0.3f);
        t.items.push_back(it);
        sceneParity("erosion soft + edge", t, baseOpts());
        t.items.back().material.erosionSoftness = 0;
        sceneParity("erosion hard", t, baseOpts(), STol{0.004, 0.995, 0.01});
    }
    SUBCASE("distortion of base and erosion uv") {
        Scene t = s;
        SceneItem it = dome;
        it.material.texture = checker(64, 8, Vec4(1, 0.8f, 0.4f, 1), Vec4(0.2f, 0.3f, 0.9f, 0.6f));
        it.material.distortionTexture = noiseTex(64, 4);
        it.material.distortionStrength = 0.08f;
        it.material.distortionUvScale = Vec2(1.5f, 1.5f);
        it.material.distortionUvOffset = Vec2(0.2f, 0.5f);
        t.items.push_back(it);
        sceneParity("distortion", t, baseOpts());
    }
    SUBCASE("fresnel both signs, lit translucent mesh, unlit emissive") {
        for (float str : {1.0f, -0.7f}) {
            Scene t = s;
            SceneItem it = dome;
            it.material.fresnelPower = 2.5f;
            it.material.fresnelStrength = str;
            it.material.emissive = 1.7f;
            t.items.push_back(it);
            sceneParity(str > 0 ? "fresnel +" : "fresnel -", t, baseOpts());
        }
        Scene t = s;
        SceneItem it = dome;
        it.material.lit = true;
        it.material.doubleSided = false;
        t.items.push_back(it);
        sceneParity("lit translucent single-sided", t, baseOpts());
    }
    SUBCASE("depth fade against the ground and an opaque mesh") {
        Scene t = s;
        t.items.push_back(torusItem(SceneBlend::Opaque, Vec4(0.5f, 0.5f, 0.5f, 1), true));
        SceneItem it = spritesItem(150, 11, SceneBlend::Alpha, 0.3f);
        it.material.depthFade = 0.4f;
        t.items.push_back(it);
        sceneParity("depth fade", t, baseOpts());
    }
    SUBCASE("refraction: mesh normals and sprite (with and without distortion)") {
        Scene t = s;
        t.items.push_back(meshItem(quadGeo(Vec3(0, 0.6f, -0.6f), Vec3(1.2f, 0, 0), Vec3(0, 0.7f, 0)), SceneBlend::Opaque));
        t.items.back().material.texture = checker(64, 4, Vec4(1, 1, 1, 1), Vec4(0.1f, 0.1f, 0.1f, 1));
        SceneItem it = dome;
        it.material.refraction = 0.15f;
        it.material.tint = Vec4(1, 1, 1, 0.3f);
        t.items.push_back(it);
        sceneParity("refraction mesh", t, baseOpts());
        SceneItem sp = spritesItem(40, 13, SceneBlend::Additive, 0.3f);
        sp.material.refraction = 0.2f;
        t.items.back() = sp;
        sceneParity("refraction sprite", t, baseOpts());
        t.items.back().material.distortionTexture = noiseTex(32, 2);
        sceneParity("refraction sprite, distortion normals", t, baseOpts());
        t.environment.background.w = 0.0f; // transparent background: the refraction offset also moves alpha
        t.environment.backgroundTop.w = 0.0f;
        t.environment.ground = false;
        sceneParity("refraction over transparent background", t, baseOpts());
    }
}

TEST_CASE("REQ-GPU-013: renderScene post (exposure, bloom, tone mapping)") {
    Scene s = withEnv(true);
    SceneItem it = spritesItem(200, 21, SceneBlend::Additive, 0.08f);
    it.material.emissive = 6;
    s.items.push_back(it);
    s.items.push_back(torusItem(SceneBlend::Opaque, Vec4(0.7f, 0.7f, 0.7f, 1), true));
    SceneRenderOptions o = baseOpts(200, 150);
    sceneParity("HDR without post", s, o);
    o.exposure = 1.0f;
    sceneParity("viewer exposure", s, o);
    o.applyPost = true;
    s.post.exposure = -0.5f;
    s.post.bloomIntensity = 0.8f;
    s.post.bloomThreshold = 1.0f;
    s.post.bloomRadius = 0.03f;
    for (ScenePost::Tonemap tm : {ScenePost::Tonemap::Aces, ScenePost::Tonemap::Reinhard, ScenePost::Tonemap::None}) {
        s.post.tonemap = tm;
        const char* n = tm == ScenePost::Tonemap::Aces ? "bloom + ACES" : tm == ScenePost::Tonemap::Reinhard ? "bloom + Reinhard" : "bloom, no tone map";
        sceneParity(n, s, o);
    }
    // Bloom energy (spec 19 §4.6: within 3 %), measured without tone mapping.
    s.post.tonemap = ScenePost::Tonemap::None;
    if (haveGpuScene()) {
        const auto cpu = renderSceneCpu(s, o);
        BackendScope b(RenderBackend::Gpu);
        const auto gpu = renderScene(s, o);
        const double ec = energy(*cpu), eg = energy(*gpu);
        MESSAGE("bloom energy CPU " << ec << " GPU " << eg);
        CHECK(std::abs(eg - ec) <= 0.03 * ec);
    }
}

TEST_CASE("REQ-GPU-013: renderScene determinism, stats and limits") {
    Scene s = withEnv(true);
    s.items.push_back(spritesItem(500, 31, SceneBlend::Alpha));
    SceneRenderOptions o = baseOpts();
    SceneRenderStats st;
    o.stats = &st;
    BackendScope b(RenderBackend::Gpu);
    const auto a = renderScene(s, o);
    const auto c = renderScene(s, o);
    CHECK(sameBits(*a, *c));
    if (haveGpuScene()) {
        CHECK(renderFallbackReason().empty());
        CHECK(st.totalMs > 0);
        CHECK(st.sprites == 500);
        // Above the internal-size limit the GPU declines and the CPU draws.
        SceneRenderOptions big = baseOpts(4200, 8);
        big.stats = nullptr;
        const auto img = renderScene(s, big);
        CHECK(renderFallbackReason().find("does not support") != std::string::npos);
        CHECK(sameBits(*img, *renderSceneCpu(s, big)));
    }
}

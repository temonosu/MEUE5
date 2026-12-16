// GPU decal pass against renderSceneCpu (docs/spec/24-decals.md §4.5, REQ-DECAL-020). Both renderers take the
// decal setup (box transform, axes, LODs, order) from render/scene_decal.h; the scenes cover colour, normal
// maps with point + directional lights, glow + erosion edges, priorities, supersampling and a mesh receiver.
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

constexpr double kMad = 0.01, kCoverage = 0.99; // docs/spec/24 REQ-DECAL-020

void dump(const std::string& name, const Image& cpu, const Image& gpu) {
    const char* dir = std::getenv("VFX_GPU_DUMP");
    if (!dir) return;
    std::string file = "decal_";
    for (char c : name) file += std::isalnum((unsigned char)c) ? c : '_';
    ImageWriteOptions w;
    w.srgbEncode = true;
    writeImageFile(std::string(dir) + "/" + file + "_cpu.png", cpu, w);
    writeImageFile(std::string(dir) + "/" + file + "_gpu.png", gpu, w);
}

Diff parity(const std::string& name, const Scene& s, const SceneRenderOptions& o) {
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
        return {};
    }
    CHECK_MESSAGE(reason.empty(), name << ": fell back: " << reason);
    const Diff d = compare(*cpu, *gpu);
    dump(name, *cpu, *gpu);
    MESSAGE(name << ": " << d.str());
    CHECK_MESSAGE(d.mad <= kMad, name << ": " << d.str());
    CHECK_MESSAGE(d.coverage >= kCoverage, name << ": " << d.str());
    return d;
}

// The transform fx.decal builds (docs/spec/24 §3.4).
SceneItem decalItem(Vec3 pos, Vec3 normal, float rotDeg, float size, float aspect, float depth, const char* name = "decal") {
    SceneItem it;
    it.name = name;
    it.layerType = "decal";
    it.kind = SceneItemKind::Decal;
    const Vec3 n = normalize(normal);
    const Vec3 ref = std::abs(n.x) > 0.99f ? Vec3(0, 0, 1) : Vec3(1, 0, 0);
    const Vec3 X = normalize(ref - n * dot(ref, n)), Z = cross(X, n);
    Mat4 b;
    b.m[0] = X.x; b.m[1] = X.y; b.m[2] = X.z;
    b.m[4] = n.x; b.m[5] = n.y; b.m[6] = n.z;
    b.m[8] = Z.x; b.m[9] = Z.y; b.m[10] = Z.z;
    it.transform = Mat4::translate(pos) * Mat4::rotateAxis(n, rotDeg * kPi / 180.0f) * b * Mat4::scale(Vec3(size, depth, size * aspect));
    it.material.blend = SceneBlend::Alpha;
    it.material.lit = true;
    return it;
}

// Stamp-like RGBA texture: coloured centre fading to a transparent border, with some structure.
ImagePtr stamp(int n, Vec3 col, uint32_t seed) {
    auto img = std::make_shared<Image>(n, n);
    for (int y = 0; y < n; ++y)
        for (int x = 0; x < n; ++x) {
            const float u = (x + 0.5f) / n - 0.5f, v = (y + 0.5f) / n - 0.5f;
            const float r = 2.0f * std::sqrt(u * u + v * v);
            const float wob = 0.5f + 0.5f * std::sin(9.0f * std::atan2(v, u) + (float)seed) * std::cos(13.0f * r);
            const float a = std::clamp(1.2f - r - 0.25f * wob, 0.0f, 1.0f);
            img->set(x, y, Vec4(col * (0.6f + 0.4f * wob), a));
        }
    return img;
}

// Tangent-space normal map of bumps (DirectX convention, +G = +v).
ImagePtr bumps(int n) {
    auto img = std::make_shared<Image>(n, n);
    for (int y = 0; y < n; ++y)
        for (int x = 0; x < n; ++x) {
            const float fx = 6.2831853f * 3 * x / n, fy = 6.2831853f * 3 * y / n;
            Vec3 t(0.6f * std::cos(fx) * std::sin(fy), 0.6f * std::sin(fx) * std::cos(fy), 1.0f);
            t = normalize(t);
            img->set(x, y, Vec4(t * 0.5f + Vec3(0.5f), 1));
        }
    return img;
}

ImagePtr radial(int n) {
    auto img = std::make_shared<Image>(n, n);
    for (int y = 0; y < n; ++y)
        for (int x = 0; x < n; ++x) {
            const float u = (x + 0.5f) / n - 0.5f, v = (y + 0.5f) / n - 0.5f;
            const float g = std::max(0.0f, 1.0f - 2.0f * std::sqrt(u * u + v * v)) * (0.85f + 0.15f * std::sin(40.0f * u) * std::sin(37.0f * v));
            img->set(x, y, Vec4(g, g, g, 1));
        }
    return img;
}

Scene env() {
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
    SceneLight pt;
    pt.type = SceneLight::Type::Point;
    pt.position = Vec3(0.4f, 0.5f, 0.3f);
    pt.color = Vec3(1, 0.6f, 0.3f);
    pt.intensity = 4;
    pt.radius = 3;
    s.lights.push_back(pt);
    return s;
}

SceneRenderOptions opts(int w = 160, int h = 120) {
    SceneRenderOptions o;
    o.width = w;
    o.height = h;
    o.applyPost = false;
    o.camera.yaw = 25;
    o.camera.pitch = 50;
    return o;
}

} // namespace

TEST_CASE("REQ-DECAL-020: GPU decal pass matches the CPU") {
    SUBCASE("colour decal on the ground") {
        Scene s = env();
        SceneItem d = decalItem(Vec3(0), Vec3(0, 1, 0), 20, 2, 1, 1);
        d.material.texture = stamp(64, Vec3(0.05f, 0.04f, 0.03f), 1);
        s.items.push_back(d);
        parity("colour", s, opts());
    }
    SUBCASE("normal map with point + directional light") {
        Scene s = env();
        SceneItem d = decalItem(Vec3(0.1f, 0, 0), Vec3(0, 1, 0), -35, 2.2f, 0.8f, 0.6f);
        d.material.texture = stamp(64, Vec3(0.5f, 0.45f, 0.4f), 2);
        d.decal.normal = bumps(64);
        d.decal.normalStrength = 1.5f;
        s.items.push_back(d);
        parity("normal", s, opts());
    }
    SUBCASE("glow, emissive texture and erosion edge") {
        Scene s = env();
        SceneItem d = decalItem(Vec3(0), Vec3(0, 1, 0), 0, 2, 1, 1);
        d.material.texture = stamp(64, Vec3(0.1f, 0.08f, 0.06f), 3);
        d.decal.emissive = stamp(32, Vec3(1, 0.8f, 0.5f), 4);
        d.material.emissionColor = Vec3(1, 0.35f, 0.08f);
        d.material.emissive = 3;
        d.material.erosionTexture = radial(64);
        d.material.erosionThreshold = 0.35f;
        d.material.erosionSoftness = 0.05f;
        d.material.edgeWidth = 0.1f;
        d.material.edgeColor = Vec4(3, 1.2f, 0.2f, 1);
        s.items.push_back(d);
        SceneRenderOptions o = opts();
        o.applyPost = true;
        s.post.tonemap = ScenePost::Tonemap::Aces;
        parity("glow_erosion", s, o);
    }
    SUBCASE("overlapping decals with priorities, affect_color off") {
        Scene s = env();
        SceneItem a = decalItem(Vec3(-0.3f, 0, 0), Vec3(0, 1, 0), 0, 1.8f, 1, 1, "a");
        a.material.texture = stamp(64, Vec3(0.8f, 0.1f, 0.1f), 5);
        a.sortPriority = 2;
        SceneItem b = decalItem(Vec3(0.3f, 0, 0.1f), Vec3(0, 1, 0), 45, 1.8f, 1, 1, "b");
        b.material.texture = stamp(64, Vec3(0.1f, 0.2f, 0.9f), 6);
        b.material.tint = Vec4(1, 1, 1, 0.7f);
        SceneItem c = decalItem(Vec3(0, 0, -0.2f), Vec3(0, 1, 0), 10, 1.5f, 1.4f, 1, "c");
        c.decal.affectColor = false;
        c.decal.normal = bumps(32);
        s.items.push_back(a);
        s.items.push_back(b);
        s.items.push_back(c);
        parity("priorities", s, opts());
    }
    SUBCASE("supersample 2") {
        Scene s = env();
        SceneItem d = decalItem(Vec3(0), Vec3(0, 1, 0), 30, 2, 1, 1);
        d.material.texture = stamp(128, Vec3(0.2f, 0.15f, 0.1f), 7);
        d.decal.normal = bumps(128);
        s.items.push_back(d);
        SceneRenderOptions o = opts();
        o.supersample = 2;
        parity("supersample", s, o);
    }
    SUBCASE("decal on a mesh receiver") {
        Scene s = env();
        s.environment.ground = false;
        auto g = std::make_shared<Geometry>();
        const int base = g->addPoints(4);
        const Vec3 c(0, 0.5f, 0), ax = normalize(Vec3(1, 0, 0.3f)), ay = normalize(Vec3(0, 1, -0.6f));
        const Vec3 p[4] = {c - ax - ay, c + ax - ay, c + ax + ay, c - ax + ay};
        for (int i = 0; i < 4; ++i) g->setP(base + i, p[i]);
        g->addQuad(base, base + 1, base + 2, base + 3);
        SceneItem m;
        m.name = "wall";
        m.kind = SceneItemKind::Mesh;
        m.geometry = g;
        m.material.blend = SceneBlend::Opaque;
        m.material.lit = true;
        m.material.tint = Vec4(0.6f, 0.6f, 0.62f, 1);
        s.items.push_back(m);
        SceneItem d = decalItem(c, cross(ax, ay), 0, 1.4f, 1, 0.5f);
        d.material.texture = stamp(64, Vec3(0.6f, 0.05f, 0.05f), 8);
        d.decal.normal = bumps(64);
        s.items.push_back(d);
        parity("mesh_receiver", s, opts());
    }
}

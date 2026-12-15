// Tests of the GPU renderer: selection / fallback, context protection, CPU-vs-GPU parity, determinism,
// limits, failure handling and speed. Spec: docs/spec/18-gpu-renderer.md
//
// Without a usable GPU (gpuInfo().available == false: other platforms, VFXTOOL_GPU=off, no hardware
// renderer) every test checks the fallback path instead and says so with MESSAGE.
#include "gpu_test_common.h"

#include "core/image_io.h"
#include "core/parallel.h"
#include "gpu/gpu_test_hooks.h"

#include <cctype>
#include <chrono>
#include <limits>
#include <thread>

#if defined(__APPLE__)
#define GL_SILENCE_DEPRECATION 1
#include <OpenGL/OpenGL.h>
#endif

using namespace gputest;

namespace {

bool haveGpu() {
    static const bool ok = [] {
        const GpuInfo i = gpuInfo();
        if (!i.available) MESSAGE("GPU renderer unavailable (" << i.reason << "): checking the CPU fallback path only");
        else MESSAGE("GPU: " << i.device << " / " << i.api);
        return i.available;
    }();
    return ok;
}

struct Tol {
    double mad, coverage, big;
};
constexpr Tol kTolSurface{0.004, 0.995, 0.005};
constexpr Tol kTolPoints{0.006, 0.99, 0.01};
constexpr Tol kTolVolume{0.004, 0.995, 0.005};

// VFX_GPU_DUMP=<dir> writes the CPU and GPU images of every parity case as PNG (sRGB) for inspection.
void dump(const std::string& name, const Image& cpu, const Image& gpu) {
    const char* dir = std::getenv("VFX_GPU_DUMP");
    if (!dir) return;
    std::string file;
    for (char c : name) file += std::isalnum((unsigned char)c) ? c : '_';
    ImageWriteOptions w;
    w.srgbEncode = true;
    writeImageFile(std::string(dir) + "/" + file + "_cpu.png", cpu, w);
    writeImageFile(std::string(dir) + "/" + file + "_gpu.png", gpu, w);
}

// Renders on both backends and checks the GPU result against the CPU reference (or, without a GPU,
// that the dispatcher fell back to a bit-identical CPU image with a reason).
void geoParity(const char* name, const Geometry& g, const GeoRenderOptions& o, Tol tol = kTolSurface) {
    const auto cpu = renderGeometryCpu(g, o);
    std::string reason;
    const auto gpu = gpuGeometry(g, o, &reason);
    if (!haveGpu()) {
        CHECK_MESSAGE(sameBits(*cpu, *gpu), name);
        CHECK_MESSAGE(!reason.empty(), name);
        return;
    }
    CHECK_MESSAGE(reason.empty(), std::string(name) << ": fell back: " << reason);
    const Diff d = compare(*cpu, *gpu);
    dump(name, *cpu, *gpu);
    MESSAGE(std::string(name) << ": " << d.str());
    CHECK_MESSAGE(d.mad <= tol.mad, std::string(name) << ": " << d.str());
    CHECK_MESSAGE(d.coverage >= tol.coverage, std::string(name) << ": " << d.str());
    CHECK_MESSAGE(d.big <= tol.big, std::string(name) << ": " << d.str());
}

void volParity(const char* name, const Volume& v, const VolumeRenderOptions& o, Tol tol = kTolVolume) {
    const auto cpu = renderVolumeCpu(v, o);
    std::string reason;
    const auto gpu = gpuVolume(v, o, &reason);
    if (!haveGpu()) {
        CHECK_MESSAGE(sameBits(*cpu, *gpu), name);
        CHECK_MESSAGE(!reason.empty(), name);
        return;
    }
    CHECK_MESSAGE(reason.empty(), std::string(name) << ": fell back: " << reason);
    const Diff d = compare(*cpu, *gpu);
    dump(name, *cpu, *gpu);
    MESSAGE(std::string(name) << ": " << d.str());
    CHECK_MESSAGE(d.mad <= tol.mad, std::string(name) << ": " << d.str());
    CHECK_MESSAGE(d.coverage >= tol.coverage, std::string(name) << ": " << d.str());
    CHECK_MESSAGE(d.big <= tol.big, std::string(name) << ": " << d.str());
}

GeoRenderOptions baseGeo(int w = 160, int h = 120) {
    GeoRenderOptions o;
    o.width = w;
    o.height = h;
    o.supersample = 1;
    return o;
}

VolumeRenderOptions baseVol(int w = 128, int h = 112) {
    VolumeRenderOptions o;
    o.width = w;
    o.height = h;
    return o;
}

double seconds(std::chrono::steady_clock::time_point a) {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - a).count();
}

} // namespace

TEST_CASE("REQ-GPU-001: backend selection and fallback to the CPU") {
    CHECK(renderBackend() == RenderBackend::Cpu); // the default keeps library users deterministic
    RenderBackend b;
    CHECK(parseRenderBackend("gpu", b));
    CHECK(b == RenderBackend::Gpu);
    CHECK(parseRenderBackend("auto", b));
    CHECK(b == RenderBackend::Auto);
    CHECK_FALSE(parseRenderBackend("vulkan", b));
    CHECK(std::string(renderBackendName(RenderBackend::Gpu)) == "gpu");

    const Geometry g = torus();
    const GeoRenderOptions o = baseGeo();
    const auto cpu = renderGeometryCpu(g, o);
    {
        BackendScope s(RenderBackend::Cpu);
        CHECK(sameBits(*renderGeometry(g, o), *cpu));
        CHECK(activeRenderBackend() == RenderBackend::Cpu);
    }
    if (!haveGpu()) {
        std::string reason;
        const auto img = gpuGeometry(g, o, &reason);
        CHECK(sameBits(*img, *cpu));
        CHECK_FALSE(reason.empty());
        BackendScope s(RenderBackend::Auto);
        CHECK(activeRenderBackend() == RenderBackend::Cpu);
        return;
    }
    {
        BackendScope s(RenderBackend::Auto);
        CHECK(activeRenderBackend() == RenderBackend::Gpu);
    }
    std::string reason = "x";
    gpuGeometry(g, o, &reason);
    CHECK(reason.empty());

    // A volume beyond the GPU limits is drawn by the CPU, with the reason.
    Volume huge(1100, 2, 2, 1, Vec3(-1), Vec3(1));
    for (float& f : huge.data) f = 0.5f;
    VolumeRenderOptions vo = baseVol(32, 32);
    const auto vimg = gpuVolume(huge, vo, &reason);
    CHECK(sameBits(*vimg, *renderVolumeCpu(huge, vo)));
    CHECK(reason.find("does not support") != std::string::npos);
    CHECK(reason.find("1100") != std::string::npos);
}

TEST_CASE("REQ-GPU-002: off-screen context, any thread, the caller's context is restored") {
    const Geometry g = torus();
    const GeoRenderOptions o = baseGeo(96, 64);
    const Volume v = sphereVolume(24);
    const VolumeRenderOptions vo = baseVol(64, 64);
    const auto ref = gpuGeometry(g, o);
#if defined(__APPLE__)
    // Another context (as the GUI's GLFW context) is current on this thread.
    CGLPixelFormatAttribute attrs[] = {kCGLPFAOpenGLProfile, (CGLPixelFormatAttribute)kCGLOGLPVersion_3_2_Core, (CGLPixelFormatAttribute)0};
    CGLPixelFormatObj pix = nullptr;
    GLint npix = 0;
    CGLContextObj mine = nullptr;
    if (CGLChoosePixelFormat(attrs, &pix, &npix) == kCGLNoError && pix) {
        CGLCreateContext(pix, nullptr, &mine);
        CGLReleasePixelFormat(pix);
    }
    if (mine) {
        CGLSetCurrentContext(mine);
        const auto a = gpuGeometry(g, o);
        CHECK(CGLGetCurrentContext() == mine);
        gpuVolume(v, vo);
        CHECK(CGLGetCurrentContext() == mine);
        CHECK(sameBits(*a, *ref));
        CGLSetCurrentContext(nullptr);
        gpuGeometry(g, o);
        CHECK(CGLGetCurrentContext() == nullptr);
        // Failures restore the context as well.
        gpu::testInjectFailures(1);
        CGLSetCurrentContext(mine);
        gpuGeometry(g, o);
        CHECK(CGLGetCurrentContext() == mine);
        CGLSetCurrentContext(nullptr);
        CGLReleaseContext(mine);
    } else {
        MESSAGE("could not create a second CGL context; the context-restore check was skipped");
    }
#else
    MESSAGE("context-restore check needs a platform GL API; only the thread check runs here");
#endif
    // From other threads, one after another and concurrently (the dispatcher serialises the calls).
    std::shared_ptr<Image> fromThread[3];
    std::thread t0([&] { fromThread[0] = gpuGeometry(g, o); });
    std::thread t1([&] { fromThread[1] = gpuGeometry(g, o); });
    std::thread t2([&] { fromThread[2] = gpuGeometry(g, o); });
    t0.join();
    t1.join();
    t2.join();
    for (auto& img : fromThread) CHECK(sameBits(*img, *ref));
}

TEST_CASE("REQ-GPU-003: gpuInfo describes the device or why it is unavailable") {
    const GpuInfo i = gpuInfo();
    if (i.available) {
        CHECK_FALSE(i.device.empty());
        CHECK(i.api.find("OpenGL") != std::string::npos);
        CHECK(i.reason.empty());
        MESSAGE("device: " << i.device << ", api: " << i.api);
    } else {
        CHECK_FALSE(i.reason.empty());
        MESSAGE("unavailable: " << i.reason);
    }
}

TEST_CASE("REQ-GPU-004: polygons match the CPU (shading modes, normals, culling, projections)") {
    const Geometry t = torus();
    GeoRenderOptions o = baseGeo();
    geoParity("lit torus", t, o);
    o.shading = ShadeMode::Unlit;
    geoParity("unlit torus", t, o);
    o.shading = ShadeMode::UV;
    geoParity("uv torus", t, o);
    o.shading = ShadeMode::Normals;
    geoParity("normals torus", t, o);
    o.shading = ShadeMode::Lit;
    o.doubleSided = false;
    o.camera.pitch = 60;
    geoParity("single-sided torus from above", t, o);
    o.doubleSided = true;
    o.camera.ortho = true;
    o.camera.yaw = -120;
    geoParity("ortho torus", t, o);
    // With an explicit N attribute (no cusp rule) and a manual camera close to the object.
    Geometry tn = t;
    Attribute& N = tn.points.addFloat("N", 3);
    for (size_t i = 0; i < tn.pointCount(); ++i) N.setVec3(i, normalize(tn.P(i) * Vec3(1, 3, 1)));
    GeoRenderOptions m = baseGeo(128, 128);
    m.autoFrame = false;
    m.camera.distance = 2.2f;
    m.camera.fovY = 60;
    geoParity("N attribute, near camera (clipped)", tn, m);
    // Faceted box (cusp rule).
    Geometry box;
    addQuad(box, Vec3(0, 0, 0.5f), Vec3(0.5f, 0, 0), Vec3(0, 0.5f, 0), Vec3(1, 0.2f, 0.2f), 1);
    addQuad(box, Vec3(0.5f, 0, 0), Vec3(0, 0, -0.5f), Vec3(0, 0.5f, 0), Vec3(0.2f, 1, 0.2f), 1);
    addQuad(box, Vec3(0, 0.5f, 0), Vec3(0.5f, 0, 0), Vec3(0, 0, -0.5f), Vec3(0.2f, 0.2f, 1), 1);
    o = baseGeo();
    geoParity("faceted box", box, o);
}

TEST_CASE("REQ-GPU-005: blending, background alpha, exposure and supersampling match the CPU") {
    Geometry g;
    for (int i = 0; i < 6; ++i)
        addQuad(g, Vec3(-0.6f + 0.25f * i, 0.1f * i, -0.3f * i), Vec3(0.4f, 0, 0), Vec3(0, 0.4f, 0),
                Vec3(i % 3 == 0, i % 3 == 1, i % 3 == 2) * 0.8f + Vec3(0.1f), 0.55f);
    GeoRenderOptions o = baseGeo();
    o.camera.yaw = 20;
    o.background = Vec4(0, 0, 0, 0);
    for (BlendMode b : {BlendMode::Opaque, BlendMode::Alpha, BlendMode::Additive}) {
        o.blend = b;
        o.shading = ShadeMode::Unlit;
        geoParity(b == BlendMode::Opaque ? "opaque, transparent bg" : b == BlendMode::Alpha ? "alpha, transparent bg" : "additive, transparent bg", g, o);
    }
    o.blend = BlendMode::Alpha;
    o.background = Vec4(0.2f, 0.3f, 0.4f, 1);
    geoParity("alpha, opaque bg", g, o);
    o.background = Vec4(0.2f, 0.3f, 0.4f, 0.5f);
    geoParity("alpha, half bg", g, o);
    o.exposure = 1.5f;
    geoParity("exposure +1.5", g, o);
    o.exposure = -2;
    o.supersample = 2;
    geoParity("exposure -2, supersample 2", g, o);
    const Geometry t = torus();
    GeoRenderOptions s = baseGeo(200, 150);
    s.supersample = 2;
    geoParity("lit torus, supersample 2", t, s);
    s.blend = BlendMode::Additive;
    geoParity("additive torus, supersample 2", t, s);
}

TEST_CASE("REQ-GPU-006: sprites, points, polylines, wireframe and grid match the CPU") {
    const Geometry p = particles(1500, 7);
    GeoRenderOptions o = baseGeo(192, 144);
    geoParity("sprites opaque", p, o, kTolPoints);
    o.blend = BlendMode::Alpha;
    geoParity("sprites alpha", p, o, kTolPoints);
    o.blend = BlendMode::Additive;
    geoParity("sprites additive", p, o, kTolPoints);
    o.blend = BlendMode::Alpha;
    o.supersample = 2;
    geoParity("sprites alpha ss2", p, o, kTolPoints);
    o.sprites = false;
    o.pointSize = 2.5f;
    o.supersample = 1;
    geoParity("pixel points", p, o, kTolPoints);
    o.sprites = true;
    o.shading = ShadeMode::UV;
    geoParity("sprites uv", p, o, kTolPoints);
    o.shading = ShadeMode::Unlit;
    const auto tex = checkerTexture();
    o.texture = tex.get();
    geoParity("textured sprites", particles(300, 3, 0.15f), o, kTolPoints);
    o.texture = nullptr;
    const Geometry tiny = particles(3000, 11, 0.004f); // sub-pixel sprites keep their area
    geoParity("sub-pixel sprites", tiny, o, kTolPoints);

    const Geometry lines = polylines();
    GeoRenderOptions l = baseGeo(160, 160);
    l.lineWidth = 2.0f;
    geoParity("polylines opaque", lines, l, kTolPoints);
    l.blend = BlendMode::Additive;
    geoParity("polylines additive", lines, l, kTolPoints);
    l.shading = ShadeMode::Normals;
    l.blend = BlendMode::Alpha;
    geoParity("polylines normals", lines, l, kTolPoints);

    // Trails / streaks as in the sparks and vector-field recipes: polylines with Cd, Alpha and width, short and
    // degenerate primitives (one vertex, repeated points), drawn with every blend mode and the viewport grid.
    {
        Geometry tr = polylines();
        Attribute& al = tr.points.addFloat("Alpha", 1, 1.0f);
        for (size_t i = 0; i < tr.pointCount(); ++i) al.setFloat(i, 0.2f + 0.8f * (float)(i % 60) / 59.0f);
        const int b = tr.addPoints(4);
        tr.setP(b, Vec3(0.2f, 0.1f, 0.0f));
        tr.setP(b + 1, Vec3(0.2f, 0.1f, 0.0f)); // zero-length segment
        tr.setP(b + 2, Vec3(-0.5f, 0.6f, 0.3f));
        tr.setP(b + 3, Vec3(0.7f, -0.4f, 0.1f));
        const int one[1] = {b + 2};
        tr.addPrim(one, false);                  // single-vertex polyline
        const int two[2] = {b, b + 1};
        tr.addPrim(two, false);
        const int three[3] = {b + 1, b + 2, b + 3};
        tr.addPrim(three, false);
        GeoRenderOptions t2 = baseGeo(180, 140);
        t2.lineWidth = 3.0f;
        t2.showGrid = true;
        for (BlendMode bm : {BlendMode::Opaque, BlendMode::Alpha, BlendMode::Additive}) {
            t2.blend = bm;
            geoParity(bm == BlendMode::Opaque ? "trails Cd/Alpha/width + grid, opaque"
                      : bm == BlendMode::Alpha ? "trails Cd/Alpha/width + grid, alpha" : "trails Cd/Alpha/width + grid, additive",
                      tr, t2, kTolPoints);
        }
        t2.supersample = 2;
        t2.background = Vec4(0, 0, 0, 0);
        geoParity("trails, transparent bg, ss2", tr, t2, kTolPoints);
        // The grid alone (empty geometry) and under particles: it must be drawn by the GPU as well.
        GeoRenderOptions gridOnly = baseGeo(160, 120);
        gridOnly.showGrid = true;
        gridOnly.autoFrame = false;
        gridOnly.camera.distance = 6;
        geoParity("grid only", Geometry(), gridOnly, kTolPoints);
        if (haveGpu()) {
            GeoRenderOptions noGrid = gridOnly;
            noGrid.showGrid = false;
            CHECK_MESSAGE(compare(*gpuGeometry(Geometry(), gridOnly), *gpuGeometry(Geometry(), noGrid)).mad > 0.002, "the GPU draws the grid");
        }
        gridOnly.blend = BlendMode::Additive;
        geoParity("grid under additive particles", particles(500, 9), gridOnly, kTolPoints);
    }

    const Geometry t = torus(12, 24);
    GeoRenderOptions w = baseGeo(200, 150);
    w.wireframe = true;
    geoParity("wireframe", t, w, kTolPoints);
    w.showGrid = true;
    geoParity("wireframe + grid", t, w, kTolPoints);
    w.blend = BlendMode::Alpha;
    w.supersample = 2;
    geoParity("alpha + wireframe + grid ss2", t, w, kTolPoints);

    // Everything at once in the alpha sort (triangles, lines and sprites interleaved).
    Geometry mix = t;
    {
        const Geometry pp = particles(400, 5, 0.08f);
        const int base = mix.addPoints(pp.pointCount());
        Attribute& ps = mix.points.addFloat("pscale", 1, 0.05f);
        for (size_t i = 0; i < pp.pointCount(); ++i) {
            mix.setP(base + i, pp.P(i) * 1.6f);
            ps.setFloat(base + i, 0.07f);
        }
    }
    GeoRenderOptions a = baseGeo(180, 140);
    a.blend = BlendMode::Alpha;
    geoParity("mixed alpha sort", mix, a, kTolPoints);
}

TEST_CASE("REQ-GPU-007: textures (repeat, bilinear) match the CPU") {
    const Geometry t = torus();
    const auto tex = checkerTexture();
    GeoRenderOptions o = baseGeo();
    o.texture = tex.get();
    o.shading = ShadeMode::Unlit;
    geoParity("textured unlit", t, o);
    o.shading = ShadeMode::Lit;
    geoParity("textured lit", t, o);
    o.blend = BlendMode::Alpha;
    geoParity("textured alpha (texture alpha)", t, o);
}

TEST_CASE("REQ-GPU-008: volume beauty and alpha match the CPU (with every quality option)") {
    const Volume s = sphereVolume(32);
    const Volume p = plumeVolume(40), temp = plumeVolume(40, true);
    VolumeRenderOptions o = baseVol();
    volParity("sphere beauty", s, o);
    o.output = VolumeOutput::Alpha;
    volParity("sphere alpha", s, o);
    o.output = VolumeOutput::Beauty;
    o.temperature = &temp;
    volParity("plume + fire (default ramp)", p, o);
    const Ramp ramp = Ramp::colorKeys({{0, Vec4(0, 0, 0, 1)}, {0.4f, Vec4(1, 0.2f, 0, 1)}, {1.2f, Vec4(1, 1, 0.7f, 1)}});
    o.emissionRamp = &ramp;
    o.emissionScale = 2;
    o.background = Vec4(0.15f, 0.2f, 0.3f, 1);
    o.camera.ortho = true;
    o.camera.yaw = -70;
    o.steps = 40;
    volParity("plume + fire, ramp, ortho, opaque bg, 40 steps", p, o);
    o.camera.ortho = false;
    o.autoFrame = false;
    o.camera.target = Vec3(0, 1.2f, 0);
    o.camera.distance = 2.0f; // camera inside the bounds' neighbourhood: rays start in the volume
    o.camera.fovY = 70;
    o.densityScale = 20;
    o.shadowDensity = 0.5f;
    volParity("manual close camera, thick", p, o);

    // Quality options, one at a time and all together.
    VolumeRenderOptions q = baseVol();
    q.temperature = &temp;
    q.densityScale = 12;
    struct Case {
        const char* name;
        void (*set)(VolumeRenderOptions&);
    };
    const Case cases[] = {
        {"multi_scatter", [](VolumeRenderOptions& v) { v.multiScatter = 0.8f; }},
        {"anisotropy", [](VolumeRenderOptions& v) { v.anisotropy = 0.6f; v.lightDir = Vec3(0.3f, -0.2f, 1); }},
        {"blackbody", [](VolumeRenderOptions& v) { v.blackbody = true; v.blackbodyKelvin = 1800; }},
        {"fire_light", [](VolumeRenderOptions& v) { v.fireLight = 1.5f; v.fireLightRadius = 0.4f; }},
        {"light2", [](VolumeRenderOptions& v) { v.light2Color = Vec3(0.4f, 0.6f, 1.0f); }},
        {"sky_ground", [](VolumeRenderOptions& v) { v.skyAmbient = true; v.ambient = Vec3(0.3f, 0.4f, 0.6f); }},
        {"jitter", [](VolumeRenderOptions& v) { v.jitter = true; v.jitterSeed = 3; v.steps = 24; }},
        {"adaptive", [](VolumeRenderOptions& v) { v.adaptive = true; v.steps = 32; }},
        {"detail", [](VolumeRenderOptions& v) { v.detailAmount = 0.5f; v.detailScale = 0.15f; }},
        {"shadow_tint", [](VolumeRenderOptions& v) { v.shadowTint = Vec3(1.0f, 0.6f, 0.4f); }},
        {"albedo_dense", [](VolumeRenderOptions& v) { v.albedoDense = Vec3(0.6f, 0.5f, 0.45f); }},
        {"all", [](VolumeRenderOptions& v) {
             v.multiScatter = 0.7f; v.anisotropy = 0.3f; v.blackbody = true; v.fireLight = 1; v.light2Color = Vec3(0.3f);
             v.skyAmbient = true; v.jitter = true; v.adaptive = true; v.detailAmount = 0.35f; v.shadowTint = Vec3(1, 0.7f, 0.5f);
             v.albedoDense = Vec3(0.8f); v.steps = 48;
         }},
    };
    for (const Case& c : cases) {
        VolumeRenderOptions v = q;
        c.set(v);
        volParity(c.name, p, v);
    }
}

TEST_CASE("REQ-GPU-008: volumes with NaN / Inf voxels and a flat temperature box match the CPU") {
    // One rule on both backends: each non-finite voxel is 0 on its own (GPU upload, CPU ScalarField::at),
    // and a temperature axis of zero extent samples its first voxel (CPU invCell = 0, GPU tempAt guard).
    const Volume den = plumeVolume(48);
    const Volume temp = plumeVolume(32, true);
    const float bad[3] = {std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity(), -std::numeric_limits<float>::infinity()};
    std::mt19937 rng(7);
    VolumeRenderOptions o = baseVol(128, 128);
    {
        Volume t = temp;
        std::uniform_int_distribution<size_t> pick(0, t.data.size() - 1);
        for (int i = 0; i < 500; ++i) t.data[pick(rng)] = std::numeric_limits<float>::quiet_NaN();
        o.temperature = &t;
        volParity("NaN temperature voxels", den, o);
    }
    {
        Volume d = den;
        std::uniform_int_distribution<size_t> pick(0, d.data.size() - 1);
        for (int i = 0; i < 2000; ++i) d.data[pick(rng)] = bad[i % 3];
        o.temperature = &temp;
        volParity("NaN / Inf density voxels", d, o);
    }
    {
        // Temperature with bmin.z == bmax.z: one slab that the CPU extends over every z.
        Volume flat(32, 40, 1, 1, Vec3(-1, 0, 0), Vec3(1, 2.5f, 0));
        for (int y = 0; y < flat.ny; ++y)
            for (int x = 0; x < flat.nx; ++x) {
                const Vec3 p = flat.cellCenter(x, y, 0);
                flat.data[flat.index(x, y, 0)] = std::max(0.0f, 1.2f - std::abs(p.x) * 1.5f - p.y * 0.3f);
            }
        o.temperature = &flat;
        volParity("flat temperature box (zero z extent)", den, o);
    }
}

TEST_CASE("REQ-GPU-009: six-way lightmaps match the CPU") {
    const Volume p = plumeVolume(40), temp = plumeVolume(40, true);
    VolumeRenderOptions o = baseVol(96, 128);
    o.camera.ortho = true;
    o.camera.yaw = 0;
    o.camera.pitch = 0;
    o.temperature = &temp;
    o.output = VolumeOutput::SixWayPositive;
    volParity("six-way positive", p, o);
    o.output = VolumeOutput::SixWayNegative;
    volParity("six-way negative (emission alpha)", p, o);
    o.multiScatter = 0.6f;
    o.blackbody = true;
    volParity("six-way negative, multi-scatter + blackbody", p, o);
    o.output = VolumeOutput::SixWayPositive;
    volParity("six-way positive, multi-scatter", p, o);
}

TEST_CASE("REQ-GPU-010: repeated GPU renders are bit-identical") {
    const Geometry t = torus();
    GeoRenderOptions o = baseGeo();
    o.supersample = 2;
    o.wireframe = true;
    const Volume p = plumeVolume(32), temp = plumeVolume(32, true);
    VolumeRenderOptions v = baseVol();
    v.temperature = &temp;
    v.jitter = true;
    v.detailAmount = 0.3f;
    const auto g0 = gpuGeometry(t, o), v0 = gpuVolume(p, v);
    for (int i = 0; i < 2; ++i) {
        CHECK(sameBits(*gpuGeometry(t, o), *g0));
        CHECK(sameBits(*gpuVolume(p, v), *v0));
    }
    std::shared_ptr<Image> tv;
    std::thread th([&] { tv = gpuVolume(p, v); });
    th.join();
    CHECK(sameBits(*tv, *v0));
}

TEST_CASE("REQ-GPU-011: large volumes, tiled images and bounded resources") {
    // 256^3 volume.
    Volume big(256, 256, 256, 1, Vec3(-1), Vec3(1));
    parallelFor(0, 256, 1, [&](int64_t b, int64_t e) {
        for (int z = (int)b; z < (int)e; ++z)
            for (int y = 0; y < 256; ++y)
                for (int x = 0; x < 256; ++x) {
                    const Vec3 c = big.cellCenter(x, y, z);
                    const float r = length(c);
                    big.data[big.index(x, y, z)] = std::max(0.0f, 0.85f - r) * (1.2f + 0.8f * std::sin(c.x * 13) * std::sin(c.y * 11) * std::sin(c.z * 9));
                }
    });
    VolumeRenderOptions o = baseVol(160, 160);
    o.steps = 128;
    volParity("256^3 volume", big, o);
    // Wide images are rendered in tiles.
    const Geometry t = torus();
    GeoRenderOptions g = baseGeo(2300, 160);
    g.supersample = 2;
    g.camera.fovY = 10;
    geoParity("tiled geometry 2300x160 ss2", t, g);
    VolumeRenderOptions w = baseVol(1100, 90);
    w.camera.fovY = 12;
    volParity("tiled volume 1100x90", plumeVolume(24), w);
    // Limits: over 1024 per axis -> CPU with a reason (checked in REQ-GPU-001 as well).
    Volume tooLong(1025, 4, 4, 1, Vec3(-1), Vec3(1));
    std::string reason;
    const auto img = gpuVolume(tooLong, baseVol(16, 16), &reason);
    CHECK(img->width == 16);
    if (haveGpu()) CHECK(reason.find("exceeds the GPU limits") != std::string::npos);
    else CHECK_FALSE(reason.empty());
}

TEST_CASE("REQ-GPU-012: failures fall back to the CPU and the renderer recovers") {
    const Geometry t = torus();
    const GeoRenderOptions o = baseGeo();
    const auto cpu = renderGeometryCpu(t, o);
    if (!haveGpu()) {
        std::string reason;
        CHECK(sameBits(*gpuGeometry(t, o, &reason), *cpu));
        CHECK_FALSE(reason.empty());
        return;
    }
    const int resets = gpu::testResourceResets();
    gpu::testInjectFailures(1);
    std::string reason;
    const auto fallback = gpuGeometry(t, o, &reason);
    CHECK(sameBits(*fallback, *cpu));
    CHECK(reason.find("failed") != std::string::npos);
    CHECK(gpu::testResourceResets() == resets + 1);
    // The next call rebuilds programs and targets and succeeds.
    const auto again = gpuGeometry(t, o, &reason);
    CHECK(reason.empty());
    CHECK(compare(*again, *cpu).mad <= kTolSurface.mad);
    const Volume s = sphereVolume(24);
    gpu::testInjectFailures(1);
    gpuVolume(s, baseVol(), &reason);
    CHECK(reason.find("failed") != std::string::npos);
    gpuVolume(s, baseVol(), &reason);
    CHECK(reason.empty());
}

// REQ-GPU-013 (renderScene): tests/gpu/test_gpu_scene.cpp

TEST_CASE("REQ-GPU-014: the GPU is faster than the CPU (timings)") {
    if (!haveGpu()) {
        MESSAGE("no GPU: timings skipped");
        return;
    }
    const bool full = std::getenv("VFX_GPU_BENCH") != nullptr; // the full table takes a while on the CPU
    auto timeIt = [](auto&& fn) {
        fn(); // warm-up (uploads, program compilation)
        const auto t0 = std::chrono::steady_clock::now();
        fn();
        return seconds(t0);
    };
    std::vector<int> sizes = full ? std::vector<int>{64, 128, 256} : std::vector<int>{128};
    std::vector<int> res = full ? std::vector<int>{512, 1024} : std::vector<int>{512};
    double cpu128 = 0, gpu128 = 0;
    for (int n : sizes) {
        Volume v(n, n, n, 1, Vec3(-1), Vec3(1));
        parallelFor(0, n, 1, [&](int64_t b, int64_t e) {
            for (int z = (int)b; z < (int)e; ++z)
                for (int y = 0; y < n; ++y)
                    for (int x = 0; x < n; ++x) {
                        const Vec3 c = v.cellCenter(x, y, z);
                        v.data[v.index(x, y, z)] = std::max(0.0f, 0.8f - length(c)) * (1.0f + 0.5f * std::sin(c.x * 9) * std::sin(c.y * 7));
                    }
        });
        for (int r : res) {
            VolumeRenderOptions o = baseVol(r, r);
            o.steps = 128;
            o.shadowSteps = 32;
            const double tc = timeIt([&] { renderVolumeCpu(v, o); });
            const double tg = timeIt([&] { gpuVolume(v, o); });
            MESSAGE("volume " << n << "^3 at " << r << "^2, 128 steps: CPU " << tc * 1000 << " ms, GPU " << tg * 1000 << " ms (x" << tc / tg << ")");
            if (n == 128 && r == 512) { cpu128 = tc; gpu128 = tg; }
        }
    }
    CHECK(gpu128 < cpu128);
    if (full) {
        for (int k : {1, 2}) {
            const int rows = k == 1 ? 158 : 500, cols = k == 1 ? 316 : 1000; // ~100k / ~1M triangles
            const Geometry t = torus(rows, cols);
            GeoRenderOptions o = baseGeo(1024, 1024);
            o.supersample = 2;
            const double tc = timeIt([&] { renderGeometryCpu(t, o); });
            const double tg = timeIt([&] { gpuGeometry(t, o); });
            MESSAGE("geometry " << rows * cols * 2 << " triangles at 1024^2 ss2: CPU " << tc * 1000 << " ms, GPU " << tg * 1000 << " ms (x" << tc / tg << ")");
        }
        const Geometry p = particles(100000, 2, 0.02f);
        GeoRenderOptions o = baseGeo(1024, 1024);
        o.blend = BlendMode::Additive;
        const double tc = timeIt([&] { renderGeometryCpu(p, o); });
        const double tg = timeIt([&] { gpuGeometry(p, o); });
        MESSAGE("100k sprites additive at 1024^2: CPU " << tc * 1000 << " ms, GPU " << tg * 1000 << " ms (x" << tc / tg << ")");
    }
}

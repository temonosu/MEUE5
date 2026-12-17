// Flow maps on effect layers (docs/spec/27-flowmap.md): the layer nodes, the CPU two-phase flow and the
// cases in which the flow is off. The analytic tests draw a quad that fills a 64 x 64 orthographic view, so
// pixel x has u = (x + 0.5) / 64.
#include "test_util.h"
#include "core/scene.h"
#include "render/render.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

using namespace vfxtest;

namespace {

constexpr float kFlowTwoPi = 6.2831853f;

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

SceneItem quadItem(SceneBlend blend = SceneBlend::Opaque) {
    SceneItem it;
    it.name = "q";
    it.kind = SceneItemKind::Mesh;
    it.geometry = quadZ(Vec3(0), 1.0f);
    it.material.blend = blend;
    it.material.tint = Vec4(1);
    return it;
}

SceneRenderOptions opts(int size = 64) {
    SceneRenderOptions o;
    o.width = o.height = size;
    o.camera.yaw = 0;
    o.camera.pitch = 0;
    o.camera.distance = 5;
    o.camera.ortho = true;
    o.camera.orthoHeight = 2.0f;
    o.autoFrame = false;
    o.applyPost = false;
    o.overrideBackground = true;
    o.background = Vec4(0, 0, 0, 1);
    return o;
}

std::shared_ptr<Image> render(const Scene& s) { return renderSceneCpu(s, opts()); }

bool sameBits(const Image& a, const Image& b) {
    return a.width == b.width && a.height == b.height && a.data.size() == b.data.size() &&
           std::memcmp(a.data.data(), b.data.data(), a.data.size() * sizeof(float)) == 0;
}

// A W x 4 texture whose RGB is f(u) at the texel centres (constant in v).
ImagePtr uTexture(int w, float (*f)(float)) {
    auto img = std::make_shared<Image>(w, 4);
    for (int y = 0; y < 4; ++y)
        for (int x = 0; x < w; ++x) {
            const float v = f(((float)x + 0.5f) / (float)w);
            img->set(x, y, Vec4(v, v, v, 1));
        }
    return img;
}
float sine(float u) { return 0.5f + 0.5f * std::sin(kFlowTwoPi * u); }
ImagePtr sineTexture() { return uTexture(64, sine); }

// Constant flow map: RG encodes v, B the phase noise.
ImagePtr flowConst(Vec2 v, float b = 0.0f) { return std::make_shared<Image>(4, 4, Vec4(0.5f + 0.5f * v.x, 0.5f + 0.5f * v.y, b, 1)); }

// Bilinear Repeat lookup of a W-texel row (the texture sampling of the renderer, along u).
float bilerpRepeat(const std::vector<float>& t, float u) {
    const int w = (int)t.size();
    const float x = u * (float)w - 0.5f;
    const float fx = std::floor(x);
    const float f = x - fx;
    const int i0 = (((int)fx % w) + w) % w, i1 = (i0 + 1) % w;
    return t[(size_t)i0] + (t[(size_t)i1] - t[(size_t)i0]) * f;
}
std::vector<float> row(const Image& img) {
    std::vector<float> r((size_t)img.width);
    for (int x = 0; x < img.width; ++x) r[(size_t)x] = img.at(x, 0).x;
    return r;
}

struct Phases {
    float p0, p1, w;
};
Phases phases(float c) {
    Phases p;
    p.p0 = c - std::floor(c);
    p.p1 = (c + 0.5f) - std::floor(c + 0.5f);
    p.w = std::abs(2.0f * p.p0 - 1.0f);
    return p;
}
// Two-phase flow of a 1-D texture: lerp(T(u - F p0), T(u - F p1), w).
float flowed(const std::vector<float>& t, float u, float F, float c) {
    const Phases p = phases(c);
    const float a = bilerpRepeat(t, u - F * p.p0), b = bilerpRepeat(t, u - F * p.p1);
    return a + (b - a) * p.w;
}

float maxRowError(const Image& img, int y, const std::vector<float>& t, float uOffset, float F, float c) {
    float e = 0;
    for (int x = 0; x < img.width; ++x) {
        const float u = ((float)x + 0.5f) / (float)img.width;
        e = std::max(e, std::abs(img.at(x, y).x - flowed(t, u + uOffset, F, c)));
    }
    return e;
}

ScenePtr sceneOf(TestGraph& t, const Node& n, double frame) {
    DataPtr d = t.eval.cook(n.id, 0, frame);
    REQUIRE(d->type() == DataType::Scene);
    return std::static_pointer_cast<const Scene>(d);
}
const SceneItem& onlyItem(const ScenePtr& s) {
    REQUIRE(s->items.size() == 1);
    return s->items[0];
}
std::vector<std::string> warningsOf(TestGraph& t, const Node& n, double frame) {
    t.eval.cook(n.id, 0, frame);
    const NodeStatus* st = t.eval.status(n.id);
    return st ? st->warnings : std::vector<std::string>{};
}
bool hasWarning(const std::vector<std::string>& w, const char* needle) {
    for (const std::string& s : w)
        if (s.find(needle) != std::string::npos) return true;
    return false;
}

} // namespace

TEST_CASE("REQ-FLOW-001: the four layers have the flowmap input and the flow parameters; cooking fills the material") {
    const std::pair<const char*, int> ports[] = {{"fx.sprite", 5}, {"fx.mesh", 5}, {"fx.ribbon", 4}, {"fx.beam", 3}};
    for (const auto& [type, port] : ports) {
        CAPTURE(type);
        const NodeTypeDef* d = NodeRegistry::instance().find(type);
        REQUIRE(d != nullptr);
        CHECK(d->inputIndex("flowmap") == port);
        CHECK(port == (int)d->inputs.size() - 1);
        CHECK(d->inputs[(size_t)port].optional);
        REQUIRE(d->findParam("flow_strength") != nullptr);
        CHECK(d->findParam("flow_strength")->def[0] == doctest::Approx(0.15));
        CHECK(d->findParam("flow_period")->def[0] == doctest::Approx(1.0));
        CHECK(d->findParam("flow_phase_noise")->def[0] == doctest::Approx(0.0));
        CHECK(d->findParam("flow_target")->menu == std::vector<std::string>{"base", "erosion", "both"});
        CHECK(d->findParam("flow_target")->defString == "base");
        const ParamDef* sc = d->findParam("flow_uv_scale");
        const ParamDef* sr = d->findParam("flow_uv_scroll");
        REQUIRE(sc != nullptr);
        REQUIRE(sr != nullptr);
        CHECK((sc->def[0] == 1.0 && sc->def[1] == 1.0));
        CHECK((sr->def[0] == 0.0 && sr->def[1] == 0.0));
    }

    TestGraph t;
    t.graph.settings.fps = 30;
    Node& grid = t.add("geo.grid", {{"orientation", "xy"}});
    Node& tex = t.add("img.constant", {{"width", 8}, {"height", 8}, {"color", json::array({0.6, 0.5, 0.5, 1})}}, "base_tex");
    Node& flow = t.add("img.flowmap", {{"width", 16}, {"height", 16}}, "my_flow");
    Node& mesh = t.add("fx.mesh", {{"start_frame", 15}, {"duration", 100}, {"flow_period", 0.4}, {"flow_strength", 0.25},
                                   {"flow_phase_noise", 0.5}, {"flow_uv_scale", json::array({2, 3})},
                                   {"flow_uv_scroll", json::array({0.2, -0.1})}});
    t.link(grid, mesh, 0);
    t.link(tex, mesh, 1);
    t.link(flow, "image", mesh, "flowmap");
    {
        const SceneMaterial& m = onlyItem(sceneOf(t, mesh, 45)).material; // age 1 s
        REQUIRE(m.flowTexture != nullptr);
        CHECK(m.flowStrength == doctest::Approx(0.25f));
        CHECK(m.flowPeriod == doctest::Approx(0.4f));
        CHECK(std::abs(m.flowPhase - 0.5f) <= 1e-6f); // frac(1 / 0.4)
        CHECK(m.flowPhaseNoise == doctest::Approx(0.5f));
        CHECK(m.flowUvScale.x == doctest::Approx(2.0f));
        CHECK(m.flowUvScale.y == doctest::Approx(3.0f));
        CHECK(m.flowUvOffset.x == doctest::Approx(0.2f));
        CHECK(m.flowUvOffset.y == doctest::Approx(-0.1f));
        CHECK(m.sources.flow == "my_flow");
        CHECK(m.flowBase);
        CHECK(!m.flowErosion);
        CHECK(sceneFlowUse(m).base);
    }
    t.set(mesh, "flow_target", "erosion");
    {
        const SceneMaterial& m = onlyItem(sceneOf(t, mesh, 45)).material;
        CHECK(!m.flowBase);
        CHECK(m.flowErosion);
    }
    t.set(mesh, "flow_target", "both");
    {
        const SceneMaterial& m = onlyItem(sceneOf(t, mesh, 45)).material;
        CHECK(m.flowBase);
        CHECK(m.flowErosion);
    }
    // The phase repeats exactly every period (computed from frames, not accumulated in float).
    t.set(mesh, "flow_period", 1.0);
    const float ph0 = onlyItem(sceneOf(t, mesh, 25)).material.flowPhase;
    CHECK(ph0 == doctest::Approx(10.0f / 30.0f));
    CHECK(onlyItem(sceneOf(t, mesh, 55)).material.flowPhase == ph0);
    CHECK(onlyItem(sceneOf(t, mesh, 85)).material.flowPhase == ph0);

    // Sprite and beam (no geometry input) carry the same fields.
    Node& spr = t.add("fx.sprite", {{"duration", 50}, {"flow_strength", 0.3}});
    t.link(tex, spr, 0);
    t.link(flow, "image", spr, "flowmap");
    CHECK(onlyItem(sceneOf(t, spr, 5)).material.flowStrength == doctest::Approx(0.3f));
    CHECK(sceneFlowUse(onlyItem(sceneOf(t, spr, 5)).material).base);
    Node& beam = t.add("fx.beam", {{"duration", 50}, {"flow_target", "both"}});
    Node& ero = t.add("img.noise", {{"width", 16}, {"height", 16}});
    t.link(tex, beam, 0);
    t.link(ero, beam, 1);
    t.link(flow, "image", beam, "flowmap");
    t.set(beam, "erosion_over_life", json{{"interp", "linear"}, {"keys", json::array({json{{"pos", 0}, {"value", 0.3}}, json{{"pos", 1}, {"value", 0.3}}})}});
    const SceneMaterial& bm = onlyItem(sceneOf(t, beam, 5)).material;
    CHECK(bm.flowStrength == doctest::Approx(0.15f));
    CHECK(sceneFlowUse(bm).base);
    CHECK(sceneFlowUse(bm).erosion);
}

TEST_CASE("REQ-FLOW-002: a flow that is off renders bit-identically") {
    auto ref = [](Scene s) { return render(s); };
    Scene base;
    base.items.push_back(quadItem(SceneBlend::Alpha));
    SceneMaterial& m0 = base.items[0].material;
    m0.texture = sineTexture();
    m0.erosionTexture = uTexture(64, [](float u) { return 0.5f + 0.5f * std::cos(kFlowTwoPi * 2.0f * u); });
    m0.erosionThreshold = 0.4f;
    m0.erosionSoftness = 0.1f;
    const auto withFlow = [](SceneMaterial& m) {
        m.flowTexture = flowConst(Vec2(0.7f, -0.3f), 0.6f);
        m.flowStrength = 0.2f;
        m.flowPhase = 0.3f;
        m.flowPhaseNoise = 0.5f;
        m.flowUvOffset = Vec2(0.1f, 0.2f);
    };
    SUBCASE("no flow texture") {
        Scene s = base;
        withFlow(s.items[0].material);
        s.items[0].material.flowTexture = nullptr;
        CHECK(sameBits(*render(s), *ref(base)));
    }
    SUBCASE("flow_strength 0") {
        Scene s = base;
        withFlow(s.items[0].material);
        s.items[0].material.flowStrength = 0.0f;
        CHECK(sameBits(*render(s), *ref(base)));
    }
    SUBCASE("flipbook base with target base") {
        Scene b = base;
        b.items[0].material.subUVColumns = 2;
        b.items[0].material.subUVRows = 2;
        Scene s = b;
        withFlow(s.items[0].material);
        CHECK(!sceneFlowUse(s.items[0].material).any());
        CHECK(sameBits(*render(s), *ref(b)));
    }
    SUBCASE("six-way base") {
        Scene b = base;
        b.items[0].material.lit = true;
        b.items[0].material.sixWayPositive = std::make_shared<Image>(8, 8, Vec4(0.8f, 0.5f, 0.3f, 1));
        b.items[0].material.sixWayNegative = std::make_shared<Image>(8, 8, Vec4(0.2f, 0.4f, 0.6f, 1));
        Scene s = b;
        withFlow(s.items[0].material);
        CHECK(!sceneFlowUse(s.items[0].material).any());
        CHECK(sameBits(*render(s), *ref(b)));
    }
    SUBCASE("erosion target without an erosion texture") {
        Scene b = base;
        b.items[0].material.erosionTexture = nullptr;
        Scene s = b;
        withFlow(s.items[0].material);
        s.items[0].material.flowBase = false;
        s.items[0].material.flowErosion = true;
        CHECK(!sceneFlowUse(s.items[0].material).any());
        CHECK(sameBits(*render(s), *ref(b)));
    }
}

TEST_CASE("REQ-FLOW-003: the base texture follows the two-phase flow formula") {
    const ImagePtr tex = sineTexture();
    const std::vector<float> t = row(*tex);
    const float s = 0.2f;
    const float F = (0.8f - 0.5f) * 2.0f * s; // RG = (0.8, 0.5)
    Scene sc;
    sc.items.push_back(quadItem());
    SceneMaterial& m = sc.items[0].material;
    m.texture = tex;
    m.flowTexture = std::make_shared<Image>(4, 4, Vec4(0.8f, 0.5f, 0, 1));
    m.flowStrength = s;
    for (float phase : {0.0f, 0.1f, 0.25f, 0.5f, 0.75f, 0.9f}) {
        CAPTURE(phase);
        m.flowPhase = phase;
        const auto img = render(sc);
        CHECK(maxRowError(*img, 32, t, 0.0f, F, phase) <= 0.01f);
        // Sign: the pattern moves toward +u (sampling at u - F p); the opposite sign does not match.
        if (phase == 0.25f || phase == 0.75f) CHECK(maxRowError(*img, 32, t, 0.0f, -F, phase) > 0.05f);
    }
    // The pattern moves toward +u as the phase grows: the flowed value at phase p is close to T(u - F p) when w ~ 1.
    m.flowPhase = 0.02f; // p0 = 0.02, w = 0.96
    const float before = render(sc)->at(16, 32).x;
    m.flowPhase = 0.04f;
    const float after = render(sc)->at(16, 32).x;
    CHECK(after < before); // u = 0.258 sits just past the sine's peak: sampling further left (smaller u) lowers the value
}

TEST_CASE("REQ-FLOW-004: the phase is frac(age / period) and the flow has no pop at the wraps") {
    TestGraph t;
    t.graph.settings.fps = 30;
    Node& grid = t.add("geo.grid", {{"orientation", "xy"}, {"size", json::array({2, 2})}});
    Node& tex = t.add("img.noise", {{"width", 32}, {"height", 32}, {"scale", 3}});
    Node& flow = t.add("img.flowmap", {{"width", 32}, {"height", 32}, {"mode", "noise"}, {"strength", 1.0}});
    Node& mesh = t.add("fx.mesh", {{"duration", 100000}, {"flow_strength", 0.2}, {"flow_period", 1.0}});
    t.link(grid, mesh, 0);
    t.link(tex, mesh, 1);
    t.link(flow, "image", mesh, "flowmap");
    std::vector<std::shared_ptr<Image>> frames;
    for (int f = 0; f <= 40; ++f) {
        ScenePtr s = sceneOf(t, mesh, f);
        frames.push_back(render(*s));
    }
    CHECK(sameBits(*frames[10], *frames[40])); // one period later
    // Frame-to-frame changes over one cycle; the wraps are at phase 0 (frame 30) and 0.5 (frame 15).
    std::vector<double> d;
    for (int f = 1; f <= 30; ++f) {
        double sum = 0;
        for (size_t i = 0; i < frames[(size_t)f]->data.size(); ++i) sum += std::abs(frames[(size_t)f]->data[i] - frames[(size_t)f - 1]->data[i]);
        d.push_back(sum / (double)frames[(size_t)f]->data.size());
    }
    std::vector<double> sorted = d;
    std::sort(sorted.begin(), sorted.end());
    const double median = sorted[sorted.size() / 2];
    CHECK(median > 0.0);
    CAPTURE(median);
    CHECK(d[14] <= 2.0 * median); // frame 14 -> 15
    CHECK(d[15] <= 2.0 * median); // frame 15 -> 16
    CHECK(d[29] <= 2.0 * median); // frame 29 -> 30
    // flow_period 0 is clamped to 0.01 s; the output stays finite.
    t.set(mesh, "flow_period", 0.0);
    const SceneMaterial& m = onlyItem(sceneOf(t, mesh, 7)).material;
    CHECK(m.flowPeriod == doctest::Approx(0.01f));
    CHECK(m.flowPhase >= 0.0f);
    CHECK(m.flowPhase < 1.0f);
    const auto img = render(*sceneOf(t, mesh, 7));
    for (float v : img->data) CHECK_FALSE(!std::isfinite(v));
}

TEST_CASE("REQ-FLOW-005: the erosion lookup flows with flow_target erosion or both") {
    const ImagePtr ero = sineTexture();
    const std::vector<float> e = row(*ero);
    const float s = 0.25f;
    const float F = (0.9f - 0.5f) * 2.0f * s;
    Scene sc;
    sc.items.push_back(quadItem());
    SceneMaterial& m = sc.items[0].material;
    m.erosionTexture = ero;
    m.erosionThreshold = 0.5f;
    m.erosionSoftness = 0.0f;
    m.flowTexture = std::make_shared<Image>(4, 4, Vec4(0.9f, 0.5f, 0, 1));
    m.flowStrength = s;
    m.flowBase = false;
    m.flowErosion = true;
    for (float phase : {0.1f, 0.3f, 0.6f, 0.85f}) {
        CAPTURE(phase);
        m.flowPhase = phase;
        const auto img = render(sc);
        int checked = 0, wrong = 0;
        for (int x = 0; x < 64; ++x) {
            const float u = ((float)x + 0.5f) / 64.0f;
            const float want = flowed(e, u, F, phase);
            if (std::abs(want - 0.5f) < 0.02f) continue; // too close to the threshold for bilinear rounding
            ++checked;
            const bool in = img->at(x, 32).x > 0.5f;
            if (in != (want >= 0.5f)) ++wrong;
        }
        CHECK(checked > 40);
        CHECK(wrong == 0);
    }
    // Target erosion leaves the base colour unflowed: with an erosion map of 1 everywhere the image equals no flow.
    {
        Scene a;
        a.items.push_back(quadItem());
        a.items[0].material.texture = sineTexture();
        a.items[0].material.erosionTexture = std::make_shared<Image>(4, 4, Vec4(1));
        a.items[0].material.erosionThreshold = 0.5f;
        Scene b = a;
        SceneMaterial& mb = b.items[0].material;
        mb.flowTexture = std::make_shared<Image>(4, 4, Vec4(0.9f, 0.5f, 0, 1));
        mb.flowStrength = 0.3f;
        mb.flowPhase = 0.3f;
        mb.flowBase = false;
        mb.flowErosion = true;
        CHECK(sameBits(*render(a), *render(b)));
    }
    // Both: the base and the erosion move by the same F, p0, p1 and w.
    m.texture = sineTexture();
    m.flowBase = true;
    m.flowPhase = 0.3f;
    const auto img = render(sc);
    int checked = 0;
    for (int x = 0; x < 64; ++x) {
        const float u = ((float)x + 0.5f) / 64.0f;
        const float want = flowed(e, u, F, 0.3f);
        if (std::abs(want - 0.5f) < 0.02f) continue;
        if (want >= 0.5f) {
            ++checked;
            CHECK(std::abs(img->at(x, 32).x - want) <= 0.01f); // base = the same flowed sine
        } else {
            CHECK(img->at(x, 32).x == doctest::Approx(0.0f)); // eroded away: the black background
        }
    }
    CHECK(checked > 20);
}

TEST_CASE("REQ-FLOW-006: phase noise offsets the phase by flow_phase_noise * B") {
    Scene sc;
    sc.items.push_back(quadItem());
    SceneMaterial& m = sc.items[0].material;
    m.texture = sineTexture();
    m.flowStrength = 0.2f;
    m.flowTexture = flowConst(Vec2(0.6f, 0.2f), 0.5f);
    m.flowPhaseNoise = 1.0f;
    m.flowPhase = 0.2f;
    const auto noisy = render(sc);
    m.flowPhaseNoise = 0.0f;
    m.flowPhase = 0.7f;
    const auto shifted = render(sc);
    double maxd = 0;
    for (size_t i = 0; i < noisy->data.size(); ++i) maxd = std::max(maxd, (double)std::abs(noisy->data[i] - shifted->data[i]));
    CHECK(maxd <= 1e-5);
    // Noise 0 ignores B.
    m.flowTexture = flowConst(Vec2(0.6f, 0.2f), 0.0f);
    const auto b0 = render(sc);
    m.flowTexture = flowConst(Vec2(0.6f, 0.2f), 1.0f);
    CHECK(sameBits(*b0, *render(sc)));
}

TEST_CASE("REQ-FLOW-007: uv offsets, distortion, flow_uv_scale and the warnings of the layer nodes") {
    const ImagePtr tex = sineTexture();
    const std::vector<float> t = row(*tex);
    // A step flow: the left half moves (RG 0.9), the right half is still (RG 0.5).
    auto step = std::make_shared<Image>(64, 4);
    for (int y = 0; y < 4; ++y)
        for (int x = 0; x < 64; ++x) step->set(x, y, Vec4(x < 32 ? 0.9f : 0.5f, 0.5f, 0, 1));
    std::vector<float> fr = row(*step);
    for (float& v : fr) v = (v - 0.5f) * 2.0f;
    const float s = 0.2f, phase = 0.3f;
    Scene sc;
    sc.items.push_back(quadItem());
    SceneMaterial& m = sc.items[0].material;
    m.texture = tex;
    m.flowTexture = step;
    m.flowStrength = s;
    m.flowPhase = phase;
    // Expected value at pixel x: the flow is read at flowScale * u (raw uv), the texture at u + shift - F p.
    auto expected = [&](float u, float shift, float flowScale) {
        const float F = bilerpRepeat(fr, u * flowScale) * s;
        return flowed(t, u + shift, F, phase);
    };
    auto maxErr = [&](const Image& img, float shift, float flowScale) {
        float err = 0;
        for (int x = 0; x < 64; ++x) {
            const float u = ((float)x + 0.5f) / 64.0f;
            err = std::max(err, std::abs(img.at(x, 32).x - expected(u, shift, flowScale)));
        }
        return err;
    };
    CHECK(maxErr(*render(sc), 0.0f, 1.0f) <= 0.01f);
    // uv_offset (the uv_scroll result) and the flow offset add.
    m.uvOffset = Vec2(0.15f, 0);
    CHECK(maxErr(*render(sc), 0.15f, 1.0f) <= 0.01f);
    m.uvOffset = Vec2(0, 0);
    // Distortion shifts the base lookup only; the flow is still read at the raw uv.
    m.distortionTexture = std::make_shared<Image>(4, 4, Vec4(1.0f, 0.5f, 0, 1)); // d = ((R - 0.5) * 2 * strength, 0)
    m.distortionStrength = 0.25f;                                                   // d = (0.25, 0)
    {
        const auto img = render(sc);
        CHECK(maxErr(*img, 0.25f, 1.0f) <= 0.01f);
        // Reading the flow at the distorted uv would give a visibly different image.
        float wrong = 0;
        for (int x = 0; x < 64; ++x) {
            const float u = ((float)x + 0.5f) / 64.0f;
            const float F = bilerpRepeat(fr, u + 0.25f) * s;
            wrong = std::max(wrong, std::abs(img->at(x, 32).x - flowed(t, u + 0.25f, F, phase)));
        }
        CHECK(wrong > 0.05f);
    }
    m.distortionTexture = nullptr;
    m.distortionStrength = 0;
    // flow_uv_scale tiles the flow lookup.
    m.flowUvScale = Vec2(2, 1);
    CHECK(maxErr(*render(sc), 0.0f, 2.0f) <= 0.01f);

    // Warnings of the layer nodes.
    TestGraph g;
    Node& grid = g.add("geo.grid", {{"orientation", "xy"}});
    Node& img = g.add("img.constant", {{"width", 8}, {"height", 8}});
    Node& flow = g.add("img.flowmap", {{"width", 16}, {"height", 16}});
    Node& flip = g.add("fx.mesh", {{"columns", 2}, {"rows", 2}});
    g.link(grid, flip, 0);
    g.link(img, flip, 1);
    g.link(flow, "image", flip, "flowmap");
    CHECK(hasWarning(warningsOf(g, flip, 1), "flipbook textures are not flowed"));
    Node& six = g.add("fx.sprite", {{"lit", true}});
    g.link(img, six, 0);
    g.link(img, six, 3);
    g.link(img, six, 4);
    g.link(flow, "image", six, "flowmap");
    CHECK(hasWarning(warningsOf(g, six, 1), "six-way lightmaps are not flowed"));
    Node& bare = g.add("fx.beam");
    g.link(flow, "image", bare, "flowmap");
    CHECK(hasWarning(warningsOf(g, bare, 1), "nothing to move"));
    g.set(bare, "flow_target", "erosion");
    CHECK(hasWarning(warningsOf(g, bare, 1), "needs an erosion texture"));
    // No warning when the flow is used, nor when it is switched off.
    Node& ok = g.add("fx.mesh");
    g.link(grid, ok, 0);
    g.link(img, ok, 1);
    g.link(flow, "image", ok, "flowmap");
    CHECK(!hasWarning(warningsOf(g, ok, 1), "flow"));
    g.set(bare, "flow_strength", 0.0);
    CHECK(!hasWarning(warningsOf(g, bare, 1), "flow"));
}

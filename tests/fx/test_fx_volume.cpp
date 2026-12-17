// fx.volume node (docs/spec/26-fx-volume.md §3): REQ-FXVOL-001..003.
#include "test_util.h"
#include "core/node.h"
#include "core/scene.h"
#include "render/render.h"

#include <cmath>
#include <cstring>

using namespace vfxtest;

namespace {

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
bool sameData(const Volume& a, const Volume& b) {
    return a.nx == b.nx && a.ny == b.ny && a.nz == b.nz && a.data.size() == b.data.size() &&
           std::memcmp(a.data.data(), b.data.data(), a.data.size() * sizeof(float)) == 0;
}
void checkVec(Vec3 got, Vec3 want, float eps = 1e-4f) {
    CAPTURE(got.x);
    CAPTURE(got.y);
    CAPTURE(got.z);
    CAPTURE(want.x);
    CAPTURE(want.y);
    CAPTURE(want.z);
    CHECK(length(got - want) <= eps);
}
json ramp2(double a, double b) {
    return {{"interp", "linear"}, {"keys", json::array({{{"pos", 0.0}, {"value", a}}, {{"pos", 1.0}, {"value", b}}})}};
}
json colorRamp2(json a, json b) {
    return {{"interp", "linear"}, {"keys", json::array({{{"pos", 0.0}, {"value", a}}, {{"pos", 1.0}, {"value", b}}})}};
}

// A small, fast smoke sim (changes every frame).
Node& smallSim(TestGraph& t) {
    return t.add("sim.smoke3d", {{"resolution", 12}, {"size", json::array({1, 1.5, 1})}, {"center", json::array({0, 0.75, 0})},
                                 {"source_center", json::array({0, 0.2, 0})}, {"source_radius", 0.25}, {"pressure_iterations", 10}},
                 "smoke");
}

} // namespace

TEST_CASE("REQ-FXVOL-001: fx.volume layer") {
    const NodeTypeDef* def = NodeRegistry::instance().find("fx.volume");
    REQUIRE(def != nullptr);
    CHECK(def->category == "Effect/Layer");
    CHECK(def->time == TimeBehavior::Dependent);
    CHECK(def->inputs.size() == 3);
    CHECK(def->inputs[0].name == "density");
    CHECK_FALSE(def->inputs[0].optional);
    CHECK(def->inputs[1].name == "temperature");
    CHECK(def->inputs[1].optional);
    CHECK(def->inputs[2].name == "flame");
    CHECK(def->inputs[2].optional);

    TestGraph t;
    Node& den = t.add("sim.smoke3d", {{"resolution", 8}, {"size", json::array({2, 1, 1})}, {"center", json::array({1, 0.5, 0})},
                                      {"pressure_iterations", 4}},
                      "puff");
    Node& v = t.add("fx.volume", {{"start_frame", 10}, {"duration", 20}}, "steam");
    t.link(den, "density", v, "density");

    SUBCASE("timing, kind and sources") {
        CHECK(sceneOf(t, v, 5)->items.empty());
        CHECK(sceneOf(t, v, 31)->items.empty());
        CHECK(sceneOf(t, v, 10)->items.size() == 1);
        const ScenePtr s = sceneOf(t, v, 15);
        const SceneItem& it = onlyItem(s);
        CHECK(it.kind == SceneItemKind::Volume);
        CHECK(it.layerType == "volume");
        CHECK(it.name == "steam");
        CHECK(std::string(sceneItemKindName(it.kind)) == "volume");
        CHECK(it.life == doctest::Approx(0.25));
        REQUIRE(it.volume);
        CHECK(it.volume->density);
        CHECK(it.volume->densitySource == "puff");
        CHECK(it.volume->temperatureSource.empty());
        CHECK(it.volume->temperature == nullptr);
        CHECK(it.volume->flame == nullptr);
        CHECK(it.volume->inputFrame == doctest::Approx(15));
        // Identity placement: the volume stays where it was made.
        checkVec(it.transform.transformPoint(Vec3(1, 2, 3)), Vec3(1, 2, 3));
    }
    SUBCASE("placement = Mat4::trs about each pivot") {
        const Vec3 tr(0.5f, -1, 2), rot(10, 30, -20), sc(2, 0.5f, 1.5f);
        t.set(v, "translate", json::array({tr.x, tr.y, tr.z}));
        t.set(v, "rotate", json::array({rot.x, rot.y, rot.z}));
        t.set(v, "scale", json::array({sc.x, sc.y, sc.z}));
        t.set(v, "uniform_scale", 2);
        const Vec3 bmin(0, 0, -0.5f), bmax(2, 1, 0.5f);
        const std::pair<const char*, Vec3> pivots[] = {
            {"origin", Vec3(0)}, {"center", (bmin + bmax) * 0.5f}, {"bottom_center", Vec3(1, 0, 0)}};
        for (const auto& [name, pv] : pivots) {
            CAPTURE(name);
            t.set(v, "pivot", name);
            const SceneItem& it = onlyItem(sceneOf(t, v, 15));
            checkVec(it.volume->density->bmin, bmin, 1e-5f);
            checkVec(it.volume->density->bmax, bmax, 1e-5f);
            const Mat4 want = Mat4::trs(tr, rot, sc * 2.0f, pv);
            for (Vec3 p : {Vec3(0), Vec3(1, 2, 3), bmin, bmax}) checkVec(it.transform.transformPoint(p), want.transformPoint(p), 1e-4f);
            // The pivot itself only moves by translate (bottom_center: the box bottom stays at y = translate.y here).
            checkVec(it.transform.transformPoint(pv), pv + tr, 1e-4f);
        }
    }
    SUBCASE("input validation") {
        Node& bad = t.add("fx.volume", {{"duration", 20}}, "bad");
        t.link(den, "velocity", bad, "density"); // a vector volume
        const std::string err = t.cookError(bad, 5);
        CHECK(err.find("density must be a scalar volume") != std::string::npos);
        Node& ok = t.add("fx.volume", {{"duration", 20}}, "ok");
        t.link(den, "density", ok, "density");
        t.link(den, "velocity", ok, "temperature");
        CHECK(hasWarning(warningsOf(t, ok, 5), "temperature input is a vector volume"));
        CHECK(onlyItem(sceneOf(t, ok, 5)).volume->temperature == nullptr);
        // No (or an empty) density: an empty scene and a warning, not an error.
        Node& none = t.add("fx.volume", {{"duration", 20}}, "none");
        CHECK(sceneOf(t, none, 5)->items.empty());
        CHECK(hasWarning(warningsOf(t, none, 5), "density input is empty"));
    }
}

TEST_CASE("REQ-FXVOL-002: input frame mapping") {
    TestGraph t;
    t.graph.settings.frameStart = 0;
    t.graph.settings.frameEnd = 40;
    Node& sim = smallSim(t);
    Node& v = t.add("fx.volume", {{"duration", 40}}, "smoke_layer");
    t.link(sim, "density", v, "density");
    auto simAt = [&](double f) { return t.volume(sim, f, 0); };
    auto layerDensity = [&](Node& n, double f) { return onlyItem(sceneOf(t, n, f)).volume->density; };

    SUBCASE("scene mode") {
        const VolumePtr a = layerDensity(v, 7);
        CHECK(sameData(*a, *simAt(7)));
        CHECK(onlyItem(sceneOf(t, v, 7)).volume->inputFrame == doctest::Approx(7));
        CHECK_FALSE(sameData(*simAt(7), *simAt(6))); // the sim does change between frames
    }
    SUBCASE("layer mode, speed and blending") {
        t.set(v, "start_frame", 10);
        t.set(v, "input_frame_mode", "layer");
        t.set(v, "input_start", 3);
        t.set(v, "input_speed", 0.5);
        CHECK(onlyItem(sceneOf(t, v, 14)).volume->inputFrame == doctest::Approx(5));
        CHECK(sameData(*layerDensity(v, 14), *simAt(5)));
        // Frame 15 -> input 5.5: the voxel-wise mean of frames 5 and 6.
        const VolumePtr mid = layerDensity(v, 15);
        const VolumePtr f5 = simAt(5), f6 = simAt(6);
        REQUIRE(mid->data.size() == f5->data.size());
        double maxErr = 0;
        for (size_t i = 0; i < mid->data.size(); ++i)
            maxErr = std::max(maxErr, (double)std::abs(mid->data[i] - (f5->data[i] + (f6->data[i] - f5->data[i]) * 0.5f)));
        CHECK(maxErr <= 1e-6);
        t.set(v, "input_blend", false);
        CHECK(sameData(*layerDensity(v, 15), *f5));
    }
    SUBCASE("under fx.timeshift") {
        Node& ts = t.add("fx.timeshift", {{"delay", 4}}, "later");
        t.link(v, ts, 0);
        const ScenePtr s = sceneOf(t, ts, 20);
        const SceneItem& it = onlyItem(s);
        CHECK(sameData(*it.volume->density, *simAt(16)));
        CHECK(it.volume->inputFrame == doctest::Approx(16));
    }
}

TEST_CASE("REQ-FXVOL-003: over-life multipliers and limits") {
    TestGraph t;
    Node& sim = t.add("sim.smoke3d", {{"resolution", 8}, {"pressure_iterations", 4}}, "heat");
    Node& v = t.add("fx.volume", {{"duration", 20}}, "fire");
    t.link(sim, "density", v, "density");
    t.link(sim, "temperature", v, "temperature");

    SUBCASE("multipliers at life 0.5") {
        t.set(v, "albedo", json::array({0.5, 1.0, 0.25, 1}));
        t.set(v, "color_over_life", colorRamp2(json::array({1, 1, 1, 1}), json::array({0, 0.5, 1, 0.2})));
        t.set(v, "alpha_over_life", ramp2(1, 0.5));
        t.set(v, "emissive", 3);
        t.set(v, "emissive_over_life", ramp2(0, 1));
        const SceneItem& it = onlyItem(sceneOf(t, v, 10));
        CHECK(it.life == doctest::Approx(0.5));
        const SceneVolume& sv = *it.volume;
        checkVec(sv.shading.albedo, Vec3(0.5f * 0.5f, 1.0f * 0.75f, 0.25f * 1.0f), 1e-5f);
        CHECK(sv.densityMul == doctest::Approx(0.6 * 0.75)); // colour alpha 0.6 x alpha_over_life 0.75
        CHECK(sv.emissiveMul == doctest::Approx(3 * 0.5));
        CHECK(sv.temperatureSource == "heat");
        CHECK(sv.temperature);
    }
    SUBCASE("extreme parameters stay finite") {
        t.set(v, "density_scale", 1e9);
        t.set(v, "steps", 1000000000);
        t.set(v, "shadow_steps", -5);
        t.set(v, "scale", json::array({0, 1, 1}));
        t.set(v, "rotate", json::array({1e6, -1e6, 3}));
        t.set(v, "input_frame_mode", "layer");
        t.set(v, "input_speed", -100);
        t.set(v, "emissive", 1e9);
        const SceneItem& it = onlyItem(sceneOf(t, v, 10));
        const SceneVolume& sv = *it.volume;
        CHECK(std::isfinite(sv.shading.densityScale));
        CHECK(sv.shading.steps <= 1024);
        CHECK(sv.shading.shadowSteps >= 1);
        CHECK(std::isfinite(sv.emissiveMul));
        for (float f : it.transform.m) CHECK(std::isfinite(f));
        // A degenerate (scale 0) or huge-density volume renders finite pixels.
        auto s = std::make_shared<Scene>(*sceneOf(t, v, 10));
        SceneRenderOptions o;
        o.width = o.height = 64;
        for (int pass = 0; pass < 2; ++pass) {
            auto img = renderSceneCpu(*s, o);
            bool finite = true;
            for (float f : img->data) finite = finite && std::isfinite(f);
            CHECK(finite);
            t.set(v, "scale", json::array({1, 1, 1}));
            s = std::make_shared<Scene>(*sceneOf(t, v, 10));
        }
    }
}

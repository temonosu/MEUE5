// fx.impact in out.effect and the import script (docs/spec/29-impact.md §5): REQ-IMP-030..033. The HLSL of PP_ is compiled
// as C++ and compared with the preview's pass, the Python runs against a stub `unreal` module.
#include "test_util.h"
#include "core/image_io.h"
#include "core/impact.h"
#include "core/scene.h"
#include "export/export.h"
#include "export/impact_ue.h"
#include "render/impact_post.h"
#include "render/render_internal.h"

#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>

using namespace vfxtest;
namespace fs = std::filesystem;

namespace {

std::string freshDir(const std::string& name) {
    const fs::path d = fs::temp_directory_path() / ("vfxtool_impact_" + name);
    fs::remove_all(d);
    fs::create_directories(d);
    return d.string();
}
std::string readText(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    std::stringstream s;
    s << f.rdbuf();
    return s.str();
}
bool contains(const std::string& s, const std::string& w) { return s.find(w) != std::string::npos; }
bool runs(const std::string& command) { return std::system((command + " > /dev/null 2>&1").c_str()) == 0; }

struct HitExport {
    std::string dir;
    json fx, meta, manifest;
    std::vector<std::string> warnings;
};
struct Setup {
    bool impact = true, second = false;
    json params = json::object();
    double start = 0, end = 60, step = 1;
};

HitExport exportHit(const std::string& name, const Setup& o = {}) {
    TestGraph t;
    t.graph.settings.fps = 30;
    Node& layer = t.add("fx.decal", {{"start_frame", 0}, {"duration", 200}}, "scorch");
    Node& env = t.add("fx.scene", {{"camera_target", json::array({0.3, 0.8, 0})}, {"camera_distance", 4}, {"camera_yaw", 40}, {"camera_pitch", 15}, {"camera_fov", 45}}, "env");
    t.link(layer, env);
    Node& out = t.add("out.effect", {{"name", "Hit"}, {"start_frame", o.start}, {"end_frame", o.end}, {"frame_step", o.step}, {"material_target", "standalone"}}, "fx_out");
    Node* last = &env;
    if (o.impact) {
        Node& hit = t.add("fx.impact", {{"frame", 20}, {"center", json::array({0.5, 0.25, -1})}, {"seed", 3}}, "hit");
        for (const auto& [k, v] : o.params.items()) t.set(hit, k, v);
        t.link(*last, hit);
        last = &hit;
        if (o.second) {
            Node& again = t.add("fx.impact", {{"frame", 48}, {"center", json::array({2, 0, 0})}, {"flash_color", json::array({1, 0.5, 0.2, 1})}, {"frames_threshold", 0.3}}, "again");
            t.link(*last, again);
            last = &again;
        }
    }
    t.link(*last, out);
    HitExport x;
    x.dir = freshDir(name);
    ExportSink sink;
    sink.directory = x.dir;
    t.eval.runExport(out.id, 0, sink);
    if (const NodeStatus* st = t.eval.status(out.id)) x.warnings = st->warnings;
    for (const ExportedFile& f : sink.files)
        if (f.kind == "effect") x.fx = json::parse(readText(f.path));
    x.manifest = writeExportPackage(x.dir, t.graph.settings, sink.files);
    for (const json& e : x.manifest["files"])
        if (e["kind"] == "effect") x.meta = e["meta"];
    REQUIRE(x.fx.is_object());
    REQUIRE(x.meta.is_object());
    return x;
}

Vec3 v3(const json& j) { return {j[0].get<float>(), j[1].get<float>(), j[2].get<float>()}; }

// Axes of Unreal's FRotationMatrix for (pitch, yaw, roll) in degrees.
void rotationAxes(Vec3 r, Vec3& x, Vec3& y, Vec3& z) {
    const float sp = std::sin(r.x * kDegToRad), cp = std::cos(r.x * kDegToRad), sy = std::sin(r.y * kDegToRad), cy = std::cos(r.y * kDegToRad), sr = std::sin(r.z * kDegToRad),
                cr = std::cos(r.z * kDegToRad);
    x = {cp * cy, cp * sy, sp};
    y = {sr * sp * cy - cr * sy, sr * sp * sy + cr * cy, -sr * cp};
    z = {-(cr * sp * cy + sr * sy), cy * sr - cr * sp * sy, cr * cp};
}

} // namespace

TEST_CASE("REQ-IMP-030: the impact block of out.effect") {
    SUBCASE("events and samples") {
        const HitExport x = exportHit("block");
        REQUIRE(x.fx.contains("impact"));
        const json& m = x.fx["impact"];
        REQUIRE(m["events"].size() == 1);
        const json& e = m["events"][0];
        CHECK(e["name"] == "hit");
        CHECK(e["frame"] == 20.0);
        CHECK(e["seconds"].get<double>() == doctest::Approx(20.0 / 30));
        CHECK(length(v3(e["center_ue_cm"]) - Vec3(50, -100, 25)) < 1e-3f);
        CHECK(e["hit_stop"]["frames_added"] == 4.0);
        CHECK(e["hit_stop"]["speed"].get<double>() == doctest::Approx(0.05));
        CHECK(e["hit_stop"]["hold_seconds"].get<double>() == doctest::Approx(4 / 0.95 / 30).epsilon(1e-3));
        CHECK(e["shake"]["amplitude_cm"].get<double>() == doctest::Approx(8));
        CHECK(e["flash"]["start_seconds"].get<double>() == doctest::Approx(2.0 / 30).epsilon(1e-3));
        CHECK(m["flashes_per_second"].get<double>() <= m["flashes_per_second_limit"].get<double>());
        const json& s = m["samples"];
        REQUIRE(s["frames"].size() == 16); // the shake is the longest effect
        CHECK(s["frames"][0] == 20.0);
        for (const auto& [name, column] : s.items()) CHECK_MESSAGE(column.size() == s["frames"].size(), name);
        CHECK(s["frame_amount"][0] == 1.0);
        CHECK(s["frame_invert"][1] == 1.0);
        CHECK(s["flash_amount"][2].get<double>() == doctest::Approx(0.8));
        CHECK(s["fov_deg"][0].get<double>() == doctest::Approx(40));
        CHECK(x.meta["impact"]["events"] == m["events"]);
        CHECK(x.meta["impact"]["samples"] == m["samples"]);
        CHECK(x.warnings.empty());
    }
    SUBCASE("camera deltas rebuild the preview's shaken camera") {
        const HitExport x = exportHit("camera");
        const json& s = x.fx["impact"]["samples"];
        Camera cam;
        cam.target = Vec3(0.3f, 0.8f, 0);
        cam.yaw = 40;
        cam.pitch = 15;
        cam.distance = 4;
        cam.fovY = 45;
        const CameraBasis still = cameraBasis(cam);
        const Vec3 base(-15, std::atan2(still.fwd.z, still.fwd.x) / kDegToRad, 0); // pitch, yaw, roll in Unreal
        for (size_t i = 0; i < s["frames"].size(); ++i) {
            SceneImpactEvent e;
            Camera c = cam;
            const Vec3 local = v3(s["shake_local_cm"][i]) * 0.01f; // forward, right, up
            c.shakeOffset = Vec3(local.y, local.z, -local.x);
            c.shakeRotation = v3(s["shake_local_deg"][i]);
            const CameraBasis b = cameraBasis(c);
            const Vec3 pos = Vec3(still.pos.x, still.pos.z, still.pos.y) * 100.0f + v3(s["camera_location_delta_cm"][i]);
            CHECK(length(pos - Vec3(b.pos.x, b.pos.z, b.pos.y) * 100.0f) < 0.01f);
            Vec3 X, Y, Z;
            rotationAxes(base + v3(s["camera_rotation_delta_deg"][i]), X, Y, Z);
            CHECK(length(X - Vec3(b.fwd.x, b.fwd.z, b.fwd.y)) < 1e-4f);
            CHECK(length(Y - Vec3(b.right.x, b.right.z, b.right.y)) < 1e-4f);
            CHECK(length(Z - Vec3(b.up.x, b.up.z, b.up.y)) < 1e-4f);
        }
    }
    SUBCASE("two hits, the second one after the first one's hold") {
        Setup o;
        o.second = true;
        o.end = 80;
        const HitExport x = exportHit("two", o);
        const json& e = x.fx["impact"]["events"];
        REQUIRE(e.size() == 2);
        CHECK(e[0]["frame"] == 20.0);
        CHECK(e[1]["name"] == "again");
        CHECK(e[1]["frame"] == 48.0);
        CHECK(x.fx["impact"]["samples"]["frames"].size() == 32);
    }
    SUBCASE("no impact: no key; outside the range: a warning") {
        Setup o;
        o.impact = false;
        const HitExport none = exportHit("none", o);
        CHECK_FALSE(none.fx.contains("impact"));
        CHECK_FALSE(none.meta.contains("impact"));
        o.impact = true;
        o.end = 10;
        const HitExport early = exportHit("early", o);
        CHECK_FALSE(early.fx.contains("impact"));
        REQUIRE_FALSE(early.warnings.empty());
        CHECK(contains(early.warnings[0], "no hit between"));
        o.end = 60;
        o.step = 2;
        bool coarse = false;
        for (const std::string& w : exportHit("coarse", o).warnings) coarse = coarse || contains(w, "frame_step");
        CHECK(coarse);
    }
}

namespace {

// Exports the scene of `last` as effect "Hit" without further layers' settings; `x` holds the result.
HitExport exportFrom(TestGraph& t, Node& last, const std::string& name, double start = 0, double end = 80) {
    t.graph.settings.fps = 30;
    Node& out = t.add("out.effect", {{"name", "Hit"}, {"start_frame", start}, {"end_frame", end}, {"material_target", "standalone"}}, "fx_out");
    t.link(last, out);
    HitExport x;
    x.dir = freshDir(name);
    ExportSink sink;
    sink.directory = x.dir;
    t.eval.runExport(out.id, 0, sink);
    if (const NodeStatus* st = t.eval.status(out.id)) x.warnings = st->warnings;
    for (const ExportedFile& f : sink.files)
        if (f.kind == "effect") x.fx = json::parse(readText(f.path));
    x.manifest = writeExportPackage(x.dir, t.graph.settings, sink.files);
    for (const json& e : x.manifest["files"])
        if (e["kind"] == "effect") x.meta = e["meta"];
    REQUIRE(x.fx.is_object());
    return x;
}
std::vector<double> hitFrames(const HitExport& x) {
    std::vector<double> f;
    if (x.fx.contains("impact"))
        for (const json& e : x.fx["impact"]["events"]) f.push_back(e["frame"]);
    return f;
}
bool warns(const HitExport& x, const std::string& text) {
    for (const std::string& w : x.warnings)
        if (contains(w, text)) return true;
    return false;
}

} // namespace

TEST_CASE("REQ-IMP-030: the flash rate of the export counts every hit of the range") {
    TestGraph t;
    Node &layer = t.add("fx.decal", {{"duration", 200}}, "scorch"), &hit = t.add("fx.impact", {{"frame", 20}}, "hit");
    t.link(layer, hit);
    SUBCASE("a loop repeats the hit every 7 frames") {
        Node& loop = t.add("fx.timeshift", {{"mode", "loop"}, {"range_start", 18}, {"range_end", 24}});
        t.link(hit, loop);
        const HitExport x = exportFrom(t, loop, "rate_loop");
        CHECK(x.fx["impact"]["flashes_per_second"].get<double>() >= 7);
        CHECK(warns(x, "photosensitivity"));
    }
    SUBCASE("parallel hits") {
        Node &other = t.add("fx.impact", {{"frame", 28}}, "other"), &m = t.add("fx.merge");
        t.link(layer, other);
        t.link(hit, m);
        t.link(other, m);
        const HitExport x = exportFrom(t, m, "rate_merge");
        CHECK(x.fx["impact"]["flashes_per_second"].get<double>() > 3);
        CHECK(warns(x, "photosensitivity"));
        CHECK(hitFrames(x) == std::vector<double>{20, 28});
    }
    SUBCASE("one hit is below the limit") {
        const HitExport x = exportFrom(t, hit, "rate_one");
        CHECK(x.fx["impact"]["flashes_per_second"] == 2.0);
        CHECK(x.warnings.empty());
    }
}

TEST_CASE("REQ-IMP-030: one hit is one event") {
    TestGraph t;
    Node &layer = t.add("fx.decal", {{"duration", 200}}, "scorch"), &hit = t.add("fx.impact", {{"frame", 20}, {"center", json::array({2, 0.8, 0})}}, "hit");
    t.link(layer, hit);
    SUBCASE("with a moving centre: the place of the first frame") {
        t.set(hit, "center", json::array({json{{"expr", "$F * 0.1"}}, 0.8, 0}));
        const HitExport x = exportFrom(t, hit, "one_centre");
        CHECK(hitFrames(x) == std::vector<double>{20});
        CHECK(x.fx["impact"]["events"][0]["center_m"][0] == 2.0);
    }
    SUBCASE("below a moving fx.transform") {
        Node& move = t.add("fx.transform", {{"translate", json::array({json{{"expr", "$F * 0.1"}}, 0, 0})}});
        t.link(hit, move);
        CHECK(hitFrames(exportFrom(t, move, "one_transform")) == std::vector<double>{20});
    }
    SUBCASE("frozen by speed 0") {
        Node& still = t.add("fx.timeshift", {{"speed", 0}});
        t.link(hit, still);
        t.graph.settings.frameStart = 21;
        const HitExport x = exportFrom(t, still, "one_frozen", 21, 60);
        CHECK(hitFrames(x).size() == 1);
        CHECK(x.fx["impact"]["samples"]["frames"].size() == 40); // the still picture of the hit
        CHECK(x.fx["impact"]["flashes_per_second"] == 0.0);
        CHECK_FALSE(warns(x, "photosensitivity"));
    }
    SUBCASE("at an animated speed, where its time drifts") {
        Node& ramp = t.add("fx.timeshift", {{"speed", json{{"expr", "1 + $F * 0.01"}}}});
        t.link(hit, ramp);
        CHECK(hitFrames(exportFrom(t, ramp, "one_drift")).size() == 1);
    }
    SUBCASE("every repetition of a loop is one") {
        Node& loop = t.add("fx.timeshift", {{"mode", "loop"}, {"range_start", 10}, {"range_end", 29}});
        t.set(hit, "frame", 28);
        t.link(hit, loop);
        CHECK(hitFrames(exportFrom(t, loop, "one_loop", 10, 80)) == std::vector<double>{8, 28, 48, 68}); // the first is still playing at the start
    }
    SUBCASE("hits of one name a frame apart, whatever their order in the scene") {
        Node &loop = t.add("fx.timeshift", {{"mode", "loop"}, {"range_start", 20}, {"range_end", 20}}); // a hit every frame
        t.set(hit, "shake_duration", 3);
        t.set(hit, "hit_stop", false);
        for (const char* p : {"punch", "impact_frames", "flash", "radial_blur", "chromatic", "speed_lines"}) t.set(hit, p, false);
        t.link(hit, loop);
        CHECK(hitFrames(exportFrom(t, loop, "one_each_frame", 0, 6)) == std::vector<double>{0, 1, 2, 3, 4, 5, 6});
    }
    SUBCASE("hits of one name, seed and time at different places stay apart") {
        Node &move = t.add("fx.transform", {{"translate", json::array({3, 0, 0})}}), &m = t.add("fx.merge");
        t.link(hit, move);
        t.link(hit, m);
        t.link(move, m);
        const HitExport x = exportFrom(t, m, "one_pair");
        CHECK(hitFrames(x) == std::vector<double>{20, 20});
        CHECK(x.fx["impact"]["events"][1]["center_m"][0] == 5.0);
    }
}

TEST_CASE("REQ-IMP-030: no block without an active frame") {
    TestGraph t;
    Node &layer = t.add("fx.decal", {{"duration", 200}}, "scorch"), &hit = t.add("fx.impact", {{"frame", 20}}, "hit");
    t.link(layer, hit);
    auto allOff = [&] {
        for (const char* p : {"shake", "punch", "impact_frames", "flash", "radial_blur", "chromatic", "speed_lines"}) t.set(hit, p, false);
    };
    SUBCASE("strength 0 and no hit stop") {
        t.set(hit, "strength", 0);
        t.set(hit, "hit_stop", false);
        const HitExport x = exportFrom(t, hit, "empty_strength");
        CHECK_FALSE(x.fx.contains("impact"));
        CHECK_FALSE(x.meta.contains("impact"));
        CHECK(warns(x, "fx.impact 'hit'"));
    }
    SUBCASE("every effect off") {
        allOff();
        t.set(hit, "hit_stop", false);
        const HitExport x = exportFrom(t, hit, "empty_off");
        CHECK_FALSE(x.fx.contains("impact"));
        CHECK(warns(x, "fx.impact 'hit'"));
    }
    SUBCASE("the range starts when everything is over") {
        const HitExport x = exportFrom(t, hit, "empty_late", 36, 80);
        CHECK_FALSE(x.fx.contains("impact"));
        CHECK(warns(x, "no hit between"));
        CHECK(hitFrames(exportFrom(t, hit, "late_tail", 35, 80)) == std::vector<double>{20}); // one frame of the shake
    }
    SUBCASE("a hit stop alone: its gameplay step, no assets") {
        allOff();
        const HitExport x = exportFrom(t, hit, "stop_only");
        REQUIRE(x.fx.contains("impact"));
        const json& m = x.meta["impact"];
        REQUIRE(m["events"].size() == 1);
        CHECK(m["events"][0]["hit_stop"]["frames_added"] == 4.0);
        for (const char* key : {"assets", "samples", "material_plan", "collection", "camera_shake"}) CHECK_FALSE_MESSAGE(m.contains(key), key); // the import makes nothing
        CHECK(m["gameplay_steps"].size() == 1);
        bool step = false;
        for (const json& s : x.meta["niagara_steps"]) step = step || (contains(s, "Hit stop 'hit'") && contains(s, "Custom Time Dilation = 0.05") && contains(s, "0.14 s"));
        CHECK(step);
        CHECK(x.warnings.empty());
        CHECK_FALSE(exportFrom(t, hit, "stop_only_late", 30, 80).fx.contains("impact"));
    }
}

TEST_CASE("REQ-IMP-030: the hold of a reversed hit comes before it") {
    TestGraph t;
    Node &layer = t.add("fx.decal", {{"duration", 200}}, "scorch"), &hit = t.add("fx.impact", {{"frame", 20}, {"stop_frames", 4}, {"stop_delay", 1}, {"stop_speed", 0}}, "hit");
    Node &back = t.add("fx.timeshift", {{"speed", -1}, {"delay", 60}}), &again = t.add("fx.timeshift", {{"speed", -1}, {"delay", 60}});
    t.link(layer, hit);
    t.link(hit, back);
    t.link(back, again);
    const HitExport x = exportFrom(t, back, "reversed");
    const json& e = x.fx["impact"]["events"][0];
    CHECK(e["frame"] == 40.0);
    CHECK(e["hit_stop"]["first_frame"] == 35.0); // the input holds 21 over its frames 21..25 = output 35..39
    CHECK(e["hit_stop"]["last_frame"] == 39.0);
    CHECK(e["hit_stop"]["frames_added"] == 4.0);
    const HitExport y = exportFrom(t, again, "reversed_twice"); // as it was
    CHECK(y.fx["impact"]["events"][0]["hit_stop"]["first_frame"] == 21.0);
    CHECK(y.fx["impact"]["events"][0]["hit_stop"]["last_frame"] == 25.0);
    for (const char* p : {"shake", "punch", "impact_frames", "flash", "radial_blur", "chromatic", "speed_lines"}) t.set(hit, p, false);
    const HitExport z = exportFrom(t, back, "reversed_stop_only"); // the hold alone, all of it before the hit
    REQUIRE(z.fx.contains("impact"));
    CHECK(hitFrames(z) == std::vector<double>{40});
    CHECK(contains(z.fx["impact"]["gameplay_steps"][0], "0.167 s before the hit"));
}

TEST_CASE("REQ-IMP-030: many hits over many frames export quickly") {
    TestGraph t;
    Node* last = &t.add("fx.decal", {{"duration", 100000}}, "scorch");
    for (int i = 0; i < 10; ++i) {
        Node& hit = t.add("fx.impact", {{"frame", 20 + i * 140}}, "hit" + std::to_string(i));
        t.link(*last, hit);
        last = &hit;
    }
    const auto t0 = std::chrono::steady_clock::now();
    const HitExport x = exportFrom(t, *last, "fast", 0, 1500);
    const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    MESSAGE("1501 frames with 10 chained hits: " << s << " s");
    CHECK(hitFrames(x).size() == 10);
    CHECK(s < 2.0); // was 4.4 s: the flash check ran over the whole span at every frame of every node
}

namespace {

// A C++ reading of the HLSL: vector types with swizzles (clang), the intrinsics and Unreal's scene texture functions.
const char* kShim = R"CPP(
#include <cstdio>
#include <cstdlib>
#include <vector>
typedef unsigned int uint;
typedef float float2 __attribute__((ext_vector_type(2)));
typedef float float3 __attribute__((ext_vector_type(3)));
typedef float float4 __attribute__((ext_vector_type(4)));
namespace hl {
inline float2 mk2(float a, float b) { float2 r; r.x = a; r.y = b; return r; }
inline float3 mk3(float a, float b, float c) { float3 r; r.x = a; r.y = b; r.z = c; return r; }
inline float4 mk4(float3 a, float b) { float4 r; r.x = a.x; r.y = a.y; r.z = a.z; r.w = b; return r; }
inline float floor(float a) { return __builtin_floorf(a); }
inline float frac(float a) { return a - floor(a); }
inline float abs(float a) { return __builtin_fabsf(a); }
inline float min(float a, float b) { return a < b ? a : b; }
inline float max(float a, float b) { return a > b ? a : b; }
inline float clamp(float a, float lo, float hi) { return min(max(a, lo), hi); }
inline float2 clamp(float2 a, float lo, float hi) { return mk2(clamp(a.x, lo, hi), clamp(a.y, lo, hi)); }
inline float saturate(float a) { return clamp(a, 0, 1); }
inline float3 saturate(float3 a) { return mk3(saturate(a.x), saturate(a.y), saturate(a.z)); }
inline float3 max(float3 a, float b) { return mk3(max(a.x, b), max(a.y, b), max(a.z, b)); }
inline float pow(float a, float b) { return __builtin_powf(a, b); }
inline float3 pow(float3 a, float b) { return mk3(pow(a.x, b), pow(a.y, b), pow(a.z, b)); }
inline float3 step(float e, float3 a) { return mk3(a.x >= e, a.y >= e, a.z >= e); }
inline float lerp(float a, float b, float t) { return a + (b - a) * t; }
inline float3 lerp(float3 a, float3 b, float t) { return a + (b - a) * t; }
inline float3 lerp(float3 a, float3 b, float3 t) { return a + (b - a) * t; }
inline float dot(float2 a, float2 b) { return a.x * b.x + a.y * b.y; }
inline float dot(float3 a, float3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline float length(float2 a) { return __builtin_sqrtf(dot(a, a)); }
inline float atan2(float y, float x) { return __builtin_atan2f(y, x); }
inline float smoothstep(float a, float b, float x) { float t = saturate((x - a) / (b - a)); return t * t * (3 - 2 * t); }
struct Mat { float m[16]; };
inline float4 mul(float4 v, const Mat& M) { float4 r; for (int i = 0; i < 4; ++i) r[i] = M.m[i] * v.x + M.m[4 + i] * v.y + M.m[8 + i] * v.z + M.m[12 + i] * v.w; return r; }
struct View { Mat ViewToClip; } ResolvedView;
int W, H, PX, PY;
std::vector<float> img;
inline float4 GetSceneTextureViewSize(int) { float4 r; r.x = W; r.y = H; r.z = 1.0f / W; r.w = 1.0f / H; return r; }
inline float2 GetViewportUV(int) { return mk2((PX + 0.5f) / W, (PY + 0.5f) / H); }
inline float2 ViewportUVToSceneTextureUV(float2 uv, int) { return uv; }
inline float2 ClampSceneTextureUV(float2 uv, int) { return mk2(clamp(uv.x, 0.5f / W, 1 - 0.5f / W), clamp(uv.y, 0.5f / H, 1 - 0.5f / H)); }
inline float4 texel(int x, int y) { const float* p = &img[(size_t)(y * W + x) * 3]; return mk4(mk3(p[0], p[1], p[2]), 1); }
inline float4 SceneTextureLookup(float2 uv, int, bool) {
    float x = clamp(uv.x * W - 0.5f, 0, W - 1), y = clamp(uv.y * H - 0.5f, 0, H - 1);
    int x0 = (int)x, y0 = (int)y, x1 = x0 + 1 < W ? x0 + 1 : x0, y1 = y0 + 1 < H ? y0 + 1 : y0;
    float4 a = texel(x0, y0) + (texel(x1, y0) - texel(x0, y0)) * (x - x0), b = texel(x0, y1) + (texel(x1, y1) - texel(x0, y1)) * (x - x0);
    return a + (b - a) * (y - y0);
}
#define float2(...) mk2(__VA_ARGS__)
#define float3(...) mk3(__VA_ARGS__)
#define float4(...) mk4(__VA_ARGS__)
)CPP";

} // namespace

TEST_CASE("REQ-IMP-031: the PP_ material") {
    const HitExport x = exportHit("plan");
    const json& m = x.meta["impact"];
    REQUIRE(m.contains("material_plan"));
    const json& plan = m["material_plan"];
    std::map<std::string, json> nodes;
    for (const json& n : plan["nodes"]) nodes[n["id"]] = n;

    SUBCASE("domain, inputs and defaults") {
        CHECK(plan["name"] == "PP_Hit");
        CHECK(plan["material_props"]["material_domain"]["members"][0] == "MD_POST_PROCESS");
        CHECK(plan["material_props"]["blendable_location"]["members"][0] == "BL_SCENE_COLOR_AFTER_TONEMAPPING");
        std::string custom;
        for (const auto& [id, n] : nodes)
            if (n["class"] == "MaterialExpressionCustom") custom = id;
        REQUIRE(!custom.empty());
        CHECK(plan["outputs"][0]["from"] == custom);
        // Every input is linked once, and the code uses every input but the scene texture (which only registers it).
        std::set<std::string> inputs, linked;
        for (const json& i : nodes[custom]["props"]["inputs"]["vfx_custom_inputs"]) CHECK(inputs.insert(i.get<std::string>()).second);
        for (const json& l : plan["links"]) {
            CHECK(nodes.count(l["from"]) == 1);
            if (l["to"] == custom) CHECK(linked.insert(l["in"].get<std::string>()).second);
        }
        CHECK(inputs == linked);
        for (const std::string& i : inputs)
            if (i != "SceneColor") CHECK_MESSAGE(contains(impactPostHlsl(), i), i);
        // Every collection parameter is read by the material.
        std::set<std::string> read, defined;
        for (const auto& [id, n] : nodes)
            if (n["class"] == "MaterialExpressionCollectionParameter") read.insert(n["props"]["parameter_name"]);
        for (const char* kind : {"scalars", "vectors"})
            for (const json& p : m["collection"][kind]) defined.insert(p["name"]);
        CHECK(read == defined);
        std::map<std::string, json> envelope;
        for (const auto& [id, n] : nodes)
            if (n["class"] == "MaterialExpressionVectorParameter") envelope[n["props"]["parameter_name"]] = n["props"]["default_value"]["linear_color"];
        CHECK(envelope["FlashEnvelope"][0].get<double>() == doctest::Approx(0.8));
        CHECK(envelope["FlashEnvelope"][2].get<double>() == doctest::Approx(6.0 / 30));
        CHECK(envelope["FrameEnvelope"][2] == 2);
        CHECK(envelope["FrameEnvelope"][3] == 2); // alternate
    }
    SUBCASE("the HLSL draws the preview's picture, from the sequence's amounts and from the gameplay clock") {
        if (!runs("c++ --version | grep -i clang")) {
            MESSAGE("no clang (vector types with swizzles): skipping the numeric check of the HLSL");
            return;
        }
        const int W = 160, H = 90;
        const std::string dir = freshDir("hlsl");
        Image img(W, H);
        for (int y = 0; y < H; ++y)
            for (int c = 0; c < W; ++c) {
                const float u = (c + 0.5f) / W, v = (y + 0.5f) / H, ring = std::max(0.0f, 1.0f - 8.0f * std::abs(std::hypot(u - 0.6f, (v - 0.5f) * 0.56f) - 0.15f));
                img.set(c, y, Vec4(saturate(0.05f + ring + 0.3f * u), saturate(0.1f + 0.6f * ring), saturate(0.3f * v + 0.5f * ((c / 10 + y / 10) & 1)), 1));
            }
        const Mat4 vp = Mat4::perspective(40 * kDegToRad, (float)W / H, 0.1f, 100) * Mat4::lookAt(Vec3(1, 1, 6), Vec3(0.2f, 0.2f, 0), Vec3(0, 1, 0));
        const json scalars = m["collection"]["scalars"], vectors = m["collection"]["vectors"];
        auto number = [](double v) { std::ostringstream s; s.precision(9); s << std::scientific << v << "f"; return s.str(); };

        // Inputs as globals; main() reads the cases and the picture, writes the results.
        std::string src = kShim;
        src += "float Now, SceneColor; float3 CenterView;\n";
        std::vector<std::string> names;
        for (const json& p : scalars) names.push_back(p["name"]);
        for (const std::string& n : names) src += "float " + n + ";\n";
        for (const json& p : vectors)
            if (p["name"] != "Center") {
                const json& c = p["default"];
                src += "float3 " + p["name"].get<std::string>() + " = mk3(" + number(c[0]) + ", " + number(c[1]) + ", " + number(c[2]) + ");\n";
            }
        src += "inline float4 lit4(float a, float b, float c, float d) { float4 r; r.x = a; r.y = b; r.z = c; r.w = d; return r; }\n";
        for (const auto& [id, n] : nodes)
            if (n["class"] == "MaterialExpressionVectorParameter") {
                const json& c = n["props"]["default_value"]["linear_color"];
                src += "float4 " + n["props"]["parameter_name"].get<std::string>() + " = lit4(" + number(c[0]) + ", " + number(c[1]) + ", " + number(c[2]) + ", " + number(c[3]) + ");\n";
            }
        src += "float3 shade(int Parameters) {\n#pragma clang diagnostic ignored \"-Weverything\"\n" + impactPostHlsl() + "\n}\n}\n";
        src += "#undef float2\n#undef float3\n#undef float4\nint main(int, char** v) {\n  using namespace hl;\n  FILE* f = std::fopen(v[1], \"rb\"); FILE* o = std::fopen(v[2], \"wb\");\n"
               "  int head[3]; std::fread(head, 4, 3, f); W = head[0]; H = head[1]; img.resize((size_t)W * H * 3); std::fread(img.data(), 4, img.size(), f);\n"
               "  std::fread(ResolvedView.ViewToClip.m, 4, 16, f); float c[3]; std::fread(c, 4, 3, f); CenterView.x = c[0]; CenterView.y = c[1]; CenterView.z = c[2];\n"
               "  for (int k = 0; k < head[2]; ++k) {\n    std::fread(&Now, 4, 1, f);\n";
        for (const std::string& n : names) src += "    std::fread(&" + n + ", 4, 1, f);\n";
        src += "    for (PY = 0; PY < H; ++PY) for (PX = 0; PX < W; ++PX) { float3 c = shade(0); float q[3] = {c.x, c.y, c.z}; std::fwrite(q, 4, 3, o); }\n  }\n"
               "  std::fclose(o); return 0;\n}\n";
        std::ofstream(dir + "/pp.cpp") << src;
        REQUIRE(std::system(("c++ -std=c++20 -O1 -w -o \"" + dir + "/pp\" \"" + dir + "/pp.cpp\" 2> \"" + dir + "/log.txt\"").c_str()) == 0);

        TestGraph t;
        Node &layer = t.add("fx.decal"), &hit = t.add("fx.impact", {{"frame", 0}, {"center", json::array({0.5, 0.25, -1})}, {"seed", 3}}, "hit");
        t.link(layer, hit);
        struct Case { Image want; std::string name; };
        std::vector<Case> cases;
        std::ofstream in(dir + "/in.bin", std::ios::binary);
        auto put = [&](const void* p, size_t n) { in.write((const char*)p, (std::streamsize)n); };
        const std::vector<int> ages = {-2, 0, 1, 2, 3, 5, 8, 12, 20};
        const int head[3] = {W, H, (int)ages.size() * 2};
        put(head, 12);
        for (int y = 0; y < H; ++y)
            for (int c = 0; c < W; ++c) {
                const Vec4 p = img.at(c, y);
                const float q[3] = {linearToSrgb(p.x), linearToSrgb(p.y), linearToSrgb(p.z)};
                put(q, 12);
            }
        put(vp.m, 64);
        const float centre[3] = {0.5f, 0.25f, -1.0f};
        put(centre, 12);
        for (const bool clock : {false, true})
            for (const int age : ages) {
                Scene s;
                s.impact = std::static_pointer_cast<const Scene>(t.eval.cook(hit.id, 0, age))->impact;
                std::map<std::string, float> v;
                for (const json& p : scalars) v[p["name"]] = p["default"].get<float>();
                float now = 100.0f;
                if (clock) {
                    v["ImpactTime"] = now - (float)age / 30.0f;
                } else {
                    const SceneImpact& i = s.impact;
                    v["FrameAmount"] = i.frameAmount;
                    v["FrameInvert"] = i.frameInvert;
                    v["FlashAmount"] = i.flash.w;
                    v["RadialBlur"] = i.radialBlur;
                    v["Chromatic"] = i.chromatic;
                    v["SpeedLines"] = i.speedLines;
                    if (i.speedLines > 0) v["LineSeed"] = i.lineSeed;
                }
                put(&now, 4);
                for (const std::string& n : names) put(&v[n], 4);
                Image want = img;
                applyImpactPost(want, s, SceneRenderOptions{}, vp);
                cases.push_back({want, std::string(clock ? "clock" : "sequence") + " age " + std::to_string(age)});
            }
        in.close();
        REQUIRE(std::system(("\"" + dir + "/pp\" \"" + dir + "/in.bin\" \"" + dir + "/out.bin\"").c_str()) == 0);
        const std::string bytes = readText(dir + "/out.bin");
        REQUIRE(bytes.size() == cases.size() * (size_t)W * H * 12);
        const float* got = reinterpret_cast<const float*>(bytes.data());
        double worst = 0;
        for (const Case& c : cases) {
            double sum = 0;
            int off = 0;
            for (int y = 0; y < H; ++y)
                for (int k = 0; k < W; ++k, got += 3) {
                    const Vec4 p = c.want.at(k, y);
                    const double d = std::max({std::abs(got[0] - linearToSrgb(p.x)), std::abs(got[1] - linearToSrgb(p.y)), std::abs(got[2] - linearToSrgb(p.z))});
                    sum += d;
                    off += d > 0.02;
                }
            const double mean = sum / (W * H);
            worst = std::max(worst, mean);
            CHECK_MESSAGE(mean < 1e-3, c.name << ": mean difference " << mean);
            CHECK_MESSAGE(off <= W * H / 500, c.name << ": " << off << " pixels differ");
        }
        MESSAGE("HLSL against the preview, " << cases.size() << " pictures: worst mean difference " << worst);
    }
}

namespace {

// `unreal` with just enough behaviour: objects with properties, assets by path, sequences that record tracks and keys.
const char* kStub = R"PY(
import sys, types, json
unreal = types.ModuleType("unreal")
class Meta(type):
    def __getattr__(cls, n):
        if n.startswith("__"): raise AttributeError(n)
        return cls.__name__ + "." + n
class Base(metaclass=Meta):
    def __init__(self, *a, **k): self.p = {}; self.args = a; self.path = ""
    def set_editor_property(self, k, v): self.p[k] = v
    def get_editor_property(self, k): return self.p.get(k, [] if k.endswith("_parameters") else None)
    def get_path_name(self): return self.path + "." + self.path.split("/")[-1]
    def get_name(self): return self.path.split("/")[-1]
classes = {}
def anyclass(n):
    if n.startswith("__"): raise AttributeError(n)
    if n not in classes: classes[n] = Meta(n, (Base,), {})
    return classes[n]
unreal.__getattr__ = anyclass
assets, log = {}, []
class Tools:
    def create_asset(self, name, dest, cls, factory):
        o = cls(); o.path = dest + "/" + name; assets[o.path] = o; log.append("create " + o.path); return o
FAIL = set(sys.argv[3].split(",")) if len(sys.argv) > 3 else set()
class Lib:
    @staticmethod
    def delete_all_material_expressions(m): m.nodes = []
    @staticmethod
    def create_material_expression(m, cls, x, y):
        if "material" in FAIL: raise RuntimeError("stub failure")
        e = cls(); m.nodes.append(e); return e
    @staticmethod
    def connect_material_expressions(a, ao, b, bi): return True
    @staticmethod
    def connect_material_property(a, ao, p): return True
    @staticmethod
    def layout_material_expressions(m): pass
    @staticmethod
    def recompile_material(m): pass
unreal.MaterialEditingLibrary = Lib
unreal.AssetToolsHelpers = types.SimpleNamespace(get_asset_tools=lambda: Tools())
unreal.EditorAssetLibrary = types.SimpleNamespace(does_asset_exist=lambda p: p in assets, save_loaded_asset=lambda *a: True)
unreal.load_asset = lambda p: assets.get(p)
unreal.load_class = lambda o, p: anyclass(p.split(".")[-1])
unreal.new_object = lambda cls, outer=None: cls()
cdos = {}
unreal.get_default_object = lambda c: cdos.setdefault(id(c), Base())
unreal.BlueprintEditorLibrary = types.SimpleNamespace(generated_class=lambda bp: bp, compile_blueprint=lambda bp: None)
unreal.log = unreal.log_error = lambda m: None
warnings = []
unreal.log_warning = lambda m: warnings.append(str(m))
class FrameNumber:
    def __init__(self, v=0): self.value = v
unreal.FrameNumber = FrameNumber
class Key:
    def __init__(self, t, v, mode): self.t, self.v, self.mode = t.value, v, mode
    def set_interpolation_mode(self, m): self.mode = m
class Channel:
    def __init__(self, name): self.channel_name = name; self.k = []
    def get_editor_property(self, k): return getattr(self, k)
    def get_keys(self): return self.k
    def add_key(self, t, v, sub, unit, mode): self.k.append(Key(t, v, mode))
class Section(Base):
    def __init__(self, names): super().__init__(); self.ch = [Channel(n) for n in names]; self.blend = "absolute"; self.row = 0
    def get_all_channels(self): return self.ch
    def set_blend_type(self, b): self.blend = b
    def set_range(self, a, b): self.range = [a, b]
    def get_row_index(self): return self.row
    def set_row_index(self, r): self.row = r
    def add_scalar_parameter_key(self, name, t, v, mode):
        c = [c for c in self.ch if c.channel_name == name]
        if not c: self.ch.append(Channel(name)); c = self.ch[-1:]
        c[0].k.append(Key(t, v, mode if len(c[0].k) == 0 else c[0].k[-1].mode))  # as the engine does
    def add_color_parameter_key(self, name, t, v, mode): self.add_scalar_parameter_key(name, t, list(v.args), mode)
class Track(Base):
    def __init__(self, cls, names=(), prop=""): super().__init__(); self.cls, self.names, self.prop, self.sections = cls, names, prop, []
    def add_section(self): self.sections.append(Section(self.names)); return self.sections[-1]
    def get_sections(self): return self.sections
    def get_property_name(self): return self.prop
XFORM = ["Location.X", "Location.Y", "Location.Z", "Rotation.X", "Rotation.Y", "Rotation.Z", "Scale.X", "Scale.Y", "Scale.Z"]
class Binding:
    def __init__(self):
        self.tracks = [Track("MovieScene3DTransformTrack", XFORM)]; self.tracks[0].add_section()
        lens = Track("MovieSceneFloatTrack", [""], "CurrentFocalLength"); lens.add_section()
        self.child = types.SimpleNamespace(find_tracks_by_exact_type=lambda c: [lens]); self.lens = lens
        blend, post, film, comp, self.template = Base(), Base(), Base(), Base(), Base()
        blend.p["array"] = []; post.p["weighted_blendables"] = blend; film.p["sensor_height"] = 20.25
        comp.p.update({"post_process_settings": post, "filmback": film}); self.template.p["camera_component"] = comp; self.blend = blend
    def get_object_template(self): return self.template
    def find_tracks_by_exact_type(self, c): return [t for t in self.tracks if t.cls == c.__name__]
    def get_child_possessables(self): return [self.child]
class Seq:
    def __init__(self): self.tracks = []
    def get_tick_resolution(self): return types.SimpleNamespace(numerator=24000, denominator=1)
    def get_display_rate(self): return types.SimpleNamespace(numerator=30, denominator=1)
    def get_playback_start(self): return 0
    def get_playback_end(self): return 81
    def add_track(self, c): self.tracks.append(Track(c.__name__)); return self.tracks[-1]
sys.modules["unreal"] = unreal
g = {"__name__": "vfx_import", "__file__": sys.argv[1]}
exec(compile(open(sys.argv[1]).read(), sys.argv[1], "exec"), g)
meta = json.load(open(sys.argv[2]))
def dump(sec):
    return {"blend": str(sec.blend), "row": sec.row, "keys": {c.channel_name: [[k.t / 800.0, k.v, str(k.mode).split(".")[-1]] for k in c.k] for c in sec.ch if c.k}}
)PY";

json runStub(const HitExport& x, const std::string& body, const std::string& fail = {}) {
    const std::string driver = x.dir + "/driver.py", metaFile = x.dir + "/meta.json", out = x.dir + "/out.json";
    std::ofstream(driver) << kStub << body;
    std::ofstream(metaFile) << x.meta.dump();
    REQUIRE(std::system(("python3 -I \"" + driver + "\" \"" + x.dir + "/import_to_unreal.py\" \"" + metaFile + "\" " + fail + " > \"" + out + "\"").c_str()) == 0);
    return json::parse(readText(out));
}

} // namespace

TEST_CASE("REQ-IMP-032: the import script builds MPC_, PP_ and CS_") {
    const HitExport x = exportHit("script");
    const std::string py = buildUnrealImportScript(x.manifest);
    CHECK(contains(py, "def import_impact("));
    CHECK(contains(py, "def add_impact_tracks("));
    if (!runs("python3 --version")) {
        MESSAGE("python3 not found: skipping the stub run");
        return;
    }
    REQUIRE(std::system(("python3 -I -m py_compile \"" + x.dir + "/import_to_unreal.py\"").c_str()) == 0);
    const char* body = R"PY(
record = {}
g["import_impact"](meta, "/Game/T", {}, record)
first = list(log)
mpc = assets.get("/Game/T/MPC_Hit")
out = {"impact": record.get("impact"), "created": first, "warnings": warnings}
if mpc:
    s = mpc.p["scalar_parameters"]
    s[0].p["id"] = "kept"; own = unreal.CollectionScalarParameter(); own.p.update({"parameter_name": "MyOwn", "default_value": 7.0}); s.append(own)
    g["import_impact"](meta, "/Game/T", {}, {})
    out["again"] = log[len(first):]
    out["scalars"] = [[p.p["parameter_name"], p.p["default_value"], p.p.get("id")] for p in mpc.p["scalar_parameters"]]
    out["vectors"] = [[p.p["parameter_name"], list(p.p["default_value"].args)] for p in mpc.p["vector_parameters"]]
pp = assets.get("/Game/T/PP_Hit")
if pp and getattr(pp, "nodes", None):
    custom = [n for n in pp.nodes if type(n).__name__ == "MaterialExpressionCustom"][0]
    out["pins"] = [i.p["input_name"] for i in custom.p["inputs"]]
    out["collections"] = all(n.p["collection"] is mpc for n in pp.nodes if type(n).__name__ == "MaterialExpressionCollectionParameter")
cs = assets.get("/Game/T/CS_Hit")
if cs:
    root = cdos[id(cs)].p["root_shake_pattern"]
    out["shake"] = [{"class": type(c).__name__, "duration": c.p["duration"], "blend_out": c.p["blend_out_time"],
                     "axes": {a: [c.p[a].p["amplitude"], c.p[a].p["frequency"], c.p[a].p["initial_offset_type"]] for a in ("x", "y", "z", "pitch", "yaw", "roll", "fov") if a in c.p}}
                    for c in root.p["ChildPatterns"]]
print(json.dumps(out))
)PY";
    SUBCASE("assets, parameters, steps; a second import keeps ids and the user's parameters") {
        const json r = runStub(x, body);
        CHECK(r["impact"]["status"] == "created");
        CHECK(r["impact"]["problems"].empty());
        CHECK(r["impact"]["assets"]["collection"] == "/Game/T/MPC_Hit");
        CHECK(r["impact"]["assets"]["material"] == "/Game/T/PP_Hit");
        CHECK(r["impact"]["assets"]["shake"] == "/Game/T/CS_Hit");
        CHECK(r["created"].size() == 3);
        CHECK(r["again"].empty()); // updated in place
        REQUIRE(r["scalars"].size() == x.meta["impact"]["collection"]["scalars"].size() + 1);
        CHECK(r["scalars"][0] == json::array({"ImpactTime", -1000.0, "kept"}));
        CHECK(r["scalars"].back()[0] == "MyOwn");
        CHECK(r["vectors"][0] == json::array({"Center", json::array({50.0, -100.0, 25.0, 1.0})}));
        CHECK(r["pins"].size() == 25);
        CHECK(r["collections"] == true);
        REQUIRE(r["shake"].size() == 2);
        CHECK(r["shake"][0]["duration"].get<double>() == doctest::Approx(2.0 * 16 / 30 / 3).epsilon(1e-3)); // linear fade with the area of (1 - t)^2
        CHECK(r["shake"][0]["blend_out"] == r["shake"][0]["duration"]);
        CHECK(r["shake"][0]["axes"]["y"][0].get<double>() == doctest::Approx(6.4)); // 8 cm x mean 0.8
        CHECK(r["shake"][0]["axes"]["y"][1].get<double>() == doctest::Approx(12));
        CHECK(r["shake"][0]["axes"]["x"][0].get<double>() == doctest::Approx(3.2)); // half along the view
        CHECK(r["shake"][1]["axes"]["fov"][0].get<double>() < 0);
        { // -5 degrees of the preview's vertical field of view at 45 degrees, as horizontal degrees at 16:9 (what a camera shake adds to)
            const auto horizontal = [](double v) { return 2 * std::atan(std::tan(0.5 * v * kDegToRad) * 16.0 / 9.0) / kDegToRad; };
            CHECK(r["shake"][1]["axes"]["fov"][0].get<double>() == doctest::Approx((horizontal(40) - horizontal(45)) / 0.58).epsilon(1e-4));
            CHECK(x.meta["impact"]["camera_shake"]["fov"]["camera_fov_deg"] == 45.0);
        }
        CHECK(contains(r["shake"][1]["axes"]["fov"][2].get<std::string>(), "ZERO"));
        std::string steps;
        for (const json& s : r["impact"]["gameplay_steps"]) steps += s.get<std::string>() + "\n";
        for (const char* w : {"Infinite Extent", "ImpactTime = Get Real Time Seconds", "Start Camera Shake", "CS_Hit", "Custom Time Dilation = 0.05", "0.14 s", "Photosensitivity", "doubled"})
            CHECK_MESSAGE(contains(steps, w), w);
        // The hold is already in the exported curves: only the attacker and the target are dilated.
        for (const char* w : {"on the attacker and the target", "Do not dilate the effect", "export made with hit_stop off", "UMG animations run on real time"})
            CHECK_MESSAGE(contains(steps, w), w);
        CHECK_FALSE(contains(steps, "effect's actor"));
    }
    SUBCASE("a failure is a warning") {
        const json r = runStub(x, body, "material");
        CHECK(r["impact"]["status"] == "created_with_problems");
        CHECK_FALSE(r["impact"]["problems"].empty());
        CHECK_FALSE(r["warnings"].empty());
        CHECK(r["impact"]["assets"].contains("shake"));
    }
    SUBCASE("nothing without an impact") {
        Setup o;
        o.impact = false;
        const json r = runStub(exportHit("script_none", o), body);
        CHECK(r["impact"].is_null());
        CHECK(r["created"].empty());
    }
    SUBCASE("nothing for a hit stop alone: its block names no assets") {
        Setup o;
        for (const char* p : {"shake", "punch", "impact_frames", "flash", "radial_blur", "chromatic", "speed_lines"}) o.params[p] = false;
        const HitExport x = exportHit("script_stop_only", o);
        REQUIRE(x.meta.contains("impact"));
        const json r = runStub(x, body);
        CHECK(r["impact"].is_null());
        CHECK(r["created"].empty());
        const json tracks = runStub(x, R"PY(
class Untouched:
    def __getattr__(self, name):
        raise RuntimeError("the sequence was touched: " + name)
record = {}
g["add_impact_tracks"](Untouched(), None, meta, "/Game/T", {}, record)
print(json.dumps({"record": record, "created": list(log)}))
)PY");
        CHECK(tracks["record"].empty());
        CHECK(tracks["created"].empty());
    }
}

TEST_CASE("REQ-IMP-033: the hit on the Level Sequence") {
    Setup o;
    o.second = true;
    o.end = 80;
    const HitExport x = exportHit("sequence", o);
    if (!runs("python3 --version")) {
        MESSAGE("python3 not found: skipping the stub run");
        return;
    }
    const json r = runStub(x, R"PY(
record = {}
g["import_impact"](meta, "/Game/T", {}, record)
seq, cam = Seq(), Binding()
g["add_impact_tracks"](seq, cam, meta, "/Game/T", {}, record)
none = {}
g["add_impact_tracks"](Seq(), None, meta, "/Game/T", {}, none)
print(json.dumps({"tracks": [t.cls for t in seq.tracks], "mpc": seq.tracks[0].p["mpc"].path, "collection": dump(seq.tracks[0].sections[0]),
                  "transform": [dump(s) for s in cam.tracks[0].sections], "lens": [dump(s) for s in cam.lens.sections], "info": record["impact"]["sequence"],
                  "blendables": [[b.p["weight"], b.p["object"].path] for b in cam.blend.p["array"]], "camera_tracks": [t.cls for t in cam.tracks], "none": none["impact"]["sequence"]}))
)PY");
    CHECK(r["info"]["status"] == "added");
    CHECK(r["info"]["notes"].empty());
    CHECK(r["tracks"] == json::array({"MovieSceneMaterialParameterCollectionTrack"})); // no slomo, no camera shake track
    CHECK(r["camera_tracks"] == json::array({"MovieScene3DTransformTrack"}));
    CHECK(r["mpc"] == "/Game/T/MPC_Hit");
    CHECK(r["blendables"] == json::array({json::array({1.0, "/Game/T/PP_Hit"})}));

    // Playing the keys gives the samples back at every frame, and neutral values outside the hits.
    const json& s = x.fx["impact"]["samples"];
    auto play = [](const json& keys, double f, double def) {
        double v = def;
        for (size_t i = 0; i < keys.size(); ++i) {
            if (i == 0 && f < keys[0][0].get<double>()) return keys[0][1].get<double>();
            if (keys[i][0].get<double>() > f + 1e-9) break;
            v = keys[i][1].get<double>();
            if (i + 1 < keys.size() && contains(keys[i][2].get<std::string>(), "LINEAR")) {
                const double a = keys[i][0].get<double>(), b = keys[i + 1][0].get<double>();
                v += (keys[i + 1][1].get<double>() - v) * std::clamp((f - a) / (b - a), 0.0, 1.0);
            }
        }
        return v;
    };
    std::map<int, size_t> row;
    for (size_t i = 0; i < s["frames"].size(); ++i) row[(int)std::lround(s["frames"][i].get<double>())] = i;
    const json& keys = r["collection"]["keys"];
    const std::pair<const char*, const char*> amounts[] = {{"FrameAmount", "frame_amount"}, {"FrameInvert", "frame_invert"}, {"FlashAmount", "flash_amount"},
                                                          {"RadialBlur", "radial_blur"},   {"Chromatic", "chromatic"},      {"SpeedLines", "speed_lines"}};
    for (int f = 0; f <= 80; ++f) {
        const bool on = row.count(f) > 0;
        for (const auto& [name, column] : amounts)
            CHECK_MESSAGE(play(keys[name], f, 0) == doctest::Approx(on ? s[column][row[f]].get<double>() : 0.0), name << " at " << f);
        for (int k = 0; k < 3; ++k) {
            const char* loc[] = {"Location.X", "Location.Y", "Location.Z"};
            const char* rot[] = {"Rotation.Y", "Rotation.Z", "Rotation.X"}; // pitch, yaw, roll
            CHECK(play(r["transform"][1]["keys"][loc[k]], f, 0) == doctest::Approx(on ? s["camera_location_delta_cm"][row[f]][k].get<double>() : 0.0));
            CHECK(play(r["transform"][1]["keys"][rot[k]], f, 0) == doctest::Approx(on ? s["camera_rotation_delta_deg"][row[f]][k].get<double>() : 0.0));
        }
        const double fov = on ? s["fov_deg"][row[f]].get<double>() : 45.0;
        const double focal = 0.5 * 20.25 / std::tan(22.5 * kDegToRad) + play(r["lens"][1]["keys"][""], f, 0);
        CHECK(2 * std::atan(0.5 * 20.25 / focal) / kDegToRad == doctest::Approx(fov).epsilon(1e-4));
    }
    // A jump up is a step: nothing of the flash shows in the impact frame before it.
    CHECK(play(keys["FlashAmount"], 21.9, 0) == 0);
    CHECK(play(keys["FrameAmount"], 19.9, 0) == 0);
    // Additive sections on their own rows over the camera's keys.
    for (const char* t : {"transform", "lens"}) {
        REQUIRE(r[t].size() == 2);
        CHECK(r[t][0]["blend"] == "absolute");
        CHECK(contains(r[t][1]["blend"].get<std::string>(), "ADDITIVE"));
        CHECK(r[t][1]["row"] == 1);
        CHECK(r[t][1]["keys"].contains(std::string(t) == "lens" ? "" : "Location.X"));
        CHECK_FALSE(r[t][1]["keys"].contains("Scale.X"));
    }
    // The second hit's own colours and place.
    CHECK(keys["Center"].back()[1] == json::array({200.0, 0.0, 0.0, 1.0}));
    CHECK(keys["Center"][0][1] == json::array({50.0, -100.0, 25.0, 1.0}));
    CHECK(play(keys["FrameThreshold"], 48, 0) == doctest::Approx(0.3));
    CHECK(play(keys["FrameThreshold"], 30, 0) == doctest::Approx(0.6));
    CHECK(contains(r["none"]["notes"][0].get<std::string>(), "no camera"));
}

TEST_CASE("REQ-IMP-032: the gameplay steps name only what the export has") {
    const HitExport x = exportHit("steps");
    const auto steps = [](json meta) {
        addImpactAssets(meta);
        std::string s;
        for (const json& l : meta["impact"]["gameplay_steps"]) s += l.get<std::string>() + "\n";
        return s;
    };
    REQUIRE(x.meta.contains("timeline")); // out.effect timeline = sequence, with the camera of fx.scene
    REQUIRE(x.meta["timeline"].contains("camera"));
    CHECK(contains(steps(x.meta), "1. Level Sequence: LS_Hit already contains the hit"));
    json off = x.meta; // timeline = files / off: no LS_ is made
    off.erase("timeline");
    CHECK_FALSE(contains(steps(off), "LS_Hit"));
    CHECK(contains(steps(off), "1. Gameplay, once per level"));
    json blind = x.meta; // no fx.scene camera: the sequence has the screen effects only
    blind["timeline"].erase("camera");
    CHECK(contains(steps(blind), "1. Level Sequence: LS_Hit has the MPC_Hit keys of the hit but no camera"));
    CHECK_FALSE(contains(steps(blind), "already contains"));
    CHECK_FALSE(contains(steps(blind), "doubled"));
}

TEST_CASE("REQ-IMP-032: no CS_ without a shake and a lens punch") {
    Setup o;
    o.params = {{"shake", false}, {"punch", false}};
    const HitExport x = exportHit("no_shake", o);
    const json& m = x.meta["impact"];
    CHECK_FALSE(m.contains("camera_shake"));
    CHECK_FALSE(m["assets"].contains("shake"));
    CHECK_FALSE(x.fx["impact"]["assets"].contains("shake")); // FX_<name>.json names only what the import makes
    CHECK(x.fx["impact"]["assets"].contains("material"));
    CHECK(m.contains("material_plan"));
    std::string steps;
    for (const json& s : m["gameplay_steps"]) steps += s.get<std::string>() + "\n";
    CHECK_FALSE(contains(steps, "CS_Hit"));
    CHECK_FALSE(contains(steps, "Camera Shake"));
    CHECK(contains(steps, "PP_Hit"));
    if (!runs("python3 --version")) {
        MESSAGE("python3 not found: skipping the stub run");
        return;
    }
    const json r = runStub(x, R"PY(
record = {}
g["import_impact"](meta, "/Game/T", {}, record)
print(json.dumps({"impact": record["impact"], "created": list(log)}))
)PY");
    CHECK(r["impact"]["status"] == "created");
    CHECK(r["created"] == json::array({"create /Game/T/MPC_Hit", "create /Game/T/PP_Hit"})); // no empty CS_Hit
    CHECK_FALSE(r["impact"]["assets"].contains("shake"));
}

TEST_CASE("REQ-IMP-032: MPC_ and CS_ are not built over an asset of another class") {
    const HitExport x = exportHit("script_clash");
    if (!runs("python3 --version")) {
        MESSAGE("python3 not found: skipping the stub run");
        return;
    }
    const json r = runStub(x, R"PY(
for n in ("MPC_Hit", "CS_Hit"):
    other = unreal.Texture2D(); other.path = "/Game/T/" + n; assets[other.path] = other
record = {}
g["import_impact"](meta, "/Game/T", {}, record)
print(json.dumps({"impact": record["impact"], "created": list(log), "touched": [bool(assets["/Game/T/" + n].p) for n in ("MPC_Hit", "CS_Hit")]}))
)PY");
    std::string problems;
    for (const json& p : r["impact"]["problems"]) problems += p.get<std::string>() + "\n";
    CHECK(contains(problems, "collection: /Game/T/MPC_Hit exists but is a Texture2D, not a MaterialParameterCollection"));
    CHECK(contains(problems, "shake: /Game/T/CS_Hit exists but is a Texture2D, not a Blueprint"));
    CHECK(r["touched"] == json::array({false, false}));
    CHECK(r["created"].empty()); // PP_ needs the collection
    CHECK(r["impact"]["status"] == "failed");
}

TEST_CASE("REQ-IMP-032: PP_ plays the first hit that draws on the screen, CS_ the first that moves the camera") {
    TestGraph t;
    Node &layer = t.add("fx.decal", {{"duration", 200}}, "scorch"), &env = t.add("fx.scene", {{"camera_fov", 45}}, "env");
    Node &stop = t.add("fx.impact", {{"frame", 10}, {"center", json::array({0.5, 0.25, -1})}}, "stop"); // a hit stop and nothing else
    for (const char* p : {"shake", "punch", "impact_frames", "flash", "radial_blur", "chromatic", "speed_lines"}) t.set(stop, p, false);
    Node& hit = t.add("fx.impact", {{"frame", 40}, {"center", json::array({2, 0, 0})}, {"flash_color", json::array({1, 0.5, 0.2, 1})}, {"frames_threshold", 0.3}}, "hit");
    t.link(layer, env);
    t.link(env, stop);
    t.link(stop, hit);
    const HitExport x = exportFrom(t, hit, "screen_event");
    const json& m = x.meta["impact"];
    REQUIRE(m["events"].size() == 2);
    REQUIRE_FALSE(m["events"][0].contains("flash"));
    REQUIRE(m["events"][1].contains("flash"));
    const auto parameter = [&](const char* name) -> const json& {
        for (const json& n : m["material_plan"]["nodes"])
            if (n["props"].value("parameter_name", std::string()) == name && n["props"].contains("default_value")) return n["props"]["default_value"]["linear_color"];
        FAIL("no parameter " << name);
        return m;
    };
    CHECK(parameter("FlashEnvelope")[0] == m["events"][1]["flash"]["amount"]);
    CHECK(parameter("FlashEnvelope")[0].get<double>() > 0);
    CHECK(parameter("FrameEnvelope")[2] == m["events"][1]["impact_frames"]["count"]);
    CHECK(parameter("LinesEnvelope")[2].get<double>() > 0);
    const auto defaults = [&](const char* list, const char* name) {
        for (const json& p : m["collection"][list])
            if (p["name"] == name) return p["default"];
        return json();
    };
    CHECK(defaults("vectors", "Center") == json::array({200.0, 0.0, 0.0, 1.0})); // the second hit's centre in Unreal's centimetres
    CHECK(defaults("vectors", "FlashColor")[1] == 0.5);
    CHECK(defaults("scalars", "FrameThreshold") == 0.3);
    CHECK(m["camera_shake"]["event"] == "hit");
    std::string steps;
    for (const json& s : m["gameplay_steps"]) steps += s.get<std::string>() + "\n";
    CHECK(contains(steps, "2 hits are exported; PP_Hit plays the screen effects of 'hit', CS_Hit the shake of 'hit'"));
    CHECK(contains(steps, "Hit stop 'stop'"));
    CHECK(contains(steps, "Hit stop 'hit'"));
    if (!runs("python3 --version")) {
        MESSAGE("python3 not found: skipping the stub run");
        return;
    }
    const json r = runStub(x, R"PY(
record = {}
g["import_impact"](meta, "/Game/T", {}, record)
mpc, pp = assets["/Game/T/MPC_Hit"], assets["/Game/T/PP_Hit"]
flash = [n for n in pp.nodes if type(n).__name__ == "MaterialExpressionVectorParameter" and n.p["parameter_name"] == "FlashEnvelope"][0]
print(json.dumps({"impact": record["impact"], "created": list(log), "flash": list(flash.p["default_value"].args),
                  "vectors": {p.p["parameter_name"]: list(p.p["default_value"].args) for p in mpc.p["vector_parameters"]}}))
)PY");
    CHECK(r["impact"]["status"] == "created");
    CHECK(r["created"].size() == 3);
    CHECK(r["flash"][0].get<double>() > 0);                                // the envelopes of the second hit, not empty ones
    CHECK(r["vectors"]["Center"] == json::array({200.0, 0.0, 0.0, 1.0})); // and its centre
}

TEST_CASE("REQ-IMP-032: the hit stop of a reversed hit is held before the hit") {
    TestGraph t;
    Node &layer = t.add("fx.decal", {{"duration", 200}}, "scorch"), &hit = t.add("fx.impact", {{"frame", 20}, {"stop_frames", 4}, {"stop_delay", 1}, {"stop_speed", 0}}, "hit");
    Node& back = t.add("fx.timeshift", {{"speed", -1}, {"delay", 60}});
    t.link(layer, hit);
    t.link(hit, back);
    const HitExport x = exportFrom(t, back, "reversed_steps"); // with its screen effects: the steps of the import script
    const json& m = x.meta["impact"];
    REQUIRE(m.contains("material_plan"));
    REQUIRE(m["events"][0]["hit_stop"]["delay_seconds"].get<double>() < 0);
    const auto stopStep = [](const json& steps) {
        for (const json& s : steps)
            if (contains(s.get<std::string>(), "Hit stop 'hit'")) return s.get<std::string>();
        return std::string();
    };
    CHECK(contains(stopStep(m["gameplay_steps"]), "Hit stop 'hit': 0.167 s before the hit set Custom Time Dilation"));
    CHECK_FALSE(contains(stopStep(m["gameplay_steps"]), "after the hit set"));
    CHECK_FALSE(contains(stopStep(m["gameplay_steps"]), "-0.167"));
    if (!runs("python3 --version")) {
        MESSAGE("python3 not found: skipping the stub run");
        return;
    }
    const json r = runStub(x, R"PY(
record = {}
g["import_impact"](meta, "/Game/T", {}, record)
print(json.dumps({"steps": record["impact"]["gameplay_steps"]}))
)PY");
    CHECK(contains(stopStep(r["steps"]), "0.167 s before the hit set Custom Time Dilation")); // what the import prints and records
}

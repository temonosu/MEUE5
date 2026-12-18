// fx.marker and the timeline export of out.effect (docs/spec/28-timeline.md): REQ-TL-001..003, 010, 011, 013..022.
#include "test_util.h"
#include "core/ribbon.h"
#include "core/scene.h"
#include "export/export.h"
#include "render/render.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <set>
#include <sstream>

using namespace vfxtest;
namespace fs = std::filesystem;

namespace {

ScenePtr sceneOf(TestGraph& t, const Node& n, double frame = 0) {
    DataPtr d = t.eval.cook(n.id, 0, frame);
    REQUIRE(d->type() == DataType::Scene);
    return std::static_pointer_cast<const Scene>(d);
}
std::string names(const std::vector<SceneMarker>& m) {
    std::string s;
    for (const SceneMarker& x : m) s += (s.empty() ? "" : " ") + x.name + "@" + std::to_string((int)std::lround(x.frame));
    return s;
}
json vec(double x, double y, double z) { return json::array({x, y, z}); }
json ramp(std::initializer_list<std::pair<double, double>> keys) {
    json k = json::array();
    for (const auto& [p, v] : keys) k.push_back({{"pos", p}, {"value", v}});
    return {{"interp", "linear"}, {"keys", k}};
}
bool contains(const std::string& s, const std::string& what) { return s.find(what) != std::string::npos; }
std::string readText(const fs::path& path) {
    std::ifstream f(path, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}
std::string freshDir(const std::string& name) {
    const fs::path p = fs::temp_directory_path() / "vfxtool_timeline_tests" / name;
    fs::remove_all(p);
    fs::create_directories(p);
    return p.string();
}
bool havePython() { return std::system("python3 --version > /dev/null 2>&1") == 0; }

// ---- an effect with every kind of layer; `frames` 0..40 at 30 fps
struct Effect {
    TestGraph t;
    Node *merge = nullptr, *scene = nullptr, *out = nullptr;
    Effect() {
        t.graph.settings.frameStart = 0;
        t.graph.settings.frameEnd = 40;
        t.graph.settings.fps = 30;
        merge = &t.add("fx.merge", {}, "all");
        scene = &t.add("fx.scene", {{"camera_target", vec(0.5, 1, -0.25)}, {"camera_yaw", {{"expr", "20 + $F"}}}, {"camera_pitch", 12}, {"camera_distance", 6},
                                    {"camera_fov", {{"expr", "40 + 0.25 * $F"}}}}, "stage");
        out = &t.add("out.effect", {{"name", "Test"}, {"start_frame", 0}, {"end_frame", 40}, {"material_target", "both"}}, "fx_out");
        t.link(*merge, *scene);
        t.link(*scene, *out);
    }
    Node& layer(const std::string& type, std::initializer_list<std::pair<std::string, json>> params, const std::string& name) {
        Node& n = t.add(type, params, name);
        t.link(n, *merge);
        return n;
    }
};

struct Exported {
    std::string dir;
    json fx, manifest, meta, tl;
    std::vector<std::string> warnings;
};
Exported exportEffect(Effect& e, const std::string& name, const std::vector<Node*>& others = {}) {
    Exported x;
    x.dir = freshDir(name);
    ExportSink sink;
    sink.directory = x.dir;
    for (Node* n : others) e.t.eval.runExport(n->id, 0, sink);
    e.t.eval.runExport(e.out->id, 0, sink);
    for (const ExportedFile& f : sink.files)
        if (f.kind == "effect") x.fx = json::parse(readText(f.path));
    x.manifest = writeExportPackage(x.dir, e.t.graph.settings, sink.files);
    for (const json& f : x.manifest["files"])
        if (f["kind"] == "effect") x.meta = f["meta"];
    if (const fs::path p = fs::path(x.dir) / "FX_Test_Timeline.json"; fs::exists(p)) x.tl = json::parse(readText(p));
    REQUIRE(x.fx.is_object());
    REQUIRE(x.meta.is_object());
    return x;
}
const json& named(const json& list, const std::string& name, const char* key = "name") {
    for (const json& L : list)
        if (L[key] == name) return L;
    FAIL("no entry " << name);
    return list;
}

// ---- keys
double keyAt(const json& k, double f, int c = -1) {
    const json &F = k["frames"], &V = k["values"];
    const auto v = [&](size_t i) { return (c < 0 ? V[i] : V[i][(size_t)c]).get<double>(); };
    if (f <= F[0].get<double>()) return v(0);
    for (size_t i = 1; i < F.size(); ++i) {
        const double a = F[i - 1], b = F[i];
        if (f <= b) return v(i - 1) + (v(i) - v(i - 1)) * (f - a) / (b - a);
    }
    return v(F.size() - 1);
}
Vec3 key3(const json& k, double f) { return Vec3((float)keyAt(k, f, 0), (float)keyAt(k, f, 1), (float)keyAt(k, f, 2)); }

// ---- Unreal's math, independent of the exporter: FRotationMatrix rows and an actor transform
Vec3 S(Vec3 v) { return {v.x, v.z, v.y}; } // internal <-> Unreal axes
std::array<Vec3, 3> ueAxes(Vec3 pyr) {
    const double d = 3.14159265358979323846 / 180.0, P = pyr.x * d, Y = pyr.y * d, R = pyr.z * d;
    const double sp = std::sin(P), cp = std::cos(P), sy = std::sin(Y), cy = std::cos(Y), sr = std::sin(R), cr = std::cos(R);
    return {Vec3((float)(cp * cy), (float)(cp * sy), (float)sp), Vec3((float)(sr * sp * cy - cr * sy), (float)(sr * sp * sy + cr * cy), (float)(-sr * cp)),
            Vec3((float)(-(cr * sp * cy + sr * sy)), (float)(cy * sr - cr * sp * sy), (float)(cr * cp))};
}
// Unreal world position [cm] of a local point [cm] of an actor at frame f, returned in internal metres.
Vec3 actorPoint(const json& inst, Vec3 p, double f) {
    const auto a = ueAxes(key3(inst["rotation"], f));
    const Vec3 s = inst.contains("scale") ? key3(inst["scale"], f) : Vec3(1);
    return S(key3(inst["location"], f) + a[0] * (p.x * s.x) + a[1] * (p.y * s.y) + a[2] * (p.z * s.z)) * 0.01f;
}
const SceneItem* itemOf(const Scene& s, const std::string& name) {
    for (const SceneItem& it : s.items)
        if (it.name == name) return &it;
    return nullptr;
}

// First mesh primitive of a GLB (glTF metres = the tool's axes, uv origin top-left like the tool).
std::shared_ptr<Geometry> readGlb(const fs::path& path) {
    const std::string b = readText(path);
    REQUIRE_MESSAGE(b.size() > 20, path.string());
    uint32_t len = 0;
    std::memcpy(&len, b.data() + 12, 4);
    const json j = json::parse(b.substr(20, len));
    const json& prim = j["meshes"][0]["primitives"][0];
    const size_t bin = 20 + len + 8;
    const auto floats = [&](const json& acc, size_t i, int n) {
        const json& view = j["bufferViews"][acc["bufferView"].get<size_t>()];
        const size_t off = bin + view.value("byteOffset", (size_t)0) + acc.value("byteOffset", (size_t)0);
        std::array<float, 4> v{0, 0, 0, 1};
        if (acc["componentType"] == 5126) {
            const size_t stride = view.value("byteStride", (size_t)n * 4);
            std::memcpy(v.data(), b.data() + off + i * stride, (size_t)n * 4);
        } else { // normalised bytes / shorts (vertex colours)
            const size_t w = acc["componentType"] == 5121 ? 1 : 2, stride = view.value("byteStride", (size_t)n * w);
            for (int c = 0; c < n; ++c) {
                uint16_t x = 0;
                std::memcpy(&x, b.data() + off + i * stride + (size_t)c * w, w);
                v[(size_t)c] = (float)x / (w == 1 ? 255.0f : 65535.0f);
            }
        }
        return v;
    };
    const auto acc = [&](const char* n) -> const json& { return j["accessors"][prim["attributes"][n].get<size_t>()]; };
    auto g = std::make_shared<Geometry>();
    const size_t count = acc("POSITION")["count"].get<size_t>();
    g->addPoints(count);
    Attribute &uv = g->points.addFloat("uv", 2), &cd = g->points.addFloat("Cd", 3, 1.0f), &al = g->points.addFloat("Alpha", 1, 1.0f);
    for (size_t i = 0; i < count; ++i) {
        const auto p = floats(acc("POSITION"), i, 3), t = floats(acc("TEXCOORD_0"), i, 2);
        g->setP(i, Vec3(p[0], p[1], p[2]));
        uv.setVec2(i, Vec2(t[0], t[1]));
        if (prim["attributes"].contains("COLOR_0")) {
            const auto c = floats(acc("COLOR_0"), i, acc("COLOR_0")["type"] == "VEC4" ? 4 : 3);
            cd.setVec3(i, Vec3(c[0], c[1], c[2]));
            al.setFloat(i, c[3]);
        }
    }
    const json& ia = j["accessors"][prim["indices"].get<size_t>()];
    const json& iv = j["bufferViews"][ia["bufferView"].get<size_t>()];
    const size_t io = bin + iv.value("byteOffset", (size_t)0) + ia.value("byteOffset", (size_t)0), iw = ia["componentType"] == 5125 ? 4 : 2;
    for (size_t i = 0; i + 2 < ia["count"].get<size_t>(); i += 3) {
        int v[3] = {0, 0, 0};
        for (int c = 0; c < 3; ++c) std::memcpy(&v[c], b.data() + io + (i + (size_t)c) * iw, iw);
        g->addPrim(std::vector<int>{v[0], v[1], v[2]}, true);
    }
    return g;
}
// /Engine/BasicShapes/Plane in the same units: 1 m, u along +X, v along +Y (Unreal), so +Z in the tool's axes.
std::shared_ptr<Geometry> enginePlane() {
    auto g = std::make_shared<Geometry>();
    g->addPoints(4);
    Attribute& uv = g->points.addFloat("uv", 2);
    const float c[4][2] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
    for (size_t i = 0; i < 4; ++i) {
        g->setP(i, Vec3(c[i][0] - 0.5f, 0, c[i][1] - 0.5f));
        uv.setVec2(i, Vec2(c[i][0], c[i][1]));
    }
    g->addQuad(0, 1, 2, 3);
    return g;
}

// The picture of the layer as the sequence shows it: its actors' meshes moved by the exported keys, drawn by the tool's own
// renderer with the layer's material. An imported mesh has the vertices (x, z, y) x 100.
// `mirror` swaps u, to prove that the comparison would notice.
ScenePtr sequenceScene(const Exported& x, const ScenePtr& src, const std::string& layer, double f, bool mirror = false) {
    const json& a = named(x.tl["layers"], layer)["actor"];
    auto out = std::make_shared<Scene>(*src);
    const SceneItem* it = itemOf(*src, layer);
    REQUIRE(it);
    const auto mesh = a["kind"] == "plane" ? enginePlane() : readGlb(fs::path(x.dir) / (a["mesh"].get<std::string>() + ".glb"));
    std::vector<SceneItem> items;
    for (const json& inst : a["instances"]) {
        auto g = std::make_shared<Geometry>(*mesh);
        for (size_t i = 0; i < g->pointCount(); ++i) g->setP(i, actorPoint(inst, S(g->P(i)) * 100.0f, f));
        Vec4 tint(1);
        if (inst.contains("tint")) tint = Vec4(key3(inst["tint"], f), (float)keyAt(inst["tint"], f, 3));
        if (mirror) {
            Attribute& uv = *g->points.find("uv");
            for (size_t i = 0; i < g->pointCount(); ++i) uv.setVec2(i, Vec2(1 - uv.getVec2(i).x, uv.getVec2(i).y));
        }
        Attribute &cd = g->points.addFloat("Cd", 3, 1.0f), &al = g->points.addFloat("Alpha", 1, 1.0f);
        for (size_t i = 0; i < g->pointCount(); ++i) {
            cd.setVec3(i, cd.getVec3(i) * tint.xyz());
            al.setFloat(i, al.getFloat(i) * tint.w);
        }
        SceneItem m = *it;
        m.kind = SceneItemKind::Mesh;
        m.geometry = g;
        m.transform = Mat4::identity();
        m.material.doubleSided = true;
        m.material.useVertexColor = true;
        items.push_back(std::move(m));
    }
    out->items.clear();
    for (const SceneItem& o : src->items)
        if (o.name == layer) out->items.insert(out->items.end(), items.begin(), items.end());
    return out;
}
ScenePtr onlyLayer(const ScenePtr& src, const std::string& layer) {
    auto out = std::make_shared<Scene>(*src);
    out->items.clear();
    for (const SceneItem& o : src->items)
        if (o.name == layer) out->items.push_back(o);
    return out;
}
// Mean absolute difference of two pictures relative to the mean brightness of the first (black background, no post).
double pictureError(const ScenePtr& a, const ScenePtr& b) {
    SceneRenderOptions o;
    o.width = 240;
    o.height = 136;
    o.supersample = 2;
    o.applyPost = false;
    o.overrideBackground = true;
    o.background = Vec4(0, 0, 0, 1);
    const auto strip = [](const ScenePtr& s) {
        Scene c = *s;
        c.environment.ground = false;
        return c;
    };
    const auto A = renderScene(strip(a), o), B = renderScene(strip(b), o);
    double d = 0, m = 0;
    for (int y = 0; y < A->height; ++y)
        for (int x = 0; x < A->width; ++x) {
            const Vec4 p = A->at(x, y), q = B->at(x, y);
            d += std::abs(p.x - q.x) + std::abs(p.y - q.y) + std::abs(p.z - q.z);
            m += p.x + p.y + p.z;
        }
    REQUIRE(m > 0);
    return d / m;
}

} // namespace

TEST_CASE("REQ-TL-001: fx.marker adds one marker and passes the scene through") {
    TestGraph t;
    Node& sp = t.add("fx.sprite", {{"duration", 10}}, "flash");
    Node& li = t.add("fx.light", {}, "lamp");
    Node& all = t.add("fx.merge", {}, "all");
    Node& m = t.add("fx.marker", {{"frame", 12.5}}, "hit");
    t.link(sp, all);
    t.link(li, all);
    t.link(all, m);
    for (double f : {0.0, 5.0, 30.0}) {
        const ScenePtr in = sceneOf(t, all, f), s = sceneOf(t, m, f);
        CHECK(s->items.size() == in->items.size());
        CHECK(s->lights.size() == in->lights.size());
        REQUIRE(s->markers.size() == 1);
        CHECK(s->markers[0].name == "hit"); // empty name = node name
        CHECK(s->markers[0].frame == 12.5);
        CHECK(in->markers.empty());
    }
    t.set(m, "name", "Boom");
    t.set(m, "comment", "damage");
    t.set(m, "color", json::array({0, 1, 0, 1}));
    Node& second = t.add("fx.marker", {{"frame", 3}}, "early");
    t.link(m, second);
    const ScenePtr s = sceneOf(t, second, 5);
    CHECK(names(s->markers) == "Boom@13 early@3"); // appended, not sorted
    CHECK(s->markers[0].comment == "damage");
    CHECK(s->markers[0].color.y == 1.0f);
    Node& alone = t.add("fx.marker", {{"frame", 7}}, "alone"); // no input: a scene with only the marker
    CHECK(sceneOf(t, alone)->items.empty());
    CHECK(names(sceneOf(t, alone)->markers) == "alone@7");
}

TEST_CASE("REQ-TL-002: fx.merge collects markers; transform and fx.scene pass them through") {
    TestGraph t;
    Node& a = t.add("fx.marker", {{"frame", 20}}, "a");
    Node& b = t.add("fx.marker", {{"frame", 10}}, "b");
    Node& merge = t.add("fx.merge", {}, "all");
    t.link(a, merge);
    t.link(b, merge);
    t.link(a, merge); // the same branch again
    CHECK(names(sceneOf(t, merge)->markers) == "a@20 b@10");
    Node& xf = t.add("fx.transform", {{"translate", vec(1, 2, 3)}}, "xf");
    Node& stage = t.add("fx.scene", {}, "stage");
    t.link(merge, xf);
    t.link(xf, stage);
    CHECK(names(sceneOf(t, stage)->markers) == "a@20 b@10");
}

TEST_CASE("REQ-TL-003: fx.timeshift moves the markers with the picture") {
    TestGraph t;
    t.graph.settings.frameStart = 0;
    t.graph.settings.frameEnd = 60;
    Node& flash = t.add("fx.sprite", {{"start_frame", 20}, {"duration", 1}}, "flash");
    Node& mark = t.add("fx.marker", {{"frame", 20}}, "go");
    t.link(flash, mark);
    Node& ts = t.add("fx.timeshift", {{"delay", 10}, {"speed", 0.5}}, "shift");
    t.link(mark, ts);
    const auto first = [&](Node& n) { // first output frame that shows the flash
        for (int f = 0; f <= 60; ++f)
            if (!sceneOf(t, n, f)->items.empty()) return f;
        return -1;
    };
    CHECK(names(sceneOf(t, ts)->markers) == "go@50");
    CHECK(first(ts) == 50);
    t.set(ts, "mode", "loop");
    t.set(ts, "speed", 1);
    t.set(ts, "delay", 0);
    t.set(ts, "range_start", 10);
    t.set(ts, "range_end", 29);
    CHECK(names(sceneOf(t, ts, 33)->markers) == "go@0 go_2@20 go_3@40 go_4@60"); // the loop also runs before its range
    for (int f : {0, 20, 40, 60}) CHECK(!sceneOf(t, ts, f)->items.empty());
    CHECK(sceneOf(t, ts, 10)->items.empty());
    t.set(ts, "mode", "clip");
    CHECK(sceneOf(t, ts, 5)->items.empty()); // nothing to see yet, but the marker is known
    CHECK(names(sceneOf(t, ts, 5)->markers) == "go@20");
    CHECK(names(sceneOf(t, ts, 50)->markers) == "go@20");
    t.set(ts, "range_start", 25); // the flash is cut off, and so is its marker
    CHECK(sceneOf(t, ts, 26)->markers.empty());
    t.set(ts, "mode", "hold");
    CHECK(sceneOf(t, ts, 26)->markers.empty());
    t.set(ts, "mode", "none");
    t.set(ts, "speed", 0);
    CHECK(sceneOf(t, ts, 26)->markers.empty());
    REQUIRE(t.eval.status(ts.id));
    CHECK(t.eval.status(ts.id)->warnings.size() > 0);
}

TEST_CASE("REQ-TL-010: out.effect timeline = sequence, files, off") {
    const auto make = [](const char* mode) {
        Effect e;
        e.layer("fx.sprite", {{"duration", 20}, {"size", 0.5}}, "flash");
        e.layer("fx.marker", {{"frame", 5}}, "hit");
        e.t.set(*e.out, "timeline", mode);
        return exportEffect(e, std::string("mode_") + mode);
    };
    const Exported seq = make("sequence"), files = make("files"), off = make("off");
    const auto list = [](const Exported& x) {
        std::set<std::string> s;
        for (const auto& f : fs::directory_iterator(x.dir)) s.insert(f.path().filename().string());
        return s;
    };
    const std::set<std::string> added{"FX_Test_Markers.csv", "FX_Test_Timeline.csv", "FX_Test_Timeline.json", "FX_Test_Timeline.svg"};
    std::set<std::string> want = list(off);
    for (const std::string& a : added) CHECK_MESSAGE(!want.count(a), a);
    want.insert(added.begin(), added.end());
    CHECK(list(files) == want);
    CHECK(list(seq) == want); // sprites need no mesh of their own
    CHECK(seq.meta.contains("timeline"));
    CHECK_FALSE(files.meta.contains("timeline"));
    CHECK_FALSE(off.meta.contains("timeline"));
    CHECK(files.meta["materials"] == off.meta["materials"]);
    CHECK(files.fx == off.fx);
    CHECK(seq.fx == off.fx);
    CHECK(seq.tl["mode"] == "sequence");
    CHECK(files.tl["mode"] == "files");
    Effect d;
    CHECK(d.out->def->params.size() > 0);
    for (const ParamDef& p : d.out->def->params)
        if (p.name == "timeline") CHECK(p.defString == "sequence");
}

TEST_CASE("REQ-TL-011: FX_<name>_Timeline.json") {
    Effect e;
    e.t.graph.settings.frameStart = 4;
    e.t.graph.settings.frameEnd = 43;
    e.t.set(*e.out, "start_frame", 4);
    e.t.set(*e.out, "end_frame", 43);
    Node& blink = e.t.add("fx.sprite", {{"start_frame", 10}, {"duration", 3}}, "blink");
    Node& hit = e.t.add("fx.marker", {{"frame", 11}}, "hit");
    e.t.link(blink, hit);
    Node& loop = e.t.add("fx.timeshift", {{"mode", "loop"}, {"range_start", 4}, {"range_end", 18}}, "again"); // every 15 frames
    e.t.link(hit, loop);
    e.t.link(loop, *e.merge);
    e.layer("fx.marker", {{"frame", 60}, {"comment", "never seen"}}, "late");
    e.layer("fx.light", {{"start_frame", 8}, {"duration", 10}, {"intensity", 4}, {"intensity_over_life", ramp({{0, 1}, {1, 0}})}}, "lamp");
    Node& punch = e.t.add("fx.impact", {{"frame", 12}, {"hit_stop", false}, {"marker", ""}}, "punch"); // between the layers and the stage
    e.t.link(*e.merge, punch);
    e.t.link(punch, *e.scene);
    const Exported x = exportEffect(e, "json");
    const json& T = x.tl;
    CHECK(T["vfxtool"] == "effect_timeline");
    CHECK(T["fps"] == 30.0);
    CHECK(T["frame_rate"] == json::array({30, 1}));
    CHECK(T["frame_range"] == json::array({4, 43}));
    CHECK(T["frame_end_exclusive"] == 44);
    CHECK(T["duration_seconds"].get<double>() == doctest::Approx(40 / 30.0).epsilon(1e-5));
    const json& L = named(T["layers"], "blink");
    CHECK(L["spans"] == json::array({json::array({10, 14}), json::array({25, 29}), json::array({40, 44})}));
    CHECK(L["start_frame"] == 10);
    CHECK(L["end_frame"] == 43);
    CHECK(L["start_seconds"].get<double>() == doctest::Approx(6 / 30.0));
    CHECK(L["end_seconds"].get<double>() == doctest::Approx(40 / 30.0).epsilon(1e-5));
    std::string m;
    for (const json& k : T["markers"]) m += k["name"].get<std::string>() + "@" + std::to_string(k["frame"].get<int>()) + (k["in_range"].get<bool>() ? " " : "! ");
    CHECK(contains(m, "hit@11 "));
    CHECK(contains(m, "hit_2@26 hit_3@41 "));
    CHECK(contains(m, "late@60! "));
    CHECK(named(T["markers"], "hit_2")["seconds"].get<double>() == doctest::Approx(22 / 30.0).epsilon(1e-5));
    CHECK(named(T["lights"], "lamp")["spans"] == json::array({json::array({8, 19})}));
    CHECK(named(T["lights"], "lamp")["curves"]["intensity"]["frames"] == json::array({8, 18})); // a straight ramp: two keys
    if (x.fx.contains("impact")) CHECK(T["impact"] == json{{"source", "FX_Test.json"}, {"block", "impact"}});
    CHECK(T.contains("camera"));
    REQUIRE(e.t.eval.status(e.out->id));
    bool warned = false;
    for (const std::string& w : e.t.eval.status(e.out->id)->warnings) warned = warned || contains(w, "late");
    for (const json& f : x.manifest["files"])
        if (f["kind"] == "timeline") CHECK(f["meta"]["effect"] == "Test");
    CHECK(warned);
    // 29.97 fps is a rational rate.
    Effect n;
    n.t.graph.settings.fps = 29.97;
    n.layer("fx.sprite", {{"duration", 5}}, "s");
    CHECK(exportEffect(n, "json_ntsc").tl["frame_rate"] == json::array({30000, 1001}));
}

TEST_CASE("REQ-TL-013: timeline and marker CSV") {
    Effect e;
    e.layer("fx.sprite", {{"start_frame", 3}, {"duration", 6}}, "flash");
    e.layer("fx.light", {{"start_frame", 0}, {"duration", 12}}, "lamp");
    e.layer("fx.marker", {{"frame", 15}, {"name", "boom, \"big\""}}, "m1");
    e.layer("fx.marker", {{"frame", 30}, {"name", "Boom,_big_"}}, "m2");
    const Exported x = exportEffect(e, "csv");
    const std::string csv = readText(fs::path(x.dir) / "FX_Test_Timeline.csv");
    CHECK(csv.rfind("name,type,start_frame,end_frame,start_seconds,end_seconds\n", 0) == 0);
    CHECK(contains(csv, "\nflash,sprite,3,9,0.1,0.333333\n"));
    CHECK(contains(csv, "\nlamp,light_point,0,12,0,0.433333\n"));
    CHECK(contains(csv, "\n\"boom, \"\"big\"\"\",marker,15,15,0.5,0.5\n"));
    CHECK(std::count(csv.begin(), csv.end(), '\n') == 1 + 1 + 2 + 2); // header, layer, lights (with the stage's sun), markers
    // Unreal renames the rows of a curve table and compares them without case.
    CHECK(readText(fs::path(x.dir) / "FX_Test_Markers.csv") == "Name,0\nboom___big_,0.5\nBoom__big_,1\n");
    CHECK(x.tl["markers"][0]["table_row"] == "boom___big_");
    Effect none;
    none.layer("fx.sprite", {{"duration", 6}}, "flash");
    CHECK_FALSE(fs::exists(fs::path(exportEffect(none, "csv_none").dir) / "FX_Test_Markers.csv"));
}

TEST_CASE("REQ-TL-014: timeline SVG") {
    Effect e;
    e.layer("fx.sprite", {{"start_frame", 3}, {"duration", 6}}, "flash");
    Node& blink = e.t.add("fx.sprite", {{"start_frame", 2}, {"duration", 3}}, "blink");
    Node& loop = e.t.add("fx.timeshift", {{"mode", "loop"}, {"range_start", 0}, {"range_end", 14}}, "again");
    e.t.link(blink, loop);
    e.t.link(loop, *e.merge);
    e.layer("fx.marker", {{"frame", 15}, {"name", "a<b & \"c\""}}, "m1");
    e.layer("fx.marker", {{"frame", 16}, {"name", "next"}}, "m2");
    e.layer("fx.marker", {{"frame", 99}, {"name", "outside"}}, "m3");
    const Exported x = exportEffect(e, "svg");
    const fs::path path = fs::path(x.dir) / "FX_Test_Timeline.svg";
    const std::string svg = readText(path);
    const auto count = [&](const std::string& what) {
        size_t n = 0;
        for (size_t p = svg.find(what); p != std::string::npos; p = svg.find(what, p + 1)) ++n;
        return n;
    };
    size_t spans = 0;
    for (const json& L : x.tl["layers"]) spans += L["spans"].size();
    for (const json& L : x.tl["lights"]) spans += L["spans"].size();
    CHECK(named(x.tl["layers"], "blink")["spans"].size() == 3);
    CHECK(count("class=\"bar\"") == spans);
    CHECK(count("class=\"marker\"") == 2);
    CHECK(contains(svg, "a&lt;b &amp; &quot;c&quot;"));
    CHECK_FALSE(contains(svg, "outside"));
    CHECK(contains(svg, "<rect width=\"1100\" height=\"")); // paints its own background, in numbers: not every viewer resolves 100%
    for (const char* w : {"flash", "seconds", "frames", "sprite"}) CHECK_MESSAGE(contains(svg, w), w);
    if (havePython())
        CHECK(std::system(("python3 -I -c \"import sys,xml.dom.minidom as m; m.parse(sys.argv[1])\" \"" + path.string() + "\"").c_str()) == 0);

    // Japanese names are wider than Latin ones: names that would touch go to separate lines. U+FFFE is not allowed in XML.
    Effect jp;
    const std::string charge = "\xE5\x85\x85\xE5\xA1\xAB\xE9\x96\x8B\xE5\xA7\x8B\xE5\x90\x88\xE5\x9B\xB3"; // six full-width letters
    jp.layer("fx.marker", {{"frame", 10}, {"name", charge}}, "m1");
    jp.layer("fx.marker", {{"frame", 14}, {"name", "fire\xEF\xBF\xBE"}}, "m2"); // 76 px to the right
    jp.layer("fx.sprite", {{"duration", 6}}, "flash");
    const Exported y = exportEffect(jp, "svg_jp");
    const std::string wide = readText(fs::path(y.dir) / "FX_Test_Timeline.svg");
    const auto labelY = [&](const std::string& name) { // y of the <text> that holds the name
        const size_t at = wide.find("#efefef\">" + name), open = wide.rfind("<text", at), py = wide.find(" y=\"", open);
        REQUIRE((at != std::string::npos && py < at));
        return std::atof(wide.c_str() + py + 4);
    };
    CHECK(labelY(charge) != labelY("fire"));
    CHECK_FALSE(contains(wide, "\xEF\xBF\xBE"));
}

TEST_CASE("REQ-TL-015: mesh, sprite and decal actors stand where the preview draws them") {
    Effect e;
    Node& tex = e.t.add("img.noise", {{"width", 64}, {"height", 64}, {"seed", 3}}, "pattern"); // no symmetry: a flipped plane shows
    const auto textured = [&](Node& n) { e.t.link(tex, "image", n, "texture"); };
    textured(e.layer("fx.sprite", {{"duration", 40}, {"size", 1.2}, {"aspect", 0.6}, {"rotation", 25}, {"rotation_speed", 90}, {"blend", "additive"},
                                   {"size_over_life", ramp({{0, 0.4}, {1, 1}})}, {"velocity", vec(0.4, 0.6, -0.3)},
                                   {"color_over_life", {{"interp", "linear"}, {"keys", json::array({{{"pos", 0}, {"value", json::array({1, 1, 1})}}, {{"pos", 1}, {"value", json::array({1, 0.2, 0})}}})}}}}, "spin"));
    textured(e.layer("fx.sprite", {{"duration", 40}, {"size", 0.4}, {"aspect", 0.5}, {"facing", "velocity"}, {"stretch", 0.5}, {"velocity", vec(1, 2, 0.5)}, {"blend", "additive"}}, "streak"));
    textured(e.layer("fx.sprite", {{"duration", 40}, {"size", 2}, {"aspect", 0.7}, {"facing", "horizontal"}, {"rotation", 35}, {"position", vec(0, 0.1, 0)}, {"blend", "additive"}}, "floor"));
    textured(e.layer("fx.sprite", {{"duration", 40}, {"count", 3}, {"spread", vec(1, 0.5, 1)}, {"size", 0.5}, {"rotation_random", 180}, {"seed", 4}, {"blend", "additive"}}, "cards"));
    Node& box = e.t.add("geo.box", {}, "box");
    Node& bent = e.t.add("geo.transform", {{"translate", vec(0.3, 0.2, 0.1)}, {"scale", vec(1, 0.4, 0.6)}}, "bent");
    e.t.link(box, bent);
    Node& mesh = e.t.add("fx.mesh", {{"duration", 40}, {"translate", vec(-0.5, 1, 0.2)}, {"rotate", json::array({{{"expr", "3 * $F"}}, 40, 20})}, {"scale", vec(1, 0.5, 0.8)},
                                     {"scale_over_life", ramp({{0, 0.3}, {1, 1.2}})}, {"blend", "additive"}}, "slab");
    e.t.link(bent, mesh);
    textured(mesh);
    Node& group = e.t.add("fx.transform", {{"translate", vec(0.2, 0.3, -0.4)}, {"rotate", vec(0, 50, 0)}, {"uniform_scale", 1.3}}, "group");
    e.t.link(mesh, group);
    e.t.link(group, *e.merge);
    Node& meshOut = e.t.add("out.mesh", {{"name", "Slab"}}, "slab_out");
    e.t.link(bent, meshOut);
    e.layer("fx.decal", {{"start_frame", 5}, {"duration", 30}, {"position", vec(1, 0, -2)}, {"rotation", {{"expr", "$F"}}}, {"size", 2}, {"aspect", 0.5}, {"projection_depth", 0.4}}, "scorch");
    const Exported x = exportEffect(e, "actors", {&meshOut});

    for (const std::string layer : {"spin", "streak", "floor", "cards", "slab"}) {
        CAPTURE(layer);
        const json& L = named(x.tl["layers"], layer);
        CHECK(L["actor"]["kind"] == (layer == "slab" ? "static_mesh" : "plane"));
        CHECK(L["actor"]["instances"].size() == (layer == "cards" ? 3 : 1));
        for (double f : {1.0, 13.0, 29.0, 40.0}) {
            CAPTURE(f);
            const ScenePtr s = sceneOf(e.t, *e.scene, f);
            CHECK(pictureError(onlyLayer(s, layer), sequenceScene(x, s, layer, f)) < 0.01);
            CHECK(pictureError(onlyLayer(s, layer), sequenceScene(x, s, layer, f, true)) > 0.04);
        }
    }
    // Every vertex of the mesh within 1 mm, at every frame.
    const json& inst = named(x.tl["layers"], "slab")["actor"]["instances"][0];
    CHECK(named(x.tl["layers"], "slab")["actor"]["mesh"] == "SM_Slab");
    double worst = 0;
    for (int f = 0; f <= 40; ++f) {
        const SceneItem* it = itemOf(*sceneOf(e.t, *e.scene, f), "slab");
        REQUIRE(it);
        for (size_t i = 0; i < it->geometry->pointCount(); ++i) {
            const Vec3 p = it->geometry->P(i);
            worst = std::max(worst, (double)length(actorPoint(inst, S(p) * 100.0f, f) - it->transform.transformPoint(p)));
        }
    }
    MESSAGE("mesh vertex error " << worst * 1000 << " mm");
    CHECK(worst < 0.002); // location 0.1 cm + rotation 0.05 deg + scale 0.1 %
    // The decal's box: DecalActor X = projection, Y = height, Z = width (half sizes); same place as fx.decal.
    const json& d = named(x.tl["layers"], "scorch");
    CHECK(d["spans"] == json::array({json::array({5, 36})}));
    CHECK(d["actor"]["decal_size"] == json::array({20.0, 50.0, 100.0}));
    for (int f : {5, 20, 35}) {
        const Mat4& M = itemOf(*sceneOf(e.t, *e.scene, f), "scorch")->transform;
        for (const Vec3 c : {Vec3(0.5f, 0, 0), Vec3(0, 0, 0.5f), Vec3(0, -0.5f, 0)}) {
            const Vec3 local(-c.y * 2 * 20, c.z * 2 * 50, c.x * 2 * 100);
            CHECK(length(actorPoint(d["actor"]["instances"][0], local, f) - M.transformPoint(c)) < 0.002f);
        }
    }
}

TEST_CASE("REQ-TL-016: ribbon and beam actors") {
    Effect e;
    Node& tex = e.t.add("img.noise", {{"width", 64}, {"height", 64}, {"seed", 5}}, "pattern");
    const json shoot = json::array({{{"expr", "-1 + 3 * min($F / 6, 1)"}}, 1.5, {{"expr", "0.4 * min($F / 6, 1)"}}});
    Node& laser = e.layer("fx.beam", {{"duration", 40}, {"start", vec(-1, 0.5, 0)}, {"end", shoot}, {"jitter_amplitude", 0}, {"width", 0.4},
                                      {"size_over_life", ramp({{0, 0.2}, {0.3, 1}, {1, 0}})}, {"width_over_length", ramp({{0, 0.5}, {1, 1}})}}, "laser");
    Node& arc = e.layer("fx.beam", {{"duration", 40}, {"start", vec(-1, 0.5, 0)}, {"end", vec(2, 1.5, 0.4)}, {"jitter_amplitude", 0.2}, {"width", 0.1}, {"seed", 2}}, "arc");
    Node& line = e.t.add("geo.line", {}, "line");
    Node& curl = e.layer("fx.ribbon", {{"duration", 40}, {"source", "curves"}, {"width", 0.3}, {"size_over_life", ramp({{0, 1}, {1, 0}})}}, "curl");
    e.t.link(line, curl);
    for (Node* n : {&laser, &arc, &curl}) e.t.link(tex, "image", *n, "texture");
    e.t.link(line, e.layer("fx.particles", {}, "dust"));
    const Exported x = exportEffect(e, "ribbons");

    const json& L = named(x.tl["layers"], "laser")["actor"];
    CHECK(L["kind"] == "static_mesh");
    CHECK(L["mesh"] == "SM_FX_Test_laser");
    const auto mesh = readGlb(fs::path(x.dir) / "SM_FX_Test_laser.glb");
    for (int f : {1, 3, 6, 20, 35}) {
        CAPTURE(f);
        const ScenePtr s = sceneOf(e.t, *e.scene, f);
        CHECK(pictureError(onlyLayer(s, "laser"), sequenceScene(x, s, "laser", f)) < 0.02);
        // Both edges of the strip, to a millimetre.
        Camera cam;
        cam.target = s->camera.target;
        cam.yaw = s->camera.yaw;
        cam.pitch = s->camera.pitch;
        cam.distance = s->camera.distance;
        std::vector<RibbonStrip> strips;
        buildRibbonStrips(*itemOf(*s, "laser"), RibbonView{cam.position(), normalize(cam.target - cam.position()), false}, strips, false);
        REQUIRE(strips.size() == 1);
        double worst = 0;
        for (size_t i = 0; i < mesh->pointCount(); ++i) {
            const Vec3 p = actorPoint(L["instances"][0], S(mesh->P(i)) * 100.0f, f);
            float near = 1e9f;
            for (size_t k = 0; k < strips[0].a.size(); ++k) near = std::min({near, length(p - strips[0].a[k].p), length(p - strips[0].b[k].p)});
            worst = std::max(worst, (double)near);
        }
        CHECK(worst < 0.003);
    }
    // A jittered beam keeps its ends, the bends are frozen; a free curve is one pose whose size becomes opacity.
    const json& A = named(x.tl["layers"], "arc")["actor"];
    CHECK(A["kind"] == "static_mesh");
    bool frozen = false;
    for (const json& n : A["notes"]) frozen = frozen || contains(n.get<std::string>(), "bends between the ends");
    CHECK(frozen);
    const json& C = named(x.tl["layers"], "curl")["actor"];
    CHECK(C["kind"] == "static_mesh");
    CHECK(C["notes"].size() >= 1);
    // Particles are named with the reason.
    const json& P = named(x.tl["layers"], "dust");
    CHECK(P["actor"]["kind"] == "none");
    CHECK(!P["actor"]["reason"].get<std::string>().empty());
    // material_target particles: nothing to put on an actor.
    e.t.set(*e.out, "material_target", "particles");
    const Exported y = exportEffect(e, "ribbons_particles");
    CHECK(named(y.tl["layers"], "laser")["actor"]["kind"] == "none");
    CHECK(contains(named(y.tl["layers"], "laser")["actor"]["reason"].get<std::string>(), "material_target"));
}

TEST_CASE("REQ-TL-017: the sequence camera is the preview camera") {
    Effect e;
    e.layer("fx.sprite", {{"duration", 40}}, "flash");
    const Exported x = exportEffect(e, "camera");
    const json& C = x.tl["camera"];
    for (int f = 0; f <= 40; f += 4) {
        CAPTURE(f);
        const ScenePtr s = sceneOf(e.t, *e.scene, f);
        Camera cam;
        cam.target = s->camera.target;
        cam.yaw = s->camera.yaw;
        cam.pitch = s->camera.pitch;
        cam.distance = s->camera.distance;
        cam.fovY = s->camera.fovY;
        CHECK(length(key3(C["location"], f) - S(cam.position()) * 100.0f) < 0.11f);
        const Mat4 view = cam.view(); // camera space: +X right, +Y up, -Z forward
        const auto a = ueAxes(key3(C["rotation"], f)); // X forward, Y right, Z up
        for (const auto& [axis, want] : {std::pair{a[0], Vec3(0, 0, -1)}, std::pair{a[1], Vec3(1, 0, 0)}, std::pair{a[2], Vec3(0, 1, 0)}})
            CHECK(length(view.transformDir(S(axis)) - want) < 1.2e-3f); // 0.05 degrees
        const double focal = keyAt(C["focal_length_mm"], f);
        CHECK(2 * std::atan(C["sensor_height_mm"].get<double>() / (2 * focal)) * 180 / 3.14159265358979 == doctest::Approx(40 + 0.25 * f).epsilon(3e-4));
        CHECK(C["sensor_width_mm"].get<double>() / C["sensor_height_mm"].get<double>() == doctest::Approx(16.0 / 9.0));
    }
    // Without an fx.scene camera there is nothing to match.
    e.t.set(*e.scene, "set_camera", false);
    const Exported y = exportEffect(e, "camera_none");
    CHECK_FALSE(y.tl.contains("camera"));
    CHECK(contains(y.tl["camera_note"].get<std::string>(), "set_camera"));
}

TEST_CASE("REQ-TL-018: light actors") {
    Effect e;
    e.layer("fx.light", {{"duration", 20}, {"position", json::array({{{"expr", "0.1 * $F"}}, 2, -1})}, {"color", json::array({2, 1, 0.5, 1})}, {"intensity", 6},
                         {"radius", 5}, {"intensity_over_life", ramp({{0, 1}, {1, 0}})}}, "lamp");
    e.layer("fx.light", {{"duration", 20}, {"type", "directional"}, {"direction", vec(0.3, -0.8, 0.4)}, {"intensity", 2}, {"color", json::array({1, 1, 1, 1})}}, "key");
    const Exported x = exportEffect(e, "lights");
    const double pi = 3.14159265358979;
    const json& P = named(x.tl["lights"], "lamp")["actor"];
    CHECK(P["kind"] == "point_light");
    CHECK(length(key3(P["location"], 10) - Vec3(100, -100, 200)) < 0.11f);
    CHECK(keyAt(P["intensity"], 0) == doctest::Approx(0.8 * pi * 6 * 2).epsilon(1e-3)); // Unreal colours stop at 1, the rest is brightness
    CHECK(keyAt(P["intensity"], 10) == doctest::Approx(0.8 * pi * 6).epsilon(3e-3));
    CHECK(length(key3(P["color"], 5) - Vec3(1, 0.5f, 0.25f)) < 1e-3f);
    CHECK(keyAt(P["attenuation_radius"], 0) == doctest::Approx(500));
    const json& D = named(x.tl["lights"], "key")["actor"];
    CHECK(D["kind"] == "directional_light");
    CHECK(keyAt(D["intensity"], 0) == doctest::Approx(pi * 2).epsilon(1e-3));
    CHECK(length(ueAxes(key3(D["rotation"], 5))[0] - S(normalize(Vec3(0.3f, -0.8f, 0.4f)))) < 1e-3f);
    int suns = 0;
    for (const json& L : x.tl["lights"]) suns += L.value("environment", false) ? 1 : 0;
    CHECK(suns == 1);
    CHECK_FALSE(named(x.tl["lights"], "key").value("environment", false));
    // The falloff that stands in for (1 - d/r)^2.
    const double g = P["falloff_exponent"];
    for (double q = 0.1; q < 1.0; q += 0.05) CHECK(std::abs(0.8 * std::pow(1 - q * q, g) - (1 - q) * (1 - q)) < 0.05);
}

TEST_CASE("REQ-TL-020: material plans with a clock the sequence can drive") {
    const auto make = [](const char* mode) {
        Effect e;
        Node& tex = e.t.add("img.noise", {{"width", 32}, {"height", 32}}, "pattern");
        Node& texOut = e.t.add("out.texture", {{"name", "Pattern"}}, "pattern_out");
        e.t.link(tex, "image", texOut, "image");
        Node& ring = e.t.add("geo.tube", {}, "ring_geo");
        Node& mesh = e.layer("fx.mesh", {{"duration", 20}, {"uv_scroll", json::array({0.5, 0})}, {"scale_over_life", ramp({{0, 0.2}, {1, 1}})}}, "ring");
        e.t.link(ring, mesh, 0);
        e.t.link(tex, "image", mesh, "texture");
        e.t.set(*e.out, "timeline", mode);
        return exportEffect(e, std::string("plan_") + mode, {&texOut});
    };
    const auto plan = [](const Exported& x, const std::string& target) -> const json& {
        for (const json& P : x.meta["materials"])
            if (P["layer"] == "ring" && P["target"] == target) return P;
        FAIL("no plan");
        return x.meta;
    };
    const auto params = [](const json& P) {
        std::map<std::string, double> m;
        for (const json& n : P["nodes"])
            if (n["props"].contains("parameter_name") && n["props"].contains("default_value") && n["props"]["default_value"].is_number())
                m[n["props"]["parameter_name"].get<std::string>()] = n["props"]["default_value"].get<double>();
        return m;
    };
    const auto timedPanners = [](const json& P) { // (panners, panners whose Time input is linked)
        int n = 0, linked = 0;
        for (const json& q : P["nodes"]) {
            if (q["class"] != "MaterialExpressionPanner") continue;
            ++n;
            for (const json& l : P["links"])
                if (l["to"] == q["id"] && l.value("in", std::string()) == "Time") ++linked;
        }
        return std::pair{n, linked};
    };
    const Exported seq = make("sequence"), off = make("off");
    const auto p = params(plan(seq, "standalone"));
    REQUIRE(p.count("LayerAge"));
    CHECK(p.at("LayerAge") == -1.0);
    REQUIRE(p.count("CurveScale"));
    CHECK(p.at("CurveScale") == 1.0);
    CHECK(p.count("EffectTime"));
    const auto [n, linked] = timedPanners(plan(seq, "standalone"));
    CHECK(n > 0);
    CHECK(linked == n);
    const auto q = params(plan(off, "standalone"));
    CHECK_FALSE(q.count("LayerAge"));
    CHECK_FALSE(q.count("CurveScale"));
    CHECK(timedPanners(plan(off, "standalone")).second == 0);
    CHECK(plan(seq, "particles") == plan(off, "particles"));
    for (const json& l : plan(seq, "standalone")["links"]) { // no dangling link
        bool from = false, to = false;
        for (const json& k : plan(seq, "standalone")["nodes"]) {
            from = from || k["id"] == l["from"];
            to = to || k["id"] == l["to"];
        }
        CHECK((from && to));
    }
    // The keys of EffectTime hit the centre of each texel of the curves texture.
    const json& L = named(seq.tl["layers"], "ring");
    const json& fx = named(seq.fx["layers"], "ring");
    const double start = fx["start_seconds"], dur = fx["duration_seconds"];
    for (int f = 0; f <= 20; ++f) {
        const double life = (keyAt(L["actor"]["scalars"]["EffectTime"], f) - start) / dur;
        CHECK(life * 20 == doctest::Approx(f).epsilon(0.03).scale(1));
        CHECK(life > 0);
        CHECK(life < 1);
        CHECK(keyAt(L["actor"]["scalars"]["LayerAge"], f) == doctest::Approx(f / 30.0).epsilon(0.001).scale(1));
    }
    CHECK(keyAt(L["actor"]["scalars"]["CurveScale"], 5) == 0.0); // the actor's scale is keyed instead
}

// A small stand-in for the parts of `unreal` that create_level_sequence uses; it records what was made.
static const char* kSequenceStub = R"PY(
import sys, types, json, re, os, copy
unreal = types.ModuleType("unreal")
class Meta(type):
    def __getattr__(cls, n):
        if n.startswith("__"): raise AttributeError(n)
        return cls.__name__ + "." + n
class Generic(metaclass=Meta):
    path = ""
    def __init__(self, *a, **k): self.args = a; self.props = {}
    def set_editor_property(self, k, v): self.props[k] = v
    def get_editor_property(self, k): return self.props.get(k, [] if k == "static_materials" else Generic())
    def get_name(self): return type(self).__name__
    def get_path_name(self): return self.path + "." + self.path.split("/")[-1]
    def get_outermost(self): return ("package", self.path)
    def get_class(self): return type(self)()
    def __getattr__(self, n):
        if n.startswith("__") or n == "props": raise AttributeError(n)
        return lambda *a, **k: Generic()
def module_getattr(n):
    if n.startswith("__"): raise AttributeError(n)
    c = Meta(n, (Generic,), {}); setattr(unreal, n, c); return c
unreal.__getattr__ = module_getattr
calls = {"create": [], "spawned": 0, "destroyed": 0, "saved": [], "imported": [], "events": []}
store = {}                     # asset path -> object
disk = {}                      # asset path -> the object as it was last saved
fail = {"spawn": None, "factory": False, "nospawn": False, "pie": False, "undo": 0}
def put(path, obj): obj.path = path; store[path] = obj; return obj
class FrameNumber(Generic):
    def __init__(self, v): self.value = v
class FrameRate(Generic):
    def __init__(self, n, d): self.n, self.d = n, d
class Channel:
    def __init__(self): self.default = None; self.keys = []
    def set_default(self, v): self.default = v
    def add_key(self, t, v, sub=0.0, unit=None, interp=None): self.keys.append([t.value, v])
class Section(Generic):
    def __init__(self, track): super().__init__(); self.track = track; self.range = None; self.active = True; self.ch = []; self.params = {}
    def set_range(self, a, b): self.range = [a, b]
    def get_all_channels(self):
        n = {"MovieScene3DTransformTrack": 10, "MovieSceneColorTrack": 4}.get(type(self.track).__name__, 1)
        if not self.ch: self.ch = [Channel() for _ in range(n)]
        return self.ch
    def set_is_active(self, v): self.active = v
    def add_scalar_parameter_key(self, p, t, v, layer, asset, interp): self.params.setdefault(p.props["name"], []).append([t.value, v])
    def add_color_parameter_key(self, p, t, v, layer, asset, names, interp): self.params.setdefault(p.props["name"], []).append([t.value, list(v.args)])
    def set_camera_binding_id(self, b): self.cut = b
class Track(Generic):
    def __init__(self): super().__init__(); self.sections = []; self.name = None
    def add_section(self): self.sections.append(Section(self)); return self.sections[-1]
    def get_sections(self): return self.sections
    def set_property_name_and_path(self, n, p): self.name = n
for n in ("MovieSceneSpawnTrack", "MovieScene3DTransformTrack", "MovieSceneColorTrack", "MovieSceneFloatTrack", "MovieSceneComponentMaterialTrack",
          "MovieSceneCameraCutTrack", "MovieSceneNiagaraSystemTrack"):
    setattr(unreal, n, Meta(n, (Track,), {}))
class Guid:
    def __init__(self, n): self.n = n
    def to_string(self): return "%032X" % self.n
    def __str__(self): return "<Struct 'Guid' (0x1) {}>"  # as in the editor: an address, which a later Guid can have too
    def __eq__(self, o): return False  # as in 5.8
class Binding:
    count = 0
    def __init__(self, seq, name, parent=None): Binding.count += 1; self.id = Binding.count; self.seq = seq; self.name = name; self.parent = parent; self.tracks = []
    def is_valid(self): return self.seq is not None and self in self.seq.bindings
    def get_parent(self): return self.parent or Binding(None, "")
    def set_parent(self, p): self.parent = p
    def get_id(self): return Guid(self.id)
    def set_display_name(self, n): self.name = n
    def add_track(self, cls): self.tracks.append(cls()); return self.tracks[-1]
    def find_tracks_by_exact_type(self, cls): return [t for t in self.tracks if type(t) is cls]
    def remove(self):
        if not self.is_valid(): raise RuntimeError("removing a binding that is gone")
        self.seq.bindings = [b for b in self.seq.bindings if b is not self and b.parent is not self]
class Folder:
    def __init__(self, n): self.name = n; self.children = []
    def add_child_object_binding(self, b): self.children.append(b.name)
class MarkedFrame(Generic):
    def import_text(self, t):
        if "\n" in t or "\r" in t: raise RuntimeError("the text form ends at a line break")  # as the engine: nothing is set
        label = re.search(r'Label="((?:[^"\\]|\\.)*)"', t).group(1)
        self.props["label"] = re.sub(r"\\(.)", lambda m: {"n": "\n", "r": "\r"}.get(m.group(1), m.group(1)), label)
        self.frame = int(re.search(r"Value=(-?\d+)", t).group(1)); self.text = t
class LevelSequence(Generic):
    def __init__(self): super().__init__(); self.bindings = []; self.tracks = []; self.marks = []; self.folders = []; self.set = {}
    def get_bindings(self): return list(self.bindings)
    def get_tracks(self): return list(self.tracks)
    def find_tracks_by_type(self, cls): return [t for t in self.tracks if isinstance(t, cls)]
    def remove_track(self, t): self.tracks.remove(t)
    def add_track(self, cls): self.tracks.append(cls()); return self.tracks[-1]
    def delete_marked_frames(self): self.marks = []
    def add_marked_frame_to_sequence(self, m, unit): self.marks.append(m)
    def get_root_folders_in_sequence(self): return list(self.folders)
    def remove_root_folder_from_sequence(self, f): self.folders.remove(f)
    def add_root_folder_to_sequence(self, n): self.folders.append(Folder(n)); return self.folders[-1]
    def set_tick_resolution_directly(self, r): self.set["tick"] = [r.n, r.d]
    def set_display_rate(self, r): self.set["rate"] = [r.n, r.d]
    def set_playback_start(self, f): self.set["start"] = f
    def set_playback_end(self, f): self.set["end"] = f
    def get_binding_id(self, b): return b
    def add_spawnable_from_instance(self, actor):
        if fail["spawn"] in ("*", type(actor).__name__): raise RuntimeError("no spawnable for " + type(actor).__name__)
        self.bindings.append(Binding(self, type(actor).__name__)); return self.bindings[-1]
    def add_possessable(self, comp):
        auto = Binding(self, "auto"); child = Binding(self, "component", auto); self.bindings += [auto, child]; return child
unreal.LevelSequence = LevelSequence; unreal.MovieSceneMarkedFrame = MarkedFrame; unreal.FrameNumber = FrameNumber; unreal.FrameRate = FrameRate
class Actors:
    def spawn_actor_from_class(self, cls, loc, rot, transient):
        if fail["nospawn"]: return None  # as in a play session, or without a level
        assert transient; calls["spawned"] += 1; return cls()
    def destroy_actor(self, a): calls["destroyed"] += 1
    def get_selected_level_actors(self): return []
    def set_selected_level_actors(self, s): pass
class LevelEditor:
    def is_in_play_in_editor(self): os._exit(73)  # UE 5.8 in a commandlet: GUnrealEd is null there and the editor stops
class UnrealEditor:
    def get_game_world(self): return Generic() if fail["pie"] else None  # the play world; None outside a play session
unreal.EditorActorSubsystem = Meta("EditorActorSubsystem", (), {})
unreal.get_editor_subsystem = lambda cls: {"LevelEditorSubsystem": LevelEditor, "UnrealEditorSubsystem": UnrealEditor}.get(cls.__name__, Actors)()
class SystemLibrary:
    @staticmethod
    def begin_transaction(context, text, obj): calls["events"].append("begin"); return fail["undo"]
    @staticmethod
    def cancel_transaction(i): calls["events"].append("cancel %d" % i)
    @staticmethod
    def end_transaction(): calls["events"].append("end"); return 0
    @staticmethod
    def get_engine_version(): return "stub"
unreal.SystemLibrary = SystemLibrary
def reload_packages(packages, mode):
    done = False
    for kind, path in packages:
        if path in disk: store[path] = copy.deepcopy(disk[path]); calls["events"].append("reload " + path); done = True
    return (done, "")
unreal.EditorLoadingAndSavingUtils = types.SimpleNamespace(reload_packages=reload_packages)
for n in ("StaticMeshActor", "DecalActor"): setattr(unreal, n, Meta(n, (Generic,), {}))
class Component(Generic):
    def get_num_materials(self): return 1
unreal.StaticMeshActor.static_mesh_component = property(lambda self: Component())
unreal.DecalActor.decal = property(lambda self: Component())
class AssetImportTask(Generic):
    objects = ()
    def get_objects(self): return list(self.objects)
unreal.AssetImportTask = AssetImportTask
MADE = {"CSVImportFactory": "CurveTable", "TextureFactory": "Texture2D"}
class Tools:
    def create_asset(self, name, dest, cls, factory):
        calls["create"].append(name)
        if fail["factory"]: raise RuntimeError("the factory failed")
        if dest + "/" + name in store: os._exit(72)  # the editor would open its Overwrite dialog
        return put(dest + "/" + name, cls())
    def import_asset_tasks(self, tasks):
        for t in tasks:
            path = t.props["destination_path"] + "/" + t.props["destination_name"]
            cls = getattr(unreal, MADE[type(t.props["factory"]).__name__])
            old = store.get(path)
            if old is not None and (type(old) is not cls or old.path != path):
                os._exit(70)  # "Cannot replace existing object of a different class": the editor is gone (a texture factory deletes the asset instead)
            calls["imported"].append(t.props["destination_name"])
            t.objects = [put(path, cls())]
unreal.AssetToolsHelpers = types.SimpleNamespace(get_asset_tools=lambda: Tools())
def save_loaded_asset(o, only_if_dirty=False):
    calls["saved"].append(type(o).__name__)
    if o.path: disk[o.path] = copy.deepcopy(o)
    return True
unreal.EditorAssetLibrary = types.SimpleNamespace(does_asset_exist=lambda p: p in store, save_loaded_asset=save_loaded_asset, delete_asset=lambda p: store.pop(p, None))
unreal.load_asset = lambda p: store[p]
logs = []
unreal.log = unreal.log_warning = unreal.log_error = lambda m: logs.append(m)
sys.modules["unreal"] = unreal
script, meta_path, out_path = sys.argv[1:4]
g = {"__name__": "vfx_import", "__file__": script}
exec(compile(open(script).read(), script, "exec"), g)
meta = json.load(open(meta_path))
D = "/Game/Test"
class Mat(Generic): pass
def assets_of():
    a = {"/Engine/BasicShapes/Plane": Generic()}
    for L in meta["timeline"]["layers"]:
        for k in ("material", "mesh"):
            if L["actor"].get(k): a[L["actor"][k]] = Mat()
    return a
def dump(seq):
    if not isinstance(seq, LevelSequence): return type(seq).__name__
    out = {"set": seq.set, "marks": [[m.props["label"], m.__dict__["frame"] if "frame" in m.__dict__ else m.props["frame_number"].value] for m in seq.marks],
           "folders": {f.name: f.children for f in seq.folders}, "tracks": [type(t).__name__ for t in seq.tracks], "bindings": {}}
    for b in seq.bindings:
        key = b.name if b.parent is None else b.parent.name + "/" + b.name
        out["bindings"][key] = [{"type": type(t).__name__, "name": t.name, "sections": [{"range": s.range, "active": s.active, "params": s.params,
            "channels": [[c.default, c.keys] for c in s.ch]} for s in t.sections]} for t in b.tracks]
    cut = [s for t in seq.tracks for s in t.sections if hasattr(s, "cut")]
    out["cut"] = cut[0].cut.name if cut else None
    return out
R = {}
LS = D + "/LS_Test"
def run(name, assets=None, rec=None):
    rec = {"path": "FX_Test.json"} if rec is None else rec
    n, e, i, s = len(calls["create"]), len(calls["events"]), len(calls["imported"]), len(calls["saved"])
    raised = ""
    try:
        g["create_level_sequence"](meta, D, assets_of() if assets is None else assets, rec)
    except Exception as x:  # import_effect turns it into a warning
        raised = str(x)
    R[name] = {"record": rec, "seq": dump(store[LS]) if LS in store else None, "created": calls["create"][n:], "spawned": calls["spawned"], "destroyed": calls["destroyed"],
               "raised": raised, "events": calls["events"][e:], "imported": calls["imported"][i:], "saved": calls["saved"][s:],
               "styled": ["text" in m.__dict__ for m in store[LS].marks] if isinstance(store.get(LS), LevelSequence) else []}
run("first")
run("second")
store[D + "/NS_Test"] = Generic()
run("niagara")
del store[D + "/NS_Test"]
fail["spawn"] = "DecalActor"
run("one_fails")
fail["spawn"] = None
hooked = []
g["add_impact_tracks"] = lambda seq, cam, m, dest, assets, rec: hooked.append([cam.name, dest])
meta["impact"] = {"x": 1}
run("impact")
R["hooked"] = hooked
del meta["impact"]
del g["add_impact_tracks"]
# A rebuild that fails gives the saved sequence back; one that cannot even start touches nothing.
before, kept = dump(store[LS]), store[LS]
fail["spawn"] = "*"
run("all_fail")
R["all_fail"]["same"] = R["all_fail"]["seq"] == before
fail["spawn"] = None
kept = store[LS]
fail["nospawn"] = True
run("no_spawn")
R["no_spawn"]["same"] = R["no_spawn"]["seq"] == before and store[LS] is kept
fail["nospawn"] = False
fail["spawn"] = "CineCameraActor"
run("no_camera")
fail["spawn"] = None
fail["undo"] = 2  # inside somebody else's transaction
run("nested")
fail["undo"] = 0
# Another asset has the name: nothing is created or imported over it.
table = store[D + "/CT_Test_Markers"]
put(D + "/CT_Test_Markers", Mat())
run("ct_clash")
R["ct_clash"]["table"] = type(store[D + "/CT_Test_Markers"]).__name__
put(D + "/CT_Test_Markers", table).path = D + "/Moved/CT_Test_Markers"  # a redirector: loading gives the moved asset
run("ct_moved")
put(D + "/CT_Test_Markers", table)
sequence = store[LS]
put(LS, Mat())
run("ls_clash")
put(LS, sequence)
put(D + "/M_Clash", Mat())
put(D + "/T_Clash", Mat())
R["clash"] = {}
n = len(calls["saved"])
for what, call in (("material", lambda: g["create_effect_material"]({"name": "M_Clash", "blend_mode": 1, "shading_model": 1}, D, {})),
                   ("flipbook_material", lambda: g["create_flipbook_material"](Generic(), D, {"name": "T_Clash"})),
                   ("texture", lambda: g["import_texture"]("/nowhere/T_Clash.png", D, {"name": "T_Clash"}, "texture"))):
    try:
        call(); R["clash"][what] = ""
    except Exception as x:
        R["clash"][what] = str(x)
R["clash"]["saved"] = calls["saved"][n:]
R["clash"]["kept"] = [type(store[D + "/" + k]).__name__ for k in ("M_Clash", "T_Clash")]
for k in ("M_Clash", "T_Clash"): del store[D + "/" + k]
# What an earlier import left behind is listed, never changed.
for k in ("MPC_Test", "PP_Test", "CS_Test"): put(D + "/" + k, Generic())
def leftovers(m):
    rec, n, e = {"path": "FX_Test.json"}, len(logs), sorted(store)
    g["import_effect"](m, D, assets_of(), rec)
    return {"record": rec, "logged": [l for l in logs[n:] if "left over" in l], "assets": sorted(store) == e}
off = dict(meta, materials=[]); del off["timeline"]
snapshot = dump(store[LS])
R["left_off"] = leftovers(off)
R["left_off"]["same"] = dump(store[LS]) == snapshot
R["left_sequence"] = leftovers(dict(meta, materials=[]))
R["left_impact"] = leftovers(dict(meta, materials=[], impact={"material_plan": {}, "camera_shake": {"name": "CS_Test"}}))
R["left_stop"] = leftovers(dict(meta, materials=[], impact={"events": [{"name": "hit", "frame": 8, "hit_stop": {"delay_seconds": 0.033, "hold_seconds": 0.133, "speed": 0}}],
                                                             "flashes_per_second": 0, "gameplay_steps": ["Hit stop 'hit': ..."]}))
for k in ("MPC_Test", "PP_Test", "CS_Test"): del store[D + "/" + k]
# A play session: nothing is imported.
fail["pie"] = True
n, i, res = len(calls["create"]), len(calls["imported"]), g["new_result"]("running")
try:
    g["run_import"](res); R["pie"] = {"raised": ""}
except Exception as x:
    R["pie"] = {"raised": str(x)}
R["pie"].update({"created": calls["create"][n:], "imported": calls["imported"][i:], "files": res["files"]})
fail["pie"] = False
# The whole sequence fails inside an import: a warning, not a failure.
store.clear(); disk.clear(); fail["factory"] = True
rec = {"path": "FX_Test.json"}
m2 = dict(meta); m2["materials"] = []
g["import_effect"](m2, D, assets_of(), rec)
R["broken"] = {"record": rec, "warned": any("LS_Test was not finished" in l for l in logs)}
json.dump(R, open(out_path, "w"))
)PY";

static json runSequenceStub(const Exported& x) {
    const fs::path dir = x.dir, script = dir / "import_to_unreal.py", meta = dir / "meta.json", driver = dir / "driver.py", out = dir / "out.json";
    REQUIRE(fs::exists(script));
    std::ofstream(meta) << x.meta.dump();
    std::ofstream(driver) << kSequenceStub;
    const std::string cmd = "python3 -I \"" + driver.string() + "\" \"" + script.string() + "\" \"" + meta.string() + "\" \"" + out.string() + "\"";
    REQUIRE(std::system(("python3 -I -m py_compile \"" + script.string() + "\"").c_str()) == 0);
    REQUIRE(std::system(cmd.c_str()) == 0);
    return json::parse(readText(out));
}
static void buildScriptEffect(Effect& e) {
    e.layer("fx.sprite", {{"start_frame", 4}, {"duration", 10}, {"position", json::array({{{"expr", "0.1 * $F"}}, 1, 0})}}, "flash");
    e.layer("fx.decal", {{"start_frame", 5}, {"duration", 30}}, "scorch");
    e.layer("fx.light", {{"duration", 12}}, "lamp");
    Node& blink = e.t.add("fx.sprite", {{"start_frame", 2}, {"duration", 3}}, "blink");
    Node& loop = e.t.add("fx.timeshift", {{"mode", "loop"}, {"range_start", 0}, {"range_end", 14}}, "again");
    e.t.link(blink, loop);
    e.t.link(loop, *e.merge);
    Node& line = e.t.add("geo.line", {}, "line");
    e.t.link(line, e.layer("fx.particles", {}, "dust"));
    e.layer("fx.marker", {{"frame", 12}, {"name", "boom \"1\""}, {"comment", "damage"}}, "m");
    e.layer("fx.marker", {{"frame", 70}}, "late");
}

TEST_CASE("REQ-TL-021: create_level_sequence builds LS_<name> and rebuilds it in place") {
    Effect e;
    buildScriptEffect(e);
    const Exported x = exportEffect(e, "script");
    if (!havePython()) {
        MESSAGE("python3 not found: skipping the stub run");
        return;
    }
    const json r = runSequenceStub(x);
    const json &a = r["first"], &s = a["seq"];
    CHECK(a["created"] == json::array({"LS_Test"}));
    CHECK(a["record"]["sequence"]["status"] == "created");
    CHECK(a["record"]["sequence"]["asset"] == "/Game/Test/LS_Test");
    CHECK(s["set"] == json{{"tick", {24000, 1}}, {"rate", {30, 1}}, {"start", 0}, {"end", 41}});
    CHECK(s["marks"] == json::array({json::array({"boom \"1\"", 9600})})); // 12 x 800 ticks; the one outside is only noted
    CHECK(s["cut"] == "PreviewCamera");
    CHECK(s["folders"]["Layers"] == json::array({"blink", "flash", "scorch"}));
    const json& B = s["bindings"];
    CHECK(B.size() == 2 * 6); // camera, 3 layers, lamp, the stage's sun, each with its component; no stray binding
    const auto track = [](const json& list, const std::string& type) -> const json& {
        for (const json& t : list)
            if (t["type"] == type) return t["sections"][0];
        FAIL("no track " << type);
        return list;
    };
    CHECK(track(B["flash"], "MovieSceneSpawnTrack")["range"] == json::array({4, 15}));
    // The keys of the json, in ticks: X moves from 40 to 140 cm, EffectTime is linear.
    const json& tf = track(B["flash"], "MovieScene3DTransformTrack");
    CHECK(tf["range"] == json::array({4, 15}));
    CHECK(tf["channels"][0][1][0][0] == 4 * 800);
    CHECK(tf["channels"][0][1][0][1].get<double>() == doctest::Approx(40));
    CHECK(tf["channels"][0][1].back()[0] == 14 * 800);
    CHECK(tf["channels"][0][1].back()[1].get<double>() == doctest::Approx(140));
    const json& inst = named(x.tl["layers"], "flash")["actor"]["instances"][0];
    CHECK(tf["channels"][3][1][0][1] == inst["rotation"]["values"][0][2]); // channel order X = roll, Y = pitch, Z = yaw
    CHECK(tf["channels"][4][1][0][1] == inst["rotation"]["values"][0][0]);
    CHECK(tf["channels"][5][1][0][1] == inst["rotation"]["values"][0][1]);
    const json& et = named(x.tl["layers"], "flash")["actor"]["scalars"]["EffectTime"];
    const json& keys = track(B["flash/component"], "MovieSceneComponentMaterialTrack")["params"]["EffectTime"];
    REQUIRE(keys.size() == et["frames"].size());
    for (size_t i = 0; i < keys.size(); ++i) {
        CHECK(keys[i][0].get<double>() == et["frames"][i].get<double>() * 800);
        CHECK(keys[i][1].get<double>() == doctest::Approx(et["values"][i].get<double>()));
    }
    // Several spans: one spawn section over all of them, keyed on and off.
    const json& bl = track(B["blink"], "MovieSceneSpawnTrack");
    CHECK(bl["range"] == json::array({2, 36}));
    CHECK(bl["channels"][0][1] == json::array({json::array({1600, true}), json::array({4800, false}), json::array({13600, true}), json::array({16800, false}), json::array({25600, true})}));
    const std::string sun = s["folders"]["Preview environment"][0];
    CHECK(track(B[sun], "MovieSceneSpawnTrack")["active"] == false);
    CHECK(track(B["lamp"], "MovieSceneSpawnTrack")["active"] == true);
    // What is not shown, with the reason.
    REQUIRE(a["record"]["sequence_skipped"].size() == 1);
    CHECK(a["record"]["sequence_skipped"][0]["layer"] == "dust");
    CHECK(contains(a["record"]["sequence_skipped"][0]["reason"].get<std::string>(), "Niagara"));
    bool late = false;
    for (const json& n : a["record"]["sequence_notes"]) late = late || contains(n.get<std::string>(), "marker late");
    CHECK(late);
    CHECK(a["spawned"] == a["destroyed"]);
    // Again: the same asset, nothing created, nothing doubled.
    const json& b = r["second"];
    CHECK(b["created"].empty());
    CHECK(b["record"]["sequence"]["status"] == "updated");
    CHECK(b["seq"] == s);
    // With NS_<name> the layer actors are switched off; the decal and the lights stay.
    const json& n = r["niagara"]["seq"];
    CHECK(n["folders"]["Niagara"] == json::array({"NS_Test"}));
    CHECK(track(n["bindings"]["flash"], "MovieSceneSpawnTrack")["active"] == false);
    CHECK(track(n["bindings"]["scorch"], "MovieSceneSpawnTrack")["active"] == true);
    CHECK(track(n["bindings"]["lamp"], "MovieSceneSpawnTrack")["active"] == true);
    CHECK(track(n["bindings"]["NS_Test/component"], "MovieSceneNiagaraSystemTrack")["range"] == json::array({0, 41}));
    // fx.impact adds its own tracks to the same sequence.
    CHECK(r["hooked"] == json::array({json::array({"PreviewCamera", "/Game/Test"})}));
}

TEST_CASE("REQ-TL-022: a failing layer or sequence never fails the import") {
    Effect e;
    buildScriptEffect(e);
    const Exported x = exportEffect(e, "script_fail");
    if (!havePython()) {
        MESSAGE("python3 not found: skipping the stub run");
        return;
    }
    const json r = runSequenceStub(x);
    const json& one = r["one_fails"]["record"];
    CHECK(one["sequence"]["status"] == "updated");
    bool decal = false;
    for (const json& k : one["sequence_skipped"]) decal = decal || (k["layer"] == "scorch" && contains(k["reason"].get<std::string>(), "no spawnable for DecalActor"));
    CHECK(decal);
    CHECK(r["one_fails"]["spawned"] == r["one_fails"]["destroyed"]); // the temporary actor is gone even then
    CHECK(r["one_fails"]["seq"]["bindings"].contains("flash"));
    const json& all = r["broken"];
    CHECK(all["record"]["sequence"]["status"] == "failed");
    CHECK(contains(all["record"]["sequence"]["message"].get<std::string>(), "the factory failed"));
    CHECK(all["warned"] == true);
}

TEST_CASE("REQ-TL-023: a failed rebuild leaves the saved sequence, and the undo history stays clean") {
    Effect e;
    buildScriptEffect(e);
    const Exported x = exportEffect(e, "script_safe");
    if (!havePython()) {
        MESSAGE("python3 not found: skipping the stub run");
        return;
    }
    const json r = runSequenceStub(x);
    const auto text = [](const json& j) { return j.get<std::string>(); };
    // The temporary actors are inside one transaction that is cancelled: no "Add Actor" / "Delete Actors" entries stay.
    CHECK(r["first"]["events"] == json::array({"begin", "cancel 0"}));
    CHECK(r["nested"]["events"] == json::array({"begin", "end"})); // somebody else's transaction is not cancelled
    // Nothing can be bound: the transaction is closed, then the saved sequence is read back.
    const json& all = r["all_fail"];
    CHECK(contains(text(all["raised"]), "no actor could be added"));
    CHECK(contains(text(all["raised"]), "read back from disk"));
    CHECK(all["events"] == json::array({"begin", "cancel 0", "reload /Game/Test/LS_Test"}));
    CHECK(all["record"]["sequence"]["status"] == "failed");
    CHECK(all["record"]["sequence"].value("restored", false));
    CHECK(all["same"] == true);
    CHECK(all["saved"].empty());
    // The editor cannot place actors at all: found out before the sequence is emptied.
    const json& none = r["no_spawn"];
    CHECK(contains(text(none["raised"]), "could not spawn a temporary StaticMeshActor"));
    CHECK(none["same"] == true);
    CHECK(none["events"].empty());
    CHECK(none["saved"].empty());
    // The camera alone fails: it is skipped like a layer and the rest is built.
    const json& cam = r["no_camera"];
    CHECK(cam["raised"] == "");
    CHECK(cam["record"]["sequence"]["status"] == "updated");
    CHECK(cam["seq"]["cut"].is_null());
    CHECK(cam["seq"]["bindings"].contains("flash"));
    bool skipped = false;
    for (const json& k : cam["record"]["sequence_skipped"]) skipped = skipped || (k["layer"] == "PreviewCamera" && contains(text(k["reason"]), "no spawnable for CineCameraActor"));
    CHECK(skipped);
    for (const json& s : cam["record"]["sequence_steps"]) CHECK_FALSE(contains(text(s), "Camera Cuts")); // the steps name what the sequence has
    // With the camera: how to keep the game camera and how to play the effect somewhere else.
    std::string steps;
    for (const json& s : r["first"]["record"]["sequence_steps"]) steps += text(s) + "\n";
    for (const char* w : {"Disable Camera Cuts", "Override Instance Data", "Transform Origin", "camera cut's camera icon"}) CHECK_MESSAGE(contains(steps, w), w);
}

TEST_CASE("REQ-TL-024: nothing is created or imported over another asset, or during a play session") {
    Effect e;
    buildScriptEffect(e);
    const Exported x = exportEffect(e, "script_clash");
    if (!havePython()) {
        MESSAGE("python3 not found: skipping the stub run");
        return;
    }
    const json r = runSequenceStub(x); // the stub ends the process where the editor would stop or ask
    const auto text = [](const json& j) { return j.get<std::string>(); };
    const auto noted = [&](const json& run, const std::string& what) {
        for (const json& n : run["record"]["sequence_notes"])
            if (contains(text(n), what)) return true;
        return false;
    };
    // The marker table: imported into a free name or over a Curve Table only.
    CHECK(r["first"]["imported"] == json::array({"CT_Test_Markers"}));
    CHECK(r["first"]["record"]["sequence"]["marker_table"] == "/Game/Test/CT_Test_Markers");
    CHECK(r["second"]["imported"] == json::array({"CT_Test_Markers"}));
    const json& ct = r["ct_clash"];
    CHECK(ct["imported"].empty());
    CHECK(ct["table"] == "Mat");
    CHECK(ct["record"]["sequence"]["status"] == "updated");
    CHECK_FALSE(ct["record"]["sequence"].contains("marker_table"));
    CHECK(noted(ct, "CT_Test_Markers exists but is a Mat, not a CurveTable"));
    for (const json& s : ct["record"]["sequence_steps"]) CHECK_FALSE(contains(text(s), "Evaluate Curve Table Row"));
    CHECK(r["ct_moved"]["imported"].empty());
    CHECK(noted(r["ct_moved"], "is a redirector to /Game/Test/Moved/CT_Test_Markers"));
    // The sequence, the materials and a texture.
    const json& ls = r["ls_clash"];
    CHECK(contains(text(ls["raised"]), "LS_Test exists but is a Mat, not a LevelSequence"));
    CHECK(ls["seq"] == "Mat");
    CHECK(ls["created"].empty());
    CHECK(ls["events"].empty());
    for (const char* what : {"material", "flipbook_material", "texture"}) CHECK_MESSAGE(contains(text(r["clash"][what]), "exists but is a Mat, not a "), what);
    CHECK(r["clash"]["saved"].empty());
    CHECK(r["clash"]["kept"] == json::array({"Mat", "Mat"}));
    // During Play In Editor the asset functions answer "no such asset": the script stops before it imports anything.
    CHECK(contains(text(r["pie"]["raised"]), "Play In Editor session is running"));
    CHECK(r["pie"]["created"].empty());
    CHECK(r["pie"]["imported"].empty());
    CHECK(r["pie"]["files"].empty());
}

TEST_CASE("REQ-TL-025: assets left by an earlier import are listed and not changed") {
    Effect e;
    buildScriptEffect(e);
    const Exported x = exportEffect(e, "script_left");
    if (!havePython()) {
        MESSAGE("python3 not found: skipping the stub run");
        return;
    }
    const json r = runSequenceStub(x);
    const auto assets = [](const json& run) {
        std::vector<std::string> a;
        for (const json& l : run["record"]["leftovers"]) {
            a.push_back(l["asset"].get<std::string>());
            CHECK_FALSE(l["reason"].get<std::string>().empty());
        }
        return a;
    };
    using List = std::vector<std::string>;
    // timeline off after sequence: LS_ and CT_ are stale, and so is everything of a removed fx.impact.
    const json& off = r["left_off"];
    CHECK(assets(off) == List{"/Game/Test/LS_Test", "/Game/Test/CT_Test_Markers", "/Game/Test/MPC_Test", "/Game/Test/PP_Test", "/Game/Test/CS_Test"});
    CHECK(off["logged"].size() == 5);
    CHECK(off["same"] == true);   // LS_ itself is as it was
    CHECK(off["assets"] == true); // nothing deleted, nothing created
    CHECK_FALSE(off["record"].contains("sequence"));
    // With the timeline but without an impact only the impact's assets are left over; with both, nothing.
    CHECK(assets(r["left_sequence"]) == List{"/Game/Test/MPC_Test", "/Game/Test/PP_Test", "/Game/Test/CS_Test"});
    CHECK(r["left_sequence"]["assets"] == true);
    CHECK(assets(r["left_impact"]).empty());
    CHECK(r["left_impact"]["logged"].empty());
    // A hit stop alone: the impact block has events and gameplay_steps but no assets, no samples and no collection.
    const json& stop = r["left_stop"];
    CHECK(assets(stop) == List{"/Game/Test/MPC_Test", "/Game/Test/PP_Test", "/Game/Test/CS_Test"});
    CHECK(stop["record"]["sequence"]["status"] == "updated");
    CHECK_FALSE(stop["record"].contains("impact"));
    for (const json& s : stop["record"]["sequence_steps"]) CHECK_FALSE(contains(s.get<std::string>(), "MPC_"));
}

TEST_CASE("REQ-TL-013: a marker named None gets a curve table row that can be found") {
    Effect e;
    e.layer("fx.sprite", {{"duration", 6}}, "flash");
    e.layer("fx.marker", {{"frame", 15}, {"name", "None"}}, "m1");
    e.layer("fx.marker", {{"frame", 30}, {"name", "none"}}, "m2");
    const Exported x = exportEffect(e, "csv_null_name");
    CHECK(x.tl["markers"][0]["name"] == "None"); // the mark on the sequence keeps its name
    CHECK(x.tl["markers"][0]["table_row"] == "None_marker");
    CHECK(x.tl["markers"][1]["table_row"] == "none_marker_2"); // rows are compared without case
    CHECK(readText(fs::path(x.dir) / "FX_Test_Markers.csv") == "Name,0\nNone_marker,0.5\nnone_marker_2,1\n");
}

TEST_CASE("REQ-TL-021: a marker name with a line break keeps its colour and comment") {
    Effect e;
    e.layer("fx.sprite", {{"start_frame", 2}, {"duration", 20}}, "flash");
    e.layer("fx.marker", {{"frame", 8}, {"name", "two\nlines"}, {"comment", "a\r\nb"}}, "m1");
    e.layer("fx.marker", {{"frame", 12}, {"name", "plain"}}, "m2");
    const Exported x = exportEffect(e, "script_break");
    if (!havePython()) {
        MESSAGE("python3 not found: skipping the stub run");
        return;
    }
    const json r = runSequenceStub(x);
    CHECK(r["first"]["seq"]["marks"] == json::array({json::array({"two\nlines", 6400}), json::array({"plain", 9600})}));
    CHECK(r["first"]["styled"] == json::array({true, true})); // set from the text form, which carries the colour and the comment
    CHECK(x.tl["markers"][0]["table_row"] == "two_lines");
}

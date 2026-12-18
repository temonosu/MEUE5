// fx.decal and the decal export (docs/spec/24-decals.md §3.4, §5): REQ-DECAL-010, 030..033.
#include "test_util.h"
#include "core/image_io.h"
#include "core/scene.h"
#include "export/export.h"
#include "render/render.h"

#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>

using namespace vfxtest;
namespace fs = std::filesystem;

namespace {

ScenePtr decalScene(TestGraph& t, const Node& n, double frame = 0) {
    DataPtr d = t.eval.cook(n.id, 0, frame);
    REQUIRE(d->type() == DataType::Scene);
    return std::static_pointer_cast<const Scene>(d);
}

json rampConst(float v) { return {{"interp", "linear"}, {"keys", json::array({{{"pos", 0.0}, {"value", v}}, {{"pos", 1.0}, {"value", v}}})}}; }

void checkVec(Vec3 got, Vec3 want, float eps = 1e-4f) {
    CAPTURE(got.x);
    CAPTURE(got.y);
    CAPTURE(got.z);
    CAPTURE(want.x);
    CAPTURE(want.y);
    CAPTURE(want.z);
    CHECK(length(got - want) <= eps);
}

} // namespace

TEST_CASE("REQ-DECAL-010: fx.decal layer") {
    TestGraph t;
    Node& d = t.add("fx.decal", {{"start_frame", 10}, {"duration", 60}, {"size", 2}, {"aspect", 0.5}, {"projection_depth", 0.4}}, "scorch");

    SUBCASE("empty outside the life, a decal item inside") {
        CHECK(decalScene(t, d, 5)->items.empty());
        CHECK(decalScene(t, d, 71)->items.empty());
        auto s = decalScene(t, d, 20);
        REQUIRE(s->items.size() == 1);
        const SceneItem& it = s->items[0];
        CHECK(it.kind == SceneItemKind::Decal);
        CHECK(it.layerType == "decal");
        CHECK(it.name == "scorch");
        CHECK(it.geometry == nullptr);
        CHECK(it.life == doctest::Approx(10.0 / 60.0));
        CHECK(std::string(sceneItemKindName(it.kind)) == "decal");
    }
    SUBCASE("footprint: size, aspect, rotation, normal") {
        auto s = decalScene(t, d, 20);
        const Mat4& M = s->items[0].transform;
        checkVec(M.transformPoint(Vec3(0.5f, 0, 0)), Vec3(1, 0, 0));
        checkVec(M.transformPoint(Vec3(0, 0, 0.5f)), Vec3(0, 0, 0.5f));
        checkVec(M.transformPoint(Vec3(0, 0.5f, 0)), Vec3(0, 0.2f, 0)); // depth along the normal
        t.set(d, "rotation", 90);
        t.set(d, "position", json::array({1, 2, 3}));
        const Mat4& R = decalScene(t, d, 20)->items[0].transform;
        // Same sense as a horizontal sprite: u = (cos, 0, -sin).
        checkVec(R.transformPoint(Vec3(0.5f, 0, 0)), Vec3(1, 2, 2));
        checkVec(R.transformPoint(Vec3(0, 0, 0.5f)), Vec3(1.5f, 2, 3));
        t.set(d, "rotation", 0);
        t.set(d, "position", json::array({0, 0, 0}));
        t.set(d, "normal", json::array({1, 0, 0})); // a wall facing +X: u along +Z, v along +Y
        const Mat4& W = decalScene(t, d, 20)->items[0].transform;
        checkVec(W.transformPoint(Vec3(0.5f, 0, 0)), Vec3(0, 0, 1));
        checkVec(W.transformPoint(Vec3(0, 0, 0.5f)), Vec3(0, 0.5f, 0));
        checkVec(W.transformPoint(Vec3(0, 0.5f, 0)), Vec3(0.2f, 0, 0));
        t.set(d, "normal", json::array({0, 0, 0})); // degenerate -> +Y
        const Mat4& Y = decalScene(t, d, 20)->items[0].transform;
        checkVec(Y.transformPoint(Vec3(0, 0.5f, 0)), Vec3(0, 0.2f, 0));
    }
    SUBCASE("size_over_life scales the footprint, not the depth") {
        t.set(d, "size_over_life", rampConst(0.5f));
        const Mat4& M = decalScene(t, d, 20)->items[0].transform;
        checkVec(M.transformPoint(Vec3(0.5f, 0, 0)), Vec3(0.5f, 0, 0));
        checkVec(M.transformPoint(Vec3(0, 0, 0.5f)), Vec3(0, 0, 0.25f));
        checkVec(M.transformPoint(Vec3(0, 0.5f, 0)), Vec3(0, 0.2f, 0));
    }
    SUBCASE("fade in / out in frames = min of both ramps (UE LifetimeAlpha)") {
        t.set(d, "fade_in", 10);
        t.set(d, "fade_out", 10);
        t.set(d, "tint", json::array({1, 1, 1, 0.8}));
        CHECK(decalScene(t, d, 10)->items[0].material.tint.w == doctest::Approx(0.0f));
        CHECK(decalScene(t, d, 15)->items[0].material.tint.w == doctest::Approx(0.4f));
        CHECK(decalScene(t, d, 40)->items[0].material.tint.w == doctest::Approx(0.8f));
        CHECK(decalScene(t, d, 65)->items[0].material.tint.w == doctest::Approx(0.4f));
        CHECK(decalScene(t, d, 70)->items[0].material.tint.w == doctest::Approx(0.0f));
        const SceneDecal& sd = decalScene(t, d, 40)->items[0].decal;
        CHECK(sd.fadeIn == 10.0f);
        CHECK(sd.fadeOut == 10.0f);
    }
    SUBCASE("glow, colour and decal terms") {
        t.set(d, "glow", 4);
        t.set(d, "glow_over_life", rampConst(0.5f));
        t.set(d, "glow_color", json::array({1, 0.5, 0.25, 1}));
        t.set(d, "affect_color", false);
        t.set(d, "normal_strength", 2);
        t.set(d, "roughness", 0.7);
        t.set(d, "sort_priority", 3);
        auto s = decalScene(t, d, 20);
        const SceneItem& it = s->items[0];
        CHECK(it.material.emissive == doctest::Approx(2.0f));
        checkVec(it.material.emissionColor, Vec3(1, 0.5f, 0.25f));
        CHECK_FALSE(it.decal.affectColor);
        CHECK(it.decal.normalStrength == 2.0f);
        CHECK(it.decal.roughness == doctest::Approx(0.7f));
        CHECK(it.sortPriority == 3);
    }
    SUBCASE("erosion: dissolve and grow, sources recorded") {
        Node& tex = t.add("img.noise", {{"width", 16}, {"height", 16}}, "scorch_tex");
        Node& nrm = t.add("img.noise", {{"width", 16}, {"height", 16}}, "scorch_nrm");
        Node& ero = t.add("img.noise", {{"width", 16}, {"height", 16}}, "crack_growth");
        t.link(tex, "image", d, "texture");
        t.link(nrm, "image", d, "normal");
        t.link(ero, "image", d, "erosion");
        t.set(d, "erosion_over_life", rampConst(0.3f));
        auto s = decalScene(t, d, 20);
        const SceneItem& it = s->items[0];
        CHECK(it.material.erosionThreshold == doctest::Approx(0.3f));
        CHECK_FALSE(it.decal.grow);
        CHECK(it.material.texture != nullptr);
        CHECK(it.decal.normal != nullptr);
        CHECK(it.decal.emissive == nullptr);
        CHECK(it.material.sources.texture == "scorch_tex");
        CHECK(it.material.sources.decalNormal == "scorch_nrm");
        CHECK(it.material.sources.decalEmissive.empty());
        CHECK(it.material.sources.erosion == "crack_growth");
        t.set(d, "erosion_mode", "grow");
        auto g = decalScene(t, d, 20);
        CHECK(g->items[0].material.erosionThreshold == doctest::Approx(0.7f));
        CHECK(g->items[0].decal.grow);
    }
    SUBCASE("works through fx.transform and fx.merge") {
        Node& xf = t.add("fx.transform", {{"translate", json::array({0, 0, 5})}});
        t.link(d, xf);
        auto s = decalScene(t, xf, 20);
        REQUIRE(s->items.size() == 1);
        checkVec(s->items[0].transform.transformPoint(Vec3(0)), Vec3(0, 0, 5));
        const BBox b = sceneRenderBounds(*s);
        REQUIRE(b.valid());
        checkVec(b.min, Vec3(-1, 0, 4.5f));
        checkVec(b.max, Vec3(1, 0, 5.5f));
    }
}

// ------------------------------------------------------------------ export (REQ-DECAL-030..033)
namespace {

std::string freshDir(const std::string& name) {
    const fs::path p = fs::temp_directory_path() / "vfxtool_decal_tests" / name;
    fs::remove_all(p);
    fs::create_directories(p);
    return p.string();
}

std::string readText(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

bool havePython() { return std::system("python3 --version > /dev/null 2>&1") == 0; }

struct DecalExport {
    std::string dir;
    json fx, manifest, meta;
};

// Graph: scorch texture + normal map (out.texture each), an fx.decal and an fx.sprite into out.effect.
DecalExport exportDecal(const std::string& name, bool withDecal, const std::string& target = "particles", float rotation = 30,
                        float sizeStart = 0.5f) {
    TestGraph t;
    Node& tex = t.add("img.scorch", {{"width", 32}, {"height", 32}}, "scorch_tex");
    Node& texOut = t.add("out.texture", {{"name", "Scorch"}, {"address", "clamp"}}, "scorch_out");
    t.link(tex, "soot", texOut, "image");
    Node& nrm = t.add("img.noise", {{"width", 16}, {"height", 16}}, "scorch_nrm");
    Node& nrmOut = t.add("out.texture", {{"name", "ScorchN"}, {"role", "normal"}, {"srgb", false}, {"compression", "normalmap"}}, "nrm_out");
    t.link(nrm, nrmOut, 0);
    Node& ero = t.add("img.noise", {{"width", 16}, {"height", 16}}, "ero_tex");
    Node& eroOut = t.add("out.texture", {{"name", "Ero"}, {"role", "mask"}, {"srgb", false}}, "ero_out");
    t.link(ero, eroOut, 0);
    Node& decal = t.add("fx.decal", {{"start_frame", 2}, {"duration", 20}, {"size", 2}, {"aspect", 0.5}, {"projection_depth", 0.4},
                                     {"rotation", rotation}, {"position", json::array({1, 0, -2})}, {"fade_in", 3}, {"fade_out", 6},
                                     {"glow", 2}, {"glow_color", json::array({1, 0.5, 0.25, 1})}, {"sort_priority", 4}, {"roughness", 0.8},
                                     {"normal_strength", 1.5}, {"erosion_mode", "grow"},
                                     {"erosion_over_life", {{"interp", "linear"}, {"keys", json::array({{{"pos", 0}, {"value", 0}}, {{"pos", 1}, {"value", 1}}})}}},
                                     {"edge_width", 0.1}, {"edge_color", json::array({3, 1, 0, 1})},
                                     {"size_over_life", {{"interp", "linear"}, {"keys", json::array({{{"pos", 0}, {"value", sizeStart}}, {{"pos", 1}, {"value", 1}}})}}}},
                           "scorch");
    t.link(tex, "soot", decal, "texture");
    t.link(nrm, "image", decal, "normal");
    t.link(ero, "image", decal, "erosion");
    Node& flash = t.add("fx.sprite", {{"duration", 6}}, "flash");
    Node& merge = t.add("fx.merge", {}, "all");
    t.link(flash, merge, 0);
    if (withDecal) t.link(decal, merge, 0);
    Node& out = t.add("out.effect", {{"name", "Impact"}, {"end_frame", 24}, {"material_target", target}}, "fx_out");
    t.link(merge, out, 0);
    DecalExport x;
    x.dir = freshDir(name);
    ExportSink sink;
    sink.directory = x.dir;
    for (Node* n : {&texOut, &nrmOut, &eroOut, &out}) t.eval.runExport(n->id, 0, sink);
    for (const ExportedFile& f : sink.files)
        if (f.kind == "effect") x.fx = json::parse(readText(f.path));
    x.manifest = writeExportPackage(x.dir, t.graph.settings, sink.files);
    for (const json& e : x.manifest["files"])
        if (e["kind"] == "effect") x.meta = e["meta"];
    REQUIRE(x.fx.is_object());
    REQUIRE(x.meta.is_object());
    return x;
}

const json& layerNamed(const json& fx, const std::string& name) {
    for (const json& L : fx["layers"])
        if (L["name"] == name) return L;
    FAIL("no layer " << name);
    return fx;
}
const json& planFor(const json& meta, const std::string& layer) {
    for (const json& P : meta["materials"])
        if (P["layer"] == layer) return P;
    FAIL("no plan for " << layer);
    return meta;
}
std::set<std::string> planClasses(const json& plan) {
    std::set<std::string> s;
    for (const json& n : plan["nodes"]) s.insert(n["class"].get<std::string>());
    return s;
}
bool planOutput(const json& plan, const char* prop) {
    for (const json& o : plan["outputs"])
        if (o["property"] == prop) return true;
    return false;
}
bool planFeature(const json& plan, const char* f) {
    for (const json& v : plan["features"])
        if (v == f) return true;
    return false;
}

// FRotationMatrix(pitch, yaw, roll) rows (UnrealMath / RotationTranslationMatrix.h).
void ueAxes(double P, double Y, double R, Vec3& X, Vec3& Yax, Vec3& Z) {
    const double d = 3.14159265358979323846 / 180.0;
    const double sp = std::sin(P * d), cp = std::cos(P * d), sy = std::sin(Y * d), cy = std::cos(Y * d), sr = std::sin(R * d), cr = std::cos(R * d);
    X = Vec3((float)(cp * cy), (float)(cp * sy), (float)sp);
    Yax = Vec3((float)(sr * sp * cy - cr * sy), (float)(sr * sp * sy + cr * cy), (float)(-sr * cp));
    Z = Vec3((float)(-(cr * sp * cy + sr * sy)), (float)(cy * sr - cr * sp * sy), (float)(cr * cp));
}

bool contains(const std::string& s, const char* what) { return s.find(what) != std::string::npos; }

} // namespace

TEST_CASE("REQ-DECAL-030: out.effect decal layer") {
    const DecalExport x = exportDecal("decal_fx", true);
    const json& L = layerNamed(x.fx, "scorch");
    CHECK(L["type"] == "decal");
    CHECK(L["kind"] == "decal");
    CHECK(L["first_frame"] == 2);
    CHECK(L["last_frame"] == 22);
    REQUIRE(L.contains("decal"));
    const json& d = L["decal"];
    for (const char* k : {"position_ue_cm", "rotation_ue", "decal_size_half_cm", "niagara_decal_size_cm", "sort_order", "fade_in_s", "fade_out_s",
                          "affect_color", "normal_strength", "roughness", "glow_color", "erosion_mode"})
        CHECK_MESSAGE(d.contains(k), k);
    CHECK(d["position_ue_cm"] == json::array({100.0, -200.0, 0.0}));
    // Largest footprint: size 2 (size_over_life ends at 1), aspect 0.5, depth 0.4 -> half (20, 50, 100) cm.
    CHECK(d["decal_size_half_cm"] == json::array({20.0, 50.0, 100.0}));
    CHECK(d["niagara_decal_size_cm"] == json::array({40.0, 100.0, 200.0}));
    CHECK(d["sort_order"] == 4);
    CHECK(d["fade_in_s"].get<double>() == doctest::Approx(3.0 / 30.0).epsilon(1e-3));
    CHECK(d["fade_out_s"].get<double>() == doctest::Approx(6.0 / 30.0).epsilon(1e-3));
    CHECK(d["erosion_mode"] == "grow");
    CHECK(d["roughness"].get<double>() == doctest::Approx(0.8));
    // The rotator rebuilds the decal's axes: UE X = S(D), Y = S(V), Z = S(U) with S(v) = (x, z, y).
    const double th = 30.0 * 3.14159265358979323846 / 180.0;
    const Vec3 U((float)std::cos(th), 0, (float)-std::sin(th)), V((float)std::sin(th), 0, (float)std::cos(th)), D(0, -1, 0);
    auto S = [](Vec3 v) { return Vec3(v.x, v.z, v.y); };
    Vec3 X, Y, Z;
    ueAxes(d["rotation_ue"]["pitch"].get<double>(), d["rotation_ue"]["yaw"].get<double>(), d["rotation_ue"]["roll"].get<double>(), X, Y, Z);
    CHECK(length(X - S(D)) < 1e-4f);
    CHECK(length(Y - S(V)) < 1e-4f);
    CHECK(length(Z - S(U)) < 1e-4f);
    {
        const DecalExport z = exportDecal("decal_fx_rot0", true, "particles", 0);
        const json& r = layerNamed(z.fx, "scorch")["decal"]["rotation_ue"];
        CHECK(r["pitch"].get<double>() == doctest::Approx(-90.0));
        CHECK(r["yaw"].get<double>() == doctest::Approx(0.0));
        CHECK(r["roll"].get<double>() == doctest::Approx(0.0));
    }
    {
        // size_over_life(0) = 0 collapses the first sample's footprint axes; the rotator must not lose the rotation.
        const DecalExport z = exportDecal("decal_fx_ramp0", true, "particles", 30, 0.0f);
        const json& r0 = layerNamed(z.fx, "scorch")["decal"]["rotation_ue"];
        for (const char* k : {"pitch", "yaw", "roll"}) CHECK_MESSAGE(r0[k].get<double>() == doctest::Approx(d["rotation_ue"][k].get<double>()), k);
        CHECK(layerNamed(z.fx, "scorch")["decal"]["decal_size_half_cm"] == d["decal_size_half_cm"]);
    }
    // Textures, including the normal map by its out.texture.
    CHECK(L["textures"]["color"]["asset"] == "T_Scorch");
    CHECK(L["textures"]["normal"]["asset"] == "T_ScorchN");
    CHECK(L["textures"]["normal"]["role"] == "normal");
    CHECK(L["textures"]["erosion"]["asset"] == "T_Ero");
    CHECK_FALSE(L["textures"].contains("emissive"));
    // Curves texture even with material_target particles: row 0 = tint / opacity, row 1 = (threshold, glow, scale, 1).
    REQUIRE(L.contains("standalone"));
    CHECK(L["standalone"]["rows"][0] == "tint RGB, opacity");
    CHECK(L["standalone"]["scale"] == true);
    const std::string asset = L["standalone"]["curves"]["asset"].get<std::string>();
    CHECK(asset == "T_FX_Impact_scorch_Curves");
    auto curves = loadImageFile((fs::path(x.dir) / (asset + ".exr")).string(), false);
    REQUIRE(curves);
    REQUIRE(curves->width == 21);
    CHECK(curves->at(0, 0).w == doctest::Approx(0.0f).epsilon(0.01));   // fade in from 0
    CHECK(curves->at(10, 0).w == doctest::Approx(1.0f).epsilon(0.01));  // middle of the life
    CHECK(curves->at(20, 0).w == doctest::Approx(0.0f).epsilon(0.01));  // faded out
    CHECK(curves->at(10, 1).x == doctest::Approx(0.5f).epsilon(0.01));  // grow: 1 - ramp(0.5)
    CHECK(curves->at(10, 1).y == doctest::Approx(2.0f).epsilon(0.01));  // glow
    CHECK(curves->at(0, 1).z == doctest::Approx(0.5f).epsilon(0.01));   // footprint scale
    CHECK(curves->at(20, 1).z == doctest::Approx(1.0f).epsilon(0.01));
    // Non-decal layers are unchanged by a decal layer in the same effect.
    const DecalExport plain = exportDecal("decal_fx_plain", false);
    CHECK(layerNamed(plain.fx, "flash").dump() == layerNamed(x.fx, "flash").dump());
    CHECK(planFor(plain.meta, "flash").dump() == planFor(x.meta, "flash").dump());
}

TEST_CASE("REQ-DECAL-031: decal material plan") {
    const DecalExport x = exportDecal("decal_plan", true);
    const json& P = planFor(x.meta, "scorch");
    CHECK(P["name"] == "M_FX_Impact_scorch");
    CHECK(P["target"] == "decal");
    CHECK(P["material_props"]["material_domain"]["enum"] == "MaterialDomain");
    CHECK(P["material_props"]["material_domain"]["members"][0] == "MD_DEFERRED_DECAL");
    CHECK(P["blend_mode"]["members"][0] == "BLEND_TRANSLUCENT");
    CHECK(P["usage"].empty());
    for (const char* prop : {"MP_BASE_COLOR", "MP_NORMAL", "MP_ROUGHNESS", "MP_EMISSIVE_COLOR", "MP_OPACITY"}) CHECK_MESSAGE(planOutput(P, prop), prop);
    const std::set<std::string> cls = planClasses(P);
    for (const char* c : {"MaterialExpressionDecalLifetimeOpacity", "MaterialExpressionDecalColor", "MaterialExpressionTime"})
        CHECK_MESSAGE(cls.count(c), c);
    for (const std::string& c : cls) {
        CHECK_MESSAGE(c.find("MaterialExpressionParticle") == std::string::npos, c);
        CHECK_MESSAGE(c != "MaterialExpressionDynamicParameter", c);
    }
    bool curvesTex = false;
    for (const json& n : P["nodes"])
        if (n["props"].value("parameter_name", std::string()) == "CurvesTex") curvesTex = n["texture"]["asset"] == "T_FX_Impact_scorch_Curves";
    CHECK(curvesTex);
    for (const char* f : {"decal", "decal_color", "decal_normal", "decal_emissive", "erosion", "erosion_edge", "roughness", "scale_over_life"})
        CHECK_MESSAGE(planFeature(P, f), f);
    // Every link refers to existing nodes.
    std::set<std::string> ids;
    for (const json& n : P["nodes"]) ids.insert(n["id"].get<std::string>());
    for (const json& l : P["links"]) {
        CHECK(ids.count(l["from"].get<std::string>()));
        CHECK(ids.count(l["to"].get<std::string>()));
    }
    // Features follow the layer: no normal map, no glow, affect_color off.
    {
        TestGraph t;
        Node& d = t.add("fx.decal", {{"duration", 10}, {"affect_color", false}}, "mark");
        Node& out = t.add("out.effect", {{"name", "Mark"}, {"end_frame", 10}, {"material_target", "both"}}, "o");
        t.link(d, out, 0);
        const std::string dir = freshDir("decal_plan_min");
        ExportSink sink;
        sink.directory = dir;
        t.eval.runExport(out.id, 0, sink);
        const json m = writeExportPackage(dir, t.graph.settings, sink.files);
        json meta;
        for (const json& e : m["files"])
            if (e["kind"] == "effect") meta = e["meta"];
        REQUIRE(meta["materials"].size() == 1); // one decal material whatever the target
        const json& Q = meta["materials"][0];
        CHECK_FALSE(planOutput(Q, "MP_BASE_COLOR"));
        CHECK_FALSE(planOutput(Q, "MP_NORMAL"));
        CHECK_FALSE(planOutput(Q, "MP_ROUGHNESS"));
        CHECK_FALSE(planOutput(Q, "MP_EMISSIVE_COLOR"));
        CHECK(planOutput(Q, "MP_OPACITY"));
        CHECK(planFeature(Q, "soft_disc"));
    }
    // Decal checks only for effects with decals.
    auto anyHas = [](const json& a, const char* w) {
        for (const json& v : a)
            if (v.is_string() && contains(v.get<std::string>(), w)) return true;
        return false;
    };
    CHECK(anyHas(x.meta["editor_checks"], "Deferred Decal"));
    CHECK(anyHas(x.meta["editor_checks"], "Loop = 0"));
    const DecalExport plain = exportDecal("decal_plan_plain", false);
    CHECK_FALSE(anyHas(plain.meta["editor_checks"], "decal"));
    CHECK(plain.meta["materials"].size() == 1);
}

TEST_CASE("REQ-DECAL-032: import script builds the decal material and records the placement") {
    const DecalExport x = exportDecal("decal_script", true);
    const std::string py = buildUnrealImportScript(x.manifest);
    // The only actors it spawns are the temporary ones of the Level Sequence, destroyed at once (docs/spec/28-timeline.md §6):
    // the placement in a level stays with the user.
    CHECK_FALSE(contains(py, "SpawnActor"));
    size_t spawns = 0;
    for (size_t p = py.find("spawn_actor_from_"); p != std::string::npos; p = py.find("spawn_actor_from_", p + 1)) ++spawns;
    CHECK(spawns == 1);
    CHECK(contains(py, "self.actors.destroy_actor(actor)"));
    CHECK(contains(py, "decal_placements"));
    if (!havePython()) {
        MESSAGE("python3 not found: skipping the stub run");
        return;
    }
    const std::string script = (fs::path(x.dir) / "import_to_unreal.py").string();
    std::ofstream(script, std::ios::binary) << py;
    REQUIRE(std::system(("python3 -I -m py_compile \"" + script + "\"").c_str()) == 0);
    const std::string metaFile = (fs::path(x.dir) / "meta.json").string();
    std::ofstream(metaFile) << x.meta.dump();
    const std::string driver = (fs::path(x.dir) / "driver.py").string();
    std::ofstream(driver) << R"PY(
import sys, types, json
unreal = types.ModuleType("unreal")
class Meta(type):
    def __getattr__(cls, n):
        if n.startswith("__"): raise AttributeError(n)
        return cls.__name__ + "." + n
def anyclass(n): return Meta(n, (), {})
def module_getattr(n):
    if n.startswith("__"): raise AttributeError(n)
    return anyclass(n)
unreal.__getattr__ = module_getattr
created = []
class Obj:
    def __init__(self, cls=None): self.props = {}; self.cls = cls
    def set_editor_property(self, k, v): self.props[k] = v
    def get_name(self): return "M_FX_Impact_scorch"
mat = Obj()
class Lib:
    @staticmethod
    def delete_all_material_expressions(m): pass
    @staticmethod
    def create_material_expression(m, cls, x, y):
        created.append(cls.__name__)
        return Obj(cls)
    @staticmethod
    def connect_material_expressions(a, ao, b, bi): return True
    @staticmethod
    def connect_material_property(a, ao, p): return True
    @staticmethod
    def layout_material_expressions(m): pass
    @staticmethod
    def recompile_material(m): pass
class Tools:
    def create_asset(self, name, dest, cls, factory): return mat
class LinearColor:
    def __init__(self, *a): self.a = a
unreal.MaterialEditingLibrary = Lib
unreal.MaterialFactoryNew = lambda: None
unreal.Material = object
unreal.LinearColor = LinearColor
unreal.AssetToolsHelpers = types.SimpleNamespace(get_asset_tools=lambda: Tools())
unreal.EditorAssetLibrary = types.SimpleNamespace(does_asset_exist=lambda p: False, save_loaded_asset=lambda o, f: True)
unreal.log = unreal.log_warning = unreal.log_error = lambda m: None
sys.modules["unreal"] = unreal
g = {"__name__": "vfx_import", "__file__": sys.argv[1]}
exec(compile(open(sys.argv[1]).read(), sys.argv[1], "exec"), g)
meta = json.load(open(sys.argv[2]))
record = {}
g["import_effect"](meta, "/Game/Test", {}, record)
decal = [m for m in record["materials"] if m["layer"] == "scorch"][0]
print(json.dumps({"domain": str(mat.props.get("material_domain")), "created": created, "status": decal["status"],
                  "placements": record.get("decal_placements", [])}))
)PY";
    const std::string out = (fs::path(x.dir) / "out.json").string();
    REQUIRE(std::system(("python3 -I \"" + driver + "\" \"" + script + "\" \"" + metaFile + "\" > \"" + out + "\"").c_str()) == 0);
    const json r = json::parse(readText(out));
    CHECK(r["domain"] == "MaterialDomain.MD_DEFERRED_DECAL");
    CHECK(contains(r["status"].get<std::string>(), "created"));
    bool lifetime = false;
    for (const json& c : r["created"]) lifetime = lifetime || c == "MaterialExpressionDecalLifetimeOpacity";
    CHECK(lifetime);
    REQUIRE(r["placements"].size() == 1);
    CHECK(r["placements"][0]["layer"] == "scorch");
    CHECK(r["placements"][0]["material"] == "M_FX_Impact_scorch");
    CHECK(r["placements"][0]["decal"]["rotation_ue"].contains("pitch"));
}

TEST_CASE("REQ-DECAL-033: placement and Niagara steps") {
    const DecalExport x = exportDecal("decal_steps", true);
    std::string line;
    for (const json& s : x.fx["niagara_steps"])
        if (contains(s.get<std::string>(), "Decal 'scorch'")) line = s.get<std::string>();
    REQUIRE(!line.empty());
    for (const char* w : {"Decal Actor", "Decal Size", "Sort Order 4", "Decal Renderer", "CPU", "Particles.DecalSize", "Particles.DecalOrientation",
                          "EffectTime", "Engine.System.Age", "M_FX_Impact_scorch", "(20.0, 50.0, 100.0)", "(40.0, 100.0, 200.0)", "(100.0, -200.0, 0.0)"})
        CHECK_MESSAGE(contains(line, w), w << " in " << line);
}

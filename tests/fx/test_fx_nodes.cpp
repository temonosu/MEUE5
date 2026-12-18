// fx.* nodes, img.renderscene, out.effect and the UE material plans (docs/spec/19-effect-preview.md §3, §5).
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

// test.fxpoints: 3 particles on the x axis moving +y with the frame; nage = 0.25 / 0.5 / 0.75; id 0..2.
struct RegisterFxTestNodes {
    RegisterFxTestNodes() {
        NodeTypeDef d;
        d.name = "test.fxpoints";
        d.outputs = {geoOut()};
        d.time = TimeBehavior::Dependent;
        d.cook = [](CookContext& ctx) {
            auto g = std::make_shared<Geometry>();
            Attribute& nage = g->points.addFloat("nage");
            Attribute& id = g->points.addInt("id");
            Attribute& v = g->points.addFloat("v", 3);
            for (int i = 0; i < 3; ++i) {
                const int p = g->addPoint(Vec3((float)i, 0.1f * (float)ctx.frame(), 0));
                nage.setFloat((size_t)p, 0.25f * (i + 1));
                id.i[(size_t)p] = i;
                v.setVec3((size_t)p, Vec3(0, 3, 0));
            }
            ctx.setOutput(g);
        };
        NodeRegistry::instance().add(d);
    }
} registerFxTestNodes;

ScenePtr scene(TestGraph& t, const Node& n, double frame = 0) {
    DataPtr d = t.eval.cook(n.id, 0, frame);
    REQUIRE(d->type() == DataType::Scene);
    return std::static_pointer_cast<const Scene>(d);
}

json rampKeys(std::initializer_list<std::pair<float, float>> keys) {
    json k = json::array();
    for (auto [p, v] : keys) k.push_back({{"pos", p}, {"value", v}});
    return {{"interp", "linear"}, {"keys", k}};
}

const Attribute& pattr(const Geometry& g, const char* name) {
    const Attribute* a = g.points.find(name);
    REQUIRE_MESSAGE(a != nullptr, "missing point attribute " << name);
    return *a;
}

std::string freshDir(const std::string& name) {
    const fs::path p = fs::temp_directory_path() / "vfxtool_fx_tests" / name;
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

std::set<std::string> classes(const json& plan) {
    std::set<std::string> s;
    for (const json& n : plan["nodes"]) s.insert(n["class"].get<std::string>());
    return s;
}
bool hasOutput(const json& plan, const char* prop) {
    for (const json& o : plan["outputs"])
        if (o["property"] == prop) return true;
    return false;
}
bool hasParam(const json& plan, const char* name) {
    for (const json& n : plan["nodes"])
        if (n["props"].value("parameter_name", std::string()) == name) return true;
    return false;
}
bool hasFeature(const json& plan, const char* f) {
    for (const json& x : plan["features"])
        if (x == f) return true;
    return false;
}

} // namespace

TEST_CASE("REQ-FX-029: fx node metadata") {
    checkNodeMetadata("fx.");
    for (const char* n : {"img.renderscene", "out.effect"}) {
        const NodeTypeDef* d = NodeRegistry::instance().find(n);
        REQUIRE(d != nullptr);
        CHECK(d->description.size() >= 20);
        for (const ParamDef& p : d->params) {
            CAPTURE(p.name);
            CHECK(!p.help.empty());
        }
    }
}

TEST_CASE("REQ-FX-020: fx.sprite timing, ramps and flipbook frame") {
    TestGraph t;
    Node& s = t.add("fx.sprite", {{"start_frame", 10}, {"duration", 20}, {"count", 4}, {"size", 2},
                                  {"size_over_life", rampKeys({{0, 0.5f}, {1, 1.5f}})}, {"columns", 4}, {"rows", 2},
                                  {"velocity", json::array({0, 3, 0})}, {"blend", "additive"}});
    CHECK(scene(t, s, 5)->items.empty());
    CHECK(scene(t, s, 31)->items.empty());
    auto sc = scene(t, s, 20); // t = 0.5
    REQUIRE(sc->items.size() == 1);
    const SceneItem& it = sc->items[0];
    CHECK(it.kind == SceneItemKind::Sprites);
    CHECK(it.layerType == "sprite");
    CHECK(it.life == doctest::Approx(0.5f));
    CHECK(it.material.blend == SceneBlend::Additive);
    CHECK(it.material.subUVColumns == 4);
    REQUIRE(it.geometry->pointCount() == 4);
    CHECK(pattr(*it.geometry, "pscale").getFloat(0) == doctest::Approx(1.0f)); // 0.5 * 2 * 1.0
    CHECK(pattr(*it.geometry, "frame").getFloat(0) == doctest::Approx(3.5f));  // 0.5 * (8 - 1)
    CHECK(it.geometry->P(0).y == doctest::Approx(1.0f + 3.0f * 10.0f / 30.0f));
    // Deterministic.
    TestGraph t2;
    Node& s2 = t2.add("fx.sprite", {{"count", 5}, {"spread", json::array({1, 1, 1})}, {"seed", 3}});
    TestGraph t3;
    Node& s3 = t3.add("fx.sprite", {{"count", 5}, {"spread", json::array({1, 1, 1})}, {"seed", 3}});
    CHECK(scene(t2, s2, 3)->items[0].geometry->P(4).x == scene(t3, s3, 3)->items[0].geometry->P(4).x);
}

TEST_CASE("REQ-FX-021: fx.particles sprites and mesh instances") {
    TestGraph t;
    Node& pts = t.add("test.fxpoints");
    Node& p = t.add("fx.particles", {{"size_over_life", rampKeys({{0, 0}, {1, 1}})}, {"default_size", 0.1f}, {"facing", "velocity"}});
    t.link(pts, p, 0);
    auto sc = scene(t, p, 4);
    REQUIRE(sc->items.size() == 1);
    const SceneItem& it = sc->items[0];
    CHECK(it.facing == SpriteFacing::Velocity);
    CHECK(it.material.blend == SceneBlend::Additive);
    REQUIRE(it.geometry->pointCount() == 3);
    CHECK(pattr(*it.geometry, "pscale").getFloat(1) == doctest::Approx(0.05f)); // 0.1 x ramp(0.5)
    CHECK(it.geometry->P(2).y == doctest::Approx(0.4f));
    SUBCASE("mesh mode") {
        Node& box = t.add("geo.box");
        t.set(p, "render", "mesh");
        t.link(box, p, 3);
        auto m = scene(t, p, 4);
        REQUIRE(m->items.size() == 1);
        CHECK(m->items[0].kind == SceneItemKind::Mesh);
        const size_t boxPrims = t.geo(box)->primCount();
        CHECK(m->items[0].geometry->primCount() == 3 * boxPrims);
    }
    SUBCASE("mesh mode without a mesh fails") {
        t.set(p, "render", "mesh");
        CHECK(!t.cookError(p, 4).empty());
    }
}

TEST_CASE("REQ-FX-022: fx.mesh transform, scroll and material") {
    TestGraph t;
    Node& grid = t.add("geo.grid", {{"orientation", "xy"}});
    Node& noise = t.add("img.constant", {{"width", 8}, {"height", 8}, {"color", json::array({0.6, 0.5, 0.5, 1})}});
    Node& m = t.add("fx.mesh", {{"duration", 30}, {"scale_over_life", rampKeys({{0, 1}, {1, 3}})}, {"uv_scroll", json::array({0.3, 0})},
                                {"erosion_over_life", rampKeys({{0, 0}, {1, 1}})}, {"fresnel_power", 2}, {"fresnel_strength", -1},
                                {"refraction", 0.2}, {"edge_width", 0.1}});
    t.link(grid, m, 0);
    t.link(noise, m, 2);
    t.link(noise, m, 3);
    auto sc = scene(t, m, 15);
    REQUIRE(sc->items.size() == 1);
    const SceneItem& it = sc->items[0];
    CHECK(it.layerType == "mesh");
    const BBox b0 = sceneRenderBounds(*scene(t, m, 0)), b1 = sceneRenderBounds(*sc);
    CHECK((b1.max.x - b1.min.x) == doctest::Approx(2.0f * (b0.max.x - b0.min.x)).epsilon(0.01));
    CHECK(it.material.uvOffset.x == doctest::Approx(0.3f * 15.0f / 30.0f));
    CHECK(it.material.erosionThreshold == doctest::Approx(0.5f));
    CHECK(it.material.erosionTexture != nullptr);
    CHECK(it.material.distortionTexture != nullptr);
    CHECK(it.material.fresnelStrength == doctest::Approx(-1.0f));
    CHECK(it.material.refraction == doctest::Approx(0.2f));
    CHECK(it.material.sources.erosion == noise.name);
}

TEST_CASE("REQ-FX-023: fx.light") {
    TestGraph t;
    Node& l = t.add("fx.light", {{"start_frame", 2}, {"duration", 10}, {"intensity", 8}});
    CHECK(scene(t, l, 1)->lights.empty());
    auto s = scene(t, l, 7);
    REQUIRE(s->lights.size() == 1);
    CHECK(s->lights[0].intensity == doctest::Approx(4.0f));
    CHECK(s->lights[0].type == SceneLight::Type::Point);
}

TEST_CASE("REQ-FX-024 REQ-FX-025 REQ-FX-027: merge, transform and scene") {
    TestGraph t;
    Node& a = t.add("fx.sprite", {{"duration", 1000}});
    Node& b = t.add("fx.sprite", {{"duration", 1000}, {"count", 2}});
    Node& l = t.add("fx.light", {{"duration", 1000}, {"position", json::array({1, 2, 3})}});
    Node& env = t.add("fx.scene", {{"sun_intensity", 0.0}, {"bloom_intensity", 0.3}, {"camera_distance", 9}});
    Node& merge = t.add("fx.merge");
    t.link(env, merge, 0);
    t.link(a, merge, 0);
    t.link(b, merge, 0);
    t.link(l, merge, 0);
    auto s = scene(t, merge, 3);
    REQUIRE(s->items.size() == 2);
    CHECK(s->items[0].name == a.name);
    CHECK(s->items[1].name == b.name);
    CHECK(s->lights.size() == 1);
    CHECK(s->hasEnvironment);
    CHECK(s->post.bloomIntensity == doctest::Approx(0.3f));
    CHECK(s->camera.valid);
    CHECK(s->camera.distance == doctest::Approx(9.0f));
    Node& xf = t.add("fx.transform", {{"translate", json::array({10, 0, 0})}});
    t.link(merge, xf, 0);
    auto x = scene(t, xf, 3);
    CHECK(sceneRenderBounds(*x).center().x == doctest::Approx(sceneRenderBounds(*s).center().x + 10.0f));
    CHECK(x->lights[0].position.x == doctest::Approx(11.0f));
    Node& sun = t.add("fx.scene", {{"sun_intensity", 1.0}});
    auto ss = scene(t, sun, 0);
    CHECK(ss->lights.size() == 1);
    CHECK(ss->lights[0].type == SceneLight::Type::Directional);
}

TEST_CASE("REQ-FX-026: fx.timeshift") {
    TestGraph t;
    t.graph.settings.frameStart = 0;
    t.graph.settings.frameEnd = 40;
    Node& s = t.add("fx.sprite", {{"duration", 1000}, {"velocity", json::array({0, 30, 0})}}); // y = 1 + frame
    Node& ts = t.add("fx.timeshift", {{"delay", 10}});
    t.link(s, ts, 0);
    auto y = [&](double f) {
        auto sc = scene(t, ts, f);
        return sc->items.empty() ? -999.0f : sc->items[0].geometry->P(0).y;
    };
    CHECK(y(15) == doctest::Approx(1.0f + 5.0f));
    CHECK(y(5) == -999.0f); // input frame -5: before the layer's start
    t.set(ts, "delay", 0);
    t.set(ts, "speed", 0.5);
    CHECK(y(20) == doctest::Approx(1.0f + 10.0f));
    t.set(ts, "speed", 1.0);
    t.set(ts, "mode", "loop");
    t.set(ts, "range_start", 0);
    t.set(ts, "range_end", 9);
    CHECK(y(13) == doctest::Approx(1.0f + 3.0f));
    t.set(ts, "mode", "hold");
    CHECK(y(13) == doctest::Approx(1.0f + 9.0f));
    t.set(ts, "mode", "clip");
    CHECK(y(13) == -999.0f);
    CHECK(y(4) == doctest::Approx(1.0f + 4.0f));
}

TEST_CASE("REQ-FX-028: img.renderscene") {
    TestGraph t;
    Node& s = t.add("fx.sprite", {{"duration", 1000}, {"emissive", 4}, {"blend", "additive"}});
    Node& r = t.add("img.renderscene", {{"width", 64}, {"height", 48}, {"post", false}, {"override_background", true}, {"camera", "auto"}});
    t.link(s, r, 0);
    auto img = t.image(r, 1);
    CHECK(img->width == 64);
    CHECK(img->height == 48);
    CHECK(img->at(32, 24).x > 1.0f); // HDR kept without post
    CHECK(img->at(1, 1).w == 0.0f);  // transparent override background
}

TEST_CASE("REQ-FX-030 REQ-FX-031 REQ-FX-032 REQ-FX-033: out.effect, manifest material plans and the import script") {
    TestGraph t;
    t.graph.settings.frameStart = 0;
    t.graph.settings.frameEnd = 11;
    Node& atlas = t.add("img.constant", {{"width", 16}, {"height", 16}}, "fire_atlas");
    Node& outTex = t.add("out.texture", {{"name", "Fire"}}, "fire_out");
    t.link(atlas, outTex, 0);
    Node& ero = t.add("img.constant", {{"width", 8}, {"height", 8}}, "ero");
    Node& eroOut = t.add("out.texture", {{"name", "Noise"}, {"role", "mask"}, {"srgb", false}}, "ero_out");
    t.link(ero, eroOut, 0);
    Node& grid = t.add("geo.grid", {}, "ring_geo");
    Node& meshOut = t.add("out.mesh", {{"name", "Ring"}}, "ring_out");
    t.link(grid, meshOut, 0);

    Node& fire = t.add("fx.sprite", {{"start_frame", 2}, {"duration", 6}, {"columns", 4}, {"rows", 4}, {"blend", "additive"}, {"depth_fade", 0.2}}, "fireball");
    t.link(atlas, fire, 0);
    Node& ring = t.add("fx.mesh", {{"duration", 10}, {"uv_scroll", json::array({0, 0.5})}, {"erosion_over_life", rampKeys({{0, 0}, {1, 1}})},
                                   {"edge_width", 0.1}, {"edge_color", json::array({4, 2, 0, 1})}, {"fresnel_power", 2}, {"fresnel_strength", 1},
                                   {"refraction", 0.1}, {"blend", "alpha"}, {"lit", true}},
                       "ring");
    t.link(grid, ring, 0);
    t.link(ero, ring, 2);
    t.link(ero, ring, 3); // distortion (not exported by an out.* on its own: same source as the erosion out)
    Node& glow = t.add("fx.sprite", {{"duration", 4}, {"blend", "premultiplied"}}, "glow");
    Node& unres = t.add("img.constant", {{"width", 4}, {"height", 4}}, "loose");
    Node& opaque = t.add("fx.sprite", {{"duration", 4}, {"blend", "opaque"}}, "chunk");
    t.link(unres, opaque, 0);
    Node& light = t.add("fx.light", {{"duration", 6}}, "flash");
    Node& env = t.add("fx.scene", {}, "env");
    Node& merge = t.add("fx.merge", {}, "all");
    Node& pts = t.add("test.fxpoints", {}, "ember_pts");
    Node& pcOut = t.add("out.pointcache", {{"name", "Embers"}}, "ember_out");
    t.link(pts, pcOut, 0);
    Node& embers = t.add("fx.particles", {{"duration", 3}}, "embers");
    t.link(pts, embers, 0);
    for (Node* n : {&env, &fire, &ring, &glow, &opaque, &light, &embers}) t.link(*n, merge, 0);
    Node& out = t.add("out.effect", {{"name", "Boom"}}, "fx_out");
    t.link(merge, out, 0);

    const std::string dir = freshDir("effect");
    ExportSink sink;
    sink.directory = dir;
    for (Node* n : {&outTex, &eroOut, &meshOut, &pcOut, &out}) t.eval.runExport(n->id, 0, sink);
    const ExportedFile* fx = nullptr;
    for (const ExportedFile& f : sink.files)
        if (f.kind == "effect") fx = &f;
    REQUIRE(fx != nullptr);
    CHECK(fs::path(fx->path).filename() == "FX_Boom.json");

    // ---- FX_Boom.json schema
    const json j = json::parse(readText(fx->path));
    CHECK(j["vfxtool"] == "effect");
    CHECK(j["version"] == 1);
    CHECK(j["name"] == "Boom");
    CHECK(j["frames_sampled"] == 12);
    for (const char* k : {"fps", "frame_range", "frame_step", "duration_seconds", "coordinates", "environment", "post", "camera", "layers", "lights", "niagara_steps"})
        CHECK_MESSAGE(j.contains(k), k);
    REQUIRE(j["layers"].size() == 5);
    // Layers are listed in order of first appearance (frame), then scene order.
    auto layer = [&](const char* name) -> const json& {
        for (const json& L : j["layers"])
            if (L["name"] == name) return L;
        FAIL("no layer " << name);
        return j;
    };
    CHECK(j["layers"][0]["name"] == "ring");
    CHECK(j["layers"][1]["name"] == "glow");
    const json& L0 = layer("fireball");
    CHECK(L0["name"] == "fireball");
    CHECK(L0["type"] == "sprite");
    CHECK(L0["first_frame"] == 2);
    CHECK(L0["last_frame"] == 8);
    CHECK(L0["curves"]["frames"].size() == 7);
    CHECK(L0["curves"]["size"].size() == 7);
    CHECK(L0["material"]["name"] == "M_FX_Boom_fireball");
    CHECK(L0["material"]["blend"] == "additive");
    CHECK(L0["textures"]["color"]["asset"] == "T_Fire");
    CHECK(L0["textures"]["color"]["exported"] == true);
    const json& L1 = layer("ring");
    CHECK(L1["type"] == "mesh");
    CHECK(L1["mesh"]["asset"] == "SM_Ring");
    CHECK(L1["textures"]["erosion"]["asset"] == "T_Noise");
    CHECK(L1["curves"]["erosion_threshold"].size() == 11); // frames 0..10
    CHECK(layer("chunk")["textures"]["color"]["exported"] == false);
    CHECK(layer("embers")["points"]["asset"] == "PC_Embers");
    CHECK(layer("embers")["points"]["exported"] == true); // "loose" has no out.* node
    REQUIRE(j["lights"].size() == 2); // the fx.scene sun + the flash
    CHECK(j["lights"][0]["name"] == "env_sun");
    CHECK(j["lights"][1]["name"] == "flash");
    CHECK(j["lights"][1]["curves"]["intensity"].size() == 7);
    CHECK(!j["niagara_steps"].empty());

    // ---- manifest material plans
    const json m = writeExportPackage(dir, t.graph.settings, sink.files);
    const json* fxe = nullptr;
    for (const json& e : m["files"])
        if (e["kind"] == "effect") fxe = &e;
    REQUIRE(fxe != nullptr);
    const json& meta = (*fxe)["meta"];
    CHECK(!meta.contains("curves"));
    REQUIRE(meta["materials"].size() == 5);
    CHECK(!meta["editor_checks"].empty());
    auto plan = [&](const char* layerName) -> const json& {
        for (const json& P : meta["materials"])
            if (P["layer"] == layerName) return P;
        FAIL("no plan for " << layerName);
        return meta;
    };
    const json& fireP = plan("fireball");
    CHECK(fireP["name"] == "M_FX_Boom_fireball");
    CHECK(fireP["blend_mode"]["members"][0] == "BLEND_ADDITIVE");
    CHECK(fireP["shading_model"]["members"][0] == "MSM_UNLIT");
    CHECK(classes(fireP).count("MaterialExpressionParticleSubUV"));
    CHECK(classes(fireP).count("MaterialExpressionParticleColor"));
    CHECK(classes(fireP).count("MaterialExpressionDepthFade"));
    CHECK(hasFeature(fireP, "subuv"));
    CHECK(hasFeature(fireP, "depth_fade"));
    CHECK(hasOutput(fireP, "MP_EMISSIVE_COLOR"));
    CHECK(hasOutput(fireP, "MP_OPACITY"));
    CHECK(fireP["material_props"]["used_with_niagara_sprites"] == true);
    for (const json& n : fireP["nodes"])
        if (n["class"] == "MaterialExpressionParticleSubUV") CHECK(n["texture"]["asset"] == "T_Fire");

    const json& ringP = plan("ring");
    CHECK(ringP["blend_mode"]["members"][0] == "BLEND_TRANSLUCENT");
    CHECK(ringP["shading_model"]["members"][0] == "MSM_DEFAULT_LIT");
    CHECK(ringP["material_props"]["used_with_niagara_mesh_particles"] == true);
    CHECK(ringP["material_props"]["refraction_method"]["enum"] == "RefractionMode");
    for (const char* c : {"MaterialExpressionPanner", "MaterialExpressionSmoothStep", "MaterialExpressionDynamicParameter",
                          "MaterialExpressionFresnel", "MaterialExpressionVertexColor", "MaterialExpressionTextureSampleParameter2D"})
        CHECK_MESSAGE(classes(ringP).count(c), c);
    for (const char* prm : {"ErosionTex", "ErosionSoftness", "EdgeWidth", "EdgeColor", "DistortionTex", "DistortionStrength", "Tint", "Emissive", "Refraction"})
        CHECK_MESSAGE(hasParam(ringP, prm), prm);
    for (const char* f : {"erosion", "erosion_edge", "distortion", "fresnel", "refraction", "vertex_color"}) CHECK_MESSAGE(hasFeature(ringP, f), f);
    // The erosion threshold leaves the Dynamic Parameter by the output UE 5.9 calls Param1 (it refuses a link from "R";
    // the import script falls back to "R" for 5.8, where the outputs have no names).
    int thresholdLinks = 0;
    for (const json& n : ringP["nodes"]) {
        if (n["class"] != "MaterialExpressionDynamicParameter") continue;
        for (const json& l : ringP["links"])
            if (l["from"] == n["id"]) {
                CHECK(l["out"] == "Param1");
                ++thresholdLinks;
            }
    }
    CHECK(thresholdLinks >= 1);
    CHECK(hasOutput(ringP, "MP_BASE_COLOR"));
    CHECK(hasOutput(ringP, "MP_EMISSIVE_COLOR")); // the burning edge
    CHECK(hasOutput(ringP, "MP_REFRACTION"));

    const json& glowP = plan("glow");
    CHECK(glowP["blend_mode"]["members"][0] == "BLEND_ALPHA_COMPOSITE");
    CHECK(hasFeature(glowP, "soft_disc"));
    const json& chunkP = plan("chunk");
    CHECK(chunkP["blend_mode"]["members"][0] == "BLEND_MASKED");
    CHECK(hasOutput(chunkP, "MP_OPACITY_MASK"));
    CHECK(chunkP["material_props"]["opacity_mask_clip_value"] == 0.5);

    // Every link refers to existing nodes.
    for (const json& plan : meta["materials"]) {
        std::set<std::string> ids;
        for (const json& n : plan["nodes"]) ids.insert(n["id"].get<std::string>());
        for (const json& l : plan["links"]) {
            CHECK(ids.count(l["from"].get<std::string>()));
            CHECK(ids.count(l["to"].get<std::string>()));
        }
        for (const json& o : plan["outputs"]) CHECK(ids.count(o["from"].get<std::string>()));
    }

    // Non-effect entries are unchanged by the plans.
    ExportSink plain;
    plain.directory = dir;
    t.eval.runExport(outTex.id, 0, plain);
    const json pm = buildExportManifest(dir, t.graph.settings, plain.files);
    CHECK(!pm["files"][0]["meta"].contains("materials"));

    // ---- the import script
    const std::string py = buildUnrealImportScript(m);
    for (const char* s : {"def create_effect_material", "def import_effect", "\"effect\": 6", "niagara_steps", "editor_checks", "connect_material_property"})
        CHECK_MESSAGE(py.find(s) != std::string::npos, s);
    if (havePython()) {
        const std::string path = (fs::path(dir) / "import_to_unreal.py").string();
        CHECK(std::system(("python3 -m py_compile \"" + path + "\"").c_str()) == 0);
    } else {
        MESSAGE("python3 not found: skipping py_compile");
    }
}

TEST_CASE("REQ-FX-034: import script extends the bounds of fluid VAT meshes") {
    const std::string dir = freshDir("fluid_vat");
    json manifest = {{"vfxtool", "export_manifest"}, {"version", 1}, {"files", json::array()}};
    const std::string py = buildUnrealImportScript(manifest);
    CHECK(py.find("def configure_fluid_vat_bounds") != std::string::npos);
    CHECK(py.find("meta.get(\"vat_mode\") == \"fluid\"") != std::string::npos);
    if (!havePython()) {
        MESSAGE("python3 not found: skipping the stub run");
        return;
    }
    const std::string script = (fs::path(dir) / "import_to_unreal.py").string();
    std::ofstream(script, std::ios::binary) << py;
    // Run the generated functions against a stub 'unreal' module.
    const std::string driver = (fs::path(dir) / "driver.py").string();
    std::ofstream(driver) << R"PY(
import sys, types, json
calls = []
unreal = types.ModuleType("unreal")
class Vector:
    def __init__(self, x, y, z): self.v = (x, y, z)
    def __repr__(self): return "V%s" % (self.v,)
unreal.Vector = Vector
unreal.log = unreal.log_warning = unreal.log_error = lambda m: None
sys.modules["unreal"] = unreal
g = {"__name__": "vfx_import", "__file__": sys.argv[1]}
exec(compile(open(sys.argv[1]).read(), sys.argv[1], "exec"), g)
class Mesh:
    def __init__(self): self.props = {}
    def get_name(self): return "SM_Fluid"
    def set_editor_property(self, k, v): self.props[k] = v.v
m = Mesh()
g["configure_fluid_vat_bounds"](m, {"bounds_min": [-1, -1, 0], "bounds_max": [1, 1, 1],
                                    "vat_bounds_min": [-50, -40, 0], "vat_bounds_max": [60, 30, 80]})
print(json.dumps(m.props, sort_keys=True))
)PY";
    const std::string out = (fs::path(dir) / "out.json").string();
    REQUIRE(std::system(("python3 -I \"" + driver + "\" \"" + script + "\" > \"" + out + "\"").c_str()) == 0);
    const json r = json::parse(readText(out));
    CHECK(r["positive_bounds_extension"] == json::array({59.0, 29.0, 79.0}));
    CHECK(r["negative_bounds_extension"] == json::array({49.0, 39.0, 0.0}));
}

// ------------------------------------------------------------------ review fixes (out.effect and its UE plans)
namespace {

struct EffectExport {
    json fx;       // FX_<name>.json
    json meta;     // manifest meta of the effect entry (with the material plans)
    std::vector<std::string> warnings;
};

EffectExport exportEffect(TestGraph& t, Node& out, std::initializer_list<Node*> others, const std::string& dirName) {
    const std::string dir = freshDir(dirName);
    ExportSink sink;
    sink.directory = dir;
    for (Node* n : others) t.eval.runExport(n->id, 0, sink);
    t.eval.runExport(out.id, 0, sink);
    EffectExport r;
    for (const ExportedFile& f : sink.files)
        if (f.kind == "effect") r.fx = json::parse(readText(f.path));
    const json m = buildExportManifest(dir, t.graph.settings, sink.files);
    for (const json& e : m["files"])
        if (e["kind"] == "effect") r.meta = e["meta"];
    if (const NodeStatus* st = t.eval.status(out.id)) r.warnings = st->warnings;
    return r;
}

const json* planNode(const json& plan, const std::string& id) {
    for (const json& n : plan["nodes"])
        if (n["id"] == id) return &n;
    return nullptr;
}
const json* paramNode(const json& plan, const char* name) {
    for (const json& n : plan["nodes"])
        if (n["props"].value("parameter_name", std::string()) == name) return &n;
    return nullptr;
}
// Links into node `to` (pin name -> source node id).
std::map<std::string, std::string> inputsOf(const json& plan, const std::string& to) {
    std::map<std::string, std::string> m;
    for (const json& l : plan["links"])
        if (l["to"] == to) m[l["in"].get<std::string>()] = l["from"].get<std::string>();
    return m;
}
std::string firstOfClass(const json& plan, const char* cls) {
    for (const json& n : plan["nodes"])
        if (n["class"] == cls) return n["id"].get<std::string>();
    return {};
}

} // namespace

TEST_CASE("REQ-FX-030: items that share a name in one frame become separate layers with one sample per frame") {
    TestGraph t;
    Node& spr = t.add("fx.sprite", {{"duration", 4}}, "spr");
    Node& left = t.add("fx.transform", {{"translate", json::array({-1, 0, 0})}}, "left");
    Node& right = t.add("fx.transform", {{"translate", json::array({1, 0, 0})}}, "right");
    t.link(spr, left, 0);
    t.link(spr, right, 0);
    Node& merge = t.add("fx.merge", {}, "m");
    t.link(left, merge, 0);
    t.link(right, merge, 0);
    Node& l1 = t.add("fx.light", {{"duration", 3}}, "flash");
    Node& lm = t.add("fx.transform", {}, "lt");
    t.link(l1, lm, 0);
    Node& merge2 = t.add("fx.merge", {}, "m2");
    t.link(merge, merge2, 0);
    t.link(l1, merge2, 0);
    t.link(lm, merge2, 0); // the same light again, still named "flash"
    Node& out = t.add("out.effect", {{"name", "Dup"}, {"end_frame", 3}}, "fx");
    t.link(merge2, out, 0);
    const EffectExport e = exportEffect(t, out, {}, "dup_names");
    const json& layers = e.fx["layers"];
    REQUIRE(layers.size() == 2);
    CHECK(layers[0]["name"] == "spr");
    CHECK(layers[1]["name"] == "spr_2");
    for (const json& L : layers) {
        CHECK(L["curves"]["frames"] == json::array({0, 1, 2, 3})); // one sample per sampled frame
        CHECK(L["curves"]["position"].size() == 4);
        CHECK(L["count_max"] == 1);
    }
    CHECK(layers[0]["curves"]["position"][0][0].get<double>() == doctest::Approx(-1.0));
    CHECK(layers[1]["curves"]["position"][0][0].get<double>() == doctest::Approx(1.0));
    CHECK(layers[1]["material"]["name"] == "M_FX_Dup_spr_2");
    REQUIRE(e.fx["lights"].size() == 2);
    CHECK(e.fx["lights"][0]["name"] == "flash");
    CHECK(e.fx["lights"][1]["name"] == "flash_2");
    CHECK(e.fx["lights"][0]["curves"]["frames"] == json::array({0, 1, 2, 3}));
    bool warned = false;
    for (const std::string& w : e.warnings) warned = warned || w.find("'spr'") != std::string::npos;
    CHECK(warned);
}

TEST_CASE("REQ-FX-030: niagara_steps describe directional lights as Directional Light actors") {
    TestGraph t;
    Node& sun = t.add("fx.light", {{"type", "directional"}, {"direction", json::array({0, -1, 1})}, {"duration", 10}}, "sun");
    Node& bulb = t.add("fx.light", {{"type", "point"}, {"radius", 3}, {"duration", 10}}, "bulb");
    Node& merge = t.add("fx.merge", {}, "m");
    t.link(sun, merge, 0);
    t.link(bulb, merge, 0);
    Node& out = t.add("out.effect", {{"name", "Lights"}, {"end_frame", 2}}, "fx");
    t.link(merge, out, 0);
    const EffectExport e = exportEffect(t, out, {}, "light_steps");
    std::string sunStep, bulbStep;
    for (const json& s : e.fx["niagara_steps"]) {
        const std::string str = s.get<std::string>();
        if (str.find("'sun'") != std::string::npos) sunStep = str;
        if (str.find("'bulb'") != std::string::npos) bulbStep = str;
    }
    CAPTURE(sunStep);
    CAPTURE(bulbStep);
    CHECK(sunStep.find("Directional Light") != std::string::npos);
    const bool noBareRadius = sunStep.find("radius") == std::string::npos || sunStep.find("no radius") != std::string::npos;
    CHECK(noBareRadius);
    CHECK(sunStep.find("Point Light") == std::string::npos);
    // Internal (0, -1, 1) Y-up -> Unreal (x, z, y) = (0, 1, -1) / sqrt 2: pitch -45, yaw 90.
    CHECK(sunStep.find("(0.000, 0.707, -0.707)") != std::string::npos);
    CHECK(sunStep.find("pitch -45.0, yaw 90.0") != std::string::npos);
    CHECK(bulbStep.find("Point Light") != std::string::npos);
    CHECK(bulbStep.find("radius 300 cm") != std::string::npos);
}

TEST_CASE("REQ-FX-032: tint and emissive reach Unreal once (neutral material defaults, curves.particle_color)") {
    TestGraph t;
    Node& unlit = t.add("fx.sprite", {{"duration", 4}, {"tint", json::array({0.35, 0.75, 1, 0.5})}, {"emissive", 3}}, "slash");
    Node& lit = t.add("fx.sprite", {{"duration", 4}, {"tint", json::array({0.5, 0.25, 1, 1})}, {"emissive", 4}, {"lit", true}}, "smoke");
    Node& merge = t.add("fx.merge", {}, "m");
    t.link(unlit, merge, 0);
    t.link(lit, merge, 0);
    Node& out = t.add("out.effect", {{"name", "Once"}, {"end_frame", 2}}, "fx");
    t.link(merge, out, 0);
    const EffectExport e = exportEffect(t, out, {}, "tint_once");
    REQUIRE(e.fx["layers"].size() == 2);
    const json& L = e.fx["layers"][0];
    const json pc = L["curves"]["particle_color"][0];
    CHECK(pc[0].get<double>() == doctest::Approx(0.35 * 3));
    CHECK(pc[1].get<double>() == doctest::Approx(0.75 * 3));
    CHECK(pc[2].get<double>() == doctest::Approx(3.0));
    CHECK(pc[3].get<double>() == doctest::Approx(0.5)); // alpha is not scaled by emissive
    CHECK(L["curves"]["particle_color"].size() == L["curves"]["frames"].size());
    const json pcLit = e.fx["layers"][1]["curves"]["particle_color"][0];
    CHECK(pcLit[0].get<double>() == doctest::Approx(0.5)); // lit: emissive is not on the colour (as in the preview)
    // The material plans: Tint = 1,1,1,1 and Emissive = 1, so ParticleColor (= particle_color) is the only carrier.
    for (const json& plan : e.meta["materials"]) {
        const json* tint = paramNode(plan, "Tint");
        const json* emis = paramNode(plan, "Emissive");
        REQUIRE(tint != nullptr);
        REQUIRE(emis != nullptr);
        CHECK((*tint)["props"]["default_value"]["linear_color"] == json::array({1, 1, 1, 1}));
        CHECK((*emis)["props"]["default_value"].get<double>() == doctest::Approx(1.0));
        CHECK(classes(plan).count("MaterialExpressionParticleColor"));
    }
    // ...and the steps say to drive the colour from that curve, not from tint and emissive on top of the material.
    int mentions = 0;
    for (const json& s : e.fx["niagara_steps"]) {
        const std::string str = s.get<std::string>();
        if (str.find("Emitter '") == std::string::npos) continue;
        CHECK(str.find("curves.particle_color") != std::string::npos);
        CHECK(str.find("Scale Color from curves.tint (RGBA) and curves.emissive") == std::string::npos);
        ++mentions;
    }
    CHECK(mentions == 2);
}

TEST_CASE("REQ-FX-032: the static fx.mesh uv_offset is added to the UE material's UVs") {
    TestGraph t;
    Node& g = t.add("geo.grid", {}, "g");
    Node& n = t.add("img.constant", {{"width", 8}, {"height", 8}}, "n");
    Node& texOut = t.add("out.texture", {{"name", "N"}}, "tex_out");
    t.link(n, texOut, 0);
    Node& meshOut = t.add("out.mesh", {{"name", "G"}}, "mesh_out");
    t.link(g, meshOut, 0);
    Node& layer = t.add("fx.mesh", {{"uv_offset", json::array({0.5, 0.25})}, {"uv_scroll", json::array({0, 0.5})}, {"blend", "alpha"}}, "layer");
    t.link(g, layer, 0);
    t.link(n, layer, 1);
    // Sampling starts 2 frames into the layer's life, so the first sample's offset includes some scroll.
    Node& out = t.add("out.effect", {{"name", "Uv"}, {"start_frame", 2}, {"end_frame", 4}}, "fx");
    t.link(layer, out, 0);
    const EffectExport e = exportEffect(t, out, {&texOut, &meshOut}, "uv_offset");
    REQUIRE(e.fx["layers"].size() == 1);
    // Static part only (the scroll is the Panner): uv_offset, not uv_offset + scroll x age of the first sample.
    CHECK(e.fx["layers"][0]["material"]["uv_offset"] == json::array({0.5, 0.25}));
    CHECK(e.fx["layers"][0]["curves"]["uv_offset"][0][1].get<double>() > 0.26); // the curve includes the scroll
    REQUIRE(e.meta["materials"].size() == 1);
    const json& plan = e.meta["materials"][0];
    CHECK(hasFeature(plan, "uv_offset"));
    const json* off = paramNode(plan, "UVOffset");
    REQUIRE(off != nullptr);
    CHECK((*off)["props"]["default_value"]["linear_color"][0].get<double>() == doctest::Approx(0.5));
    CHECK((*off)["props"]["default_value"]["linear_color"][1].get<double>() == doctest::Approx(0.25));
    // TextureCoordinate + RG(UVOffset) -> Panner -> BaseTex.UVs
    const std::string pan = firstOfClass(plan, "MaterialExpressionPanner");
    REQUIRE(!pan.empty());
    const std::string add = inputsOf(plan, pan)["Coordinate"];
    REQUIRE(planNode(plan, add) != nullptr);
    CHECK((*planNode(plan, add))["class"] == "MaterialExpressionAdd");
    auto in = inputsOf(plan, add);
    CHECK((*planNode(plan, in["A"]))["class"] == "MaterialExpressionTextureCoordinate");
    CHECK((*planNode(plan, in["B"]))["class"] == "MaterialExpressionComponentMask");
    CHECK(inputsOf(plan, in["B"])[""] == (*off)["id"].get<std::string>());
    const json* base = paramNode(plan, "BaseTex");
    REQUIRE(base != nullptr);
    CHECK(inputsOf(plan, (*base)["id"].get<std::string>())["UVs"] == pan);
}

TEST_CASE("REQ-FX-032: erosion threshold 0 disables erosion and its edge in the UE material, as in the preview") {
    TestGraph t;
    Node& g = t.add("geo.grid", {}, "g");
    Node& ero = t.add("img.constant", {{"width", 8}, {"height", 8}}, "ero");
    Node& eroOut = t.add("out.texture", {{"name", "Ero"}, {"srgb", false}}, "ero_out");
    t.link(ero, eroOut, 0);
    Node& layer = t.add("fx.mesh", {{"edge_width", 0.1}, {"edge_color", json::array({0, 0, 8, 1})}, {"blend", "alpha"}}, "layer");
    t.link(g, layer, 0);
    t.link(ero, layer, 2);
    Node& out = t.add("out.effect", {{"name", "Ero"}, {"end_frame", 1}}, "fx");
    t.link(layer, out, 0);
    const EffectExport e = exportEffect(t, out, {&eroOut}, "erosion_gate");
    REQUIRE(e.meta["materials"].size() == 1);
    const json& plan = e.meta["materials"][0];
    CHECK(hasParam(plan, "ErodeOffset")); // the name docs/spec/19 §5.3 gives
    CHECK(!hasParam(plan, "Erosion"));
    const std::string ss = firstOfClass(plan, "MaterialExpressionSmoothStep");
    const std::string step = firstOfClass(plan, "MaterialExpressionStep");
    REQUIRE(!ss.empty());
    REQUIRE(!step.empty());
    // on = Step(1e-6, th) with th = the SmoothStep's Min.
    CHECK((*planNode(plan, step))["props"]["const_y"].get<double>() == doctest::Approx(1e-6));
    CHECK(inputsOf(plan, step)["X"] == inputsOf(plan, ss)["Min"]);
    // mask = Lerp(1, smoothstep, on); the opacity uses the gated mask, never the raw smoothstep.
    std::string gate;
    for (const json& n : plan["nodes"])
        if (n["class"] == "MaterialExpressionLinearInterpolate" && inputsOf(plan, n["id"].get<std::string>())["B"] == ss) gate = n["id"];
    REQUIRE(!gate.empty());
    CHECK((*planNode(plan, gate))["props"]["const_a"].get<double>() == doctest::Approx(1.0));
    CHECK(inputsOf(plan, gate)["Alpha"] == step);
    for (const json& l : plan["links"])
        if (l["from"] == ss) CHECK(l["to"].get<std::string>() == gate);
    // The edge band is multiplied by `on`: some Multiply takes the Step output and feeds the EdgeColor product.
    const json* edge = paramNode(plan, "EdgeColor");
    REQUIRE(edge != nullptr);
    std::string edgeMul;
    for (const json& n : plan["nodes"])
        if (n["class"] == "MaterialExpressionMultiply" && inputsOf(plan, n["id"].get<std::string>())["B"] == (*edge)["id"].get<std::string>()) edgeMul = n["id"];
    REQUIRE(!edgeMul.empty());
    const std::string band = inputsOf(plan, edgeMul)["A"];
    CHECK(inputsOf(plan, band)["B"] == step);
}

// ------------------------------------------------------------------ particle-free (standalone) materials
namespace {

struct StandaloneExport {
    json fx, meta;
    std::vector<ExportedFile> files;
};

// A sprite flipbook layer (2x2 cells, from an exported texture) and a mesh layer that grows and erodes.
StandaloneExport exportStandalone(const char* target, const std::string& dirName) {
    TestGraph t;
    t.graph.settings.frameStart = 0;
    t.graph.settings.frameEnd = 9;
    Node& atlas = t.add("img.constant", {{"width", 8}, {"height", 8}}, "atlas");
    Node& atlasOut = t.add("out.texture", {{"name", "Atlas"}}, "atlas_out");
    t.link(atlas, atlasOut, 0);
    Node& ero = t.add("img.constant", {{"width", 8}, {"height", 8}}, "ero");
    Node& eroOut = t.add("out.texture", {{"name", "Ero"}, {"role", "mask"}, {"srgb", false}}, "ero_out");
    t.link(ero, eroOut, 0);
    Node& grid = t.add("geo.grid", {}, "ring_geo");
    Node& meshOut = t.add("out.mesh", {{"name", "Ring"}}, "ring_out");
    t.link(grid, meshOut, 0);
    Node& spr = t.add("fx.sprite", {{"start_frame", 2}, {"duration", 6}, {"columns", 2}, {"rows", 2}, {"blend", "additive"}}, "puff");
    t.link(atlas, spr, 0);
    Node& ring = t.add("fx.mesh", {{"duration", 10}, {"erosion_over_life", rampKeys({{0, 0}, {1, 1}})}, {"scale_over_life", rampKeys({{0, 0.2f}, {1, 1}})}},
                       "ring");
    t.link(grid, ring, 0);
    t.link(ero, ring, 2);
    Node& merge = t.add("fx.merge", {}, "all");
    t.link(spr, merge, 0);
    t.link(ring, merge, 0);
    Node& out = t.add("out.effect", {{"name", "Puff"}, {"material_target", target}}, "fx_out");
    t.link(merge, out, 0);
    const std::string dir = freshDir(dirName);
    ExportSink sink;
    sink.directory = dir;
    for (Node* n : {&atlasOut, &eroOut, &meshOut, &out}) t.eval.runExport(n->id, 0, sink);
    StandaloneExport r;
    r.files = sink.files;
    for (const ExportedFile& f : sink.files)
        if (f.kind == "effect") r.fx = json::parse(readText(f.path));
    const json m = buildExportManifest(dir, t.graph.settings, sink.files);
    for (const json& e : m["files"])
        if (e["kind"] == "effect") r.meta = e["meta"];
    return r;
}

const json& planNamed(const json& meta, const std::string& name) {
    for (const json& P : meta["materials"])
        if (P["name"] == name) return P;
    FAIL("no plan " << name);
    return meta;
}

int countParam(const json& plan, const char* name) {
    int n = 0;
    for (const json& node : plan["nodes"])
        if (node["props"].value("parameter_name", std::string()) == name) ++n;
    return n;
}

} // namespace

TEST_CASE("REQ-FX-035: out.effect material_target writes a curves texture per layer for the standalone materials") {
    // particles (default): nothing new.
    const StandaloneExport p = exportStandalone("particles", "standalone_particles");
    for (const ExportedFile& f : p.files) CHECK(f.path.find("_Curves") == std::string::npos);
    for (const json& L : p.fx["layers"]) CHECK(!L.contains("standalone"));
    CHECK(p.fx["material_target"] == "particles");

    const StandaloneExport s = exportStandalone("standalone", "standalone_only");
    CHECK(s.fx["material_target"] == "standalone");
    CHECK(s.meta["material_target"] == "standalone");
    std::map<std::string, const ExportedFile*> curves;
    for (const ExportedFile& f : s.files)
        if (f.path.find("_Curves.exr") != std::string::npos) curves[fs::path(f.path).filename().string()] = &f;
    REQUIRE(curves.size() == 2);
    for (const json& L : s.fx["layers"]) {
        const std::string asset = "T_FX_Puff_" + L["name"].get<std::string>() + "_Curves";
        CAPTURE(asset);
        REQUIRE(curves.count(asset + ".exr"));
        const ExportedFile& f = *curves[asset + ".exr"];
        CHECK(f.kind == "texture");
        CHECK(f.meta["name"] == asset);
        CHECK(f.meta["srgb"] == false);
        CHECK(f.meta["compression"] == "hdr");
        CHECK(f.meta["address"] == "clamp");
        CHECK(f.meta["mipmaps"] == false);
        CHECK(f.meta["role"] == "curves");
        const json& st = L["standalone"];
        CHECK(st["curves"]["asset"] == asset);
        CHECK(st["curves"]["out_node"] == "fx_out");
        const size_t n = L["curves"]["frames"].size();
        CHECK(st["samples"] == n);
        std::string err;
        auto img = loadImageFile(f.path, false, &err);
        REQUIRE_MESSAGE(img, err);
        REQUIRE(img->width == (int)n);
        REQUIRE(img->height == 2);
        for (size_t i = 0; i < n; ++i) {
            const json& pc = L["curves"]["particle_color"][i];
            for (int k = 0; k < 4; ++k) CHECK(img->px((int)i, 0)[k] == doctest::Approx(pc[k].get<float>()).epsilon(2e-3));
            CHECK(img->px((int)i, 1)[0] == doctest::Approx(L["curves"]["erosion_threshold"][i].get<float>()).epsilon(2e-3));
            CHECK(img->px((int)i, 1)[1] == doctest::Approx(L["curves"]["frame"][i].get<float>()).epsilon(2e-3));
        }
        if (L["name"] == "ring") {
            CHECK(st["scale"] == true); // scale_over_life 0.2 -> 1
            CHECK(img->px(0, 1)[2] == doctest::Approx(L["curves"]["scale"][0].get<float>()).epsilon(2e-3));
        }
    }
}

TEST_CASE("REQ-FX-036: standalone material plans use no particle expressions") {
    const StandaloneExport b = exportStandalone("both", "standalone_both");
    const StandaloneExport p = exportStandalone("particles", "standalone_ref");
    REQUIRE(b.meta["materials"].size() == 4);
    REQUIRE(p.meta["materials"].size() == 2);
    // both: each layer's particle plan (unchanged) is followed by its standalone plan.
    CHECK(b.meta["materials"][0]["target"] == "particles");
    CHECK(b.meta["materials"][1]["target"] == "standalone");
    CHECK(b.meta["materials"][1]["name"] == b.meta["materials"][0]["name"].get<std::string>() + "_Standalone");
    CHECK(b.meta["materials"][0]["nodes"] == p.meta["materials"][0]["nodes"]);
    CHECK(b.meta["materials"][2]["nodes"] == p.meta["materials"][1]["nodes"]);

    for (const json& plan : b.meta["materials"]) {
        if (plan["target"] != "standalone") continue;
        CAPTURE(plan["name"]);
        for (const std::string& c : classes(plan)) {
            CHECK(c.find("MaterialExpressionParticle") == std::string::npos);
            CHECK(c != "MaterialExpressionDynamicParameter");
        }
        CHECK(classes(plan).count("MaterialExpressionTime"));
        for (const char* prm : {"StartTime", "Loop", "EffectTime", "EffectDuration", "LayerStart", "LayerDuration", "CurvesTex"}) CHECK_MESSAGE(hasParam(plan, prm), prm);
        CHECK(hasFeature(plan, "standalone"));
        CHECK(plan["usage"].empty());
        CHECK(!plan["material_props"].contains("used_with_niagara_sprites"));
        CHECK(!plan["notes"].empty());
        // Every link refers to existing nodes.
        std::set<std::string> ids;
        for (const json& n : plan["nodes"]) ids.insert(n["id"].get<std::string>());
        for (const json& l : plan["links"]) {
            CHECK(ids.count(l["from"].get<std::string>()));
            CHECK(ids.count(l["to"].get<std::string>()));
        }
    }
    // The flipbook sprite: cells from the material's clock, BaseTex sampled twice for frame blending.
    const json& puff = planNamed(b.meta, "M_FX_Puff_puff_Standalone");
    for (const char* c : {"MaterialExpressionFloor", "MaterialExpressionFrac", "MaterialExpressionRound", "MaterialExpressionAppendVector"})
        CHECK_MESSAGE(classes(puff).count(c), c);
    CHECK(countParam(puff, "BaseTex") == 2);
    CHECK(hasFeature(puff, "subuv"));
    CHECK(hasOutput(puff, "MP_EMISSIVE_COLOR"));
    CHECK(puff["blend_mode"]["members"][0] == "BLEND_ADDITIVE");
    // The ring: erosion threshold from the curves texture's R, scale over life as World Position Offset.
    const json& ring = planNamed(b.meta, "M_FX_Puff_ring_Standalone");
    std::set<std::string> curvesNodes;
    for (const json& n : ring["nodes"])
        if (n["props"].value("parameter_name", std::string()) == "CurvesTex") curvesNodes.insert(n["id"].get<std::string>());
    CHECK(curvesNodes.size() == 2);
    bool thresholdFromCurves = false, scaleFromCurves = false;
    for (const json& l : ring["links"]) {
        if (!curvesNodes.count(l["from"].get<std::string>())) continue;
        if (l["out"] == "R") thresholdFromCurves = true;
        if (l["out"] == "B") scaleFromCurves = true;
    }
    CHECK(thresholdFromCurves);
    CHECK(scaleFromCurves);
    CHECK(hasFeature(ring, "erosion"));
    CHECK(hasFeature(ring, "scale_over_life"));
    CHECK(hasOutput(ring, "MP_WORLD_POSITION_OFFSET"));
    CHECK(classes(ring).count("MaterialExpressionObjectPositionWS"));
    for (const json& n : ring["nodes"])
        if (n["props"].value("parameter_name", std::string()) == "CurvesTex") CHECK(n["texture"]["asset"] == "T_FX_Puff_ring_Curves");

    // standalone only: no particle plans.
    const StandaloneExport s = exportStandalone("standalone", "standalone_plans");
    REQUIRE(s.meta["materials"].size() == 2);
    for (const json& plan : s.meta["materials"]) CHECK(plan["target"] == "standalone");
}

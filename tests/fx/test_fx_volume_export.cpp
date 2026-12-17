// out.effect volume layers (docs/spec/26-fx-volume.md §5): REQ-FXVOL-030..035.
// Graph: a small sim.smoke3d (density, temperature and optionally flame) -> fx.volume (placed, rotated) + an
// fx.sprite flash -> fx.merge -> fx.scene -> out.effect "Jet" (frames 0..12, step 2).
#include "test_util.h"
#include "core/image_io.h"
#include "core/scene.h"
#include "export/export.h"
#include "export/vdb.h"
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

std::string freshDir(const std::string& name) {
    const fs::path p = fs::temp_directory_path() / "vfxtool_fxvol_tests" / name;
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
bool contains(const std::string& s, const std::string& w) { return s.find(w) != std::string::npos; }
bool havePython() { return std::system("python3 --version > /dev/null 2>&1") == 0; }

struct VolExport {
    std::string dir;
    json fx, manifest, meta, sv; // FX_Jet.json, export_manifest.json, the effect entry's meta, the sparse_volume entry
    std::vector<ExportedFile> files;
    std::vector<std::string> warnings;
};

struct Opts {
    std::string ueOutput = "both";
    bool flame = false;
    std::string target = "particles";
    int endFrame = 12;
    int volStart = 2;
    std::string dir;   // reuse this directory (no wipe) when set
    bool volume = true; // false: the same effect without the fx.volume layer
    double emissionScale = 0.5, emissive = 1;
    json albedo = json::array({0.8, 0.7, 0.6, 1});
    std::string flashName = "flash";
    json postScale;     // set: an fx.transform with this scale after the (rotated) fx.volume
};

VolExport exportJet(const std::string& name, const Opts& o = Opts()) {
    TestGraph t;
    t.graph.settings.fps = 30;
    Node& sim = t.add("sim.smoke3d", {{"resolution", 10}, {"size", json::array({1, 1.5, 1})}, {"center", json::array({0, 0.75, 0})},
                                      {"source_center", json::array({0, 0.25, 0})}, {"source_radius", 0.25}, {"source_velocity", json::array({0, 2, 0})},
                                      {"pressure_iterations", 6}, {"combustion", o.flame}},
                      "jet_sim");
    Node& vol = t.add("fx.volume", {{"start_frame", o.volStart}, {"duration", 30}, {"translate", json::array({0.5, 0, -0.25})},
                                    {"rotate", json::array({0, 30, 0})}, {"density_scale", 6}, {"albedo", o.albedo},
                                    {"emission_scale", o.emissionScale}, {"emissive", o.emissive}, {"ue_output", o.ueOutput},
                                    {"flipbook_columns", 2}, {"flipbook_rows", 2}, {"flipbook_cell", 32}},
                      "jet");
    t.link(sim, "density", vol, "density");
    t.link(sim, "temperature", vol, "temperature");
    if (o.flame) t.link(sim, "flame", vol, "flame");
    Node& flash = t.add("fx.sprite", {{"duration", 6}, {"blend", "additive"}}, o.flashName);
    Node& merge = t.add("fx.merge", {}, "layers");
    t.link(flash, merge, 0);
    if (o.volume && o.postScale.is_array()) {
        Node& xf = t.add("fx.transform", {{"scale", o.postScale}}, "squash");
        t.link(vol, xf, 0);
        t.link(xf, merge, 0);
    } else if (o.volume) {
        t.link(vol, merge, 0);
    }
    Node& scene = t.add("fx.scene", {{"camera_target", json::array({0.3, 0.8, 0})}, {"camera_distance", 4}}, "env");
    t.link(merge, scene, 0);
    Node& out = t.add("out.effect", {{"name", "Jet"}, {"start_frame", 0}, {"end_frame", o.endFrame}, {"frame_step", 2}, {"material_target", o.target}},
                      "fx_out");
    t.link(scene, out, 0);
    VolExport x;
    x.dir = o.dir.empty() ? freshDir(name) : o.dir;
    ExportSink sink;
    sink.directory = x.dir;
    t.eval.runExport(out.id, 0, sink);
    if (const NodeStatus* st = t.eval.status(out.id)) x.warnings = st->warnings;
    x.files = sink.files;
    for (const ExportedFile& f : sink.files)
        if (f.kind == "effect") x.fx = json::parse(readText(f.path));
    x.manifest = writeExportPackage(x.dir, t.graph.settings, sink.files);
    for (const json& e : x.manifest["files"]) {
        if (e["kind"] == "effect") x.meta = e["meta"];
        if (e["kind"] == "sparse_volume") x.sv = e;
    }
    REQUIRE(x.fx.is_object());
    REQUIRE(x.meta.is_object());
    return x;
}

const json* layerNamed(const json& fx, const std::string& name) {
    for (const json& L : fx["layers"])
        if (L["name"] == name) return &L;
    return nullptr;
}
const json* manifestFile(const json& manifest, const std::string& kind, const std::string& stem) {
    for (const json& e : manifest["files"])
        if (e["kind"] == kind && contains(e["path"].get<std::string>(), stem)) return &e;
    return nullptr;
}
const json* planNode(const json& plan, const std::string& cls, const std::string& param = {}) {
    for (const json& n : plan["nodes"])
        if (n["class"] == cls && (param.empty() || n["props"].value("parameter_name", std::string()) == param)) return &n;
    return nullptr;
}
bool planOutput(const json& plan, const char* prop) {
    for (const json& o : plan["outputs"])
        if (o["property"] == prop) return true;
    return false;
}

// UE's FRotationMatrix rows (X, Y, Z axes) of a rotator in degrees.
void ueAxes(double pitch, double yaw, double roll, Vec3 axes[3]) {
    const double d = 3.14159265358979323846 / 180.0;
    const double SP = std::sin(pitch * d), CP = std::cos(pitch * d), SY = std::sin(yaw * d), CY = std::cos(yaw * d), SR = std::sin(roll * d),
                 CR = std::cos(roll * d);
    axes[0] = Vec3((float)(CP * CY), (float)(CP * SY), (float)SP);
    axes[1] = Vec3((float)(SR * SP * CY - CR * SY), (float)(SR * SP * SY + CR * CY), (float)(-SR * CP));
    axes[2] = Vec3((float)(-(CR * SP * CY + SR * SY)), (float)(CY * SR - CR * SP * SY), (float)(CR * CP));
}
Vec3 jv3(const json& a) { return Vec3(a[0].get<float>(), a[1].get<float>(), a[2].get<float>()); }

} // namespace

TEST_CASE("REQ-FXVOL-030: out.effect volume layer JSON") {
    const VolExport x = exportJet("layer_json");
    const json* L = layerNamed(x.fx, "jet");
    REQUIRE(L);
    CHECK((*L)["type"] == "volume");
    CHECK((*L)["first_frame"] == 2);
    CHECK((*L)["last_frame"] == 12);
    const json& v = (*L)["volume"];
    for (const char* k : {"ue_output", "translucency_mode", "vdb", "placement", "hv", "shading", "flipbook_layer", "sources"}) CHECK_MESSAGE(v.contains(k), k);
    CHECK(v["ue_output"] == "both");
    CHECK(v["translucency_mode"] == "behind_translucency");
    CHECK(v["flipbook_layer"] == "jet_Flipbook");
    CHECK(v["sources"]["density"] == "jet_sim");
    CHECK(v["hv"]["looping"] == false);
    CHECK(v["hv"]["end_frame"] == 5); // frames 2..12 step 2 = 6 files
    const json& c = (*L)["curves"];
    for (const char* k : {"frames", "life", "density_mul", "emissive_mul", "albedo", "input_frame", "position_ue_cm", "rotation_ue", "scale"})
        CHECK_MESSAGE(c.contains(k), k);
    for (const char* k : {"tint", "particle_color", "size", "count", "erosion_threshold"}) CHECK_FALSE(c.contains(k)); // no sprite curves
    CHECK(c["frames"].size() == 6);
    CHECK(c["input_frame"][0] == 2);

    // Placement = S M in cm: translate (0.5, 0, -0.25) m, rotate 30 deg about +Y.
    const json& pl = v["placement"];
    const Vec3 pos = jv3(pl["position_ue_cm"]);
    CHECK(pos.x == doctest::Approx(50));
    CHECK(pos.y == doctest::Approx(-25));
    CHECK(pos.z == doctest::Approx(0).epsilon(1e-3));
    CHECK(pl["animated"] == false);
    // The rotator reproduces the swapped local axes: UE X = S(M x), UE Y = S(M z), UE Z = S(M y).
    const Mat4 M = Mat4::trs(Vec3(0.5f, 0, -0.25f), Vec3(0, 30, 0), Vec3(1));
    auto S = [](Vec3 a) { return Vec3(a.x, a.z, a.y); };
    const Vec3 want[3] = {S(M.transformDir(Vec3(1, 0, 0))), S(M.transformDir(Vec3(0, 0, 1))), S(M.transformDir(Vec3(0, 1, 0)))};
    Vec3 got[3];
    ueAxes(pl["rotation_ue"]["pitch"].get<double>(), pl["rotation_ue"]["yaw"].get<double>(), pl["rotation_ue"]["roll"].get<double>(), got);
    for (int i = 0; i < 3; ++i) {
        CAPTURE(i);
        CHECK(length(got[i] - want[i]) <= 1e-3f);
    }

    // The manifest copy of the layer has no curves; the effect's duration covers the volume layer.
    bool found = false;
    for (const json& ml : x.meta["layers"])
        if (ml["name"] == "jet") {
            found = true;
            CHECK_FALSE(ml.contains("curves"));
            CHECK(ml["volume"]["placement"] == pl);
        }
    CHECK(found);
    CHECK(x.fx["duration_seconds"].get<double>() + 1e-6 >= (*L)["start_seconds"].get<double>() + (*L)["duration_seconds"].get<double>());
}

TEST_CASE("REQ-FXVOL-031: VDB sequence") {
    Opts o;
    o.flame = true;
    const VolExport x = exportJet("vdb_seq", o);
    const fs::path folder = fs::path(x.dir) / "VDB_FX_Jet_jet";
    for (int i = 0; i < 6; ++i) {
        char n[64];
        std::snprintf(n, sizeof n, "VDB_FX_Jet_jet_%04d.vdb", i);
        CHECK_MESSAGE(fs::exists(folder / n), n);
    }
    CHECK_FALSE(fs::exists(folder / "VDB_FX_Jet_jet_0006.vdb"));
    REQUIRE(x.sv.is_object());
    CHECK(x.sv["path"] == "VDB_FX_Jet_jet/VDB_FX_Jet_jet_0000.vdb");
    const json& m = x.sv["meta"];
    CHECK(m["frames"] == 6);
    CHECK(m["fps"].get<double>() == doctest::Approx(15));
    CHECK(m["start_frame"] == 2);
    CHECK(m["density_grid"] == "density_float");
    CHECK(m["svt_channels"]["density_float"] == "A.r");
    CHECK(m["svt_formats"]["A"] == "float16");
    std::set<std::string> grids;
    for (const json& g : m["grids"]) grids.insert(g["name"].get<std::string>());
    CHECK(grids.count("density_float"));
    CHECK(grids.count("temperature"));
    CHECK(grids.count("flame"));

    // Round trip of the first file against the cooked density at frame 2 (local space, Unreal axes, cm).
    TestGraph t;
    Node& sim = t.add("sim.smoke3d", {{"resolution", 10}, {"size", json::array({1, 1.5, 1})}, {"center", json::array({0, 0.75, 0})},
                                      {"source_center", json::array({0, 0.25, 0})}, {"source_radius", 0.25}, {"source_velocity", json::array({0, 2, 0})},
                                      {"pressure_iterations", 6}, {"combustion", true}},
                      "jet_sim");
    const VolumePtr den = t.volume(sim, 2, 0);
    const std::string bytes = readText((folder / "VDB_FX_Jet_jet_0000.vdb").string());
    vdb::DecodedFile file;
    std::string err;
    REQUIRE_MESSAGE(vdb::decode((const uint8_t*)bytes.data(), bytes.size(), file, &err), err);
    const vdb::DecodedGrid* g = nullptr;
    for (const auto& gg : file.grids)
        if (gg.name == "density_float") g = &gg;
    REQUIRE(g);
    CHECK(g->half);
    const Vec3 cs = den->cellSize();
    CHECK(g->voxel[0] == doctest::Approx(cs.x * 100).epsilon(1e-4));
    CHECK(g->voxel[1] == doctest::Approx(cs.z * 100).epsilon(1e-4));
    CHECK(g->voxel[2] == doctest::Approx(cs.y * 100).epsilon(1e-4));
    CHECK(g->translation[0] == doctest::Approx(den->bmin.x * 100).epsilon(1e-4));
    CHECK(g->translation[1] == doctest::Approx(den->bmin.z * 100).epsilon(1e-4));
    CHECK(g->translation[2] == doctest::Approx(den->bmin.y * 100).epsilon(1e-4));
    size_t over = 0, matched = 0;
    for (int z = 0; z < den->nz; ++z)
        for (int y = 0; y < den->ny; ++y)
            for (int xx = 0; xx < den->nx; ++xx) {
                const float d = den->data[den->index(xx, y, z)];
                const auto it = g->active.find({xx, z, y});
                if (d > 0.001f) {
                    ++over;
                    REQUIRE(it != g->active.end());
                }
                if (it != g->active.end()) {
                    ++matched;
                    CHECK(std::abs(it->second[0] - d) <= 1e-3f * std::max(1.0f, std::abs(d)));
                }
            }
    CHECK(over > 20);
    CHECK(matched >= over);

    SUBCASE("stale files are removed") {
        Opts shorter = o;
        shorter.endFrame = 6;
        shorter.dir = x.dir;
        const VolExport y = exportJet("", shorter);
        CHECK(fs::exists(folder / "VDB_FX_Jet_jet_0002.vdb"));
        CHECK_FALSE(fs::exists(folder / "VDB_FX_Jet_jet_0003.vdb"));
        CHECK(y.sv["meta"]["frames"] == 3);
    }
    SUBCASE("ue_output flipbook writes no VDB") {
        Opts f;
        f.ueOutput = "flipbook";
        const VolExport y = exportJet("vdb_none", f);
        CHECK_FALSE(fs::exists(fs::path(y.dir) / "VDB_FX_Jet_jet"));
        CHECK(y.sv.is_null());
        const json* L = layerNamed(y.fx, "jet");
        REQUIRE(L);
        CHECK_FALSE((*L)["volume"].contains("vdb"));
        CHECK((*L)["volume"].contains("flipbook_layer"));
    }
}

TEST_CASE("REQ-FXVOL-032: volume material plan") {
    Opts o;
    o.flame = true;
    const VolExport x = exportJet("material", o);
    REQUIRE(x.sv.is_object());
    const json& plan = x.sv["meta"]["material"];
    CHECK(plan["name"] == "M_VDB_FX_Jet_jet");
    CHECK(plan["material_props"]["material_domain"]["members"][0] == "MD_VOLUME");
    CHECK(plan["material_props"]["used_with_heterogeneous_volumes"] == true);
    CHECK(plan["blend_mode"]["members"][0] == "BLEND_ADDITIVE");
    const json* svt = planNode(plan, "MaterialExpressionSparseVolumeTextureSampleParameter", "SparseVolumeTexture");
    REQUIRE(svt);
    CHECK((*svt)["texture_property"] == "sparse_volume_texture");
    CHECK((*svt)["texture"]["asset"] == "VDB_FX_Jet_jet");
    // Per-voxel units: DensityScale = density_scale x voxel_m.
    const json& vs = x.sv["meta"]["voxel_size"];
    const double voxelM = std::cbrt(vs[0].get<double>() * vs[1].get<double>() * vs[2].get<double>()) * 0.01;
    const json* ds = planNode(plan, "MaterialExpressionScalarParameter", "DensityScale");
    REQUIRE(ds);
    CHECK((*ds)["props"]["default_value"].get<double>() == doctest::Approx(6 * voxelM).epsilon(1e-4));
    const json* es = planNode(plan, "MaterialExpressionScalarParameter", "EmissionScale");
    REQUIRE(es);
    CHECK((*es)["props"]["default_value"].get<double>() == doctest::Approx(0.5 * 6 * voxelM).epsilon(1e-4));
    const json* fi = planNode(plan, "MaterialExpressionScalarParameter", "FlameIntensity");
    REQUIRE(fi);
    CHECK((*fi)["props"]["default_value"].get<double>() == doctest::Approx(10 * voxelM).epsilon(1e-4));
    const json* alb = planNode(plan, "MaterialExpressionVectorParameter", "SmokeAlbedo");
    REQUIRE(alb);
    const json& ac = (*alb)["props"]["default_value"]["linear_color"];
    CHECK(ac[0].get<double>() == doctest::Approx(0.8));
    CHECK(ac[1].get<double>() == doctest::Approx(0.7));
    CHECK(ac[2].get<double>() == doctest::Approx(0.6));
    CHECK(planOutput(plan, "MP_SUBSURFACE_COLOR"));
    CHECK(planOutput(plan, "MP_BASE_COLOR"));
    CHECK(planOutput(plan, "MP_EMISSIVE_COLOR"));
    const json* lut = planNode(plan, "MaterialExpressionTextureSampleParameter2D", "EmissionLUT");
    REQUIRE(lut);
    CHECK((*lut)["texture"]["role"] == "volume_emission");
    const json* lutFile = manifestFile(x.manifest, "texture", "T_FX_Jet_jet_EmissionLUT");
    REQUIRE(lutFile);
    CHECK((*lutFile)["meta"]["role"] == "volume_emission");
    // The layer gets no effect (Niagara) material; the flipbook sprite layer does.
    for (const json& p : x.meta["materials"]) CHECK(p["layer"] != "jet");
    bool flip = false;
    for (const json& p : x.meta["materials"]) flip = flip || p["layer"] == "jet_Flipbook";
    CHECK(flip);
    // Density only: no emission output.
    {
        TestGraph t;
        Node& sim = t.add("sim.smoke3d", {{"resolution", 8}, {"pressure_iterations", 4}}, "s");
        Node& vol = t.add("fx.volume", {{"duration", 4}, {"ue_output", "vdb"}}, "puff");
        t.link(sim, "density", vol, "density");
        Node& out = t.add("out.effect", {{"name", "Puff"}, {"start_frame", 0}, {"end_frame", 2}}, "o");
        t.link(vol, out, 0);
        const std::string dir = freshDir("material_plain");
        ExportSink sink;
        sink.directory = dir;
        t.eval.runExport(out.id, 0, sink);
        const json m = writeExportPackage(dir, t.graph.settings, sink.files);
        const json* e = manifestFile(m, "sparse_volume", "VDB_FX_Puff_puff");
        REQUIRE(e);
        CHECK_FALSE(planOutput((*e)["meta"]["material"], "MP_EMISSIVE_COLOR"));
        CHECK(manifestFile(m, "texture", "EmissionLUT") == nullptr);
    }
}

TEST_CASE("REQ-FXVOL-033: flipbook fallback") {
    const VolExport x = exportJet("flipbook");
    const std::string atlasPath = (fs::path(x.dir) / "T_FX_Jet_jet_SubUV2x2.exr").string();
    REQUIRE(fs::exists(atlasPath));
    std::string err;
    const auto atlas = loadImageFile(atlasPath, false, &err);
    REQUIRE_MESSAGE(atlas, err);
    CHECK(atlas->width == 64);
    CHECK(atlas->height == 64);
    // Every cell shows the volume (premultiplied: rgb <= alpha x emissive scale), and the cells change over time.
    double cellA[4] = {0, 0, 0, 0};
    for (int y = 0; y < 64; ++y)
        for (int xx = 0; xx < 64; ++xx) cellA[(y / 32) * 2 + xx / 32] += atlas->at(xx, y).w;
    for (double a : cellA) CHECK(a > 5.0);
    CHECK(cellA[0] != doctest::Approx(cellA[3]));
    const json* fm = manifestFile(x.manifest, "flipbook", "T_FX_Jet_jet_SubUV2x2");
    REQUIRE(fm);
    CHECK((*fm)["meta"]["sub_uv"]["columns"] == 2);
    CHECK((*fm)["meta"]["sub_uv"]["rows"] == 2);
    CHECK((*fm)["meta"]["sub_uv"]["frames"] == 4);
    CHECK((*fm)["meta"]["sub_uv"]["premultiplied"] == true);
    CHECK((*fm)["meta"]["emissive_scale"].get<double>() >= 1.0);

    const json* S = layerNamed(x.fx, "jet_Flipbook");
    REQUIRE(S);
    CHECK((*S)["type"] == "sprite");
    CHECK((*S)["material"]["blend"] == "premultiplied");
    CHECK((*S)["material"]["lit"] == false);
    CHECK((*S)["material"]["subuv"]["columns"] == 2);
    CHECK((*S)["material"]["subuv"]["rows"] == 2);
    CHECK((*S)["textures"]["color"]["asset"] == "T_FX_Jet_jet_SubUV2x2");
    CHECK((*S)["textures"]["color"]["source_node"] == "jet");
    const json& fr = (*S)["curves"]["frame"];
    REQUIRE(fr.size() >= 2);
    CHECK(fr.front().get<double>() == 0.0);
    CHECK(fr.back().get<double>() == 3.0);
    for (size_t i = 1; i < fr.size(); ++i) CHECK(fr[i].get<double>() >= fr[i - 1].get<double>());
    CHECK((*S)["curves"]["size"][0].get<double>() > 0.1);
    // material_target: particles -> one sprite plan for the flipbook layer; both -> plus a standalone plan.
    auto plansFor = [](const json& meta, const std::string& layer) {
        int n = 0;
        for (const json& p : meta["materials"]) n += p["layer"] == layer ? 1 : 0;
        return n;
    };
    CHECK(plansFor(x.meta, "jet_Flipbook") == 1);
    Opts both;
    both.target = "both";
    const VolExport y = exportJet("flipbook_both", both);
    CHECK(plansFor(y.meta, "jet_Flipbook") == 2);
    bool standalone = false;
    for (const json& p : y.meta["materials"]) standalone = standalone || contains(p["name"].get<std::string>(), "jet_Flipbook_Standalone");
    CHECK(standalone);
    Opts vdbOnly;
    vdbOnly.ueOutput = "vdb";
    const VolExport z = exportJet("flipbook_none", vdbOnly);
    CHECK_FALSE(fs::exists(fs::path(z.dir) / "T_FX_Jet_jet_SubUV2x2.exr"));
    CHECK(layerNamed(z.fx, "jet_Flipbook") == nullptr);
    CHECK_FALSE((*layerNamed(z.fx, "jet"))["volume"].contains("flipbook_layer"));
}

// The flipbook's brightness in UE: atlas RGB x particle colour x the sprite material's Emissive default, which the
// import script multiplies by the atlas' emissive_scale (effect_flipbook_notes in import_to_unreal.py). With emission
// only (albedo 0) the preview is linear in the emissive multiplier, so a dim export that needs no HDR scaling gives
// the raw render and a 40x brighter export must come out 40x as bright, not 40 x emissive_scale^2.
namespace {
struct FlipNet {
    std::shared_ptr<Image> atlas;
    double emissiveScale = 1, particle = 1, emissiveDefault = 1, scriptScale = -1;
    double factor() const { return particle * emissiveDefault * emissiveScale; }
};
FlipNet flipNet(const VolExport& x) {
    FlipNet n;
    std::string err;
    n.atlas = loadImageFile((fs::path(x.dir) / "T_FX_Jet_jet_SubUV2x2.exr").string(), false, &err);
    REQUIRE_MESSAGE(n.atlas, err);
    const json* fm = manifestFile(x.manifest, "flipbook", "T_FX_Jet_jet_SubUV2x2");
    REQUIRE(fm);
    n.emissiveScale = (*fm)["meta"].value("emissive_scale", 1.0);
    const json* S = layerNamed(x.fx, "jet_Flipbook");
    REQUIRE(S);
    const json& pc = (*S)["curves"]["particle_color"];
    REQUIRE(pc.size() >= 2);
    n.particle = pc[0][0].get<double>();
    for (const json& c : pc)
        for (int k = 0; k < 3; ++k) CHECK(c[k].get<double>() == doctest::Approx(n.particle));
    const json* plan = nullptr;
    for (const json& p : x.meta["materials"])
        if (p["layer"] == "jet_Flipbook") plan = &p;
    REQUIRE(plan);
    if (const json* e = planNode(*plan, "MaterialExpressionScalarParameter", "Emissive")) n.emissiveDefault = e->at("props").value("default_value", 1.0);
    if (havePython()) { // the factor the generated import script really applies to the Emissive default
        const std::string driver = (fs::path(x.dir) / "scale_driver.py").string();
        std::ofstream(driver) << R"PY(
import sys, types, json, os
unreal = types.ModuleType("unreal")
def module_getattr(n):
    if n.startswith("__"): raise AttributeError(n)
    return type(n, (), {})
unreal.__getattr__ = module_getattr
sys.modules["unreal"] = unreal
g = {"__name__": "vfx_import", "__file__": sys.argv[1]}
exec(compile(open(sys.argv[1]).read(), sys.argv[1], "exec"), g)
m = json.load(open(sys.argv[2]))
flipbooks = {f["meta"]["name"]: f["meta"] for f in m["files"] if f["kind"] == "flipbook"}
for f in m["files"]:
    if f["kind"] == "effect":
        for p in f["meta"]["materials"]:
            if p.get("layer") == "jet_Flipbook":
                print(g["effect_flipbook_notes"](p, flipbooks)[0])
)PY";
        const std::string outFile = (fs::path(x.dir) / "scale_out.txt").string();
        const std::string cmd = "python3 -I \"" + driver + "\" \"" + (fs::path(x.dir) / "import_to_unreal.py").string() + "\" \"" +
                                (fs::path(x.dir) / "export_manifest.json").string() + "\" > \"" + outFile + "\"";
        REQUIRE(std::system(cmd.c_str()) == 0);
        n.scriptScale = std::stod(readText(outFile));
        CHECK(n.scriptScale == doctest::Approx(n.emissiveScale).epsilon(1e-6));
    }
    return n;
}
} // namespace

TEST_CASE("REQ-FXVOL-033: the flipbook fallback has the preview's brightness in UE") {
    Opts dim;
    dim.ueOutput = "flipbook";
    dim.albedo = json::array({0, 0, 0, 1});
    dim.emissionScale = 0.2;
    Opts bright = dim;
    bright.emissive = 40;
    const VolExport xd = exportJet("flipbook_dim", dim), xb = exportJet("flipbook_bright", bright);
    const FlipNet d = flipNet(xd), b = flipNet(xb);
    REQUIRE(d.emissiveScale == 1.0); // no HDR scaling: the dim atlas is the raw render
    CHECK(d.factor() == doctest::Approx(1.0));
    CHECK(b.emissiveScale > 2.0);
    float atlasMax = 0;
    for (size_t i = 0; i < b.atlas->data.size(); i += 4)
        for (int c = 0; c < 3; ++c) atlasMax = std::max(atlasMax, b.atlas->data[i + c]);
    CHECK(atlasMax <= 1.0f + 2e-3f); // RGB was divided by emissive_scale
    CHECK(atlasMax >= 0.99f);
    MESSAGE("bright export: emissive_scale " << b.emissiveScale << ", particle colour " << b.particle << ", Emissive default "
                                             << b.emissiveDefault << " (import script x" << b.scriptScale << ")");
    double worst = 0;
    int n = 0;
    for (int y = 0; y < d.atlas->height; ++y)
        for (int x = 0; x < d.atlas->width; ++x) {
            const Vec4 pd = d.atlas->at(x, y), pb = b.atlas->at(x, y);
            for (int c = 0; c < 3; ++c) {
                const double raw = 40.0 * pd[c] * d.factor();
                if (raw < 0.05) continue;
                const double ue = pb[c] * b.factor();
                worst = std::max(worst, std::abs(ue / raw - 1.0));
                ++n;
            }
        }
    MESSAGE("UE brightness / preview over " << n << " channel values: worst relative error " << worst);
    CHECK(n > 50);
    CHECK(worst < 5e-3);
}

TEST_CASE("REQ-FXVOL-033: a scene layer named like the flipbook layer is an error") {
    Opts o;
    o.flashName = "jet_Flipbook";
    try {
        exportJet("flipbook_clash", o);
        FAIL("the export should fail");
    } catch (const std::exception& e) {
        const std::string what = e.what();
        CHECK(contains(what, "jet_Flipbook"));
        CHECK(contains(what, "already has a layer of that name"));
    }
    o.ueOutput = "vdb"; // no flipbook layer: no clash
    const VolExport x = exportJet("flipbook_clash_vdb", o);
    CHECK(layerNamed(x.fx, "jet_Flipbook") != nullptr); // the sprite keeps its name
}

TEST_CASE("REQ-FXVOL-030: a sheared or mirrored placement is reported") {
    auto warned = [](const VolExport& x) {
        int n = 0;
        for (const std::string& w : x.warnings) n += contains(w, "volume layer 'jet'") && contains(w, "cannot represent") ? 1 : 0;
        return n;
    };
    CHECK(warned(exportJet("shear_none")) == 0); // rotated, uniform scale
    Opts uniform;
    uniform.postScale = json::array({2, 2, 2});
    CHECK(warned(exportJet("shear_uniform", uniform)) == 0);
    Opts shear;
    shear.postScale = json::array({2, 1, 1}); // non-uniform after the 30 degree rotation
    const VolExport s = exportJet("shear_yes", shear);
    CHECK(warned(s) == 1); // once per layer
    bool word = false;
    for (const std::string& w : s.warnings) word = word || contains(w, "sheared");
    CHECK(word);
    Opts mirror;
    mirror.postScale = json::array({-1, 1, 1});
    const VolExport m = exportJet("shear_mirror", mirror);
    CHECK(warned(m) == 1);
}

TEST_CASE("REQ-FXVOL-034: Niagara steps, editor checks and the import script") {
    const VolExport x = exportJet("steps");
    std::string line;
    int lines = 0;
    for (const json& s : x.fx["niagara_steps"])
        if (contains(s.get<std::string>(), "Volume 'jet'")) {
            line = s.get<std::string>();
            ++lines;
        }
    CHECK(lines == 1);
    for (const char* w : {"Heterogeneous Volume", "(50.0, -25.0,", "rotation pitch", "scale (", "M_VDB_FX_Jet_jet", "Frame Rate 15", "Play()",
                          "Composite with Translucency", "either this actor or the flipbook emitter 'jet_Flipbook'"})
        CHECK_MESSAGE(contains(line, w), w << " in " << line);
    auto anyHas = [](const json& a, const char* w) {
        for (const json& v : a)
            if (v.is_string() && contains(v.get<std::string>(), w)) return true;
        return false;
    };
    CHECK(anyHas(x.meta["editor_checks"], "M_VDB_FX_"));
    CHECK(anyHas(x.meta["editor_checks"], "Composite with Translucency"));
    CHECK(anyHas(x.meta["editor_checks"], "_Flipbook"));
    Opts none;
    none.volume = false;
    const VolExport plain = exportJet("steps_plain", none);
    CHECK_FALSE(anyHas(plain.meta["editor_checks"], "volume"));

    if (!havePython()) {
        MESSAGE("python3 not found: skipping the stub run");
        return;
    }
    const std::string script = (fs::path(x.dir) / "import_to_unreal.py").string();
    REQUIRE(fs::exists(script));
    REQUIRE(std::system(("python3 -I -m py_compile \"" + script + "\"").c_str()) == 0);
    const std::string driver = (fs::path(x.dir) / "driver.py").string();
    std::ofstream(driver) << R"PY(
import sys, types, json, os
os.environ["VFXTOOL_VDB_IMPORT"] = "0"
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
materials = {}
class Obj:
    def __init__(self, name="obj"): self.props = {}; self.name = name
    def set_editor_property(self, k, v): self.props[k] = v
    def get_editor_property(self, k): return self.props.get(k)
    def get_name(self): return self.name
    def get_path_name(self): return "/Game/Test/" + self.name + "." + self.name
class Lib:
    @staticmethod
    def delete_all_material_expressions(m): pass
    @staticmethod
    def create_material_expression(m, cls, x, y):
        created.append([m.get_name(), cls.__name__])
        return Obj(cls.__name__)
    @staticmethod
    def connect_material_expressions(a, ao, b, bi): return True
    @staticmethod
    def connect_material_property(a, ao, p): return True
    @staticmethod
    def layout_material_expressions(m): pass
    @staticmethod
    def recompile_material(m): pass
class Tools:
    def create_asset(self, name, dest, cls, factory):
        o = Obj(name)
        materials[name] = o.props
        return o
class LinearColor:
    def __init__(self, *a): self.a = a
unreal.MaterialEditingLibrary = Lib
unreal.MaterialFactoryNew = lambda: None
unreal.Material = object
unreal.LinearColor = LinearColor
unreal.AssetToolsHelpers = types.SimpleNamespace(get_asset_tools=lambda: Tools())
unreal.EditorAssetLibrary = types.SimpleNamespace(does_asset_exist=lambda p: False, save_loaded_asset=lambda o, f: True)
unreal.load_asset = lambda p: None
unreal.log = unreal.log_warning = unreal.log_error = lambda m: None
sys.modules["unreal"] = unreal
g = {"__name__": "vfx_import", "__file__": sys.argv[1]}
exec(compile(open(sys.argv[1]).read(), sys.argv[1], "exec"), g)
manifest = json.load(open(sys.argv[2]))
out = {"sv": None, "effect": None}
for f in manifest["files"]:
    if f["kind"] == "sparse_volume":
        rec = {}
        svt, skip = g["import_sparse_volume"](os.path.join(os.path.dirname(sys.argv[2]), f["path"]), "/Game/Test", f["meta"], rec, {})
        out["sv"] = {"record": rec, "skip": skip, "imported": svt is not None}
    elif f["kind"] == "effect":
        rec = {}
        g["import_effect"](f["meta"], "/Game/Test", {}, rec)
        out["effect"] = rec
out["materials"] = {k: {kk: str(vv) for kk, vv in v.items()} for k, v in materials.items()}
out["created"] = created
print(json.dumps(out, default=str))
)PY";
    const std::string outFile = (fs::path(x.dir) / "stub_out.json").string();
    const std::string manifestPath = (fs::path(x.dir) / "export_manifest.json").string();
    REQUIRE(std::system(("python3 -I \"" + driver + "\" \"" + script + "\" \"" + manifestPath + "\" > \"" + outFile + "\"").c_str()) == 0);
    const json r = json::parse(readText(outFile));
    REQUIRE(r["sv"].is_object());
    CHECK(r["sv"]["imported"] == false);
    CHECK(contains(r["sv"]["skip"].get<std::string>(), "VFXTOOL_VDB_IMPORT=0"));
    CHECK(r["sv"]["record"]["material"] == "/Game/Test/M_VDB_FX_Jet_jet");
    CHECK(r["sv"]["record"]["steps"].size() == x.sv["meta"]["heterogeneous_volume_steps"].size());
    CHECK(r["materials"]["M_VDB_FX_Jet_jet"]["material_domain"] == "MaterialDomain.MD_VOLUME");
    CHECK(r["materials"]["M_VDB_FX_Jet_jet"]["used_with_heterogeneous_volumes"] == "True");
    bool svtExpr = false;
    for (const json& c : r["created"])
        svtExpr = svtExpr || (c[0] == "M_VDB_FX_Jet_jet" && c[1] == "MaterialExpressionSparseVolumeTextureSampleParameter");
    CHECK(svtExpr);
    REQUIRE(r["effect"].is_object());
    bool flipMat = false;
    for (const json& m : r["effect"]["materials"]) {
        CHECK(m["layer"] != "jet");
        if (m["layer"] == "jet_Flipbook") {
            flipMat = true;
            CHECK(contains(m["status"].get<std::string>(), "created"));
        }
    }
    CHECK(flipMat);
    CHECK(r["effect"]["niagara_steps"].size() == x.fx["niagara_steps"].size());
}

TEST_CASE("REQ-FXVOL-035: export invariance without volume layers") {
    // The same effect without the volume, and with a volume layer that is never visible in the exported range.
    Opts none;
    none.volume = false;
    const VolExport a = exportJet("inv_a", none);
    Opts hidden;
    hidden.volStart = 1000;
    const VolExport b = exportJet("inv_b", hidden);
    CHECK(readText((fs::path(a.dir) / "FX_Jet.json").string()) == readText((fs::path(b.dir) / "FX_Jet.json").string()));
    CHECK(readText((fs::path(a.dir) / "export_manifest.json").string()) == readText((fs::path(b.dir) / "export_manifest.json").string()));
    CHECK_FALSE(contains(readText((fs::path(b.dir) / "FX_Jet.json").string()), "\"volume\""));
    CHECK_FALSE(fs::exists(fs::path(b.dir) / "VDB_FX_Jet_jet"));
}

// Flow maps in the UE material plans (docs/spec/27-flowmap.md §5.2-5.3): the two-phase flow nodes of the particle
// and standalone plans, flowed erosion, the notes on the flow texture's settings and the classes / pins the plans
// use. The out.effect side (material.flow, textures.flow) is tested in tests/fx/test_fx_flow_export.cpp.
#include "test_util.h"

#include "export/export.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>

using namespace vfxtest;
namespace fs = std::filesystem;

namespace {

std::string freshDir(const std::string& name) {
    const fs::path p = fs::temp_directory_path() / "vfxtool_flow_plan_tests" / name;
    fs::remove_all(p);
    fs::create_directories(p);
    return p.string();
}

// ------------------------------------------------------------------ hand-written layers (plans)
json texRef(const char* asset, const char* role) { return {{"asset", asset}, {"out_node", "n"}, {"role", role}, {"exported", true}}; }

json flowJson(float noise = 0.0f, bool base = true, bool erosion = false) {
    return {{"strength", 0.3}, {"period_s", 0.5}, {"phase_noise", noise}, {"uv_scale", json::array({1, 1})}, {"uv_scroll", json::array({0, 0})},
            {"base", base}, {"erosion", erosion}};
}

json layer(const json& flow, bool withErosion, float softness = 0.1f) {
    json mat = {{"name", "M_FX_Flow_orb"},
                {"blend", "additive"},
                {"lit", false},
                {"two_sided", true},
                {"use_vertex_color", true},
                {"tint", json::array({1, 1, 1, 1})},
                {"emissive", 1.0},
                {"subuv", {{"columns", 1}, {"rows", 1}, {"frame_blend", true}}},
                {"motion_vectors", false},
                {"mv_strength", 0.05},
                {"uv_scale", json::array({1, 1})},
                {"uv_scroll", json::array({-1, 0})},
                {"uv_offset", json::array({0, 0})},
                {"depth_fade_m", 0.0},
                {"refraction", 0.0},
                {"six_way", false}};
    json tex = {{"color", texRef("T_Plasma", "color")}};
    if (withErosion) {
        mat["erosion"] = {{"softness", softness}, {"edge_color", json::array({0.2, 1, 3})}, {"edge_width", 0.08},
                          {"uv_scale", json::array({1, 1})}, {"uv_scroll", json::array({0, 0})}};
        tex["erosion"] = texRef("T_Tear", "mask");
    }
    if (!flow.is_null()) {
        mat["flow"] = flow;
        tex["flow"] = texRef("T_JetFlow", "flow");
    }
    return {{"name", "orb"},
            {"type", "sprite"},
            {"kind", "sprites"},
            {"start_seconds", 0.5},
            {"duration_seconds", 1.0},
            {"material", mat},
            {"textures", tex},
            {"standalone", {{"curves", texRef("T_Curves", "curves")}, {"samples", 8}, {"scale", false}}}};
}

json texMeta(const char* name, bool srgb, const char* compression, const char* address, int channels) {
    return {{"name", name}, {"node", "n"}, {"width", 16}, {"height", 16}, {"format", "png8"}, {"channels", channels}, {"srgb", srgb},
            {"compression", compression}, {"address", address}, {"mipmaps", true}, {"role", "flow"}};
}

struct Built {
    json manifest;
    json particles, standalone;
};

Built build(const json& L, const std::string& dirName, const json& flowMeta = json()) {
    const std::string dir = freshDir(dirName);
    json meta = {{"name", "FX_Flow"}, {"material_target", "both"}, {"duration_seconds", 2.0}, {"layers", json::array({L})}};
    std::vector<ExportedFile> files = {{(fs::path(dir) / "FX_Flow.json").string(), "effect", meta}};
    if (!flowMeta.is_null()) files.push_back({(fs::path(dir) / "T_JetFlow.png").string(), "texture", flowMeta});
    ProjectSettings settings;
    settings.name = "Flow";
    Built b;
    b.manifest = buildExportManifest(dir, settings, files);
    for (const json& e : b.manifest["files"])
        if (e["kind"] == "effect")
            for (const json& P : e["meta"]["materials"]) (P["target"] == "standalone" ? b.standalone : b.particles) = P;
    REQUIRE(b.particles.is_object());
    REQUIRE(b.standalone.is_object());
    return b;
}

struct PlanView {
    const json& plan;
    std::map<std::string, std::string> cls; // id -> class
    explicit PlanView(const json& p) : plan(p) {
        for (const json& n : p["nodes"]) cls[n["id"].get<std::string>()] = n["class"].get<std::string>();
    }
    std::vector<std::string> byParam(const char* name) const {
        std::vector<std::string> ids;
        for (const json& n : plan["nodes"])
            if (n["props"].value("parameter_name", std::string()) == name) ids.push_back(n["id"].get<std::string>());
        return ids;
    }
    bool param(const char* name) const { return !byParam(name).empty(); }
    int count(const char* c) const {
        int k = 0;
        for (const auto& [id, cl] : cls) k += cl == c;
        return k;
    }
    bool feature(const char* f) const {
        for (const json& v : plan["features"])
            if (v == f) return true;
        return false;
    }
    // The node linked into pin `in` of node `to` (and its output name).
    std::string input(const std::string& to, const char* in, std::string* out = nullptr) const {
        for (const json& l : plan["links"])
            if (l["to"] == to && l["in"] == in) {
                if (out) *out = l["out"].get<std::string>();
                return l["from"].get<std::string>();
            }
        return "";
    }
    std::vector<json> linksFrom(const std::string& from) const {
        std::vector<json> r;
        for (const json& l : plan["links"])
            if (l["from"] == from) r.push_back(l);
        return r;
    }
    bool noteHas(const char* s) const {
        for (const json& n : plan["notes"])
            if (n.get<std::string>().find(s) != std::string::npos) return true;
        return false;
    }
};

// Checks the two flowed samples of `param` (BaseTex / ErosionTex): UVs = Subtract(uv', Multiply(F, Frac)), blended
// by a LinearInterpolate whose Alpha is the Abs node w. Returns the Lerp id.
std::string checkFlowedPair(const PlanView& v, const char* param, const char* outPin) {
    const auto ids = v.byParam(param);
    REQUIRE(ids.size() == 2);
    std::string lerp;
    for (const std::string& s : ids) {
        const std::string sub = v.input(s, "UVs");
        REQUIRE(!sub.empty());
        CHECK(v.cls.at(sub) == "MaterialExpressionSubtract");
        const std::string off = v.input(sub, "B");
        REQUIRE(!off.empty());
        CHECK(v.cls.at(off) == "MaterialExpressionMultiply");
        const std::string ph = v.input(off, "B");
        REQUIRE(!ph.empty());
        CHECK(v.cls.at(ph) == "MaterialExpressionFrac");
        const std::string F = v.input(off, "A");
        REQUIRE(!F.empty());
        CHECK(v.cls.at(F) == "MaterialExpressionMultiply"); // (RG - 0.5) * FlowStrength * 2
        bool toLerp = false;
        for (const json& l : v.linksFrom(s))
            if (v.cls.at(l["to"].get<std::string>()) == "MaterialExpressionLinearInterpolate" && l["out"] == outPin) {
                toLerp = true;
                if (lerp.empty()) lerp = l["to"].get<std::string>();
                CHECK(l["to"] == lerp);
            }
        CHECK(toLerp);
    }
    REQUIRE(!lerp.empty());
    std::string a, b;
    v.input(lerp, "A", &a);
    v.input(lerp, "B", &b);
    CHECK(a == outPin);
    CHECK(b == outPin);
    const std::string w = v.input(lerp, "Alpha");
    REQUIRE(!w.empty());
    CHECK(v.cls.at(w) == "MaterialExpressionAbs");
    return lerp;
}

const std::map<std::string, std::set<std::string>>& verifiedPins() {
    static const std::map<std::string, std::set<std::string>> pins = {
        {"MaterialExpressionTime", {}},
        {"MaterialExpressionScalarParameter", {}},
        {"MaterialExpressionTextureCoordinate", {}},
        {"MaterialExpressionPanner", {"Coordinate", "Time", "Speed"}},
        {"MaterialExpressionMax", {"A", "B"}},
        {"MaterialExpressionDivide", {"A", "B"}},
        {"MaterialExpressionSubtract", {"A", "B"}},
        {"MaterialExpressionMultiply", {"A", "B"}},
        {"MaterialExpressionAdd", {"A", "B"}},
        {"MaterialExpressionTextureSampleParameter2D", {"UVs"}},
        {"MaterialExpressionComponentMask", {""}},
        {"MaterialExpressionFrac", {""}},
        {"MaterialExpressionAbs", {""}},
        {"MaterialExpressionLinearInterpolate", {"A", "B", "Alpha"}},
    };
    return pins;
}

std::multiset<std::string> classes(const json& plan) {
    std::multiset<std::string> s;
    for (const json& n : plan["nodes"]) s.insert(n["class"].get<std::string>());
    return s;
}

} // namespace

TEST_CASE("REQ-FLOW-021: the particle plan builds the two-phase flow on world Time") {
    const Built off = build(layer(json(), false), "particles_off");
    const Built b = build(layer(flowJson(), false), "particles_on");
    const PlanView v(b.particles);
    CHECK(v.param("FlowTex"));
    CHECK(v.param("FlowStrength"));
    CHECK(v.param("FlowPeriod"));
    CHECK_FALSE(v.param("FlowPhaseNoise"));
    CHECK_FALSE(v.feature("flow_phase_noise"));
    CHECK(PlanView(off.particles).count("MaterialExpressionTime") == 0);
    CHECK(v.count("MaterialExpressionTime") == 1);
    // FlowPeriod -> Max(0.001) -> Divide(Time, .)
    const std::string period = v.byParam("FlowPeriod")[0];
    std::string divide;
    for (const json& l : v.linksFrom(period)) {
        const std::string mx = l["to"].get<std::string>();
        REQUIRE(v.cls.at(mx) == "MaterialExpressionMax");
        for (const json& m : v.linksFrom(mx)) divide = m["to"].get<std::string>();
    }
    REQUIRE(!divide.empty());
    CHECK(v.cls.at(divide) == "MaterialExpressionDivide");
    CHECK(v.cls.at(v.input(divide, "A")) == "MaterialExpressionTime");
    const std::string lerp = checkFlowedPair(v, "BaseTex", "RGBA");
    // The blend is split into RGB and A by two masks that feed the rest of the material.
    int masks = 0;
    for (const json& l : v.linksFrom(lerp)) {
        const std::string m = l["to"].get<std::string>();
        if (v.cls.at(m) != "MaterialExpressionComponentMask") continue;
        ++masks;
        CHECK(!v.linksFrom(m).empty());
    }
    CHECK(masks == 2);
    CHECK(v.feature("flow_map"));
    CHECK(v.feature("texture"));
    CHECK(v.noteHas("world Time"));
    // Phase noise: FlowTex.B x FlowPhaseNoise added to the cycles.
    const Built n = build(layer(flowJson(0.8f), false), "particles_noise");
    const PlanView vn(n.particles);
    REQUIRE(vn.param("FlowPhaseNoise"));
    CHECK(vn.feature("flow_phase_noise"));
    const std::string ft = vn.byParam("FlowTex")[0];
    bool bOut = false;
    for (const json& l : vn.linksFrom(ft)) bOut = bOut || (l["out"] == "B" && vn.cls.at(l["to"].get<std::string>()) == "MaterialExpressionMultiply");
    CHECK(bOut);
    // A layer without a flow keeps exactly the old plan.
    const Built again = build(layer(json(), false), "particles_off_again");
    CHECK(again.particles == off.particles);
}

TEST_CASE("REQ-FLOW-022: the standalone plan runs the flow on the effect clock") {
    const Built off = build(layer(json(), false), "standalone_off");
    const Built b = build(layer(flowJson(), false), "standalone_on");
    const PlanView v(b.standalone);
    CHECK(v.count("MaterialExpressionTime") == PlanView(off.standalone).count("MaterialExpressionTime"));
    CHECK(v.count("MaterialExpressionTime") == 1);
    for (const std::string& c : classes(b.standalone)) {
        CHECK(c.find("MaterialExpressionParticle") == std::string::npos);
        CHECK(c != "MaterialExpressionDynamicParameter");
    }
    // The flow Divide's A is the te - LayerStart Subtract, which also feeds the LayerDuration divide.
    const std::string period = v.byParam("FlowPeriod")[0];
    std::string divide;
    for (const json& l : v.linksFrom(period))
        for (const json& m : v.linksFrom(l["to"].get<std::string>())) divide = m["to"].get<std::string>();
    REQUIRE(!divide.empty());
    const std::string age = v.input(divide, "A");
    REQUIRE(!age.empty());
    CHECK(v.cls.at(age) == "MaterialExpressionSubtract");
    CHECK(v.cls.at(v.input(age, "B")) == "MaterialExpressionScalarParameter");
    CHECK(v.byParam("LayerStart")[0] == v.input(age, "B"));
    const std::string ld = v.byParam("LayerDuration")[0];
    bool feedsLife = false;
    for (const json& l : v.linksFrom(age)) {
        const std::string to = l["to"].get<std::string>();
        if (to != divide && v.cls.at(to) == "MaterialExpressionDivide" && v.input(to, "B") == ld) feedsLife = true;
    }
    CHECK(feedsLife);
    checkFlowedPair(v, "BaseTex", "RGBA");
    CHECK(v.noteHas("effect clock"));
}

TEST_CASE("REQ-FLOW-023: flowed erosion blends two ErosionTex lookups before the mask and the edge band") {
    for (float softness : {0.1f, 0.0f}) {
        CAPTURE(softness);
        const Built off = build(layer(json(), true, softness), softness > 0 ? "ero_off_soft" : "ero_off_hard");
        const Built b = build(layer(flowJson(0.0f, false, true), true, softness), softness > 0 ? "ero_soft" : "ero_hard");
        for (const json* P : {&b.particles, &b.standalone}) {
            const PlanView v(*P);
            CAPTURE((*P)["target"].get<std::string>());
            const std::string lerp = checkFlowedPair(v, "ErosionTex", "R");
            CHECK(v.byParam("BaseTex").size() == 1); // target erosion: the base is not flowed
            CHECK(v.feature("flow_erosion"));
            CHECK_FALSE(v.feature("flow_map"));
            // The mask (SmoothStep Value, or Step X at softness 0) and the band take the Lerp output "".
            std::multiset<std::string> to;
            for (const json& l : v.linksFrom(lerp)) {
                CHECK(l["out"] == "");
                to.insert(v.cls.at(l["to"].get<std::string>()) + ":" + l["in"].get<std::string>());
            }
            if (softness > 0) CHECK(to.count("MaterialExpressionSmoothStep:Value") == 1);
            else CHECK(to.count("MaterialExpressionStep:X") == 1);
            CHECK(to.count("MaterialExpressionSubtract:A") == 1); // (e - th) / EdgeWidth band
        }
        // The threshold source is unchanged: the same DynamicParameter / curves nodes and parameters.
        for (const char* prm : {"ErodeOffset", "EdgeWidth", "EdgeColor"}) {
            CHECK(PlanView(b.particles).param(prm) == PlanView(off.particles).param(prm));
            CHECK(PlanView(b.standalone).param(prm) == PlanView(off.standalone).param(prm));
        }
        CHECK(PlanView(b.particles).count("MaterialExpressionDynamicParameter") == PlanView(off.particles).count("MaterialExpressionDynamicParameter"));
    }
    // Both targets in one plan share one flow block (one FlowTex).
    const Built both = build(layer(flowJson(0.5f, true, true), true), "ero_both");
    const PlanView v(both.particles);
    CHECK(v.byParam("FlowTex").size() == 1);
    CHECK(v.byParam("BaseTex").size() == 2);
    CHECK(v.byParam("ErosionTex").size() == 2);
}

TEST_CASE("REQ-FLOW-024: notes for flow texture settings that break the decode") {
    struct Case {
        json meta;
        const char* note; // nullptr: no flow-texture note
    };
    const Case cases[] = {
        {texMeta("T_JetFlow", true, "bc7", "wrap", 3), "is sRGB"},
        {texMeta("T_JetFlow", false, "normalmap", "wrap", 3), "breaks the RG decode"},
        {texMeta("T_JetFlow", false, "grayscale", "wrap", 3), "breaks the RG decode"},
        {texMeta("T_JetFlow", false, "alpha", "wrap", 3), "breaks the RG decode"},
        {texMeta("T_JetFlow", false, "default", "wrap", 3), "BC1 quantises RG"},
        {texMeta("T_JetFlow", false, "bc7", "clamp", 3), "address clamp"},
        {texMeta("T_JetFlow", false, "bc7", "wrap", 1), "1 channel(s)"},
        {texMeta("T_JetFlow", false, "bc7", "wrap", 3), nullptr},
        {texMeta("T_JetFlow", false, "vector_displacement", "wrap", 4), nullptr},
    };
    int i = 0;
    for (const Case& c : cases) {
        CAPTURE(c.meta.dump());
        const Built b = build(layer(flowJson(0.5f), false), "notes_" + std::to_string(i++), c.meta);
        for (const json* P : {&b.particles, &b.standalone}) {
            const PlanView v(*P);
            if (c.note) {
                CHECK(v.noteHas(c.note));
            } else {
                CHECK_FALSE(v.noteHas("flow texture"));
            }
        }
    }
}

TEST_CASE("REQ-FLOW-025: the flow nodes use only verified classes and pins; the import script compiles") {
    const Built off = build(layer(json(), true), "pins_off");
    const Built b = build(layer(flowJson(0.7f, true, true), true), "pins_on");
    for (const auto& [on, ref] : {std::pair<const json*, const json*>{&b.particles, &off.particles}, {&b.standalone, &off.standalone}}) {
        CAPTURE((*on)["target"].get<std::string>());
        // Classes the flow adds are all verified ones.
        std::multiset<std::string> added = classes(*on);
        for (const std::string& c : classes(*ref)) {
            const auto it = added.find(c);
            if (it != added.end()) added.erase(it);
        }
        CHECK(!added.empty());
        for (const std::string& c : added) CHECK_MESSAGE(verifiedPins().count(c) == 1, c);
        // Every link into a node of a verified class uses one of its pins; sample outputs are UE's names.
        const PlanView v(*on);
        const std::set<std::string> sampleOuts = {"RGB", "R", "G", "B", "A", "RGBA"};
        for (const json& l : (*on)["links"]) {
            const std::string to = l["to"].get<std::string>(), from = l["from"].get<std::string>();
            REQUIRE(v.cls.count(to) == 1);
            REQUIRE(v.cls.count(from) == 1);
            const auto it = verifiedPins().find(v.cls.at(to));
            if (it != verifiedPins().end()) CHECK_MESSAGE(it->second.count(l["in"].get<std::string>()) == 1, v.cls.at(to) << " pin " << l["in"]);
            if (v.cls.at(from) == "MaterialExpressionTextureSampleParameter2D") CHECK(sampleOuts.count(l["out"].get<std::string>()) == 1);
        }
        // Max carries const_b (the period guard).
        for (const json& n : (*on)["nodes"])
            if (n["class"] == "MaterialExpressionMax") CHECK(n["props"]["const_b"].get<double>() == doctest::Approx(0.001));
    }
    const std::string py = buildUnrealImportScript(b.manifest);
    if (std::system("python3 --version > /dev/null 2>&1") != 0) {
        MESSAGE("python3 not found: skipping py_compile");
        return;
    }
    const std::string script = (fs::temp_directory_path() / "vfxtool_flow_plan_tests" / "pins_on" / "import_to_unreal.py").string();
    std::ofstream(script, std::ios::binary) << py;
    CHECK(std::system(("python3 -I -m py_compile \"" + script + "\"").c_str()) == 0);
}

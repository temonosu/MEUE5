// Toon dissolve in the UE material plans (docs/spec/25-toon.md REQ-TOON-041): erosion softness 0 becomes a
// Step (X = ErosionTex.R, Y = threshold) instead of SmoothStep(th, th), and edge_mode "hard" draws the edge
// band as 1 - Step(Y = th + EdgeWidth, X = ErosionTex.R). Applies to the particle, standalone and decal plans.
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
    const fs::path p = fs::temp_directory_path() / "vfxtool_toon_plan_tests" / name;
    fs::remove_all(p);
    fs::create_directories(p);
    return p.string();
}

json texRef(const char* asset, const char* role) { return {{"asset", asset}, {"out_node", "n"}, {"role", role}, {"exported", true}}; }

// One effect layer as out.effect writes it, with an erosion texture.
json layer(const std::string& name, const std::string& type, const json& erosion) {
    json L = {{"name", name},
              {"type", type},
              {"kind", type == "decal" ? "decal" : "sprites"},
              {"start_seconds", 0.0},
              {"duration_seconds", 1.0},
              {"material",
               {{"name", "M_FX_Toon_" + name},
                {"blend", "alpha"},
                {"lit", false},
                {"two_sided", true},
                {"use_vertex_color", true},
                {"tint", json::array({1, 1, 1, 1})},
                {"emissive", 1.0},
                {"subuv", {{"columns", 1}, {"rows", 1}, {"frame_blend", true}}},
                {"motion_vectors", false},
                {"mv_strength", 0.05},
                {"uv_scale", json::array({1, 1})},
                {"uv_scroll", json::array({0, 0})},
                {"uv_offset", json::array({0, 0})},
                {"erosion", erosion},
                {"depth_fade_m", 0.0},
                {"refraction", 0.0},
                {"six_way", false}}},
              {"textures", {{"color", texRef("T_Color", "color")}, {"erosion", texRef("T_Ero", "mask")}}},
              {"standalone", {{"curves", texRef("T_Curves", "curves")}, {"samples", 8}, {"scale", false}}}};
    if (type == "decal") L["decal"] = {{"affect_color", true}};
    return L;
}

json erosion(float softness, float edgeWidth, const char* edgeMode = nullptr) {
    json e = {{"softness", softness}, {"edge_color", json::array({3, 1, 0})}, {"edge_width", edgeWidth},
              {"uv_scale", json::array({1, 1})}, {"uv_scroll", json::array({0, 0})}};
    if (edgeMode) e["edge_mode"] = edgeMode;
    return e;
}

struct Built {
    json manifest;
    std::vector<json> plans;
};

// Manifest of one out.effect (material_target both) with a sprite and a decal layer.
Built build(const json& ero, const std::string& dirName) {
    const std::string dir = freshDir(dirName);
    json meta = {{"name", "FX_Toon"}, {"material_target", "both"}, {"duration_seconds", 1.0},
                 {"layers", json::array({layer("dissolve", "sprite", ero), layer("scorch", "decal", ero)})}};
    std::vector<ExportedFile> files = {{(fs::path(dir) / "FX_Toon.json").string(), "effect", meta}};
    ProjectSettings settings;
    settings.name = "Toon";
    Built b;
    b.manifest = buildExportManifest(dir, settings, files);
    for (const json& e : b.manifest["files"])
        if (e["kind"] == "effect")
            for (const json& P : e["meta"]["materials"]) b.plans.push_back(P);
    REQUIRE(b.plans.size() == 3); // particles + standalone for the sprite, one decal plan
    return b;
}

struct PlanView {
    const json& plan;
    std::map<std::string, std::string> cls; // id -> class
    std::string ero;                        // id of the ErosionTex sample
    explicit PlanView(const json& p) : plan(p) {
        for (const json& n : p["nodes"]) {
            cls[n["id"].get<std::string>()] = n["class"].get<std::string>();
            if (n["props"].value("parameter_name", std::string()) == "ErosionTex") ero = n["id"].get<std::string>();
        }
    }
    // Classes (and input pins) the ErosionTex R output feeds.
    std::multiset<std::string> fromEroR() const {
        std::multiset<std::string> s;
        for (const json& l : plan["links"])
            if (l["from"] == ero && l["out"] == "R") s.insert(cls.at(l["to"].get<std::string>()) + ":" + l["in"].get<std::string>());
        return s;
    }
    bool feature(const char* f) const {
        for (const json& v : plan["features"])
            if (v == f) return true;
        return false;
    }
    bool param(const char* name) const {
        for (const json& n : plan["nodes"])
            if (n["props"].value("parameter_name", std::string()) == name) return true;
        return false;
    }
    // The node linked into pin `in` of node `to`.
    std::string input(const std::string& to, const char* in) const {
        for (const json& l : plan["links"])
            if (l["to"] == to && l["in"] == in) return l["from"].get<std::string>();
        return "";
    }
};

std::string planName(const json& P) { return P["name"].get<std::string>() + " (" + P["target"].get<std::string>() + ")"; }

} // namespace

TEST_CASE("REQ-TOON-041: softness 0 uses Step, hard edge uses a Step band, the default plan is unchanged") {
    SUBCASE("default (soft) plan: SmoothStep mask and the fading band") {
        const Built b = build(erosion(0.1f, 0.08f), "soft");
        const Built explicitSoft = build(erosion(0.1f, 0.08f, "soft"), "soft_explicit");
        for (size_t i = 0; i < b.plans.size(); ++i) {
            CAPTURE(planName(b.plans[i]));
            CHECK(b.plans[i] == explicitSoft.plans[i]); // "soft" (and an absent key) give the same plan
            const PlanView v(b.plans[i]);
            REQUIRE(!v.ero.empty());
            const auto to = v.fromEroR();
            CHECK(to.count("MaterialExpressionSmoothStep:Value") == 1);
            CHECK(to.count("MaterialExpressionSubtract:A") == 1); // (R - th) / EdgeWidth band
            CHECK(to.count("MaterialExpressionStep:X") == 0);
            CHECK(v.param("ErosionSoftness"));
            CHECK(v.feature("erosion"));
            CHECK(v.feature("erosion_edge"));
            CHECK_FALSE(v.feature("erosion_hard"));
            CHECK_FALSE(v.feature("erosion_edge_hard"));
        }
    }
    SUBCASE("softness 0: Step(Y = th, X = R) instead of SmoothStep(th, th)") {
        const Built b = build(erosion(0.0f, 0.0f), "hard_mask");
        for (const json& P : b.plans) {
            CAPTURE(planName(P));
            const PlanView v(P);
            const auto to = v.fromEroR();
            CHECK(to.count("MaterialExpressionSmoothStep:Value") == 0);
            REQUIRE(to.count("MaterialExpressionStep:X") == 1);
            CHECK_FALSE(v.param("ErosionSoftness"));
            CHECK(v.feature("erosion"));
            CHECK(v.feature("erosion_hard"));
            CHECK_FALSE(v.feature("erosion_edge")); // edge width 0: no band
            // The Step's Y is the threshold node (the Add of the threshold source and ErodeOffset), and the Step
            // feeds the gated mask (Lerp B).
            for (const json& l : P["links"]) {
                if (!(l["from"] == v.ero && l["out"] == "R" && v.cls.at(l["to"].get<std::string>()) == "MaterialExpressionStep")) continue;
                const std::string st = l["to"].get<std::string>();
                const std::string y = v.input(st, "Y");
                REQUIRE(!y.empty());
                CHECK(v.cls.at(y) == "MaterialExpressionAdd");
                bool feedsLerp = false;
                for (const json& m : P["links"])
                    if (m["from"] == st && v.cls.at(m["to"].get<std::string>()) == "MaterialExpressionLinearInterpolate" && m["in"] == "B") feedsLerp = true;
                CHECK(feedsLerp);
            }
        }
    }
    SUBCASE("edge_mode hard: band = 1 - Step(Y = th + EdgeWidth, X = R)") {
        const Built b = build(erosion(0.1f, 0.08f, "hard"), "hard_edge");
        for (const json& P : b.plans) {
            CAPTURE(planName(P));
            const PlanView v(P);
            const auto to = v.fromEroR();
            CHECK(to.count("MaterialExpressionSmoothStep:Value") == 1); // the mask is still soft
            CHECK(to.count("MaterialExpressionSubtract:A") == 0);       // no fading band
            REQUIRE(to.count("MaterialExpressionStep:X") == 1);
            CHECK(v.param("EdgeWidth"));
            CHECK(v.param("EdgeColor"));
            CHECK(v.feature("erosion_edge"));
            CHECK(v.feature("erosion_edge_hard"));
            CHECK_FALSE(v.feature("erosion_hard"));
            for (const json& l : P["links"]) {
                if (!(l["from"] == v.ero && l["out"] == "R" && v.cls.at(l["to"].get<std::string>()) == "MaterialExpressionStep")) continue;
                const std::string st = l["to"].get<std::string>();
                const std::string y = v.input(st, "Y");
                REQUIRE(!y.empty());
                CHECK(v.cls.at(y) == "MaterialExpressionAdd");
                const std::string a = v.input(y, "A"), bw = v.input(y, "B");
                REQUIRE(!bw.empty());
                bool widthParam = false;
                for (const json& n : P["nodes"])
                    if (n["id"] == bw && n["props"].value("parameter_name", std::string()) == "EdgeWidth") widthParam = true;
                CHECK(widthParam);
                CHECK(v.cls.at(a) == "MaterialExpressionAdd"); // the threshold
                bool oneMinus = false;
                for (const json& m : P["links"])
                    if (m["from"] == st && v.cls.at(m["to"].get<std::string>()) == "MaterialExpressionOneMinus") oneMinus = true;
                CHECK(oneMinus);
            }
        }
    }
    SUBCASE("both: Step mask and Step band, and the import script still compiles") {
        const Built b = build(erosion(0.0f, 0.1f, "hard"), "both");
        for (const json& P : b.plans) {
            CAPTURE(planName(P));
            const PlanView v(P);
            const auto to = v.fromEroR();
            CHECK(to.count("MaterialExpressionStep:X") == 2);
            CHECK(to.count("MaterialExpressionSmoothStep:Value") == 0);
            CHECK(v.feature("erosion_hard"));
            CHECK(v.feature("erosion_edge_hard"));
        }
        const std::string py = buildUnrealImportScript(b.manifest);
        if (std::system("python3 --version > /dev/null 2>&1") != 0) {
            MESSAGE("python3 not found: skipping py_compile");
            return;
        }
        const std::string script = (fs::temp_directory_path() / "vfxtool_toon_plan_tests" / "both" / "import_to_unreal.py").string();
        std::ofstream(script, std::ios::binary) << py;
        CHECK(std::system(("python3 -I -m py_compile \"" + script + "\"").c_str()) == 0);
    }
}

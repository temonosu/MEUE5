// Flow maps in the out.effect export (docs/spec/27-flowmap.md §5.1): material.flow and textures.flow are written
// only when the flow is on, and an export whose flow is off is byte-identical to one without the flow map. The
// UE material plans are tested in tests/export/test_flow_plan.cpp.
#include "test_util.h"

#include "core/scene.h"
#include "export/export.h"

#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>

using namespace vfxtest;
namespace fs = std::filesystem;

namespace {

std::string freshDir(const std::string& name) {
    const fs::path p = fs::temp_directory_path() / "vfxtool_flow_export_tests" / name;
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

bool feature(const json& plan, const char* f) {
    for (const json& v : plan["features"])
        if (v == f) return true;
    return false;
}

// ------------------------------------------------------------------ graph-based export (out.effect)
struct EffectExport {
    std::string fxText; // FX_<name>.json bytes
    json fx;
    json meta; // manifest meta of the effect entry (with the material plans)
    std::vector<std::string> warnings;
};

EffectExport exportGraph(TestGraph& t, Node& out, const std::vector<Node*>& others, const std::string& dirName) {
    const std::string dir = freshDir(dirName);
    ExportSink sink;
    sink.directory = dir;
    for (Node* n : others) t.eval.runExport(n->id, 0, sink);
    t.eval.runExport(out.id, 0, sink);
    EffectExport r;
    for (const ExportedFile& f : sink.files)
        if (f.kind == "effect") {
            r.fxText = readText(f.path);
            r.fx = json::parse(r.fxText);
        }
    const json m = buildExportManifest(dir, t.graph.settings, sink.files);
    for (const json& e : m["files"])
        if (e["kind"] == "effect") r.meta = e["meta"];
    if (const NodeStatus* st = t.eval.status(out.id)) r.warnings = st->warnings;
    return r;
}

// A sprite layer with an exported texture, erosion and flow map; `connectFlow` false leaves the flowmap input open.
struct FlowGraph {
    TestGraph t;
    Node* sprite = nullptr;
    Node* out = nullptr;
    std::vector<Node*> exports;
    FlowGraph(bool connectFlow, bool exportFlow, std::initializer_list<std::pair<std::string, json>> params) {
        t.graph.settings.frameStart = 0;
        t.graph.settings.frameEnd = 5;
        Node& tex = t.add("img.noise", {{"width", 16}, {"height", 16}}, "plasma");
        Node& ero = t.add("img.noise", {{"width", 16}, {"height", 16}, {"seed", 3}}, "tear");
        Node& flow = t.add("img.flowmap", {{"width", 16}, {"height", 16}}, "jet_flow");
        sprite = &t.add("fx.sprite", {{"duration", 30}, {"erosion_over_life", json{{"interp", "linear"}, {"keys", json::array({json{{"pos", 0}, {"value", 0.3}}, json{{"pos", 1}, {"value", 0.6}}})}}}}, "orb");
        for (const auto& [k, v] : params) t.set(*sprite, k, v);
        t.link(tex, *sprite, 0);
        t.link(ero, *sprite, 2);
        if (connectFlow) t.link(flow, "image", *sprite, "flowmap");
        exports.push_back(&t.add("out.texture", {{"name", "Plasma"}}, "plasma_out"));
        t.link(tex, *exports.back(), 0);
        exports.push_back(&t.add("out.texture", {{"name", "Tear"}}, "tear_out"));
        t.link(ero, *exports.back(), 0);
        if (exportFlow) {
            exports.push_back(&t.add("out.texture", {{"name", "JetFlow"}, {"srgb", false}, {"compression", "bc7"}, {"channels", "rgb"}, {"role", "flow"}}, "flow_out"));
            t.link(flow, *exports.back(), 0);
        }
        out = &t.add("out.effect", {{"name", "FlowTest"}, {"material_target", "both"}}, "fx_out");
        t.link(*sprite, *out, 0);
    }
};

const json& firstLayer(const EffectExport& e) {
    REQUIRE(e.fx.contains("layers"));
    REQUIRE(e.fx["layers"].size() == 1);
    return e.fx["layers"][0];
}

} // namespace

TEST_CASE("REQ-FLOW-020: out.effect writes material.flow and textures.flow only when the flow is on") {
    SUBCASE("on: values, flags and the flow texture reference") {
        FlowGraph g(true, true, {{"flow_strength", 0.31234}, {"flow_period", 0.75}, {"flow_phase_noise", 0.5}, {"flow_target", "both"},
                                 {"flow_uv_scale", json::array({2, 1})}, {"flow_uv_scroll", json::array({0.1, 0})}});
        const EffectExport e = exportGraph(g.t, *g.out, g.exports, "on");
        const json& L = firstLayer(e);
        REQUIRE(L["material"].contains("flow"));
        const json& f = L["material"]["flow"];
        CHECK(f["strength"].get<double>() == doctest::Approx(0.3123));
        CHECK(f["period_s"].get<double>() == doctest::Approx(0.75));
        CHECK(f["phase_noise"].get<double>() == doctest::Approx(0.5));
        CHECK(f["uv_scale"] == json::array({2.0, 1.0}));
        CHECK(f["uv_scroll"][0].get<double>() == doctest::Approx(0.1));
        CHECK(f["base"] == true);
        CHECK(f["erosion"] == true);
        REQUIRE(L["textures"].contains("flow"));
        CHECK(L["textures"]["flow"]["role"] == "flow");
        CHECK(L["textures"]["flow"]["exported"] == true);
        CHECK(L["textures"]["flow"]["asset"] == "T_JetFlow");
        CHECK(L["textures"]["flow"]["source_node"] == "jet_flow");
        for (const std::string& w : e.warnings) CHECK(w.find("jet_flow") == std::string::npos);
        // Both plans (particles and standalone) carry the flow.
        REQUIRE(e.meta["materials"].size() == 2);
        for (const json& P : e.meta["materials"]) {
            CHECK(feature(P, "flow_map"));
            CHECK(feature(P, "flow_erosion"));
            CHECK(feature(P, "flow_phase_noise"));
        }
    }
    SUBCASE("target erosion: base false") {
        FlowGraph g(true, true, {{"flow_target", "erosion"}});
        const EffectExport e = exportGraph(g.t, *g.out, g.exports, "erosion");
        const json& f = firstLayer(e)["material"]["flow"];
        CHECK(f["base"] == false);
        CHECK(f["erosion"] == true);
    }
    SUBCASE("a flow source that no out.texture writes is reported") {
        FlowGraph g(true, false, {});
        const EffectExport e = exportGraph(g.t, *g.out, g.exports, "unresolved");
        CHECK(firstLayer(e)["textures"]["flow"]["exported"] == false);
        bool warned = false;
        for (const std::string& w : e.warnings) warned = warned || (w.find("jet_flow (flow)") != std::string::npos);
        CHECK(warned);
    }
}

TEST_CASE("REQ-FLOW-002: an export whose flow is off is byte-identical to one without the flow map") {
    FlowGraph plain(false, true, {});
    const EffectExport ref = exportGraph(plain.t, *plain.out, plain.exports, "plain");
    REQUIRE(!ref.fxText.empty());
    CHECK(!firstLayer(ref)["material"].contains("flow"));
    CHECK(!firstLayer(ref)["textures"].contains("flow"));
    SUBCASE("flow_strength 0") {
        FlowGraph g(true, true, {{"flow_strength", 0.0}});
        const EffectExport e = exportGraph(g.t, *g.out, g.exports, "zero");
        CHECK(e.fxText == ref.fxText);
        CHECK(e.meta["materials"] == ref.meta["materials"]);
    }
    SUBCASE("flipbook base with target base") {
        FlowGraph p2(false, true, {{"columns", 2}, {"rows", 2}});
        const EffectExport r2 = exportGraph(p2.t, *p2.out, p2.exports, "flip_plain");
        FlowGraph g(true, true, {{"columns", 2}, {"rows", 2}});
        const EffectExport e = exportGraph(g.t, *g.out, g.exports, "flip");
        CHECK(e.fxText == r2.fxText);
        CHECK(e.meta["materials"] == r2.meta["materials"]);
    }
}

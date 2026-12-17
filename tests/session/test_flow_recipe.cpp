// Flow-map recipe and guide (docs/spec/27-flowmap.md REQ-FLOW-040, 041). REQ-SESSION-008 already applies, cooks
// and exports every recipe; these tests check the flowed layers, their motion and the exported flow materials.
#include "session_test_util.h"

#include "core/image.h"
#include "core/scene.h"
#include "render/render.h"

#include <map>
#include <set>

using namespace sessiontest;

namespace {

ScenePtr displayScene(Session& s, double frame) {
    const Node* n = s.graph().find(s.graph().displayNode);
    REQUIRE(n != nullptr);
    DataPtr d = s.evaluator().cook(n->id, 0, frame);
    REQUIRE(d->type() == DataType::Scene);
    return std::static_pointer_cast<const Scene>(d);
}

std::map<std::string, SceneFlowUse> flowByLayer(Session& s, double frame) {
    std::map<std::string, SceneFlowUse> m;
    for (const SceneItem& it : displayScene(s, frame)->items) m[it.name] = sceneFlowUse(it.material);
    return m;
}

ImagePtr renderDisplay(Session& s, double frame, int size) {
    SceneRenderOptions o;
    o.width = o.height = size;
    return renderSceneCpu(*displayScene(s, frame), o);
}

// Mean absolute RGB change over the middle band of the image, where the beam is.
double beamChange(const Image& a, const Image& b) {
    double sum = 0;
    size_t n = 0;
    for (int y = a.height * 2 / 5; y < a.height * 3 / 5; ++y)
        for (int x = a.width / 5; x < a.width * 4 / 5; ++x) {
            const Vec4 p = a.at(x, y), q = b.at(x, y);
            sum += std::abs(p.x - q.x) + std::abs(p.y - q.y) + std::abs(p.z - q.z);
            ++n;
        }
    return sum / (double)(3 * n);
}

// The beams without their scrolling and jitter, so only the flow can move the texture between two frames.
void stillBeams(Session& s, double flowStrengthScale) {
    for (const char* beam : {"jet_core", "jet_body"}) {
        json p = {{"uv_scroll", json::array({0, 0})}, {"erosion_uv_scroll", json::array({0, 0})}, {"jitter_amplitude", 0}};
        if (flowStrengthScale == 0) p["flow_strength"] = 0;
        run(s, "set_params", {{"node", beam}, {"params", p}});
    }
}

} // namespace

TEST_CASE("REQ-FLOW-040: energy_cannon_flow recipe flows its beams and sprites and exports the flow materials") {
    Session s;
    run(s, "apply_recipe", {{"name", "energy_cannon_flow"}});
    {
        const auto charge = flowByLayer(s, 10);
        REQUIRE(charge.count("charge"));
        CHECK(charge.at("charge").base);
        const auto beams = flowByLayer(s, 30);
        REQUIRE(beams.count("jet_core"));
        REQUIRE(beams.count("jet_body"));
        REQUIRE(beams.count("impact"));
        CHECK(beams.at("jet_core").base);
        CHECK_FALSE(beams.at("jet_core").erosion);
        CHECK(beams.at("jet_body").base);
        CHECK(beams.at("jet_body").erosion);
        CHECK(beams.at("impact").base);
        // inspect_node summarises the flow of each item (only when it is on).
        const json sum = run(s, "inspect_node", {{"node", "cannon_fx"}, {"frame", 30}});
        int withFlow = 0;
        for (const json& it : sum["output"]["items"]) {
            if (!it.contains("flow")) {
                CHECK(it["name"] == "muzzle");
                continue;
            }
            ++withFlow;
            CHECK(it["flow"]["source"] == (it["name"] == "impact" ? "swirl_flow" : "jet_flow"));
            CHECK(it["flow"]["erosion"] == (it["name"] == "jet_body"));
        }
        CHECK(withFlow == 3);
    }
    // The flow moves the beams on its own: with scrolling and jitter off, frames 30 and 31 differ; the same recipe
    // with flow_strength 0 is (nearly) still.
    {
        Session f;
        run(f, "apply_recipe", {{"name", "energy_cannon_flow"}});
        stillBeams(f, 1);
        const double flowing = beamChange(*renderDisplay(f, 30, 160), *renderDisplay(f, 31, 160));
        Session z;
        run(z, "apply_recipe", {{"name", "energy_cannon_flow"}});
        stillBeams(z, 0);
        const double still = beamChange(*renderDisplay(z, 30, 160), *renderDisplay(z, 31, 160));
        MESSAGE("beam change 30 -> 31: flow " << flowing << ", flow_strength 0 " << still);
        CHECK(flowing > 0.001);
        CHECK(flowing > 3.0 * still);
    }
    // Export: material.flow on the flowed layers, the flow textures linear BC7 with role flow.
    s.graph().settings.frameStart = 16;
    s.graph().settings.frameEnd = 22;
    s.graph().touch();
    const fs::path dir = tempDir("flow_recipe_export");
    const json ex = run(s, "export_assets", {{"directory", dir.string()}});
    json fx;
    std::map<std::string, json> texMeta;
    for (const json& f : ex["files"]) {
        const fs::path p = f["path"].get<std::string>();
        if (p.filename() == "FX_FluidCannon.json") {
            std::ifstream in(p, std::ios::binary);
            fx = json::parse(in);
        }
    }
    REQUIRE(fx.is_object());
    std::set<std::string> flowed;
    for (const json& L : fx["layers"])
        if (L["material"].contains("flow")) {
            flowed.insert(L["name"].get<std::string>());
            CHECK(L["textures"]["flow"]["role"] == "flow");
            CHECK(L["textures"]["flow"]["exported"] == true);
        }
    for (const char* l : {"charge", "jet_core", "jet_body", "impact"}) CHECK_MESSAGE(flowed.count(l), l);
    std::ifstream mf(dir / "export_manifest.json", std::ios::binary);
    const json manifest = json::parse(mf);
    int flowTextures = 0;
    for (const json& e : manifest["files"]) {
        if (e["kind"] != "texture" || e["meta"].value("role", std::string()) != "flow") continue;
        ++flowTextures;
        CAPTURE(e["meta"]["name"].get<std::string>());
        CHECK(e["meta"]["srgb"] == false);
        CHECK(e["meta"]["compression"] == "bc7");
        CHECK(e["meta"]["address"] == "wrap");
    }
    CHECK(flowTextures == 2);
    // The plans build the flow (particle and standalone materials of every flowed layer).
    int flowPlans = 0;
    for (const json& e : manifest["files"])
        if (e["kind"] == "effect")
            for (const json& P : e["meta"]["materials"])
                for (const json& feat : P["features"]) flowPlans += feat == "flow_map";
    CHECK(flowPlans == 8);
}

TEST_CASE("REQ-FLOW-041: the workflows guide explains the flow-map inputs") {
    const std::string g = Session::guide("workflows");
    for (const char* s : {"flowmap", "flow_strength", "flow_target", "flow_period", "flow_phase_noise", "energy_cannon_flow", "along_u"})
        CHECK_MESSAGE(has(g, s), s);
}

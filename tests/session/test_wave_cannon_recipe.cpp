// Wave-cannon recipe (docs/spec/27-flowmap.md REQ-FLOW-042). REQ-SESSION-008 already applies, cooks and exports every
// recipe on a short frame range; this test checks the phases of the shot (charge, fire, impact, end), the flowed and
// volume layers and an export of the sustain phase.
#include "session_test_util.h"

#include "core/image.h"
#include "core/scene.h"
#include "render/render.h"

#include <fstream>
#include <map>

using namespace sessiontest;

namespace {

ScenePtr displayScene(Session& s, double frame) {
    const Node* n = s.graph().find(s.graph().displayNode);
    REQUIRE(n != nullptr);
    DataPtr d = s.evaluator().cook(n->id, 0, frame);
    REQUIRE(d->type() == DataType::Scene);
    return std::static_pointer_cast<const Scene>(d);
}

std::map<std::string, const SceneItem*> itemsByName(const Scene& sc) {
    std::map<std::string, const SceneItem*> m;
    for (const SceneItem& it : sc.items) m[it.name] = &it;
    return m;
}

size_t pointCount(const SceneItem* it) { return it && it->geometry ? it->geometry->pointCount() : 0; }

// World x extent of an item's geometry.
std::pair<float, float> xRange(const SceneItem& it) {
    REQUIRE(it.geometry);
    const BBox b = it.geometry->bounds();
    const Vec3 a = it.transform.transformPoint(b.min), c = it.transform.transformPoint(b.max);
    return {std::min(a.x, c.x), std::max(a.x, c.x)};
}

ImagePtr render96(const Scene& sc) {
    SceneRenderOptions o;
    o.width = o.height = 96;
    return renderSceneCpu(sc, o);
}

// Pixels that change by more than 0.05 (RGB sum) when the volume layer is removed.
size_t volumeFootprint(const ScenePtr& with) {
    auto without = std::make_shared<Scene>(*with);
    std::erase_if(without->items, [](const SceneItem& it) { return it.kind == SceneItemKind::Volume; });
    const auto a = render96(*with), b = render96(*without);
    size_t n = 0;
    for (int y = 0; y < a->height; ++y)
        for (int x = 0; x < a->width; ++x) {
            const Vec4 p = a->at(x, y), q = b->at(x, y);
            n += std::abs(p.x - q.x) + std::abs(p.y - q.y) + std::abs(p.z - q.z) > 0.05f ? 1 : 0;
        }
    return n;
}

} // namespace

TEST_CASE("REQ-FLOW-042: wave_cannon_complete recipe - charge, beam, volumetric impact, export") {
    Session s;
    run(s, "apply_recipe", {{"name", "wave_cannon_complete"}});
    CHECK(s.graph().settings.frameStart == 0);
    CHECK(s.graph().settings.frameEnd == 110);

    // Charge (frame 30): particles gathering, the flowed orb, closing rings and the vortex, a light; no beam yet.
    {
        const ScenePtr sc = displayScene(s, 30);
        const auto items = itemsByName(*sc);
        CHECK(pointCount(items.count("charge_motes") ? items.at("charge_motes") : nullptr) > 100);
        REQUIRE(items.count("charge_orb"));
        const SceneFlowUse orb = sceneFlowUse(items.at("charge_orb")->material);
        CHECK(orb.base);
        CHECK(items.at("charge_orb")->material.sources.flow == "swirl_flow");
        for (const char* n : {"charge_ring_3", "charge_vortex", "charge_core", "barrel", "tower", "barrel_coils"}) CHECK_MESSAGE(items.count(n), n);
        for (const char* n : {"beam_core", "beam_body", "blast_volume"}) CHECK_MESSAGE(!items.count(n), n);
        CHECK(sc->lights.size() == 2); // the sun and the charge light
    }
    // Fire: the beam shoots from the muzzle (x = -4) to the target (x = 3.8) between frames 40 and 44.
    {
        const auto i41 = itemsByName(*displayScene(s, 41));
        REQUIRE(i41.count("beam_core"));
        REQUIRE(i41.count("beam_head"));
        const auto [lo41, hi41] = xRange(*i41.at("beam_core"));
        CHECK(lo41 < -3.5f);
        CHECK(hi41 < 0.0f);
        const auto i46 = itemsByName(*displayScene(s, 46));
        const auto [lo46, hi46] = xRange(*i46.at("beam_core"));
        CHECK(lo46 < -3.5f);
        CHECK(hi46 > 3.5f);
        CHECK(!i46.count("beam_head"));
        for (const char* n : {"muzzle_shock_2", "muzzle_haze", "impact_flash", "ground_shock_1"}) CHECK_MESSAGE(i46.count(n), n);
    }
    // Sustain (frame 60): the flowed beam (body: base and erosion), spirals, arcs, the burning volume, decals, sparks.
    {
        const ScenePtr sc = displayScene(s, 60);
        const auto items = itemsByName(*sc);
        REQUIRE(items.count("beam_body"));
        const SceneFlowUse body = sceneFlowUse(items.at("beam_body")->material);
        CHECK(body.base);
        CHECK(body.erosion);
        CHECK(items.at("beam_body")->material.sources.flow == "jet_flow");
        CHECK(sceneFlowUse(items.at("beam_plasma")->material).base);
        CHECK(sceneFlowUse(items.at("impact_splash")->material).base);
        for (const char* n : {"beam_core", "beam_haze", "beam_arcs", "spiral_a", "spiral_b", "muzzle_glow", "scorch_decal", "crack_decal"})
            CHECK_MESSAGE(items.count(n), n);
        CHECK(pointCount(items.count("impact_sparks") ? items.at("impact_sparks") : nullptr) > 50);
        REQUIRE(items.count("blast_volume"));
        CHECK(items.at("blast_volume")->kind == SceneItemKind::Volume);
        CHECK(sc->lights.size() == 3); // the sun, the muzzle light and the impact light
        const size_t fp = volumeFootprint(sc);
        MESSAGE("volume footprint at frame 60: " << fp << " of 9216 px");
        CHECK(fp > 150);
    }
    // End (frame 100): the beam is gone, the smoke still stands (and is bigger than at the impact).
    {
        const ScenePtr sc = displayScene(s, 100);
        const auto items = itemsByName(*sc);
        for (const char* n : {"beam_core", "beam_body", "spiral_a", "impact_splash"}) CHECK_MESSAGE(!items.count(n), n);
        REQUIRE(items.count("blast_volume"));
        const size_t fp100 = volumeFootprint(sc), fp48 = volumeFootprint(displayScene(s, 48));
        MESSAGE("volume footprint: frame 48 " << fp48 << " px, frame 100 " << fp100 << " px");
        CHECK(fp100 > 2 * fp48);
    }

    // Export of the sustain phase (frames 58-61): every texture, the flowed materials, the volume (VDB + flipbook).
    s.graph().settings.frameStart = 58;
    s.graph().settings.frameEnd = 61;
    s.graph().touch();
    const fs::path dir = tempDir("wave_cannon_export");
    run(s, "export_assets", {{"directory", dir.string()}});
    REQUIRE(fs::exists(dir / "FX_WaveCannon.json"));
    std::ifstream fxf(dir / "FX_WaveCannon.json");
    const json fx = json::parse(fxf);
    CHECK(fx["material_target"] == "both");
    std::map<std::string, json> layers;
    for (const json& L : fx["layers"]) layers[L["name"].get<std::string>()] = L;
    for (const char* n : {"beam_core", "beam_plasma", "beam_body", "spiral_a", "blast_volume", "blast_volume_Flipbook", "scorch_decal", "impact_sparks"})
        CHECK_MESSAGE(layers.count(n), n);
    REQUIRE(layers.count("beam_body"));
    CHECK(layers["beam_body"]["material"]["flow"]["erosion"] == true);
    CHECK(layers["blast_volume"]["type"] == "volume");
    for (int f = 58; f <= 61; ++f) {
        char n[96];
        std::snprintf(n, sizeof n, "VDB_FX_WaveCannon_blast_volume/VDB_FX_WaveCannon_blast_volume_%04d.vdb", f - 58);
        CHECK_MESSAGE(fs::exists(dir / n), n);
    }
    for (const char* t : {"T_WaveCannonJetFlow.png", "T_WaveCannonSwirlFlow.png", "T_WaveCannonPlasma.png", "T_WaveCannonTear.png",
                          "T_WaveCannonScorch.png", "T_WaveCannonCracksN.png", "SM_WaveCannonBarrel.glb", "PC_WaveCannonSparks.hbjson"})
        CHECK_MESSAGE(fs::exists(dir / t), t);
    std::ifstream mf(dir / "export_manifest.json");
    const json manifest = json::parse(mf);
    int flowTextures = 0;
    bool volumePlan = false;
    for (const json& e : manifest["files"]) {
        const json meta = e.value("meta", json::object());
        if (e["kind"] == "texture" && meta.value("role", std::string()) == "flow") {
            ++flowTextures;
            CHECK(meta["srgb"] == false);
            CHECK(meta["compression"] == "bc7");
        }
        if (e["kind"] == "sparse_volume") volumePlan = volumePlan || meta["material"]["name"] == "M_VDB_FX_WaveCannon_blast_volume";
    }
    CHECK(flowTextures == 2);
    CHECK(volumePlan);
}

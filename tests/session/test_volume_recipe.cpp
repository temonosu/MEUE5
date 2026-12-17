// fx.volume recipe and guide (docs/spec/26-fx-volume.md §7: REQ-FXVOL-040, 041). REQ-SESSION-008 already applies, cooks
// and exports every recipe; these tests check the volume layer, the look of the jet and its export.
#include "session_test_util.h"

#include "core/image.h"
#include "core/scene.h"
#include "render/render.h"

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

ImagePtr renderScene128(const Scene& s) {
    SceneRenderOptions o;
    o.width = o.height = 128;
    return renderSceneCpu(s, o);
}

// The volume's footprint: pixels that change when the volume item is removed from the scene.
struct Footprint {
    size_t pixels = 0;
    double cx = 0; // mean x of the changed pixels
};
Footprint footprint(Session& s, double frame) {
    const ScenePtr with = displayScene(s, frame);
    auto without = std::make_shared<Scene>(*with);
    std::erase_if(without->items, [](const SceneItem& it) { return it.kind == SceneItemKind::Volume; });
    const auto a = renderScene128(*with), b = renderScene128(*without);
    Footprint f;
    double sx = 0;
    for (int y = 0; y < a->height; ++y)
        for (int x = 0; x < a->width; ++x) {
            const Vec4 p = a->at(x, y), q = b->at(x, y);
            if (std::abs(p.x - q.x) + std::abs(p.y - q.y) + std::abs(p.z - q.z) > 0.05f) {
                ++f.pixels;
                sx += x;
            }
        }
    f.cx = f.pixels ? sx / (double)f.pixels : 0.0;
    return f;
}

// Light grey smoke: bright and nearly colourless.
size_t smokePixels(const Image& im) {
    size_t n = 0;
    for (size_t i = 0; i < im.pixelCount(); ++i) {
        const float r = im.data[i * 4], g = im.data[i * 4 + 1], b = im.data[i * 4 + 2];
        const float mx = std::max({r, g, b}), mn = std::min({r, g, b});
        n += (mn > 0.55f && mx - mn < 0.12f) ? 1 : 0;
    }
    return n;
}

} // namespace

TEST_CASE("REQ-FXVOL-040: smoke_jet_volume recipe") {
    Session s;
    run(s, "apply_recipe", {{"name", "smoke_jet_volume"}});
    // The layers of the effect: the volume, the nozzle and post (opaque), the flash sprite and its light.
    {
        const ScenePtr sc = displayScene(s, 4);
        std::set<std::string> names;
        bool volume = false;
        for (const SceneItem& it : sc->items) {
            names.insert(it.name);
            volume = volume || (it.kind == SceneItemKind::Volume && it.name == "jet_volume");
        }
        CHECK(volume);
        for (const char* n : {"nozzle", "post", "muzzle_flash"}) CHECK_MESSAGE(names.count(n), n);
        CHECK_FALSE(sc->lights.empty());
    }
    // The jet grows along +X (to the right on screen) and reads as light grey smoke.
    const Footprint f6 = footprint(s, 6), f24 = footprint(s, 24);
    MESSAGE("volume footprint: frame 6 " << f6.pixels << " px (centre x " << f6.cx << "), frame 24 " << f24.pixels << " px (centre x " << f24.cx << ")");
    CHECK(f6.pixels > 30);
    CHECK(f24.pixels > 2 * f6.pixels);
    CHECK(f24.cx > f6.cx + 5);
    const size_t smoke = smokePixels(*renderScene128(*displayScene(s, 24)));
    MESSAGE("light grey smoke pixels at frame 24: " << smoke);
    CHECK(smoke > 300);

    // A short export: FX_SmokeJet.json with the volume layer, its VDB sequence, the flipbook atlas and the Volume material.
    s.graph().settings.frameEnd = s.graph().settings.frameStart + 4;
    s.graph().touch();
    const fs::path dir = tempDir("fxvol_recipe_export");
    run(s, "export_assets", {{"directory", dir.string()}});
    REQUIRE(fs::exists(dir / "FX_SmokeJet.json"));
    std::ifstream fxf(dir / "FX_SmokeJet.json");
    const json fx = json::parse(fxf);
    bool layer = false, flip = false;
    for (const json& L : fx["layers"]) {
        layer = layer || (L["name"] == "jet_volume" && L["type"] == "volume");
        flip = flip || L["name"] == "jet_volume_Flipbook";
    }
    CHECK(layer);
    CHECK(flip);
    for (int i = 0; i < 5; ++i) {
        char n[96];
        std::snprintf(n, sizeof n, "VDB_FX_SmokeJet_jet_volume/VDB_FX_SmokeJet_jet_volume_%04d.vdb", i);
        CHECK_MESSAGE(fs::exists(dir / n), n);
    }
    CHECK(fs::exists(dir / "T_FX_SmokeJet_jet_volume_SubUV4x4.exr"));
    std::ifstream mf(dir / "export_manifest.json");
    const json manifest = json::parse(mf);
    bool plan = false;
    for (const json& e : manifest["files"])
        if (e["kind"] == "sparse_volume") plan = plan || e["meta"]["material"]["name"] == "M_VDB_FX_SmokeJet_jet_volume";
    CHECK(plan);
}

TEST_CASE("REQ-FXVOL-041: the workflows guide explains volume layers") {
    const std::string g = Session::guide("workflows");
    for (const char* w : {"fx.volume", "ue_output", "volume_translucency", "Composite with Translucency", "smoke_jet_volume"})
        CHECK_MESSAGE(has(g, w), w);
}

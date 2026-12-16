// Decal recipes (ground_impact_decals, explosion_complete). Spec: docs/spec/24-decals.md §7 (REQ-DECAL-040, 041).
// REQ-SESSION-008 already applies, cooks and exports every recipe; these tests check the decal layers and the look.
#include "session_test_util.h"

#include "core/image.h"
#include "core/scene.h"
#include "render/render.h"

#include <set>

using namespace sessiontest;

namespace {

ImagePtr renderDisplay(Session& s, double frame, int size) {
    const Node* n = s.graph().find(s.graph().displayNode);
    REQUIRE(n != nullptr);
    DataPtr d = s.evaluator().cook(n->id, 0, frame);
    REQUIRE(d->type() == DataType::Scene);
    SceneRenderOptions o;
    o.width = o.height = size;
    return renderSceneCpu(*std::static_pointer_cast<const Scene>(d), o);
}

// Glowing orange pixels (lava cracks, embers): bright red well above blue.
size_t hotPixels(const Image& im) {
    size_t n = 0;
    for (size_t i = 0; i < im.pixelCount(); ++i) {
        const float r = im.data[i * 4], g = im.data[i * 4 + 1], b = im.data[i * 4 + 2];
        n += (r > 0.55f && r > 1.6f * b && g > 0.15f) ? 1 : 0;
    }
    return n;
}

std::set<std::string> decalLayers(Session& s, double frame) {
    const Node* n = s.graph().find(s.graph().displayNode);
    DataPtr d = s.evaluator().cook(n->id, 0, frame);
    std::set<std::string> names;
    for (const SceneItem& it : std::static_pointer_cast<const Scene>(d)->items)
        if (it.kind == SceneItemKind::Decal) names.insert(it.name);
    return names;
}

std::set<std::string> exportedAssets(Session& s, const std::string& dirName) {
    const fs::path dir = tempDir(dirName);
    const json ex = run(s, "export_assets", {{"directory", dir.string()}});
    std::set<std::string> files;
    for (const json& f : ex["files"]) files.insert(fs::path(f["path"].get<std::string>()).stem().string());
    return files;
}

} // namespace

TEST_CASE("REQ-DECAL-040: ground_impact_decals recipe") {
    Session s;
    run(s, "apply_recipe", {{"name", "ground_impact_decals"}});
    CHECK(decalLayers(s, 30) == std::set<std::string>{"scorch_decal", "crack_decal", "splat_decal"});
    // Cracks spread out and glow, then cool. The flash and the light are switched off so only the decals glow.
    run(s, "set_params", {{"node", "flash"}, {"params", {{"duration", 1}}}});
    run(s, "set_params", {{"node", "impact_light"}, {"params", {{"intensity", 0}}}});
    const size_t h5 = hotPixels(*renderDisplay(s, 5, 192));
    const size_t h30 = hotPixels(*renderDisplay(s, 30, 192));
    const size_t h80 = hotPixels(*renderDisplay(s, 80, 192));
    MESSAGE("hot pixels at 5 / 30 / 80: " << h5 << " / " << h30 << " / " << h80);
    CHECK(h30 > 200);
    CHECK(h30 > 2 * h5);
    CHECK(h80 * 5 < h30);
    // Every decal texture is exported, and the effect has three decal layers.
    const std::set<std::string> files = exportedAssets(s, "decal_recipe_gid");
    for (const char* t : {"T_ImpactCracks", "T_ImpactCracksN", "T_ImpactCracksGrowth", "T_ImpactCracksGlow", "T_ImpactScorch", "T_ImpactEmbers",
                          "T_ImpactSplat", "T_ImpactSplatN", "FX_GroundImpact"})
        CHECK_MESSAGE(files.count(t), t);
}

TEST_CASE("REQ-DECAL-041: explosion_complete has scorch and crack decals") {
    Session s;
    run(s, "apply_recipe", {{"name", "explosion_complete"}});
    s.graph().settings.frameEnd = s.graph().settings.frameStart + 3; // keep the smoke sim short
    s.graph().touch();
    CHECK(decalLayers(s, 3) == std::set<std::string>{"scorch_decal", "crack_decal"});
    const std::set<std::string> files = exportedAssets(s, "decal_recipe_expl");
    for (const char* t : {"T_ExplosionScorch", "T_ExplosionEmbers", "T_ExplosionCracks", "T_ExplosionCracksN", "T_ExplosionCracksGrowth",
                          "T_ExplosionCracksGlow", "FX_Explosion"})
        CHECK_MESSAGE(files.count(t), t);
}

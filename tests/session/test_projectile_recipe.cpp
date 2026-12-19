// Elemental projectile recipe (docs/spec/19-effect-preview.md REQ-FX-042). REQ-SESSION-008 already applies, cooks and
// exports every recipe on a short frame range; this test checks the phases of the shot (cast, flight, impact, residue),
// that motion is eased (the cast ring snaps shut, the shot accelerates), that the smoke is the simulated six-way
// flipbook, that the one global ELEMENT recolours every layer and lights one hit layer per element, and a full export.
#include "session_test_util.h"

#include "core/scene.h"

#include <cmath>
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

// World x extent of an item's geometry.
std::pair<float, float> xRange(const SceneItem& it) {
    REQUIRE(it.geometry);
    const BBox b = it.geometry->bounds();
    const Vec3 a = it.transform.transformPoint(b.min), c = it.transform.transformPoint(b.max);
    return {std::min(a.x, c.x), std::max(a.x, c.x)};
}

} // namespace

TEST_CASE("REQ-FX-042: elemental_projectile_complete recipe - cast, flight, impact, one global switches the element") {
    Session s;
    run(s, "apply_recipe", {{"name", "elemental_projectile_complete"}});
    CHECK(s.graph().settings.frameStart == 0);
    CHECK(s.graph().settings.frameEnd == 71);
    CHECK(s.graph().settings.globals.count("ELEMENT") == 1);

    // Cast (frame 6): the ball forms in the hand (x = -2.5); nothing flies yet.
    {
        const ScenePtr sc = displayScene(s, 6);
        const auto items = itemsByName(*sc);
        for (const char* n : {"cast_orb", "cast_halo", "cast_core", "cast_ring_1", "cast_ring_2", "cast_motes"})
            CHECK_MESSAGE(items.count(n), n);
        for (const char* n : {"shot_core", "trail_body", "hit_cone"}) CHECK_MESSAGE(!items.count(n), n);
        REQUIRE(items.count("cast_motes"));
        CHECK(items.at("cast_motes")->geometry->pointCount() > 20);
        CHECK(sceneFlowUse(items.at("cast_orb")->material).base);
        CHECK_FALSE(sc->impact.active);
    }
    // Eased contraction: the first cast ring shrinks slowly at first and snaps shut at the end (ease-in), and the ball
    // overshoots its size before it is squeezed for the release.
    {
        auto width = [&](const char* name, double frame) {
            const auto items = itemsByName(*displayScene(s, frame));
            REQUIRE_MESSAGE(items.count(name), name << " at " << frame);
            const SceneItem& it = *items.at(name);
            const Attribute* ps = it.geometry->points.find("pscale"); // sprite half width in metres
            REQUIRE(ps != nullptr);
            REQUIRE(!ps->f.empty());
            return 2.0f * ps->f[0] * it.sizeScale;
        };
        const float early = width("cast_ring_1", 1) - width("cast_ring_1", 3);
        const float late = width("cast_ring_1", 8) - width("cast_ring_1", 10);
        CHECK(early > 0.0f);
        CHECK(late > 3.0f * early);
        CHECK(width("cast_orb", 6) > 1.08f * 1.25f); // overshoots its final size (1.25 m)
        CHECK(width("cast_orb", 9) == doctest::Approx(1.25f).epsilon(0.05)); // settled
        CHECK(width("cast_orb", 11) < 0.92f * width("cast_orb", 9)); // squeezed before the release
    }
    // Flight (frame 19): the shot accelerates (x = -2.5 + 4.8 t^1.35), its trail ends at the shot and starts behind it.
    {
        const auto items = itemsByName(*displayScene(s, 19));
        for (const char* n : {"shot_halo", "shot_orb", "shot_shell", "shot_core", "shot_spiral", "trail_body", "trail_sparks",
                              "trail_smoke"})
            CHECK_MESSAGE(items.count(n), n);
        REQUIRE(items.count("shot_core"));
        REQUIRE(items.count("trail_body"));
        const auto [clo, chi] = xRange(*items.at("shot_core"));
        const float shotX = 0.5f * (clo + chi);
        CHECK(shotX == doctest::Approx(-2.5f + 4.8f * std::pow(7.0f / 12.0f, 1.35f)).epsilon(0.02).scale(1.0));
        auto coreX = [&](double frame) {
            const auto it = itemsByName(*displayScene(s, frame));
            REQUIRE(it.count("shot_core"));
            const auto [lo, hi] = xRange(*it.at("shot_core"));
            return 0.5f * (lo + hi);
        };
        CHECK(coreX(23) - coreX(21) > 1.5f * (coreX(15) - coreX(13))); // faster near the target than after the release
        const auto [tlo, thi] = xRange(*items.at("trail_body"));
        CHECK(thi == doctest::Approx(shotX).epsilon(0.1).scale(1.0));
        CHECK(tlo < shotX - 0.8f);
        CHECK(items.at("trail_sparks")->geometry->pointCount() > 30);
        CHECK(sceneFlowUse(items.at("trail_body")->material).erosion);
    }
    // Impact (frame 24): the hit at the target, three frames of hit stop, the markers; the shot is gone afterwards.
    {
        CHECK_FALSE(displayScene(s, 23)->impact.active);
        const ScenePtr a = displayScene(s, 24);
        CHECK(a->impact.active);
        CHECK(a->impact.frameAmount == doctest::Approx(0.7f)); // strength 0.7
        CHECK(length(a->impact.center - Vec3(2.3f, 1.3f, 0.0f)) < 1e-5f);
        std::map<std::string, int> at;
        for (const SceneMarker& m : a->markers) at[m.name] = (int)std::lround(m.frame);
        CHECK(at == std::map<std::string, int>{{"cast", 0}, {"fire", 12}, {"impact", 24}});
        const Node* hit = s.graph().findByName("projectile_hit");
        REQUIRE(hit != nullptr);
        REQUIRE(s.evaluator().status(hit->id) != nullptr);
        CHECK(s.evaluator().status(hit->id)->warnings.empty()); // below the photosensitivity limit
        // hit_flash lasts three frames of the effect's own time (24-26), shown three frames later because of the stop.
        const auto i29 = itemsByName(*displayScene(s, 29)); // own frame 26
        for (const char* n : {"hit_flash", "hit_core", "hit_cone", "hit_dome", "hit_ring_1", "hit_sparks", "hit_smoke"})
            CHECK_MESSAGE(i29.count(n), n);
        CHECK_MESSAGE(!i29.count("shot_core"), "shot_core");
        const auto i31 = itemsByName(*displayScene(s, 31)); // own frame 28
        CHECK_MESSAGE(!i31.count("hit_flash"), "hit_flash");
    }
    // Residue (frame 50): the simulated smoke is left, as a six-way lit flipbook with motion vectors.
    {
        const auto items = itemsByName(*displayScene(s, 50));
        REQUIRE(items.count("hit_smoke"));
        const SceneMaterial& m = items.at("hit_smoke")->material;
        CHECK(m.sixWayPositive);
        CHECK(m.sixWayNegative);
        CHECK(m.subUVColumns == 7);
        CHECK(m.subUVRows == 7);
        for (const char* n : {"hit_cone", "hit_ring_2", "trail_body", "shot_orb"}) CHECK_MESSAGE(!items.count(n), n);
    }

    // ELEMENT recolours every layer: fire is red-dominant, ice and lightning blue-dominant, poison green-dominant;
    // the arcs along the trail are lit for lightning only, and each element lights exactly one hit layer of its own; ice leaves less residue than poison.
    std::map<int, Vec4> orb, haze;
    std::map<int, float> arcs;
    const char* const own[4] = {"hit_flames", "hit_crystal", "hit_bolts", "hit_splat"}; // one hit layer per element
    float ownAmount[4][4] = {};
    for (int e = 0; e < 4; ++e) {
        run(s, "set_project_settings", {{"globals", {{"ELEMENT", e}}}});
        const auto items = itemsByName(*displayScene(s, 19));
        REQUIRE(items.count("shot_orb"));
        REQUIRE(items.count("trail_arcs"));
        orb[e] = items.at("shot_orb")->material.tint;
        arcs[e] = items.at("trail_arcs")->material.emissive;
        const auto late = itemsByName(*displayScene(s, 40));
        REQUIRE(late.count("hit_smoke"));
        haze[e] = late.at("hit_smoke")->material.tint;
        const auto hit = itemsByName(*displayScene(s, 30));
        REQUIRE(hit.count("hit_cone"));
        for (int k = 0; k < 4; ++k) {
            REQUIRE_MESSAGE(hit.count(own[k]), own[k]);
            ownAmount[e][k] = hit.at(own[k])->material.emissive;
        }
    }
    CHECK(orb[0].x > 2.0f * orb[0].z);
    CHECK(orb[1].z > 2.0f * orb[1].x);
    CHECK(orb[2].z > orb[2].x);
    CHECK(orb[2].x > orb[2].y);
    CHECK(orb[3].y > 2.0f * orb[3].x);
    CHECK(arcs[0] == 0.0f);
    CHECK(arcs[1] == 0.0f);
    CHECK(arcs[2] > 3.0f);
    CHECK(arcs[3] == 0.0f);
    for (int e = 0; e < 4; ++e)
        for (int k = 0; k < 4; ++k) {
            INFO("element " << e << " layer " << own[k]);
            if (e == k) CHECK(ownAmount[e][k] > 0.5f);
            else CHECK(ownAmount[e][k] == 0.0f);
        }
    CHECK(haze[1].w < haze[3].w);
    CHECK(haze[2].w < haze[1].w);

    // Full export as lightning: the effect description with every layer, the impact, the timeline and the textures.
    run(s, "set_project_settings", {{"globals", {{"ELEMENT", 2}}}});
    const fs::path dir = tempDir("elemental_projectile_export");
    const json exported = run(s, "export_assets", {{"directory", dir.string()}});
    CHECK_MESSAGE(!exported.contains("warnings"), exported.value("warnings", json::array()).dump());
    REQUIRE(fs::exists(dir / "FX_ElementalProjectile.json"));
    std::ifstream fxf(dir / "FX_ElementalProjectile.json");
    const json fx = json::parse(fxf);
    std::map<std::string, json> layers;
    for (const json& L : fx["layers"]) layers[L["name"].get<std::string>()] = L;
    for (const char* n : {"cast_orb", "cast_motes", "fire_flash", "shot_orb", "shot_core", "trail_body", "trail_arcs", "trail_sparks",
                          "trail_smoke", "shot_shell", "shot_spiral", "hit_flash", "hit_cone", "hit_dome", "hit_ring_1", "hit_sparks",
                          "hit_smoke", "hit_flames", "hit_crystal", "hit_bolts", "hit_splat", "hit_bubbles"})
        CHECK_MESSAGE(layers.count(n), n);
    CHECK(fx["impact"]["events"].size() == 1);
    std::ifstream tf(dir / "FX_ElementalProjectile_Timeline.json");
    const json tl = json::parse(tf);
    CHECK(tl["markers"].size() == 3);
    for (const char* t : {"T_ProjectileGlow.png", "T_ProjectileOrb.png", "T_ProjectileTrail.png", "SM_ProjectileRing.glb",
                          "T_ProjectileShock.png", "T_ProjectileNoise.png", "T_ProjectileRays.png", "T_ProjectileStreak.png",
                          "T_ProjectileSplat.png", "T_ProjectileBubble.png", "T_ProjectileSmoke_SubUV7x7.png",
                          "T_ProjectileSmoke_SixWay_01_SubUV7x7.png", "T_ProjectileSmoke_SixWay_02_SubUV7x7.png",
                          "SM_ProjectileCone.glb", "SM_ProjectileCrystal.glb", "SM_ProjectileBolts.glb", "SM_ProjectileSpiral.glb", "T_ProjectileSwirlFlow.png", "T_ProjectileTrailFlow.png",
                          "PC_ProjectileTrailSparks.hbjson", "PC_ProjectileHitSparks.hbjson", "import_to_unreal.py"})
        CHECK_MESSAGE(fs::exists(dir / t), t);
}

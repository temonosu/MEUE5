// Effect timeline through the commands (docs/spec/28-timeline.md): REQ-TL-002 (loops), 004, 005, 012 on recipe curves.
#include "session_test_util.h"

#include "core/scene.h"

#include <cmath>
#include <map>

using namespace sessiontest;

namespace {

json readJson(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return json::parse(ss.str());
}
std::vector<double> components(const json& v) {
    if (v.is_number()) return {v.get<double>()};
    if (v.is_object()) return {v["pitch"].get<double>(), v["yaw"].get<double>(), v["roll"].get<double>()};
    return v.get<std::vector<double>>();
}
std::vector<double> keyAt(const json& k, double f) {
    const json &F = k["frames"], &V = k["values"];
    if (f <= F[0].get<double>()) return components(V[0]);
    for (size_t i = 1; i < F.size(); ++i) {
        const double a = F[i - 1], b = F[i];
        if (f > b) continue;
        std::vector<double> p = components(V[i - 1]), q = components(V[i]);
        for (size_t c = 0; c < p.size(); ++c) p[c] += (q[c] - p[c]) * (f - a) / (b - a);
        return p;
    }
    return components(V[V.size() - 1]);
}

} // namespace

TEST_CASE("REQ-TL-002: a loop gathers the markers of its iterations") {
    Session s;
    run(s, "create_node", {{"type", "flow.foreach"}, {"name", "loop"}, {"params", {{"method", "number"}, {"count", 3}}}});
    run(s, "create_node", {{"type", "fx.marker"}, {"name", "step"}, {"parent", "loop"}, {"params", {{"frame", {{"expr", "10 * ($ITER + 1)"}}}}}});
    run(s, "create_node", {{"type", "flow.output_scene"}, {"name", "result"}, {"parent", "loop"}, {"inputs", {{"scene", "step"}}}});
    const json m = run(s, "inspect_node", {{"node", "loop"}})["output"]["markers"];
    REQUIRE(m.size() == 3);
    for (size_t i = 0; i < 3; ++i) {
        CHECK(m[i]["name"] == "step");
        CHECK(m[i]["frame"] == 10.0 * (double)(i + 1));
    }
}

// A simulation is in the scene from the first frame on; its bar covers only the frames that have particles.
TEST_CASE("REQ-TL-011: the span of a particle layer starts with its first particle") {
    Session s;
    run(s, "set_project_settings", {{"frame_start", 0}, {"frame_end", 40}});
    run(s, "create_node", {{"type", "geo.line"}, {"name", "line"}});
    run(s, "create_node", {{"type", "geo.delete"}, {"name", "gone"}, {"params", {{"expression", "$F < 12 || $F > 30"}}}, {"inputs", {{"geometry", "line"}}}});
    run(s, "create_node", {{"type", "fx.particles"}, {"name", "sparks"}, {"inputs", {{"points", "gone"}}}});
    run(s, "create_node", {{"type", "out.effect"}, {"name", "fx_out"}, {"params", {{"name", "Late"}}}, {"inputs", {{"scene", "sparks"}}}});
    const fs::path dir = tempDir("timeline_particles");
    run(s, "export_assets", {{"directory", dir.string()}});
    const json tl = readJson(dir / "FX_Late_Timeline.json");
    REQUIRE(tl["layers"].size() == 1);
    CHECK(tl["layers"][0]["spans"] == json::array({json::array({12, 31})}));
    CHECK(tl["layers"][0]["start_frame"] == 12);
    CHECK(tl["layers"][0]["end_frame"] == 30);
}

TEST_CASE("REQ-TL-004: markers in the scene summary") {
    Session s;
    run(s, "create_node", {{"type", "fx.sprite"}, {"name", "flash"}});
    const json plain = run(s, "inspect_node", {{"node", "flash"}})["output"];
    CHECK_FALSE(plain.contains("markers")); // nothing new without fx.marker
    run(s, "create_node", {{"type", "fx.marker"}, {"name", "hit"}, {"params", {{"frame", 12}, {"comment", "damage"}, {"color", {1, 0.5, 0, 1}}}}, {"inputs", {{"scene", "flash"}}}});
    json o = run(s, "inspect_node", {{"node", "hit"}})["output"];
    REQUIRE(o["markers"].size() == 1);
    CHECK(o["markers"][0] == json{{"name", "hit"}, {"frame", 12.0}, {"color", {1.0, 0.5, 0.0, 1.0}}, {"comment", "damage"}});
    o.erase("markers");
    CHECK(o["memory_bytes"].get<size_t>() > plain["memory_bytes"].get<size_t>()); // the marker is part of the scene's size (REQ-IMP-012)
    o["memory_bytes"] = plain["memory_bytes"];
    CHECK(o == plain); // the picture is the input's
}

// Equal nodes share a cached result, but a scene carries the names of its nodes.
TEST_CASE("REQ-EVAL-003: scene nodes with equal parameters keep their own names") {
    Session s;
    for (const char* n : {"tex_a", "tex_b"}) run(s, "create_node", {{"type", "img.noise"}, {"name", n}, {"params", {{"width", 16}, {"height", 16}}}});
    run(s, "create_node", {{"type", "fx.sprite"}, {"name", "left"}, {"inputs", {{"texture", "tex_a"}}}});
    run(s, "create_node", {{"type", "fx.sprite"}, {"name", "right"}, {"inputs", {{"texture", "tex_b"}}}});
    run(s, "create_node", {{"type", "fx.marker"}, {"name", "fire"}, {"params", {{"frame", 10}}}});
    run(s, "create_node", {{"type", "fx.marker"}, {"name", "charge_end"}, {"params", {{"frame", 10}}}});
    run(s, "create_node", {{"type", "fx.merge"}, {"name", "all"}, {"inputs", {{"scenes", json::array({"left", "right", "fire", "charge_end"})}}}});
    const Node* n = s.graph().findByName("all");
    REQUIRE(n != nullptr);
    const auto sc = std::static_pointer_cast<const Scene>(s.evaluator().cook(n->id, 0, 0));
    REQUIRE(sc->items.size() == 2);
    CHECK(sc->items[0].name == "left");
    CHECK(sc->items[1].name == "right");
    CHECK(sc->items[0].material.sources.texture == "tex_a");
    CHECK(sc->items[1].material.sources.texture == "tex_b");
    REQUIRE(sc->markers.size() == 2);
    CHECK(sc->markers[0].name == "fire");
    CHECK(sc->markers[1].name == "charge_end");
}

TEST_CASE("REQ-TL-005: the guide explains markers and the Level Sequence") {
    const std::string g = Session::guide("workflows"), e = Session::guide("export");
    for (const char* s : {"fx.marker", "LS_<name>", "material_target", "sequence_skipped", "CT_<name>_Markers"}) CHECK_MESSAGE(has(g, s), s);
    for (const char* s : {"FX_<name>_Timeline.json", "LS_<name>"}) CHECK_MESSAGE(has(e, s), s);
}

TEST_CASE("REQ-TL-012: recipe curves can be rebuilt from the exported keys") {
    const std::pair<const char*, const char*> recipes[] = {{"wave_cannon_complete", "WaveCannon"}, {"energy_cannon_flow", "FluidCannon"}, {"sword_trail_complete", "SwordTrail"}};
    for (const auto& [recipe, effect] : recipes) {
        CAPTURE(std::string(recipe));
        Session s;
        run(s, "apply_recipe", {{"name", recipe}});
        const fs::path dir = tempDir(std::string("timeline_") + recipe);
        run(s, "export_assets", {{"directory", dir.string()}});
        const json fx = readJson(dir / (std::string("FX_") + effect + ".json")), tl = readJson(dir / (std::string("FX_") + effect + "_Timeline.json"));
        std::map<std::string, const json*> keys;
        for (const char* list : {"layers", "lights"})
            for (const json& L : tl[list]) keys[L["name"].get<std::string>()] = &L["curves"];
        double worst = 0;
        size_t samples = 0, kept = 0;
        for (const char* list : {"layers", "lights"})
            for (const json& L : fx[list]) {
                const std::string layer = L["name"];
                REQUIRE_MESSAGE(keys.count(layer), layer);
                const json &K = *keys[layer], &C = L["curves"], &F = C["frames"];
                for (auto it = K.begin(); it != K.end(); ++it) {
                    const std::string& key = it.key();
                    if (!C.contains(key)) continue; // lights: the position is converted to Unreal only here
                    const json& v = C[key];
                    REQUIRE(v.size() == F.size());
                    double peak = 0;
                    for (const json& x : v)
                        for (double c : components(x)) peak = std::max(peak, std::abs(c));
                    const bool cm = key.size() > 6 && key.substr(key.size() - 6) == "_ue_cm", turn = key == "rotation_ue";
                    const double tol = cm ? 0.1 : turn ? 0.05 : key == "scale" ? std::max(0.001, 0.001 * peak) : std::max(1e-4, 0.002 * peak); // §4.2
                    for (size_t i = 0; i < F.size(); ++i) {
                        const auto want = components(v[i]), got = keyAt(it.value(), F[i].get<double>());
                        REQUIRE(want.size() == got.size());
                        for (size_t c = 0; c < want.size(); ++c) {
                            double e = std::abs(want[c] - got[c]);
                            if (turn) e = std::abs(std::remainder(e, 360.0)); // the same angle, unwrapped
                            worst = std::max(worst, e / tol);
                        }
                    }
                    samples += F.size();
                    kept += it.value()["frames"].size();
                }
            }
        MESSAGE(recipe << ": " << kept << " keys for " << samples << " samples, largest error " << worst << " x the tolerance");
        CHECK(worst <= 1.01); // 1 % for the rounding of the written numbers
        CHECK(kept * 4 < samples);
    }
}

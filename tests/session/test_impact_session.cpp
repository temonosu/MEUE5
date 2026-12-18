// fx.impact in the scene summary and the guide (docs/spec/29-impact.md §3.6), and gathered by loops (the test executable with all nodes): REQ-IMP-005, 007.
#include "session_test_util.h"

#include "core/scene.h"

#include <functional>

using namespace sessiontest;

TEST_CASE("REQ-IMP-007: the scene summary lists the hits") {
    Session s;
    run(s, "create_node", {{"type", "fx.decal"}, {"name", "mark"}});
    run(s, "create_node", {{"type", "fx.impact"}, {"name", "hit"}, {"params", {{"frame", 10}, {"stop_frames", 5}, {"center", json::array({1, 0.5, 0})}}}});
    run(s, "connect", {{"from", "mark"}, {"to", "hit"}});
    const json before = run(s, "inspect_node", {{"node", "mark"}, {"frame", 12}});
    CHECK_FALSE(has(before.dump(), "\"impact\""));
    const json j = run(s, "inspect_node", {{"node", "hit"}, {"frame", 12}});
    const std::string text = j.dump();
    REQUIRE(has(text, "\"frames_since_impact\""));
    const std::function<const json*(const json&)> find = [&](const json& v) -> const json* {
        if (v.is_object() && v.contains("impact") && v["impact"].contains("events")) return &v["impact"];
        if (v.is_structured())
            for (const json& c : v)
                if (const json* r = find(c)) return r;
        return nullptr;
    };
    const json* m = find(j);
    REQUIRE(m != nullptr);
    CHECK((*m)["active"] == true);
    REQUIRE((*m)["events"].size() == 1);
    CHECK((*m)["events"][0]["name"] == "hit");
    CHECK((*m)["events"][0]["frames_since_impact"] == 2);
    CHECK((*m)["events"][0]["hit_stop_frames"] == 5);
    CHECK((*m)["events"][0]["center"] == json::array({1, 0.5, 0}));
    const std::string guide = Session::guide("workflows");
    CHECK(has(guide, "fx.impact"));
    CHECK(has(guide, "CS_<effect>"));
}

TEST_CASE("REQ-IMP-005: loops gather the hits of every iteration") {
    Session s;
    Graph& g = s.graph();
    Node& loop = g.addNode("flow.foreach", "loop");
    g.setParam(loop.id, "method", "number");
    g.setParam(loop.id, "count", 3);
    Node& layer = loop.sub->addNode("fx.decal", "pulse");
    Node& each = loop.sub->addNode("fx.impact", "each");
    loop.sub->setParam(each.id, "frame", {{"expr", "10 * ($ITER + 1)"}});
    loop.sub->setParam(each.id, "stop_frames", 0);
    loop.sub->connect(layer.id, 0, each.id, 0);
    Node& out = loop.sub->addNode("flow.output_scene", "out");
    loop.sub->connect(each.id, 0, out.id, 0);
    const DataPtr d = s.evaluator().cook(loop.id, 0, 21);
    REQUIRE(d->type() == DataType::Scene);
    const SceneImpact& m = std::static_pointer_cast<const Scene>(d)->impact;
    REQUIRE(m.events.size() == 3);
    for (int i = 0; i < 3; ++i) CHECK(m.events[(size_t)i].age == doctest::Approx(21 - 10 * (i + 1)));
    CHECK(m.active);
    CHECK(m.frameAmount == 1); // the second hit's impact frame
}

TEST_CASE("REQ-IMP-006: a loop that gathers too many hits warns") {
    Session s;
    Graph& g = s.graph();
    Node& loop = g.addNode("flow.foreach", "loop");
    g.setParam(loop.id, "method", "number");
    g.setParam(loop.id, "count", 3);
    Node& layer = loop.sub->addNode("fx.decal", "pulse");
    Node& each = loop.sub->addNode("fx.impact", "each");
    loop.sub->setParam(each.id, "frame", {{"expr", "20 + 8 * $ITER"}});
    loop.sub->setParam(each.id, "stop_frames", 0);
    loop.sub->connect(layer.id, 0, each.id, 0);
    Node& out = loop.sub->addNode("flow.output_scene", "out");
    loop.sub->connect(each.id, 0, out.id, 0);
    auto warned = [&] {
        s.evaluator().cook(loop.id, 0, 0);
        for (const std::string& w : s.evaluator().status(loop.id)->warnings)
            if (has(w, "photosensitivity")) return true;
        return false;
    };
    CHECK(warned()); // every hit alone is harmless
    loop.sub->setParam(each.id, "frame", {{"expr", "20 + 60 * $ITER"}});
    CHECK_FALSE(warned());
}

TEST_CASE("REQ-TL-003: fx.timeshift clip finds markers through subnets and loops") {
    Session s;
    Graph& g = s.graph();
    auto markers = [&](const Node& n) {
        const DataPtr d = s.evaluator().cook(n.id, 0, 100);
        const auto scene = std::static_pointer_cast<const Scene>(d);
        CHECK(scene->items.empty());
        return scene->markers.size();
    };
    auto clipNode = [&](Graph& in, const char* name) -> Node& {
        Node& n = in.addNode("fx.timeshift", name);
        in.setParam(n.id, "mode", "clip");
        in.setParam(n.id, "range_start", 0);
        in.setParam(n.id, "range_end", 60);
        return n;
    };
    // The marker is inside a loop upstream.
    Node& loop = g.addNode("flow.foreach", "loop");
    g.setParam(loop.id, "method", "number");
    g.setParam(loop.id, "count", 2);
    Node& mark = loop.sub->addNode("fx.marker", "go");
    loop.sub->setParam(mark.id, "frame", {{"expr", "10 + $ITER"}});
    Node& out = loop.sub->addNode("flow.output_scene", "out");
    loop.sub->connect(mark.id, 0, out.id, 0);
    Node& clip = clipNode(g, "clip");
    g.connect(loop.id, 0, clip.id, 0);
    CHECK(markers(clip) == 2);
    // The clip is inside a subnet, the marker outside in front of it.
    Node& sub = g.addNode("flow.subnet", "sub");
    Node& in = sub.sub->addNode("flow.input_scene", "in");
    Node& inner = clipNode(*sub.sub, "clip");
    Node& subOut = sub.sub->addNode("flow.output_scene", "out");
    sub.sub->connect(in.id, 0, inner.id, 0);
    sub.sub->connect(inner.id, 0, subOut.id, 0);
    Node& outer = g.addNode("fx.marker", "outer");
    g.connect(outer.id, 0, sub.id, 0);
    CHECK(markers(sub) == 1);
    // Without any marker nothing upstream is cooked.
    Node& layer = g.addNode("fx.decal", "layer");
    g.connect(layer.id, 0, sub.id, 0);
    CHECK(markers(sub) == 0);
    CHECK(s.evaluator().status(layer.id) == nullptr);
}

// The photosensitivity warning of an export reaches whoever ran it (GUI, CLI, MCP), not only the node's status.
TEST_CASE("REQ-IMP-006: export_assets returns the warnings of its export nodes") {
    Session s;
    run(s, "set_project_settings", {{"frame_start", 0}, {"frame_end", 60}});
    run(s, "create_node", {{"type", "fx.sprite"}, {"name", "flare"}});
    run(s, "create_node", {{"type", "fx.impact"}, {"name", "hit_a"}, {"params", {{"frame", 20}}}, {"inputs", {{"scene", "flare"}}}});
    run(s, "create_node", {{"type", "out.effect"}, {"name", "fx_out"}, {"params", {{"name", "Calm"}}}, {"inputs", {{"scene", "hit_a"}}}});
    const fs::path dir = tempDir("impact_export_warnings");
    CHECK_FALSE(run(s, "export_assets", {{"directory", dir.string()}}).contains("warnings")); // one hit with the defaults stays below the limit
    run(s, "create_node", {{"type", "fx.impact"}, {"name", "hit_b"}, {"params", {{"frame", 28}}}, {"inputs", {{"scene", "hit_a"}}}});
    run(s, "connect", {{"from", "hit_b"}, {"to", "fx_out"}});
    for (int pass = 0; pass < 2; ++pass) { // a second export does not repeat them
        const json r = run(s, "export_assets", {{"directory", dir.string()}});
        REQUIRE(r.contains("warnings"));
        size_t flashes = 0;
        for (const json& w : r["warnings"]) {
            CHECK(w["node"] == "fx_out");
            flashes += has(w["message"].get<std::string>(), "photosensitivity") ? 1 : 0;
        }
        CHECK(flashes == 1);
    }
}

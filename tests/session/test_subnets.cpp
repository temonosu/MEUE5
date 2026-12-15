// Subnet commands: node paths, collapse / expand, promoted parameters, interfaces, undo, loops seen
// through inspect_node. Requirement IDs refer to docs/spec/16-subnets-assets-loops.md §3.5.
#include "session_test_util.h"

#include "render/render.h"

using namespace vfx;
using namespace sessiontest;

namespace {

// Every session of this test program uses a scratch user directory (never the real one).
const int kEnvInit = (setEnv("VFXTOOL_USER_DIR", sharedUserDir().string()), setEnv("VFXTOOL_ASSET_PATH", ""), 0);

// noise1 -> fx (subnet: image -> blur1 -> result) -> after
void buildSoften(Session& s) {
    (void)kEnvInit;
    const json r = run(s, "edit_graph",
                       {{"operations",
                         json::array({
                             {{"op", "create"}, {"type", "img.noise"}, {"name", "noise1"}, {"params", {{"width", 64}, {"height", 64}, {"scale", 4}}}},
                             {{"op", "create"}, {"type", "flow.subnet"}, {"name", "fx"}},
                             {{"op", "interface"},
                              {"node", "fx"},
                              {"inputs", json::array({{{"name", "image"}, {"type", "image"}}})},
                              {"outputs", json::array({{{"name", "result"}, {"type", "image"}}})}},
                             {{"op", "create"}, {"parent", "fx"}, {"type", "img.blur"}, {"name", "blur1"}, {"inputs", {{"image", "image"}}}, {"params", {{"radius", 6}}}},
                             {{"op", "connect"}, {"from", "fx/blur1"}, {"to", "fx/result"}},
                             {{"op", "connect"}, {"from", "noise1"}, {"to", "fx"}},
                             {{"op", "create"}, {"type", "img.levels"}, {"name", "after"}, {"inputs", {{"image", "fx"}}}, {"display", true}},
                         })},
                        {"inspect", "after"}});
    REQUIRE(r["applied"] == 7);
    REQUIRE(r["inspect"]["output"]["type"] == "image");
}

} // namespace

TEST_CASE("REQ-SUBNET-020: commands address nodes inside containers by path") {
    Session s;
    buildSoften(s); // one edit_graph call builds the subnet, its inside and the wiring, and cooks it

    // get_graph: the container is one node with a summary; `parent` lists its inside.
    json top = run(s, "get_graph");
    REQUIRE(top["nodes"].size() == 3);
    const json fx = run(s, "get_graph", {{"nodes", json::array({"fx"})}})["nodes"][0];
    CHECK(fx["type"] == "flow.subnet");
    CHECK(fx["subnet"]["kind"] == "flow.subnet");
    CHECK(fx["subnet"]["nodes"] == 3);
    CHECK(fx["subnet"]["params"] == json::array());
    CHECK(fx["inputs"]["image"] == "noise1");
    json inside = run(s, "get_graph", {{"parent", "fx"}});
    CHECK(inside["parent"] == "fx");
    CHECK(inside["parent_type"] == "flow.subnet");
    REQUIRE(inside["nodes"].size() == 3);
    for (const json& n : inside["nodes"]) CHECK(n["path"] == "fx/" + n["name"].get<std::string>());
    CHECK(run(s, "get_graph", {{"parent", "fx"}, {"nodes", json::array({"blur1"})}})["nodes"][0]["inputs"]["image"] == "image");

    // create / connect / set / update / disconnect / delete with paths and with `parent`.
    const json inv = run(s, "create_node", {{"parent", "fx"}, {"type", "img.invert"}, {"name", "inv"}});
    CHECK(inv["path"] == "fx/inv");
    run(s, "connect", {{"from", "blur1"}, {"to", "fx/inv"}}); // a plain `from` is looked up next to `to`
    run(s, "connect", {{"from", "fx/inv"}, {"to", "fx/result"}});
    const json base = outputOf(s, "after");
    CHECK(run(s, "set_params", {{"node", "fx/blur1"}, {"params", {{"radius", 1}}}})["params"]["radius"] == 1.0);
    CHECK(outputOf(s, "after") != base);
    CHECK(run(s, "update_node", {{"node", "fx/inv"}, {"bypass", true}})["bypass"] == true);
    CHECK(run(s, "update_node", {{"node", "fx/inv"}, {"name", "flip"}})["path"] == "fx/flip");
    CHECK(run(s, "disconnect", {{"to", "fx/result"}}).value("inputs", json::object()).empty());
    CHECK(has(errorOf(s, "inspect_node", {{"node", "after"}}), "fx/result"));
    run(s, "connect", {{"from", "fx/blur1"}, {"to", "fx/result"}});
    run(s, "delete_nodes", {{"nodes", json::array({"fx/flip"})}});
    CHECK(run(s, "get_graph", {{"parent", "fx"}})["nodes"].size() == 3);
    // Numeric ids are project-wide.
    const NodeId blurId = s.graph().resolve("fx/blur1").id;
    CHECK(run(s, "set_params", {{"node", std::to_string(blurId)}, {"params", {{"radius", 3}}}})["path"] == "fx/blur1");
    CHECK_NOTHROW(run(s, "layout_graph", {{"parent", "fx"}}));
    CHECK(outputOf(s, "after")["type"] == "image");

    // edit_graph operations take the same addressing.
    run(s, "edit_graph", {{"operations", json::array({
                                              {{"op", "create"}, {"parent", "fx"}, {"type", "img.invert"}, {"name", "inv2"}, {"inputs", {{"image", "blur1"}}}},
                                              {{"op", "set_params"}, {"parent", "fx"}, {"node", "blur1"}, {"params", {{"radius", 2}}}},
                                              {{"op", "connect"}, {"parent", "fx"}, {"from", "inv2"}, {"to", "result"}},
                                              {{"op", "update"}, {"node", "fx/inv2"}, {"comment", "flipped"}},
                                              {{"op", "disconnect"}, {"to", "fx/result"}},
                                              {{"op", "connect"}, {"from", "fx/blur1"}, {"to", "fx/result"}},
                                              {{"op", "delete"}, {"parent", "fx"}, {"nodes", json::array({"inv2"})}},
                                              {{"op", "layout"}, {"parent", "fx"}},
                                          })}});
    CHECK(s.graph().resolve("fx/blur1").param("radius").v[0] == 2.0);
    CHECK(run(s, "get_graph", {{"parent", "fx"}})["nodes"].size() == 3);

    // Errors say what to do.
    std::string e = errorOf(s, "connect", {{"from", "noise1"}, {"to", "fx/blur1"}});
    CHECK(has(e, "different graphs"));
    CHECK(has(e, "edit_interface"));
    e = errorOf(s, "create_node", {{"parent", "noise1"}, {"type", "img.blur"}});
    CHECK(has(e, "noise1"));
    CHECK(has(e, "container"));
    CHECK(has(errorOf(s, "set_params", {{"node", "fx/nope"}, {"params", {{"radius", 1}}}}), "nope"));
    CHECK(has(errorOf(s, "get_graph", {{"parent", "nope"}}), "nope"));
    CHECK(has(errorOf(s, "inspect_node", {{"node", "noise1/blur1"}}), "noise1"));
    CHECK(has(errorOf(s, "connect", {{"from", "fx/blur1"}, {"to", "after"}}), "different graphs"));
}

TEST_CASE("REQ-SUBNET-021: inspection commands cook inner nodes in the context of their container") {
    Session s;
    buildSoften(s);
    // The inner node sees the outer input ...
    const json inner = outputOf(s, "fx/blur1");
    CHECK(inner["type"] == "image");
    CHECK(inner["width"] == 64);
    CHECK(inner == outputOf(s, "fx"));
    run(s, "set_params", {{"node", "noise1"}, {"params", {{"seed", 5}, {"width", 32}, {"height", 32}}}});
    const json inner2 = outputOf(s, "fx/blur1");
    CHECK(inner2["width"] == 32);
    CHECK(inner2 != inner);
    // ... and the promoted parameter of its container.
    run(s, "promote_param", {{"node", "fx/blur1"}, {"param", "radius"}});
    run(s, "set_params", {{"node", "fx"}, {"params", {{"radius", 0}}}});
    CHECK(outputOf(s, "fx/blur1") == outputOf(s, "noise1")); // radius 0 leaves the image unchanged
    run(s, "set_params", {{"node", "fx"}, {"params", {{"radius", 5}}}});
    CHECK(outputOf(s, "fx/blur1") != outputOf(s, "noise1"));

    // Pictures and data of inner nodes.
    CommandResult png = s.execute("render_preview", {{"node", "fx/blur1"}, {"size", 48}});
    REQUIRE(png.images.size() == 1);
    CHECK(isPng(png.images[0].bytes));
    CHECK(png.data["node"] == "fx/blur1");
    const json px = run(s, "sample_image", {{"node", "fx/blur1"}, {"uvs", json::array({json::array({0.5, 0.5})})}});
    CHECK(px["node"] == "fx/blur1");
    CHECK(px["width"] == 32);
    run(s, "edit_graph", {{"operations", json::array({
                                              {{"op", "create"}, {"type", "geo.grid"}, {"name", "grid"}, {"params", {{"rows", 2}, {"columns", 2}}}},
                                              {{"op", "create"}, {"type", "geo.transform"}, {"name", "lift"}, {"inputs", {{"geometry", "grid"}}}, {"params", {{"translate", json::array({0, 2, 0})}}}},
                                              {{"op", "collapse"}, {"nodes", json::array({"lift"})}, {"name", "geo_fx"}},
                                          })}});
    const json rows = run(s, "get_geometry_data", {{"node", "geo_fx/lift"}, {"attributes", json::array({"P"})}, {"limit", 1}});
    CHECK(rows["node"] == "geo_fx/lift");
    CHECK(rows["count"] == 9);
    CHECK(rows["rows"][0][1][1] == 2.0);

    // Status of inner nodes: cook time, time dependence, errors.
    run(s, "set_params", {{"node", "fx/blur1"}, {"params", {{"radius", "=1 + $F"}}}});
    outputOf(s, "after", 2);
    json st = run(s, "get_graph", {{"parent", "fx"}, {"nodes", json::array({"blur1"})}})["nodes"][0]["status"];
    CHECK(st["time_dependent"] == true);
    CHECK(st.contains("cook_ms"));
    CHECK(run(s, "get_graph", {{"nodes", json::array({"fx"})}})["nodes"][0]["status"]["time_dependent"] == true);
    run(s, "create_node", {{"parent", "fx"}, {"type", "img.blend"}, {"name", "bad"}, {"inputs", {{"a", "blur1"}}}});
    run(s, "connect", {{"from", "fx/bad"}, {"to", "fx/result"}});
    const std::string err = errorOf(s, "inspect_node", {{"node", "after"}});
    CHECK(has(err, "fx/bad"));
    st = run(s, "get_graph", {{"parent", "fx"}, {"nodes", json::array({"bad"})}})["nodes"][0]["status"];
    CHECK(!st.value("error", std::string()).empty());
    st = run(s, "get_graph", {{"nodes", json::array({"fx"})}})["nodes"][0]["status"];
    CHECK(has(st.value("error", std::string()), "fx/bad"));
}

TEST_CASE("REQ-SUBNET-022: collapse_nodes wraps nodes without changing the result") {
    Session s;
    run(s, "edit_graph",
        {{"operations", json::array({
                            {{"op", "create"}, {"type", "geo.grid"}, {"name", "a"}, {"params", {{"rows", 1}, {"columns", 1}}}},
                            {{"op", "create"}, {"type", "geo.box"}, {"name", "b"}},
                            {{"op", "create"}, {"type", "geo.transform"}, {"name", "t1"}, {"inputs", {{"geometry", "a"}}}, {"params", {{"translate", json::array({0, 1, 0})}}}},
                            {{"op", "create"}, {"type", "geo.transform"}, {"name", "t2"}, {"inputs", {{"geometry", "b"}}}, {"params", {{"translate", json::array({3, 0, 0})}}}},
                            {{"op", "create"}, {"type", "geo.merge"}, {"name", "m"}, {"inputs", {{"0", json::array({"t1", "t2", "a"})}}}, {"display", true}},
                            {{"op", "create"}, {"type", "geo.null"}, {"name", "end"}, {"inputs", {{"0", "m"}}}},
                            {{"op", "create"}, {"type", "out.mesh"}, {"name", "mesh"}, {"inputs", {{"geometry", "m"}}}},
                        })}});
    const json beforePoints = pointsOf(s, "end");
    const json beforeOut = outputOf(s, "end");
    const json beforeJson = s.graph().toJson(true);
    const NodeId t1 = s.graph().resolve("t1").id, m = s.graph().resolve("m").id;
    const size_t history = s.undoCount();

    const json r = run(s, "collapse_nodes", {{"nodes", json::array({"t1", "m"})}, {"name", "grp"}});
    CHECK(r["node"] == "grp");
    CHECK(r["container"]["type"] == "flow.subnet");
    CHECK(r["moved"] == json::array({"t1", "m"}));
    // One input port per outside source (a feeds t1 and m: one port), one output port for m.
    REQUIRE(r["inputs"].size() == 2);
    REQUIRE(r["outputs"].size() == 1);
    const Node& grp = s.graph().resolve("grp");
    CHECK(grp.def->inputs.size() == 2);
    CHECK(grp.def->outputs.size() == 1);
    CHECK(grp.inputs[0][0].node == s.graph().resolve("a").id);
    CHECK(grp.inputs[1][0].node == s.graph().resolve("t2").id);
    // Same result, same order of the merged inputs, same ids, display moved to the container.
    CHECK(pointsOf(s, "end") == beforePoints);
    CHECK(outputOf(s, "end") == beforeOut);
    CHECK(s.graph().resolve("grp/t1").id == t1);
    CHECK(s.graph().resolve("grp/m").id == m);
    CHECK(s.graph().resolve("grp/m").inputs[0].size() == 3);
    CHECK(run(s, "get_graph")["display_node"] == "grp");
    CHECK(run(s, "get_graph", {{"parent", "grp"}})["display_node"] == "m");
    CHECK(s.graph().resolve("end").inputs[0][0].node == s.graph().resolve("grp").id);
    CHECK(run(s, "get_graph", {{"nodes", json::array({"mesh"})}})["nodes"][0]["inputs"]["geometry"] == "grp");
    // One undo step back to exactly the graph before.
    CHECK(s.undoCount() == history + 1);
    run(s, "undo");
    CHECK(s.graph().toJson(true) == beforeJson);
    CHECK(pointsOf(s, "end") == beforePoints);
    run(s, "redo");
    CHECK(s.graph().resolve("grp/t1").id == t1);
    CHECK(pointsOf(s, "end") == beforePoints);

    // A loose end stays reachable: its output 0 becomes a port.
    run(s, "create_node", {{"type", "geo.sphere"}, {"name", "lonely"}});
    const json lone = run(s, "collapse_nodes", {{"nodes", json::array({"lonely"})}});
    CHECK(lone["inputs"].empty());
    CHECK(lone["outputs"].size() == 1);
    CHECK(outputOf(s, lone["node"].get<std::string>())["points"].get<int>() > 0);

    // Refused selections say why.
    const json before = s.graph().toJson(true);
    std::string e = errorOf(s, "collapse_nodes", {{"nodes", json::array({"b", "end"})}});
    CHECK(has(e, "between")); // t2 and grp sit between b and end
    CHECK(has(e, "add"));
    e = errorOf(s, "collapse_nodes", {{"nodes", json::array({r["inputs"][0].get<std::string>()})}, {"parent", "grp"}});
    CHECK(has(e, "interface node"));
    e = errorOf(s, "collapse_nodes", {{"nodes", json::array({"end", "mesh"})}});
    CHECK(has(e, "export node"));
    e = errorOf(s, "collapse_nodes", {{"nodes", json::array({"a", "grp/t1"})}});
    CHECK(has(e, "different graphs"));
    CHECK(has(errorOf(s, "collapse_nodes", {{"nodes", json::array({"a"})}, {"type", "geo.merge"}}), "container"));
    CHECK(has(errorOf(s, "collapse_nodes", {{"nodes", json::array()}}), "nodes"));
    CHECK(s.graph().toJson(true) == before);

    // Nodes inside a container collapse too (a subnet in a subnet).
    const json nested = run(s, "collapse_nodes", {{"nodes", json::array({"grp/t1"})}, {"name", "inner"}});
    CHECK(nested["node"] == "grp/inner");
    CHECK(s.graph().resolve("grp/inner/t1").id == t1);
    CHECK(pointsOf(s, "end") == beforePoints);
}

TEST_CASE("REQ-SUBNET-023: expand_subnet moves the inside out without changing the result") {
    Session s;
    run(s, "edit_graph",
        {{"operations", json::array({
                            {{"op", "create"}, {"type", "img.noise"}, {"name", "noise1"}, {"params", {{"width", 48}, {"height", 48}}}},
                            {{"op", "create"}, {"type", "img.blur"}, {"name", "blur1"}, {"inputs", {{"image", "noise1"}}}, {"params", {{"radius", 3}}}},
                            {{"op", "create"}, {"type", "img.transform"}, {"name", "move"}, {"inputs", {{"image", "blur1"}}}, {"params", {{"translate", json::array({0.1, 0.2})}}}},
                            {{"op", "create"}, {"type", "img.levels"}, {"name", "after"}, {"inputs", {{"image", "move"}}}, {"display", true}},
                        })}});
    const json flat = wiring(s);
    const json result = outputOf(s, "after");

    // collapse -> expand gives the same wiring back.
    run(s, "collapse_nodes", {{"nodes", json::array({"blur1", "move"})}, {"name", "grp"}});
    CHECK(outputOf(s, "after") == result);
    json ex = run(s, "expand_subnet", {{"node", "grp"}});
    CHECK(ex["nodes"] == json::array({"blur1", "move"}));
    CHECK(ex["renamed"].empty());
    CHECK(wiring(s) == flat);
    CHECK(outputOf(s, "after") == result);

    // References to promoted parameters are replaced by the container's values.
    run(s, "collapse_nodes", {{"nodes", json::array({"blur1", "move"})}, {"name", "grp"}});
    run(s, "promote_param", {{"node", "grp/blur1"}, {"param", "radius"}});
    run(s, "promote_param", {{"node", "grp/blur1"}, {"param", "wrap"}});
    run(s, "promote_param", {{"node", "grp/move"}, {"param", "translate"}});
    run(s, "set_params", {{"node", "grp"}, {"params", {{"radius", "=2 + 3"}, {"wrap", "clamp"}, {"translate", json::array({0.3, -0.1})}}}});
    run(s, "set_params", {{"node", "grp/move"}, {"params", {{"rotate", "=ch(\"../translate.x\") * 100 + ch(\"../radius\")"}}}});
    const json promoted = outputOf(s, "after");
    CHECK(promoted != result);
    // A name that is taken outside is changed and reported.
    run(s, "create_node", {{"type", "img.blur"}, {"name", "blur1"}, {"inputs", {{"image", "noise1"}}}});
    ex = run(s, "expand_subnet", {{"node", "grp"}});
    REQUIRE(ex["renamed"].contains("blur1"));
    const std::string blur = ex["renamed"]["blur1"].get<std::string>();
    CHECK(blur != "blur1");
    CHECK(outputOf(s, "after") == promoted);
    const Node& b = s.graph().resolve(blur);
    CHECK(b.param("radius").expr[0] == "2 + 3");
    CHECK(b.param("wrap").s == "clamp");
    CHECK(b.param("wrap").link.empty());
    const Node& mv = s.graph().resolve("move");
    CHECK(mv.param("translate").v[0] == doctest::Approx(0.3));
    CHECK(mv.param("translate").expr[0].empty());
    CHECK(mv.param("rotate").expr[0] == "0.3 * 100 + (2 + 3)");
    CHECK(s.graph().findByName("grp") == nullptr);
    run(s, "undo");
    CHECK(s.graph().findByName("grp") != nullptr);
    CHECK(outputOf(s, "after") == promoted);

    // Refused: loops, and references that cannot be rewritten.
    const json before = s.graph().toJson(true);
    run(s, "create_node", {{"type", "flow.repeat"}, {"name", "loop"}});
    std::string e = errorOf(s, "expand_subnet", {{"node", "loop"}});
    CHECK(has(e, "loop"));
    CHECK(has(errorOf(s, "expand_subnet", {{"node", "noise1"}}), "not a subnet"));
    run(s, "delete_nodes", {{"node", "loop"}});
    // ... a node two levels down that reads this subnet
    run(s, "collapse_nodes", {{"nodes", json::array({"grp/move"})}, {"name", "deep"}});
    e = errorOf(s, "expand_subnet", {{"node", "grp"}});
    CHECK(has(e, "grp/deep/move"));
    CHECK(has(e, "levels up"));
    // ... while plain values reach nodes at any depth, and references further out lose one "../".
    run(s, "set_params", {{"node", "grp"}, {"params", {{"radius", 4}}}});
    const json plain = outputOf(s, "after");
    CHECK(s.graph().resolve("grp/deep/move").param("rotate").expr[0] == "ch(\"../../translate.x\") * 100 + ch(\"../../radius\")");
    run(s, "expand_subnet", {{"node", "grp"}});
    CHECK(outputOf(s, "after") == plain);
    CHECK(s.graph().resolve("deep/move").param("rotate").expr[0] == "0.3 * 100 + 4");
    CHECK(s.graph().resolve("deep/move").param("translate").expr[0].empty());
    CHECK(s.graph().resolve("deep/move").param("translate").v[1] == doctest::Approx(-0.1));
    run(s, "undo"); // expand
    run(s, "undo"); // set_params
    run(s, "undo"); // collapse
    CHECK(s.graph().toJson(true) == before);
    // A value that becomes a constant goes through the rounding of the parameter that receives it.
    run(s, "edit_graph", {{"operations", json::array({
                                              {{"op", "create"}, {"type", "img.noise"}, {"name", "cells"}, {"params", {{"width", 32}, {"height", 32}}}},
                                              {{"op", "collapse"}, {"nodes", json::array({"cells"})}, {"name", "gen"}},
                                              {{"op", "interface"}, {"node", "gen"}, {"params", json::array({{{"name", "detail"}, {"type", "float"}, {"default", 2.6}}})}},
                                              {{"op", "set_params"}, {"node", "gen/cells"}, {"params", {{"octaves", "=ch(\"../detail\")"}}}},
                                          })}});
    const json rounded = outputOf(s, "gen");
    run(s, "expand_subnet", {{"node", "gen"}});
    CHECK(s.graph().resolve("cells").param("octaves").v[0] == 3.0);
    CHECK(s.graph().resolve("cells").param("octaves").expr[0].empty());
    CHECK(outputOf(s, "cells") == rounded);
    run(s, "undo");
    run(s, "undo");
    // ... a snippet that reads the subnet
    run(s, "edit_graph", {{"operations", json::array({
                                              {{"op", "create"}, {"type", "geo.grid"}, {"name", "grid"}},
                                              {{"op", "create"}, {"type", "geo.wrangle"}, {"name", "wr"}, {"inputs", {{"geometry", "grid"}}}},
                                              {{"op", "collapse"}, {"nodes", json::array({"wr"})}, {"name", "wsub"}},
                                              {{"op", "set_params"}, {"node", "wsub/wr"}, {"params", {{"code", "@P.y += ch(\"../amount\");"}}}},
                                          })}});
    e = errorOf(s, "expand_subnet", {{"node", "wsub"}});
    CHECK(has(e, "snippet"));
    CHECK(s.graph().findByName("wsub") != nullptr);
    // ... a bypassed subnet (it passes its input through; its nodes would not)
    run(s, "update_node", {{"node", "grp"}, {"bypass", true}});
    CHECK(has(errorOf(s, "expand_subnet", {{"node", "grp"}}), "bypass"));
}

TEST_CASE("REQ-SUBNET-024: promote_param exposes inner parameters on the container") {
    Session s;
    run(s, "edit_graph",
        {{"operations", json::array({
                            {{"op", "create"}, {"type", "img.noise"}, {"name", "noise1"}, {"params", {{"width", 48}, {"height", 48}}}},
                            {{"op", "create"}, {"type", "img.blur"}, {"name", "blur1"}, {"inputs", {{"image", "noise1"}}}, {"params", {{"radius", 3}, {"wrap", "mirror"}}}},
                            {{"op", "create"}, {"type", "img.transform"}, {"name", "move"}, {"inputs", {{"image", "blur1"}}},
                             {"params", {{"translate", json::array({0.1, 0.2})}, {"rotate", "=$F * 10"}}}},
                            {{"op", "create"}, {"type", "img.ramp"}, {"name", "tint"}, {"inputs", {{"image", "move"}}}},
                            {{"op", "create"}, {"type", "img.levels"}, {"name", "after"}, {"inputs", {{"image", "tint"}}}, {"display", true}},
                            {{"op", "collapse"}, {"nodes", json::array({"blur1", "move", "tint"})}, {"name", "grp"}},
                        })}});
    const json f0 = outputOf(s, "after", 0), f3 = outputOf(s, "after", 3);
    CHECK(f0 != f3);

    // Scalar: definition and value move to the container, the inner parameter reads it.
    json r = run(s, "promote_param", {{"node", "grp/blur1"}, {"param", "radius"}});
    CHECK(r["container"] == "grp");
    CHECK(r["param"]["name"] == "radius");
    CHECK(r["param"]["type"] == "float");
    CHECK(r["param"]["hard_min"] == true); // the range comes along
    CHECK(!r["param"]["help"].get<std::string>().empty());
    CHECK(r["value"] == 3.0);
    CHECK(r["inner"]["value"] == json({{"expr", "ch(\"../radius\")"}}));
    CHECK(s.graph().resolve("grp").param("radius").v[0] == 3.0);
    // Vector: one expression per component.
    r = run(s, "promote_param", {{"node", "grp/move"}, {"param", "translate"}, {"name", "offset"}, {"label", "Offset"}});
    CHECK(r["param"]["name"] == "offset");
    CHECK(r["param"]["label"] == "Offset");
    CHECK(r["inner"]["value"] == json::array({{{"expr", "ch(\"../offset.x\")"}}, {{"expr", "ch(\"../offset.y\")"}}}));
    // An expression moves to the container as it is (still animated).
    r = run(s, "promote_param", {{"node", "grp/move"}, {"param", "rotate"}});
    CHECK(s.graph().resolve("grp").param("rotate").expr[0] == "$F * 10");
    // Menu and ramp: links.
    r = run(s, "promote_param", {{"node", "grp/blur1"}, {"param", "wrap"}});
    CHECK(r["param"]["type"] == "menu");
    CHECK(r["param"]["items"].size() == 4);
    CHECK(r["value"] == "mirror");
    CHECK(r["inner"]["value"] == json({{"link", "../wrap"}}));
    r = run(s, "promote_param", {{"node", "grp/tint"}, {"param", "color_ramp"}});
    CHECK(r["inner"]["value"] == json({{"link", "../color_ramp"}}));
    // Nothing changed in the result ...
    CHECK(outputOf(s, "after", 0) == f0);
    CHECK(outputOf(s, "after", 3) == f3);
    CHECK(run(s, "get_graph", {{"nodes", json::array({"grp"})}})["nodes"][0]["subnet"]["params"] == json::array({"radius", "offset", "rotate", "wrap", "color_ramp"}));
    // ... and the container's values now drive it.
    json last = f0;
    for (const json& change : {json{{"radius", 9}}, json{{"offset", json::array({0.4, 0.0})}}, json{{"wrap", "black"}},
                               json{{"color_ramp", {{"interp", "linear"}, {"keys", json::array({{{"pos", 0}, {"value", json::array({1, 0, 0, 1})}}, {{"pos", 1}, {"value", json::array({0, 0, 1, 1})}}})}}}}}) {
        CAPTURE(change.dump());
        run(s, "set_params", {{"node", "grp"}, {"params", change}});
        const json now = outputOf(s, "after", 0);
        CHECK(now != last);
        last = now;
    }
    // Promoting onto an existing parameter of the same type just connects.
    run(s, "create_node", {{"parent", "grp"}, {"type", "img.blur"}, {"name", "blur2"}, {"inputs", {{"image", "blur1"}}}, {"params", {{"radius", 1}}}});
    r = run(s, "promote_param", {{"node", "grp/blur2"}, {"param", "radius"}});
    CHECK(r.contains("note"));
    CHECK(s.graph().resolve("grp").param("radius").v[0] == 9.0);
    CHECK(s.graph().resolve("grp").def->params.size() == 5);

    // Refused.
    const json before = s.graph().toJson(true);
    std::string e = errorOf(s, "promote_param", {{"node", "noise1"}, {"param", "scale"}});
    CHECK(has(e, "top level"));
    CHECK(has(e, "collapse_nodes"));
    e = errorOf(s, "promote_param", {{"node", "grp/blur1"}, {"param", "nope"}});
    CHECK(has(e, "radius")); // lists the parameters
    e = errorOf(s, "promote_param", {{"node", "grp/blur2"}, {"param", "wrap"}, {"name", "radius"}});
    CHECK(has(e, "already has")); // same name, other type
    e = errorOf(s, "promote_param", {{"node", "grp/blur1"}, {"param", "channels"}, {"name", "9lives"}});
    CHECK(has(e, "invalid parameter name"));
    run(s, "set_params", {{"node", "grp/blur2"}, {"params", {{"radius", "=ch(\"../radius\") * 2"}}}});
    e = errorOf(s, "promote_param", {{"node", "grp/blur2"}, {"param", "radius"}, {"name", "other"}});
    CHECK(has(e, "already reads the container"));
    // Loops: built-in names and loop variables stay inside.
    run(s, "edit_graph", {{"operations", json::array({
                                              {{"op", "create"}, {"type", "geo.grid"}, {"name", "grid"}},
                                              {{"op", "create"}, {"type", "geo.transform"}, {"name", "step"}, {"inputs", {{"geometry", "grid"}}},
                                               {"params", {{"translate", json::array({0, "=$ITER", 0})}, {"uniform_scale", 1.5}}}},
                                              {{"op", "collapse"}, {"nodes", json::array({"step"})}, {"name", "loop"}, {"type", "flow.repeat"}},
                                          })}});
    e = errorOf(s, "promote_param", {{"node", "loop/step"}, {"param", "uniform_scale"}, {"name", "iterations"}});
    CHECK(has(e, "built-in parameter"));
    e = errorOf(s, "promote_param", {{"node", "loop/step"}, {"param", "translate"}});
    CHECK(has(e, "$ITER"));
    CHECK_NOTHROW(run(s, "promote_param", {{"node", "loop/step"}, {"param", "uniform_scale"}}));
    (void)before;
}

TEST_CASE("REQ-SUBNET-025: edit_interface edits promoted parameters and ports") {
    Session s;
    buildSoften(s);
    // Add definitions, then use them inside.
    json r = run(s, "edit_interface",
                 {{"node", "fx"},
                  {"params", json::array({
                                 {{"name", "amount"}, {"type", "float"}, {"default", 4.0}, {"min", 0}, {"max", 10}, {"help", "Blur radius."}},
                                 {{"name", "mode"}, {"type", "menu"}, {"items", json::array({"repeat", "clamp"})}, {"default", "clamp"}},
                                 {{"name", "spare"}, {"type", "int"}, {"default", 2}},
                             })}});
    CHECK(r["type"] == "flow.subnet");
    REQUIRE(r["interface"]["params"].size() == 3);
    CHECK(r["interface"]["params"][0]["name"] == "amount");
    CHECK(r["interface"]["inputs"][0]["name"] == "image");
    CHECK(r["interface"]["outputs"][0]["name"] == "result");
    CHECK(s.graph().resolve("fx").param("amount").v[0] == 4.0);
    run(s, "set_params", {{"node", "fx/blur1"}, {"params", {{"radius", "=ch(\"../amount\")"}, {"wrap", {{"link", "../mode"}}}}}});
    run(s, "set_params", {{"node", "fx"}, {"params", {{"amount", 7}, {"spare", 5}}}});
    const json result = outputOf(s, "after");

    // Update a definition (the value stays), reorder, remove.
    r = run(s, "edit_interface", {{"node", "fx"}, {"params", json::array({{{"name", "amount"}, {"type", "float"}, {"default", 1.0}, {"min", 0}, {"max", 100}, {"label", "Amount"}}})}});
    CHECK(r["interface"]["params"][0]["max"] == 100.0);
    CHECK(s.graph().resolve("fx").param("amount").v[0] == 7.0);
    r = run(s, "edit_interface", {{"node", "fx"}, {"order", json::array({"mode", "amount"})}});
    CHECK(r["subnet"]["params"] == json::array({"mode", "amount", "spare"}));
    r = run(s, "edit_interface", {{"node", "fx"}, {"remove", json::array({"spare"})}});
    CHECK(r["subnet"]["params"] == json::array({"mode", "amount"}));
    CHECK(!r.contains("warnings"));
    CHECK(outputOf(s, "after") == result);
    // A type change resets the value to the new default.
    run(s, "edit_interface", {{"node", "fx"}, {"params", json::array({{{"name", "spare"}, {"type", "float"}, {"default", 0.25}}})}});
    run(s, "set_params", {{"node", "fx"}, {"params", {{"spare", 0.75}}}});
    run(s, "edit_interface", {{"node", "fx"}, {"params", json::array({{{"name", "spare"}, {"type", "int"}, {"default", 3}}})}});
    CHECK(s.graph().resolve("fx").param("spare").v[0] == 3.0);

    // Rename: inner expressions and links follow, the value stays, the result does not change.
    r = run(s, "edit_interface", {{"node", "fx"}, {"rename", {{"amount", "strength"}, {"mode", "edges"}}}});
    CHECK(r["subnet"]["params"] == json::array({"edges", "strength", "spare"}));
    CHECK(s.graph().resolve("fx").param("strength").v[0] == 7.0);
    CHECK(s.graph().resolve("fx/blur1").param("radius").expr[0] == "ch(\"../strength\")");
    CHECK(s.graph().resolve("fx/blur1").param("wrap").link == "../edges");
    CHECK(outputOf(s, "after") == result);
    // Removing a parameter that is still read: done, with a warning that names the reader.
    r = run(s, "edit_interface", {{"node", "fx"}, {"remove", json::array({"strength"})}});
    REQUIRE(r.contains("warnings"));
    CHECK(has(r["warnings"][0].get<std::string>(), "fx/blur1"));
    run(s, "undo");
    CHECK(outputOf(s, "after") == result);

    // Ports: create, describe, reorder; outside connections stay on their ports.
    r = run(s, "edit_interface", {{"node", "fx"}, {"inputs", json::array({{{"name", "mask"}, {"type", "image"}, {"optional", true}, {"description", "Where to blur."}}, "image"})}});
    REQUIRE(r["interface"]["inputs"].size() == 2);
    CHECK(r["interface"]["inputs"][0]["name"] == "mask");
    CHECK(r["interface"]["inputs"][0]["optional"] == true);
    CHECK(r["interface"]["inputs"][0]["description"] == "Where to blur.");
    CHECK(r["interface"]["inputs"][1]["name"] == "image");
    CHECK(r["inputs"] == json({{"image", "noise1"}}));
    CHECK(outputOf(s, "after") == result);
    r = run(s, "edit_interface", {{"node", "fx"}, {"outputs", json::array({{{"name", "extra"}, {"type", "geometry"}}})}});
    CHECK(r["interface"]["outputs"][0]["name"] == "extra");
    CHECK(r["interface"]["outputs"][1]["name"] == "result");
    CHECK(run(s, "get_graph", {{"nodes", json::array({"after"})}})["nodes"][0]["inputs"]["image"] == "fx.result");
    run(s, "edit_interface", {{"node", "fx"}, {"outputs", json::array({"result", "extra"})}});
    CHECK(run(s, "get_graph", {{"nodes", json::array({"after"})}})["nodes"][0]["inputs"]["image"] == "fx");

    // Invalid requests change nothing.
    const json before = s.graph().toJson(true);
    CHECK(has(errorOf(s, "edit_interface", {{"node", "fx"}, {"params", json::array({{{"name", "x"}, {"type", "quaternion"}}})}}), "quaternion"));
    CHECK(!errorOf(s, "edit_interface", {{"node", "fx"}, {"params", json::array({{{"name", "x"}, {"type", "float"}}, {{"name", "y"}, {"type", "menu"}}})}}).empty()); // menu without items
    CHECK(has(errorOf(s, "edit_interface", {{"node", "fx"}, {"rename", {{"strength", "edges"}}}}), "already has"));
    CHECK(has(errorOf(s, "edit_interface", {{"node", "fx"}, {"remove", json::array({"nope"})}}), "nope"));
    CHECK(has(errorOf(s, "edit_interface", {{"node", "fx"}, {"order", json::array({"nope"})}}), "nope"));
    CHECK(has(errorOf(s, "edit_interface", {{"node", "fx"}, {"inputs", json::array({"missing"})}}), "type"));
    CHECK(has(errorOf(s, "edit_interface", {{"node", "fx"}, {"inputs", json::array({{{"name", "image"}, {"type", "geometry"}}})}}), "cannot change"));
    CHECK(has(errorOf(s, "edit_interface", {{"node", "fx"}, {"inputs", json::array({"image", "image"})}}), "twice"));
    CHECK(has(errorOf(s, "edit_interface", {{"node", "fx"}, {"params", json::array({{{"name", "x"}, {"type", "float"}}, {{"name", "x"}, {"type", "int"}}})}}), "twice"));
    CHECK(has(errorOf(s, "edit_interface", {{"node", "fx"}, {"params", json::array({{{"name", "bad name"}, {"type", "float"}}})}}), "bad name"));
    CHECK(has(errorOf(s, "edit_interface", {{"node", "noise1"}, {"remove", json::array({"x"})}}), "not a subnet"));
    CHECK(s.graph().toJson(true) == before);
}

TEST_CASE("REQ-SUBNET-026: undo and redo restore nested graphs exactly") {
    AssetEnv env("undo");
    Session s;
    buildSoften(s);
    // Each operation is one undo step; undo gives back the exact project (ids of inner nodes included).
    struct Step {
        const char* command;
        json args;
    };
    const std::vector<Step> steps = {
        {"set_params", {{"node", "fx/blur1"}, {"params", {{"radius", 2}}}}},
        {"create_node", {{"parent", "fx"}, {"type", "img.invert"}, {"name", "inv"}, {"inputs", {{"image", "blur1"}}}}},
        {"promote_param", {{"node", "fx/blur1"}, {"param", "radius"}}},
        {"edit_interface", {{"node", "fx"}, {"params", json::array({{{"name", "extra"}, {"type", "float"}, {"default", 1.0}}})}, {"inputs", json::array({{{"name", "mask"}, {"type", "image"}, {"optional", true}}})}}},
        {"collapse_nodes", {{"nodes", json::array({"fx/blur1", "fx/inv"})}, {"name", "core"}}},
        {"expand_subnet", {{"node", "fx/core"}}},
        {"collapse_nodes", {{"nodes", json::array({"fx", "after"})}, {"name", "all"}}},
        {"save_asset", {{"node", "all/fx"}, {"name", "undo_probe"}}},
        {"unlock_asset", {{"node", "all/fx"}}},
        {"delete_nodes", {{"nodes", json::array({"all/fx/blur1"})}}},
        {"update_asset", {{"node", "all/fx"}, {"revert", true}}},
        {"expand_subnet", {{"node", "all"}}},
    };
    for (const Step& step : steps) {
        CAPTURE(step.command);
        CAPTURE(step.args.dump());
        const json before = s.graph().toJson(true);
        const size_t history = s.undoCount();
        REQUIRE_NOTHROW(run(s, step.command, step.args));
        const json after = s.graph().toJson(true);
        CHECK(after != before);
        CHECK(s.undoCount() == history + 1);
        run(s, "undo");
        CHECK(s.graph().toJson(true) == before);
        run(s, "redo");
        CHECK(s.graph().toJson(true) == after);
    }
    CHECK(outputOf(s, "after")["type"] == "image");

    // A failing command changes nothing, also inside containers.
    CHECK(has(errorOf(s, "create_node", {{"parent", "fx"}, {"type", "img.blur"}}), "unlock_asset")); // fx is a locked instance by now
    run(s, "unlock_asset", {{"node", "fx"}});
    const json before = s.graph().toJson(true);
    const size_t history = s.undoCount();
    const std::string e = errorOf(s, "edit_graph", {{"operations", json::array({
                                                                        {{"op", "create"}, {"parent", "fx"}, {"type", "img.blur"}, {"name", "temp"}},
                                                                        {{"op", "promote"}, {"node", "fx/temp"}, {"param", "radius"}, {"name", "temp_radius"}},
                                                                        {{"op", "collapse"}, {"nodes", json::array({"fx/temp"})}},
                                                                        {{"op", "set_params"}, {"node", "fx/nope"}, {"params", {{"radius", 1}}}},
                                                                    })}});
    CHECK(has(e, "operation 3"));
    CHECK(s.graph().toJson(true) == before);
    CHECK(s.undoCount() == history);
    // All the way back to the empty project and forward again.
    const json final = s.graph().toJson(true);
    size_t count = 0;
    while (s.canUndo()) {
        run(s, "undo");
        ++count;
    }
    CHECK(s.graph().nodes().empty());
    for (size_t k = 0; k < count; ++k) run(s, "redo");
    CHECK(s.graph().toJson(true) == final);
}

TEST_CASE("REQ-LOOP-010: inspect_node shows one iteration of a loop") {
    Session s;
    // Feedback loop: every pass lifts the grid by 1.
    run(s, "edit_graph", {{"operations", json::array({
                                              {{"op", "create"}, {"type", "geo.grid"}, {"name", "grid"}, {"params", {{"rows", 1}, {"columns", 1}}}},
                                              {{"op", "create"}, {"type", "geo.transform"}, {"name", "lift"}, {"inputs", {{"geometry", "grid"}}}, {"params", {{"translate", json::array({0, 1, 0})}}}},
                                              {{"op", "collapse"}, {"nodes", json::array({"lift"})}, {"name", "loop"}, {"type", "flow.repeat"}},
                                              {{"op", "set_params"}, {"node", "loop"}, {"params", {{"iterations", 5}}}},
                                          })}});
    CHECK(outputOf(s, "loop")["bounds"]["center"][1] == 5.0);
    auto heightAt = [&](json iteration) {
        json args = {{"node", "loop/lift"}};
        if (!iteration.is_null()) args["iteration"] = iteration;
        const json r = run(s, "inspect_node", args);
        return r["output"]["bounds"]["center"][1].get<double>();
    };
    CHECK(heightAt(nullptr) == 1.0); // default: the first pass
    CHECK(heightAt(0) == 1.0);
    CHECK(heightAt(3) == 4.0);
    CHECK(heightAt(json::array({4})) == 5.0);
    CHECK(run(s, "inspect_node", {{"node", "loop/lift"}, {"iteration", 2}})["iteration"] == json::array({2}));
    std::string e = errorOf(s, "inspect_node", {{"node", "loop/lift"}, {"iteration", 5}});
    CHECK(has(e, "iteration 5 does not exist"));
    CHECK(has(e, "5 iterations"));
    CHECK(has(errorOf(s, "inspect_node", {{"node", "loop/lift"}, {"iteration", -1}}), "iteration"));
    CHECK(has(errorOf(s, "inspect_node", {{"node", "loop/lift"}, {"iteration", "last"}}), "iteration"));
    CHECK(has(errorOf(s, "inspect_node", {{"node", "loop/lift"}, {"iteration", json::array({0, 1})}}), "inside 1 loop")); // more values than loops
    CHECK(has(errorOf(s, "inspect_node", {{"node", "loop"}, {"iteration", 0}}), "not inside a loop"));                    // the loop node itself
    const json rows = run(s, "get_geometry_data", {{"node", "loop/lift"}, {"iteration", 2}, {"attributes", json::array({"P"})}, {"limit", 1}});
    CHECK(rows["rows"][0][1][1] == 3.0);
    CommandResult png = s.execute("render_preview", {{"node", "loop/lift"}, {"iteration", 1}, {"size", 32}});
    CHECK(isPng(png.images[0].bytes));

    // For-each: the piece of one pass, and collapse_nodes straight into a loop.
    run(s, "edit_graph", {{"operations", json::array({
                                              {{"op", "create"}, {"type", "geo.box"}, {"name", "box"}},
                                              {{"op", "create"}, {"type", "geo.voronoifracture"}, {"name", "frac"}, {"inputs", {{"geometry", "box"}}}, {"params", {{"count", 6}}}},
                                              {{"op", "create"}, {"type", "geo.transform"}, {"name", "up"}, {"inputs", {{"geometry", "frac"}}}, {"params", {{"translate", json::array({0, "=$ITER", 0})}}}},
                                              {{"op", "collapse"}, {"nodes", json::array({"up"})}, {"name", "each"}, {"type", "flow.foreach"}},
                                          })}});
    const json all = outputOf(s, "each");
    const json whole = outputOf(s, "frac");
    CHECK(all["points"] == whole["points"]);
    CHECK(all["bounds"]["max"][1].get<double>() > 5.0); // the last piece moved up by 5
    const std::string inPort = run(s, "get_graph", {{"parent", "each"}, {"nodes", json::array({"up"})}})["nodes"][0]["inputs"]["geometry"].get<std::string>();
    int total = 0;
    for (int k = 0; k < 6; ++k) {
        const json piece = run(s, "inspect_node", {{"node", "each/" + inPort}, {"iteration", k}})["output"];
        for (const json& a : piece["attributes"]["primitive"])
            if (a["name"] == "piece") {
                CHECK(a["min"] == k);
                CHECK(a["max"] == k);
            }
        total += piece["points"].get<int>();
    }
    CHECK(total == whole["points"].get<int>());
    CHECK(has(errorOf(s, "inspect_node", {{"node", "each/up"}, {"iteration", 6}}), "does not exist"));

    // Nested loops: an array picks the pass of each, outermost first.
    run(s, "collapse_nodes", {{"nodes", json::array({"loop/lift"})}, {"name", "inner"}, {"type", "flow.repeat"}});
    run(s, "set_params", {{"node", "loop/inner"}, {"params", {{"iterations", 3}}}});
    run(s, "set_params", {{"node", "loop"}, {"params", {{"iterations", 2}}}});
    CHECK(outputOf(s, "loop")["bounds"]["center"][1] == 6.0);
    auto nestedAt = [&](json iteration) {
        return run(s, "inspect_node", {{"node", "loop/inner/lift"}, {"iteration", iteration}})["output"]["bounds"]["center"][1].get<double>();
    };
    CHECK(nestedAt(json::array({0, 0})) == 1.0);
    CHECK(nestedAt(json::array({0, 2})) == 3.0);
    CHECK(nestedAt(json::array({1, 1})) == 5.0);
    CHECK(nestedAt(1) == 4.0); // outer pass 1, inner pass 0
    CHECK(has(errorOf(s, "inspect_node", {{"node", "loop/inner/lift"}, {"iteration", json::array({1, 3})}}), "does not exist"));
}

TEST_CASE("REQ-SESSION-012: previews report a CPU fallback and apply exposure to scenes") {
    Session s;
    run(s, "create_node", {{"type", "geo.sphere"}, {"name", "ball"}});
    const RenderBackend saved = renderBackend();
    // CPU selected: nothing to report.
    setRenderBackend(RenderBackend::Cpu);
    CHECK(!s.execute("render_preview", {{"node", "ball"}, {"size", 32}}).data.contains("renderer_note"));
    // GPU requested: a note exactly when the picture was drawn by the CPU renderer after all.
    setRenderBackend(RenderBackend::Gpu);
    const json r = s.execute("render_preview", {{"node", "ball"}, {"size", 32}}).data;
    const std::string why = renderFallbackReason();
    if (why.empty()) {
        CHECK(!r.contains("renderer_note"));
    } else {
        REQUIRE(r.contains("renderer_note"));
        CHECK(has(r["renderer_note"].get<std::string>(), why));
        CHECK(has(r["renderer_note"].get<std::string>(), "CPU"));
    }
    setRenderBackend(RenderBackend::Cpu);

    // Scene previews: `exposure` reaches the scene renderer (brighter picture).
    run(s, "create_node", {{"type", "fx.scene"}, {"name", "stage"}});
    const Node& stage = s.graph().resolve("stage");
    auto brightness = [&](float exposure) {
        PreviewOptions po;
        po.size = 48;
        po.exposure = exposure;
        const auto img = s.renderPreview(stage, po);
        double sum = 0;
        for (size_t k = 0; k < img->pixelCount(); ++k) sum += img->data[k * 4] + img->data[k * 4 + 1] + img->data[k * 4 + 2];
        return sum / (double)img->pixelCount();
    };
    const double normal = brightness(0), brighter = brightness(2), darker = brightness(-2);
    CHECK(brighter > normal * 1.2);
    CHECK(darker < normal * 0.8);
    setRenderBackend(saved);
}

namespace {

// box -> sn (subnet with input g, output o and a promoted float amt) ; inside: g -> <inner> -> o.
void buildAmtSubnet(Session& s, double amt, const json& inner) {
    run(s, "create_node", {{"type", "geo.box"}, {"name", "box"}});
    run(s, "create_node", {{"type", "flow.subnet"}, {"name", "sn"}});
    run(s, "edit_interface", {{"node", "sn"},
                              {"inputs", json::array({{{"name", "g"}, {"type", "geometry"}}})},
                              {"outputs", json::array({{{"name", "o"}, {"type", "geometry"}}})},
                              {"params", json::array({{{"name", "amt"}, {"type", "float"}, {"default", amt}}})}});
    json c = inner;
    c["parent"] = "sn";
    const std::string name = c["name"];
    run(s, "create_node", c);
    run(s, "connect", {{"from", "sn/g"}, {"to", "sn/" + name}});
    run(s, "connect", {{"from", "sn/" + name}, {"to", "sn/o"}});
    run(s, "connect", {{"from", "box"}, {"to", "sn"}});
}

double centerY(Session& s, const std::string& node, double frame = 0) { return outputOf(s, node, frame)["bounds"]["center"][1].get<double>(); }

} // namespace

TEST_CASE("REQ-SUBNET-013: a snippet's ch('../name') with single quotes is a dependency like ch(\"../name\")") {
    Session s;
    buildAmtSubnet(s, 1, {{"type", "geo.wrangle"}, {"name", "w"}, {"params", {{"code", "@P.y += ch('../amt');"}}}});
    CHECK(centerY(s, "sn") == doctest::Approx(1.0));
    run(s, "set_params", {{"node", "sn"}, {"params", {{"amt", 5}}}});
    CHECK(centerY(s, "sn") == doctest::Approx(5.0)); // was served stale from the cache
    run(s, "set_params", {{"node", "sn"}, {"params", {{"amt", "=$F"}}}});
    CHECK(centerY(s, "sn", 3) == doctest::Approx(3.0));
    CHECK(centerY(s, "sn", 9) == doctest::Approx(9.0));
    CHECK(run(s, "inspect_node", {{"node", "sn"}, {"frame", 9}})["status"]["time_dependent"] == true);
}

TEST_CASE("REQ-SUBNET-008: a snippet that arrives through a link keeps its loop and container dependencies") {
    SUBCASE("ch(\"../amt\") in a promoted snippet") {
        Session s;
        buildAmtSubnet(s, 1, {{"type", "geo.wrangle"}, {"name", "w"}, {"params", {{"code", "@P.y += ch(\"../amt\");"}}}});
        CHECK(centerY(s, "sn") == doctest::Approx(1.0));
        run(s, "promote_param", {{"node", "sn/w"}, {"param", "code"}});
        CHECK(centerY(s, "sn") == doctest::Approx(1.0));
        run(s, "set_params", {{"node", "sn"}, {"params", {{"amt", 5}}}});
        CHECK(centerY(s, "sn") == doctest::Approx(5.0));
        run(s, "set_params", {{"node", "sn"}, {"params", {{"amt", "=$F"}}}});
        CHECK(centerY(s, "sn", 4) == doctest::Approx(4.0));
        CHECK(centerY(s, "sn", 7) == doctest::Approx(7.0));
    }
    SUBCASE("$ITER in a promoted snippet of a loop") {
        Session s;
        run(s, "create_node", {{"type", "geo.box"}, {"name", "box"}});
        run(s, "create_node", {{"type", "flow.foreach"}, {"name", "fe"}, {"params", {{"method", "number"}, {"count", 3}}}});
        run(s, "edit_interface", {{"node", "fe"},
                                  {"inputs", json::array({{{"name", "g"}, {"type", "geometry"}, {"loop", "input"}}})},
                                  {"outputs", json::array({{{"name", "o"}, {"type", "geometry"}}})}});
        run(s, "create_node", {{"type", "geo.wrangle"}, {"name", "w"}, {"parent", "fe"}, {"params", {{"code", "@P.x += $ITER;"}}}});
        run(s, "connect", {{"from", "fe/g"}, {"to", "fe/w"}});
        run(s, "connect", {{"from", "fe/w"}, {"to", "fe/o"}});
        run(s, "connect", {{"from", "box"}, {"to", "fe"}});
        CHECK(outputOf(s, "fe")["bounds"]["max"][0].get<double>() == doctest::Approx(2.5));
        run(s, "promote_param", {{"node", "fe/w"}, {"param", "code"}});
        CHECK(outputOf(s, "fe")["bounds"]["max"][0].get<double>() == doctest::Approx(2.5));
        run(s, "set_params", {{"node", "fe"}, {"params", {{"count", 4}}}});
        const json o = outputOf(s, "fe");
        CHECK(o["points"] == 96);
        CHECK(o["bounds"]["max"][0].get<double>() == doctest::Approx(3.5)); // all copies sat at x = 0 before
    }
}

TEST_CASE("REQ-SUBNET-022: collapse_nodes and edit_interface rewrite ch('../name') written with single quotes") {
    Session s;
    buildAmtSubnet(s, 2, {{"type", "geo.transform"}, {"name", "xf"}, {"params", {{"translate", json::array({0, {{"expr", "ch('../amt')"}}, 0})}}}});
    CHECK(centerY(s, "sn") == doctest::Approx(2.0));
    run(s, "collapse_nodes", {{"nodes", json::array({"xf"})}, {"parent", "sn"}, {"name", "inner"}});
    CHECK(errorOf(s, "inspect_node", {{"node", "sn"}}).empty());
    CHECK(centerY(s, "sn") == doctest::Approx(2.0));
    const json xf = run(s, "get_graph", {{"parent", "sn/inner"}, {"nodes", json::array({"xf"})}})["nodes"][0];
    CHECK(xf["params"]["translate"][1]["expr"] == "ch('../../amt')"); // the quote style is kept
    run(s, "undo");

    // A rename follows single-quoted references too.
    run(s, "edit_interface", {{"node", "sn"}, {"rename", {{"amt", "lift"}}}});
    CHECK(run(s, "get_graph", {{"parent", "sn"}, {"nodes", json::array({"xf"})}})["nodes"][0]["params"]["translate"][1]["expr"] == "ch('../lift')");
    CHECK(centerY(s, "sn") == doctest::Approx(2.0));
}

TEST_CASE("REQ-SUBNET-023: expand_subnet replaces ch('../name') written with single quotes") {
    Session s;
    buildAmtSubnet(s, 2, {{"type", "geo.transform"}, {"name", "xf"}, {"params", {{"translate", json::array({0, {{"expr", "ch('../amt') * 2"}}, 0})}}}});
    CHECK(centerY(s, "sn") == doctest::Approx(4.0));
    run(s, "expand_subnet", {{"node", "sn"}});
    CHECK(errorOf(s, "inspect_node", {{"node", "xf"}}).empty());
    CHECK(centerY(s, "xf") == doctest::Approx(4.0));
}

TEST_CASE("REQ-SUBNET-023: expand_subnet refuses a linked snippet that reads the subnet") {
    Session s;
    buildAmtSubnet(s, 5, {{"type", "geo.wrangle"}, {"name", "w"}, {"params", {{"code", "@P.y += ch(\"../amt\");"}}}});
    CHECK(centerY(s, "sn") == doctest::Approx(5.0));
    run(s, "promote_param", {{"node", "sn/w"}, {"param", "code"}});
    const json before = run(s, "get_graph");
    const std::string e = errorOf(s, "expand_subnet", {{"node", "sn"}});
    CHECK(has(e, "reads a parameter of the subnet"));
    CHECK(run(s, "get_graph") == before); // nothing changed
    CHECK(centerY(s, "sn") == doctest::Approx(5.0));

    // A linked snippet that does not read the subnet is copied and still cooks after expanding.
    Session t;
    buildAmtSubnet(t, 5, {{"type", "geo.wrangle"}, {"name", "w"}, {"params", {{"code", "@P.y += 3;"}}}});
    run(t, "promote_param", {{"node", "sn/w"}, {"param", "code"}});
    run(t, "expand_subnet", {{"node", "sn"}});
    CHECK(centerY(t, "w") == doctest::Approx(3.0));

    // collapse_nodes refuses to move a node whose linked snippet reads a container around it.
    Session u;
    buildAmtSubnet(u, 5, {{"type", "geo.wrangle"}, {"name", "w"}, {"params", {{"code", "@P.y += ch(\"../amt\");"}}}});
    run(u, "promote_param", {{"node", "sn/w"}, {"param", "code"}});
    CHECK(has(errorOf(u, "collapse_nodes", {{"nodes", json::array({"w"})}, {"parent", "sn"}}), "before collapsing"));
    CHECK(centerY(u, "sn") == doctest::Approx(5.0));
}

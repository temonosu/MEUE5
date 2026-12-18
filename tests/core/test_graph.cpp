// Graph, parameter and evaluator tests. Requirement IDs refer to docs/spec/01-requirements.md.
#include <set>
#include <limits>
#include <doctest.h>

#include "core/evaluator.h"
#include "core/sim.h"
#include "core/wrangle.h"

using namespace vfx;

namespace {

int gCooks = 0; // incremented by every test node cook
uint64_t gExternalStamp = 1;
float gExternalValue = 0.25f;

// test.value: image whose red channel is `value`; test.add: sums two images; test.fail: always errors;
// test.points: N points; test.sim: counter simulation; test.wrangle / test.pixel: snippet hosts.
struct RegisterTestNodes {
    RegisterTestNodes() {
        NodeRegistry& r = NodeRegistry::instance();
        {
            NodeTypeDef d;
            d.name = "test.value";
            d.outputs = {imageOut()};
            d.params = {P::Float("value", 1).range(0, 10), P::Int("count", 3).hardRange(1, 8), P::Vec3("vec", 1, 2, 3),
                        P::Menu("mode", {"a", "b", "c"}, 1), P::String("text", "hi"), P::Ramp("ramp"), P::Color("tint", 1, 1, 1, 1),
                        P::Bool("flag", true)};
            d.cook = [](CookContext& ctx) {
                ++gCooks;
                auto img = std::make_shared<Image>(2, 2, Vec4(ctx.f("value"), (float)ctx.frame(), ctx.v3("vec").z, 1));
                ctx.setOutput(img);
            };
            r.add(d);
        }
        {
            NodeTypeDef d;
            d.name = "test.add";
            d.inputs = {imageIn("a"), imageIn("b", true)};
            d.outputs = {imageOut()};
            d.params = {P::Float("offset", 0)};
            d.cook = [](CookContext& ctx) {
                ++gCooks;
                auto out = cloneImage(ctx.image(0));
                ImagePtr b = ctx.image(1);
                for (size_t i = 0; i < out->pixelCount(); ++i) out->data[i * 4] += (b ? b->data[i * 4] : 0.0f) + ctx.f("offset");
                ctx.setOutput(out);
            };
            r.add(d);
        }
        {
            NodeTypeDef d;
            d.name = "test.fail";
            d.inputs = {imageIn("a", true)};
            d.outputs = {imageOut()};
            d.cook = [](CookContext& ctx) { ctx.warn("about to fail"); ctx.fail("deliberate failure"); };
            r.add(d);
        }
        {
            NodeTypeDef d;
            d.name = "test.merge";
            d.inputs = {PortDef{"in", DataType::Image, true, true, {}}};
            d.outputs = {imageOut()};
            d.cook = [](CookContext& ctx) {
                auto out = std::make_shared<Image>(2, 2);
                for (int k = 0; k < ctx.inputCount(0); ++k) out->data[0] += ctx.image(0, k)->data[0];
                ctx.setOutput(out);
            };
            r.add(d);
        }
        {
            NodeTypeDef d;
            d.name = "test.points";
            d.outputs = {geoOut()};
            d.params = {P::Int("count", 4)};
            d.cook = [](CookContext& ctx) {
                auto g = std::make_shared<Geometry>();
                for (int k = 0; k < ctx.i("count"); ++k) g->addPoint({(float)k, 0, 0});
                ctx.setOutput(g);
            };
            r.add(d);
        }
        {
            NodeTypeDef d;
            d.name = "test.sim";
            d.outputs = {imageOut()};
            d.params = {P::Float("rate", 1)};
            d.time = TimeBehavior::Dependent;
            d.cook = [](CookContext& ctx) {
                struct S { float total = 0; int steps = 0; };
                const float rate = ctx.f("rate");
                const S& s = simulate<S>(ctx, ctx.frameStart(), [](S& st) { st = S(); }, [&](S& st, int) { st.total += rate; ++st.steps; ++gCooks; });
                ctx.setOutput(std::make_shared<Image>(1, 1, Vec4(s.total, (float)s.steps, 0, 1)));
            };
            r.add(d);
        }
        {
            NodeTypeDef d;
            d.name = "test.wrangle";
            d.inputs = {geoIn()};
            d.outputs = {geoOut()};
            d.params = {P::Code("code", ""), P::Float("a", 2), P::Vec3("va", 1, 2, 3), P::Ramp("ramp"), P::String("expr", "")};
            d.cook = [](CookContext& ctx) {
                auto g = cloneGeo(ctx.geo(0));
                runAttribWrangle(ctx, *g, AttribOwner::Point, ctx.s("code"));
                if (!ctx.s("expr").empty()) {
                    std::vector<float> v = evalAttribExpression(ctx, *g, AttribOwner::Point, ctx.s("expr"));
                    Attribute& sel = g->points.addFloat("sel");
                    for (size_t i = 0; i < v.size(); ++i) sel.setFloat(i, v[i]);
                }
                ctx.setOutput(g);
            };
            r.add(d);
        }
        {
            NodeTypeDef d;
            d.name = "test.pixel";
            d.inputs = {imageIn("a", true)};
            d.outputs = {imageOut()};
            d.params = {P::Code("code", "")};
            d.cook = [](CookContext& ctx) {
                auto img = std::make_shared<Image>(4, 2, Vec4(0, 0, 0, 1));
                ImagePtr a = ctx.image(0);
                runImageWrangle(ctx, *img, ctx.s("code"), {a.get()});
                ctx.setOutput(img);
            };
            r.add(d);
        }
        {
            NodeTypeDef d;
            d.name = "test.voxel";
            d.outputs = {volumeOut()};
            d.params = {P::Code("code", ""), P::Bool("vector", false)};
            d.cook = [](CookContext& ctx) {
                auto v = std::make_shared<Volume>(4, 3, 2, ctx.b("vector") ? 3 : 1, Vec3(0), Vec3(4, 3, 2));
                runVolumeWrangle(ctx, *v, ctx.s("code"));
                ctx.setOutput(v);
            };
            r.add(d);
        }
        {
            NodeTypeDef d;
            d.name = "test.shift";
            d.inputs = {imageIn("a")};
            d.outputs = {imageOut()};
            d.params = {P::Float("frame", 0)};
            d.time = TimeBehavior::Independent;
            d.cook = [](CookContext& ctx) { ctx.setOutput(ctx.imageAt(0, ctx.params().d("frame"))); };
            r.add(d);
        }
        {
            NodeTypeDef d;
            d.name = "test.external";
            d.outputs = {imageOut()};
            d.params = {P::File("file", "")};
            d.contentStamp = [](const Node&, const std::function<const ParamValue&(std::string_view)>& param) -> uint64_t {
                return param("file").s.empty() ? 0ull : gExternalStamp;
            };
            d.cook = [](CookContext& ctx) {
                ++gCooks;
                ctx.setOutput(std::make_shared<Image>(2, 2, Vec4(gExternalValue, 0, 0, 1)));
            };
            r.add(d);
        }
    }
} registerTestNodes;

float red(Evaluator& ev, const Node& n, double frame = 0) {
    return std::static_pointer_cast<const Image>(ev.cook(n.id, 0, frame))->data[0];
}

} // namespace

TEST_CASE("REQ-GRAPH-001: nodes get unique names and can be removed") {
    Graph g;
    Node& a = g.addNode("test.value");
    Node& b = g.addNode("test.value");
    Node& c = g.addNode("test.value", "hero");
    CHECK(a.name == "value1");
    CHECK(b.name == "value2");
    CHECK(c.name == "hero");
    CHECK(g.addNode("test.value", "hero").name == "hero1");
    CHECK(&g.resolve("value2") == &b);
    CHECK(&g.resolve(std::to_string(a.id)) == &a);
    CHECK_THROWS_AS(g.resolve("nope"), GraphError);
    CHECK_THROWS_AS(g.addNode("no.such.type"), GraphError);
    NodeId id = a.id;
    g.removeNode(id);
    CHECK(g.find(id) == nullptr);
    CHECK(g.nodes().size() == 3);
}

TEST_CASE("REQ-GRAPH-006: rename validates names") {
    Graph g;
    Node& a = g.addNode("test.value");
    g.addNode("test.value", "taken");
    g.rename(a.id, "fire_core");
    CHECK(a.name == "fire_core");
    CHECK_THROWS_AS(g.rename(a.id, "taken"), GraphError);
    CHECK_THROWS_AS(g.rename(a.id, "1bad"), GraphError);
    CHECK_THROWS_AS(g.rename(a.id, "has space"), GraphError);
}

TEST_CASE("REQ-GRAPH-002: connections are type checked and cycles rejected") {
    Graph g;
    Node& v = g.addNode("test.value");
    Node& a1 = g.addNode("test.add");
    Node& a2 = g.addNode("test.add");
    Node& pts = g.addNode("test.points");
    g.connect(v.id, 0, a1.id, 0);
    g.connect(a1.id, 0, a2.id, 0);
    CHECK(g.dependsOn(a2.id, v.id));
    CHECK_THROWS_AS(g.connect(a2.id, 0, a1.id, 1), GraphError); // cycle
    CHECK_THROWS_AS(g.connect(a1.id, 0, a1.id, 1), GraphError); // self
    CHECK_THROWS_AS(g.connect(pts.id, 0, a1.id, 1), GraphError); // geometry -> image
    CHECK_THROWS_AS(g.connect(v.id, 3, a1.id, 0), GraphError);
    CHECK_THROWS_AS(g.connect(v.id, 0, a1.id, 9), GraphError);
    // A single-link input is replaced by a new connection.
    Node& v2 = g.addNode("test.value");
    g.connect(v2.id, 0, a1.id, 0);
    CHECK(a1.inputs[0].size() == 1);
    CHECK(a1.inputs[0][0].node == v2.id);
    g.disconnect(a1.id, 0);
    CHECK(a1.inputs[0].empty());
    // Removing a node removes links that reference it.
    g.removeNode(a1.id);
    CHECK(a2.inputs[0].empty());
}

TEST_CASE("REQ-GRAPH-003: multi-input ports keep an ordered list") {
    Graph g;
    Node& m = g.addNode("test.merge");
    Node& a = g.addNode("test.value");
    Node& b = g.addNode("test.value");
    g.setParam(b.id, "value", 5);
    g.connect(a.id, 0, m.id, 0);
    g.connect(b.id, 0, m.id, 0);
    g.connect(b.id, 0, m.id, 0); // duplicate ignored
    CHECK(m.inputs[0].size() == 2);
    Evaluator ev(&g);
    CHECK(red(ev, m) == doctest::Approx(6));
    g.disconnect(m.id, 0, 0);
    CHECK(red(ev, m) == doctest::Approx(5));
}

TEST_CASE("REQ-PARAM-001: parameter JSON encoding round-trips for every type") {
    Graph g;
    Node& n = g.addNode("test.value");
    g.setParam(n.id, "value", 2.5);
    g.setParam(n.id, "count", 5);
    g.setParam(n.id, "vec", json::array({1, 2, 9}));
    g.setParam(n.id, "mode", "c");
    g.setParam(n.id, "text", "hello");
    g.setParam(n.id, "flag", false);
    g.setParam(n.id, "tint", json::array({0.1, 0.2, 0.3})); // alpha defaults to 1
    g.setParam(n.id, "ramp", json::parse(R"({"interp":"smooth","keys":[{"pos":0,"value":1},{"pos":1,"value":0}]})"));
    CHECK(g.getParam(n.id, "value") == 2.5);
    CHECK(g.getParam(n.id, "count") == 5);
    CHECK(g.getParam(n.id, "vec")[2] == 9.0);
    CHECK(g.getParam(n.id, "mode") == "c");
    CHECK(g.getParam(n.id, "flag") == false);
    CHECK(g.getParam(n.id, "tint")[3] == 1.0);
    CHECK(g.getParam(n.id, "ramp")["interp"] == "smooth");
    g.setParam(n.id, "mode", 0); // by index
    CHECK(g.getParam(n.id, "mode") == "a");
    g.setParam(n.id, "vec", 4); // uniform shorthand
    CHECK(g.getParam(n.id, "vec")[1] == 4.0);
}

TEST_CASE("REQ-PARAM-005: invalid parameter values are rejected with helpful messages") {
    Graph g;
    Node& n = g.addNode("test.value");
    try {
        g.setParam(n.id, "mode", "zzz");
        FAIL("expected an error");
    } catch (const GraphError& e) {
        CHECK(std::string(e.what()).find("a, b, c") != std::string::npos);
    }
    try {
        g.setParam(n.id, "nope", 1);
        FAIL("expected an error");
    } catch (const GraphError& e) {
        CHECK(std::string(e.what()).find("value") != std::string::npos); // lists valid parameter names
    }
    CHECK_THROWS_AS(g.setParam(n.id, "vec", json::array({1, 2})), GraphError);
    CHECK_THROWS_AS(g.setParam(n.id, "text", 5), GraphError);
    CHECK_THROWS_AS(g.setParam(n.id, "ramp", "x"), GraphError);
    CHECK(g.getParam(n.id, "mode") == "b"); // unchanged after failures
}

TEST_CASE("REQ-PARAM-004: hard ranges clamp constants and expression results") {
    Graph g;
    Node& n = g.addNode("test.value");
    g.setParam(n.id, "count", 100);
    CHECK(g.getParam(n.id, "count") == 8);
    g.setParam(n.id, "count", "=$F * 100");
    Evaluator ev(&g);
    CHECK(ev.evalParams(n, 3).i("count") == 8);
    CHECK(ev.evalParams(n, 0).i("count") == 1);
}

TEST_CASE("REQ-PARAM-002: per-component expressions are evaluated at the cook frame") {
    Graph g;
    g.settings.fps = 10;
    g.settings.globals["SPEED"] = 3;
    Node& n = g.addNode("test.value");
    g.setParam(n.id, "value", json{{"expr", "$F * 2"}});
    g.setParam(n.id, "vec", json::array({1, "=$T", json{{"expr", "$SPEED + 1"}}}));
    Evaluator ev(&g);
    EvalParams p = ev.evalParams(n, 5);
    CHECK(p.f("value") == doctest::Approx(10));
    CHECK(p.v3("vec").x == 1.0f);
    CHECK(p.v3("vec").y == doctest::Approx(0.5));
    CHECK(p.v3("vec").z == doctest::Approx(4));
    CHECK(p.menu("mode") == 1);
    CHECK(p.menuIs("mode", "b"));
    CHECK(p.s("text") == "hi");
    CHECK(g.getParam(n.id, "value")["expr"] == "$F * 2");
    g.setParam(n.id, "value", "=$NOPE");
    CHECK_THROWS_AS(ev.evalParams(n, 0), CookError);
    g.setParam(n.id, "value", "=1 +");
    CHECK_THROWS_AS(ev.evalParams(n, 0), CookError);
    CHECK(ev.evalExpression("$FEND - $FSTART + 1", 0) == doctest::Approx(64));
}

TEST_CASE("REQ-GRAPH-004: project JSON round-trips") {
    Graph g;
    g.settings.name = "Fire";
    g.settings.fps = 24;
    g.settings.frameEnd = 47;
    g.settings.globals["AMP"] = 0.5;
    Node& v = g.addNode("test.value", "src");
    Node& a = g.addNode("test.add");
    g.setParam(v.id, "value", "=$F");
    g.setParam(v.id, "mode", "c");
    g.connect(v.id, 0, a.id, 0);
    g.connect(v.id, 0, a.id, 1);
    a.x = 120;
    a.y = -40;
    a.bypass = true;
    a.comment = "note";
    g.displayNode = a.id;
    json j = g.toJson();
    Graph h;
    h.fromJson(json::parse(j.dump()));
    CHECK(h.toJson() == j);
    CHECK(h.settings.fps == 24);
    CHECK(h.settings.globals.at("AMP") == 0.5);
    const Node& a2 = h.resolve("add1");
    CHECK(a2.inputs[1].size() == 1);
    CHECK(a2.bypass);
    CHECK(a2.comment == "note");
    CHECK(a2.x == 120.0f);
    CHECK(h.displayNode == a2.id);
    CHECK(h.getParam(h.resolve("src").id, "value")["expr"] == "$F");
    // New nodes get ids that do not collide with loaded ones.
    Node& n = h.addNode("test.value");
    CHECK(n.id != a2.id);
    CHECK(n.id != h.resolve("src").id);
}

TEST_CASE("REQ-GRAPH-005: a failed load leaves the graph untouched") {
    Graph g;
    g.addNode("test.value", "keep");
    uint64_t rev = g.revision();
    CHECK_THROWS_AS(g.fromJson(json::parse(R"({"hello":1})")), GraphError);
    CHECK_THROWS_AS(g.fromJson(json::parse(R"({"vfxtool":"project","version":1,"nodes":[{"name":"x","type":"no.such"}]})")), GraphError);
    CHECK_THROWS_AS(g.fromJson(json::parse(R"({"vfxtool":"project","version":99,"nodes":[]})")), GraphError);
    CHECK_THROWS_AS(g.fromJson(json::parse(
                        R"({"vfxtool":"project","version":1,"nodes":[{"name":"a","type":"test.add","inputs":{"a":[{"node":"ghost"}]}}]})")),
                    GraphError);
    CHECK(g.findByName("keep") != nullptr);
    CHECK(g.revision() == rev);
}

TEST_CASE("REQ-EVAL-001: cooking is lazy and pull based") {
    Graph g;
    Node& v = g.addNode("test.value");
    Node& unused = g.addNode("test.fail");
    Node& a = g.addNode("test.add");
    g.connect(v.id, 0, a.id, 0);
    g.setParam(v.id, "value", 4);
    g.setParam(a.id, "offset", 1);
    Evaluator ev(&g);
    CHECK(red(ev, a) == doctest::Approx(5)); // the unconnected failing node is never cooked
    CHECK(ev.status(unused.id) == nullptr);
    CHECK(ev.status(a.id)->cooked);
    CHECK(ev.status(a.id)->cookMs >= 0.0);
    Node& lonely = g.addNode("test.add");
    try {
        ev.cook(lonely.id, 0, 0);
        FAIL("expected an error");
    } catch (const CookError& e) {
        CHECK(std::string(e.what()).find("not connected") != std::string::npos);
        CHECK(e.nodeName == lonely.name);
    }
}

TEST_CASE("REQ-EVAL-002/003: results are cached and only affected nodes recook") {
    Graph g;
    Node& v1 = g.addNode("test.value");
    Node& v2 = g.addNode("test.value");
    Node& a = g.addNode("test.add");
    g.setParam(v2.id, "value", 2);
    g.connect(v1.id, 0, a.id, 0);
    g.connect(v2.id, 0, a.id, 1);
    Evaluator ev(&g);
    gCooks = 0;
    CHECK(red(ev, a) == doctest::Approx(3));
    CHECK(gCooks == 3);
    CHECK(red(ev, a) == doctest::Approx(3));
    CHECK(gCooks == 3); // full cache hit
    CHECK(ev.cookCount() == 3);
    g.setParam(v2.id, "value", 10);
    CHECK(red(ev, a) == doctest::Approx(11));
    CHECK(gCooks == 5); // v2 and add recook; v1 is reused
    g.setParam(v2.id, "value", 2);
    CHECK(red(ev, a) == doctest::Approx(3));
    CHECK(gCooks == 5); // reverting a value hits the old cache entry again (content addressed)
    v1.x = 99; // editor-only changes never invalidate
    g.touch();
    CHECK(red(ev, a) == doctest::Approx(3));
    CHECK(gCooks == 5);
    // Identical type + parameters + inputs -> identical signature -> one shared cache entry.
    g.setParam(v2.id, "value", 1);
    CHECK(ev.signature(v1.id) == ev.signature(v2.id));
    CHECK(red(ev, a) == doctest::Approx(2));
    CHECK(gCooks == 6); // only `add` recooks: v2 reuses v1's result
}

TEST_CASE("REQ-EVAL-004: static nodes cook once across frames, animated ones per frame") {
    Graph g;
    Node& stat = g.addNode("test.value");
    Node& anim = g.addNode("test.value");
    g.setParam(anim.id, "value", "=$F");
    Node& a = g.addNode("test.add");
    g.connect(stat.id, 0, a.id, 0);
    g.connect(anim.id, 0, a.id, 1);
    Evaluator ev(&g);
    CHECK(!ev.isTimeDependent(stat.id));
    CHECK(ev.isTimeDependent(anim.id));
    CHECK(ev.isTimeDependent(a.id));
    gCooks = 0;
    CHECK(red(ev, a, 0) == doctest::Approx(1));
    CHECK(red(ev, a, 1) == doctest::Approx(2));
    CHECK(red(ev, a, 2) == doctest::Approx(3));
    CHECK(gCooks == 1 + 3 + 3);
    CHECK(red(ev, a, 1) == doctest::Approx(2));
    CHECK(gCooks == 7);
    g.setParam(anim.id, "value", "=$FPS"); // not a time-varying variable
    CHECK(!ev.isTimeDependent(a.id));
}

TEST_CASE("REQ-EVAL-005: errors are recorded on the failing node and block downstream") {
    Graph g;
    Node& f = g.addNode("test.fail");
    Node& a = g.addNode("test.add");
    g.connect(f.id, 0, a.id, 0);
    Evaluator ev(&g);
    try {
        ev.cook(a.id, 0, 0);
        FAIL("expected an error");
    } catch (const CookError& e) {
        CHECK(e.nodeName == f.name);
        CHECK(std::string(e.what()) == "deliberate failure");
    }
    CHECK(ev.status(f.id)->error == "deliberate failure");
    CHECK(ev.status(f.id)->warnings.size() == 1);
    CHECK(ev.status(a.id)->error.find(f.name) != std::string::npos);
    CHECK(!ev.status(a.id)->cooked);
    CHECK_THROWS_AS(ev.cook(a.id, 5, 0), CookError);
    CHECK_THROWS_AS(ev.cook(9999, 0, 0), CookError);
}

TEST_CASE("REQ-EVAL-006: bypassed nodes pass their first input through") {
    Graph g;
    Node& v = g.addNode("test.value");
    Node& a = g.addNode("test.add");
    g.setParam(a.id, "offset", 100);
    g.connect(v.id, 0, a.id, 0);
    Evaluator ev(&g);
    CHECK(red(ev, a) == doctest::Approx(101));
    a.bypass = true;
    g.touch();
    CHECK(red(ev, a) == doctest::Approx(1));
}

TEST_CASE("REQ-EVAL-007: simulations step forward, reuse state and restart when needed") {
    Graph g;
    Node& s = g.addNode("test.sim");
    Evaluator ev(&g);
    gCooks = 0;
    CHECK(red(ev, s, 5) == doctest::Approx(5));
    CHECK(gCooks == 5);
    CHECK(red(ev, s, 8) == doctest::Approx(8));
    CHECK(gCooks == 8); // continued from frame 5
    CHECK(red(ev, s, 5) == doctest::Approx(5));
    CHECK(gCooks == 8); // output cache
    ev.clearCache();
    CHECK(red(ev, s, 3) == doctest::Approx(3));
    CHECK(gCooks == 11); // earlier frame without cache: restart from the start frame
    g.setParam(s.id, "rate", 2);
    CHECK(red(ev, s, 4) == doctest::Approx(8));
    CHECK(gCooks == 15); // parameter change resets the state
    CHECK(red(ev, s, -10) == doctest::Approx(0)); // before the start frame: initial state
    CHECK(ev.isTimeDependent(s.id));
}

TEST_CASE("REQ-EVAL-008: the cache respects its memory limit") {
    Graph g;
    Node& v = g.addNode("test.value");
    g.setParam(v.id, "value", "=$F");
    Evaluator ev(&g);
    ev.setCacheLimit(1024);
    for (int f = 0; f < 200; ++f) red(ev, v, f);
    CHECK(ev.cacheBytes() <= 1024 + 512);
    CHECK(ev.cacheEntries() < 200);
    CHECK(red(ev, v, 3) == doctest::Approx(3)); // evicted entries simply recook
}

TEST_CASE("REQ-EVAL-009: nodes can evaluate inputs at other frames") {
    Graph g;
    Node& v = g.addNode("test.value");
    g.setParam(v.id, "value", "=$F");
    Node& sh = g.addNode("test.shift");
    g.connect(v.id, 0, sh.id, 0);
    g.setParam(sh.id, "frame", 7);
    Evaluator ev(&g);
    CHECK(red(ev, sh, 0) == doctest::Approx(7));
    CHECK(red(ev, sh, 50) == doctest::Approx(7));
    CHECK(!ev.isTimeDependent(sh.id)); // frozen at a constant frame
    g.setParam(sh.id, "frame", "=$F - 2");
    CHECK(ev.isTimeDependent(sh.id));
    CHECK(red(ev, sh, 10) == doctest::Approx(8));
}

TEST_CASE("REQ-EVAL-011: a cancel request aborts the cook") {
    Graph g;
    Node& v = g.addNode("test.value");
    Evaluator ev(&g);
    ev.cancelCheck = [] { return true; };
    CHECK_THROWS_AS(ev.cook(v.id, 0, 0), CookError);
    ev.cancelCheck = nullptr;
    CHECK(red(ev, v) == doctest::Approx(1));
}

TEST_CASE("REQ-EXPR-003/008: geometry snippets create attributes and read node parameters") {
    Graph g;
    Node& pts = g.addNode("test.points");
    Node& w = g.addNode("test.wrangle");
    g.connect(pts.id, 0, w.id, 0);
    g.setParam(w.id, "code", "@P.y = @ptnum * ch(\"a\"); v@Cd = ch(\"va\"); f@t = chramp(\"ramp\", @ptnum / (@numpt - 1)); i@k = @ptnum * 2; @P.z = $F;");
    g.setParam(w.id, "expr", "@P.x >= 2");
    Evaluator ev(&g);
    auto geo = std::static_pointer_cast<const Geometry>(ev.cook(w.id, 0, 3));
    CHECK(geo->validate().empty());
    CHECK(geo->P(3).y == doctest::Approx(6));
    CHECK(geo->P(1).z == doctest::Approx(3));
    CHECK(geo->points.find("Cd")->tupleSize == 3);
    CHECK(geo->points.find("Cd")->getVec3(2).z == doctest::Approx(3));
    CHECK(geo->points.find("t")->getFloat(3) == doctest::Approx(1));
    CHECK(geo->points.find("k")->type == AttribType::Int);
    CHECK(geo->points.find("k")->i[3] == 6);
    CHECK(geo->points.find("sel")->getFloat(1) == 0.0f);
    CHECK(geo->points.find("sel")->getFloat(2) == 1.0f);
    CHECK(ev.isTimeDependent(w.id)); // REQ-EVAL-004: $F inside a snippet makes the node time dependent
    CHECK(std::static_pointer_cast<const Geometry>(ev.cook(w.id, 0, 9))->P(1).z == doctest::Approx(9));
    g.setParam(w.id, "code", "@P.y = ;");
    try {
        ev.cook(w.id, 0, 0);
        FAIL("expected an error");
    } catch (const CookError& e) {
        CHECK(std::string(e.what()).find("line 1") != std::string::npos);
    }
    g.setParam(w.id, "code", "@P.y = ch(\"missing\");");
    CHECK_THROWS_AS(ev.cook(w.id, 0, 0), CookError);
}

TEST_CASE("REQ-EXPR-009: pixel snippets see @C @uv @x @y and tex()") {
    Graph g;
    Node& v = g.addNode("test.value");
    g.setParam(v.id, "value", 0.25);
    Node& p = g.addNode("test.pixel");
    g.connect(v.id, 0, p.id, 0);
    g.setParam(p.id, "code", "@C = set(@uv.x, @y, tex(0, 0.5, 0.5).x, @x / @resx);");
    Evaluator ev(&g);
    auto img = std::static_pointer_cast<const Image>(ev.cook(p.id, 0, 0));
    CHECK(img->at(1, 0).x == doctest::Approx(0.375f)); // (1 + 0.5) / 4
    CHECK(img->at(2, 1).y == 1.0f);
    CHECK(img->at(0, 0).z == doctest::Approx(0.25f));
    CHECK(img->at(3, 1).w == doctest::Approx(0.75f));
    g.setParam(p.id, "code", "@P = 1;");
    CHECK_THROWS_AS(ev.cook(p.id, 0, 0), CookError);
    g.setParam(p.id, "code", "@uv = 1;");
    CHECK_THROWS_AS(ev.cook(p.id, 0, 0), CookError);
}

TEST_CASE("REQ-EXPR-010: volume snippets see @P, voxel indices and the voxel value") {
    Graph g;
    Node& v = g.addNode("test.voxel");
    g.setParam(v.id, "code", "@density = @P.x + @iy * 10 + @iz * 100;");
    Evaluator ev(&g);
    auto vol = std::static_pointer_cast<const Volume>(ev.cook(v.id, 0, 0));
    CHECK(vol->scalar(0, 0, 0) == doctest::Approx(0.5f));
    CHECK(vol->scalar(3, 2, 1) == doctest::Approx(3.5f + 20 + 100));
    g.setParam(v.id, "vector", true);
    g.setParam(v.id, "code", "@v = set(@ix, @P.y, 7);");
    vol = std::static_pointer_cast<const Volume>(ev.cook(v.id, 0, 0));
    CHECK(vol->vector(2, 1, 0).x == 2.0f);
    CHECK(vol->vector(2, 1, 0).y == doctest::Approx(1.5f));
    CHECK(vol->vector(2, 1, 0).z == 7.0f);
    g.setParam(v.id, "code", "@density = 1;");
    CHECK_THROWS_AS(ev.cook(v.id, 0, 0), CookError);
}

TEST_CASE("REQ-GRAPH-001: names that differ only in punctuation do not collide") {
    Graph g;
    CHECK(g.addNode("test.value", "a_b").name == "a_b");
    CHECK(g.addNode("test.value", "a b").name == "a_b1"); // cleaned up to a_b, which is taken
    CHECK(g.addNode("test.value", "a-b").name == "a_b2");
    Graph copy;
    copy.fromJson(g.toJson()); // a project with these nodes must load again
    CHECK(copy.nodes().size() == 3);
}

TEST_CASE("REQ-GRAPH-002: the cycle check visits each node once") {
    // A ladder of diamonds: x[i] = add(x[i-1], add(x[i-1])). A naive recursive check is O(2^n) here.
    Graph g;
    NodeId prev = g.addNode("test.value").id;
    for (int i = 0; i < 200; ++i) {
        const NodeId side = g.addNode("test.add").id;
        const NodeId next = g.addNode("test.add").id;
        g.connect(prev, 0, side, 0);
        g.connect(prev, 0, next, 0);
        g.connect(side, 0, next, 1);
        prev = next;
    }
    CHECK(g.dependsOn(prev, g.nodes().front()->id));
    CHECK(!g.dependsOn(g.nodes().front()->id, prev));
    CHECK_THROWS_AS(g.connect(prev, 0, g.nodes()[1]->id, 1), GraphError); // would close a loop
    Graph copy;
    copy.fromJson(g.toJson());
    CHECK(copy.nodes().size() == g.nodes().size());
    // A long chain neither overflows the stack nor needs more than the cook depth limit promises.
    Graph chain;
    NodeId last = chain.addNode("test.value").id;
    for (int i = 0; i < 5000; ++i) {
        const NodeId n = chain.addNode("test.add").id;
        chain.connect(last, 0, n, 0);
        last = n;
    }
    CHECK(chain.dependsOn(last, chain.nodes().front()->id));
    Evaluator ev(&chain);
    CHECK_THROWS_WITH_AS(ev.cook(last, 0, 0), doctest::Contains("too deep"), CookError);
}

TEST_CASE("REQ-GRAPH-005: node ids from a file are unique and settings are validated") {
    Graph g;
    // 'blue' repeats the id of 'red' and 'green' has none: links must still follow the names.
    g.fromJson(json::parse(R"({"vfxtool":"project","version":1,"nodes":[
        {"id":2,"name":"red","type":"test.value"},
        {"id":2,"name":"blue","type":"test.value"},
        {"name":"green","type":"test.value"},
        {"id":7,"name":"sum","type":"test.add","inputs":{"a":[{"node":"blue"}],"b":[{"node":"green"}]}}]})"));
    std::set<NodeId> ids;
    for (const auto& n : g.nodes()) ids.insert(n->id);
    CHECK(ids.size() == 4);
    CHECK(g.resolve("red").id == 2);
    CHECK(g.resolve("sum").id == 7);
    CHECK(g.resolve("sum").inputs[0][0].node == g.resolve("blue").id);
    CHECK(g.resolve("sum").inputs[1][0].node == g.resolve("green").id);
    CHECK(g.addNode("test.value").id > 7); // new nodes never reuse an id
    // A non-numeric or missing position falls back to the origin instead of failing the load.
    g.fromJson(json::parse(R"({"vfxtool":"project","version":1,"nodes":[{"name":"p","type":"test.value","pos":[null,5]}]})"));
    CHECK(g.resolve("p").x == 0);
    // Settings obey the same limits as set_project_settings.
    const uint64_t rev = g.revision();
    for (const char* bad : {R"({"fps":0})", R"({"fps":-5})", R"({"frame_start":10,"frame_end":-5})", R"({"frame_end":2000000000})", R"({"frame_start":-2000000000})"}) {
        json j = {{"vfxtool", "project"}, {"version", 1}, {"settings", json::parse(bad)}, {"nodes", json::array()}};
        CHECK_THROWS_AS(g.fromJson(j), GraphError);
    }
    CHECK(g.revision() == rev);
    // Ids are not handed out twice by one graph, also across a reload of an older state (undo).
    Graph h;
    const json empty = h.toJson();
    const NodeId first = h.addNode("test.value").id;
    h.fromJson(empty);
    CHECK(h.addNode("test.add").id != first);
}

TEST_CASE("REQ-PARAM-004: expressions that give NaN or infinity fail the cook instead of passing the range") {
    Graph g;
    Node& n = g.addNode("test.value");
    Evaluator ev(&g);
    g.setParam(n.id, "count", "=pow(-1, 0.5)");
    CHECK_THROWS_WITH_AS(ev.evalParams(n, 0), doctest::Contains("NaN"), CookError);
    g.setParam(n.id, "count", "=1e30 * 1e30");
    CHECK_THROWS_WITH_AS(ev.evalParams(n, 0), doctest::Contains("infinite"), CookError);
    g.setParam(n.id, "count", "=$F");
    CHECK(ev.evalParams(n, 4).i("count") == 4);
    // Constants far outside the int range convert to a defined value.
    Node& p = g.addNode("test.points");
    g.setParam(p.id, "count", 3e12);
    CHECK(ev.evalParams(p, 0).i("count") == std::numeric_limits<int>::max());
}

TEST_CASE("REQ-EVAL-006: a bypassed node follows its input through time, whatever its own time behaviour") {
    Graph g;
    Node& v = g.addNode("test.value");
    g.setParam(v.id, "value", "=$F");
    Node& shift = g.addNode("test.shift"); // time-independent: always shows frame 0 of its input
    g.connect(v.id, 0, shift.id, 0);
    Evaluator ev(&g);
    CHECK(red(ev, shift, 0) == doctest::Approx(0));
    CHECK(red(ev, shift, 7) == doctest::Approx(0));
    shift.bypass = true;
    g.touch();
    CHECK(red(ev, shift, 0) == doctest::Approx(0));
    CHECK(red(ev, shift, 7) == doctest::Approx(7)); // not the cached frame-0 result
    CHECK(ev.isTimeDependent(shift.id));
}

TEST_CASE("REQ-EVAL-007: a simulation refuses to step more than kMaxSimSteps frames") {
    Graph g;
    Node& s = g.addNode("test.sim");
    Evaluator ev(&g);
    CHECK_THROWS_WITH_AS(ev.cook(s.id, 0, 900000), doctest::Contains("steps"), CookError);
    CHECK(red(ev, s, 3) == doctest::Approx(3));
}

TEST_CASE("REQ-EVAL-002: contentStamp invalidates a node and its downstream when external state changes") {
    Graph g;
    Node& ext = g.addNode("test.external");
    g.setParam(ext.id, "file", "virtual.png");
    Node& add = g.addNode("test.add");
    g.setParam(add.id, "offset", 1.0f);
    g.connect(ext.id, 0, add.id, 0);
    Evaluator ev(&g);

    gExternalStamp = 10;
    gExternalValue = 0.25f;
    gCooks = 0;
    CHECK(red(ev, add) == doctest::Approx(1.25f));
    CHECK(gCooks == 2);
    const uint64_t sig1 = ev.signature(add.id);
    // Unchanged stamp: cache hit, no recook.
    CHECK(red(ev, add) == doctest::Approx(1.25f));
    CHECK(gCooks == 2);
    CHECK(ev.signature(add.id) == sig1);
    // Stamp changes without touching the graph: both nodes recook with a new signature.
    gExternalStamp = 11;
    gExternalValue = 0.75f;
    CHECK(ev.signature(add.id) != sig1);
    CHECK(red(ev, add) == doctest::Approx(1.75f));
    CHECK(gCooks == 4);
}

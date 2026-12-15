// Nested graphs in the core: containers, interface nodes, promoted parameters, links, nested evaluation.
// Spec: docs/spec/16-subnets-assets-loops.md §3 (and REQ-EVAL-012 in docs/spec/04-graph-eval.md).
// Uses the test node types of test_graph.cpp (test.value, test.add, test.fail, test.shift, test.sim) plus
// minimal container / interface types registered here; the real flow.* nodes are tested in tests/flow.
#include <doctest.h>

#include "core/evaluator.h"
#include "core/sim.h"

#include <chrono>
#include <functional>

using namespace vfx;

namespace {

int gSimSteps = 0;
bool gFileAnimated = false;

struct RegisterSubnetTestNodes {
    RegisterSubnetTestNodes() {
        NodeRegistry& r = NodeRegistry::instance();
        {
            NodeTypeDef d;
            d.name = "test.subnet";
            d.container = ContainerKind::Subnet;
            d.params = {P::Float("gain", 1)};
            d.cook = [](CookContext& ctx) {
                for (int k = 0; k < (int)ctx.node().outputPorts.size(); ++k) ctx.setOutput(k, ctx.cookInner(k));
            };
            r.add(d);
        }
        {
            NodeTypeDef d;
            d.name = "test.in";
            d.outputs = {imageOut()};
            d.params = {P::Int("index", 0), P::Bool("optional", false), P::String("description", "")};
            d.interfaceRole = InterfaceRole::Input;
            d.cook = [](CookContext& ctx) { ctx.setOutput(ctx.outerInput()); };
            r.add(d);
        }
        {
            NodeTypeDef d;
            d.name = "test.out";
            d.inputs = {imageIn()};
            d.outputs = {imageOut()};
            d.params = {P::Int("index", 0), P::String("description", "")};
            d.interfaceRole = InterfaceRole::Output;
            d.cook = [](CookContext& ctx) { ctx.setOutput(ctx.input(0)); };
            r.add(d);
        }
        {
            NodeTypeDef d;
            d.name = "test.export";
            d.inputs = {imageIn()};
            d.outputs = {imageOut()};
            d.cook = [](CookContext& ctx) { ctx.setOutput(ctx.input(0)); };
            d.exportFn = [](CookContext&, ExportSink&) {};
            r.add(d);
        }
        {
            // Counts every simulation step, so a test can tell "continued" from "restarted".
            NodeTypeDef d;
            d.name = "test.stepsim";
            d.inputs = {imageIn("a", true)};
            d.outputs = {imageOut()};
            d.time = TimeBehavior::Dependent;
            d.cook = [](CookContext& ctx) {
                struct S { int steps = 0; };
                const S& s = simulate<S>(ctx, 0, [](S& st) { st = S(); }, [](S& st, int) { ++st.steps; ++gSimSteps; });
                ctx.setOutput(std::make_shared<Image>(1, 1, Vec4((float)s.steps, 0, 0, 1)));
            };
            r.add(d);
        }
        {
            // Reads strings, menus, ramps and vectors so links can be observed.
            NodeTypeDef d;
            d.name = "test.show";
            d.outputs = {imageOut()};
            d.params = {P::Menu("mode", {"a", "b", "c"}, 0), P::String("text", ""), P::Ramp("ramp"), P::Bool("flag", false), P::Vec3("vec", 0, 0, 0),
                        P::Code("code", ""), P::Float("num", 0).hardRange(0, 10)};
            d.cook = [](CookContext& ctx) {
                const Vec3 v = ctx.v3("vec");
                ctx.setOutput(std::make_shared<Image>(2, 1, Vec4((float)ctx.menu("mode"), (float)ctx.s("text").size(), ctx.ramp("ramp").eval(0.5f).x, ctx.b("flag") ? 1.0f : 0.0f)));
                auto img = std::make_shared<Image>(2, 1, Vec4((float)ctx.menu("mode"), (float)ctx.s("text").size(), ctx.ramp("ramp").eval(0.5f).x, ctx.b("flag") ? 1.0f : 0.0f));
                img->set(1, 0, Vec4(v.x, v.y, v.z, ctx.f("num") + (float)ctx.s("code").size() * 100));
                ctx.setOutput(img);
            };
            r.add(d);
        }
        {
            NodeTypeDef d;
            d.name = "test.filetime";
            d.outputs = {imageOut()};
            d.params = {P::Float("frame", 0)};
            d.time = TimeBehavior::Independent;
            d.timeDependent = [](const Node&) { return gFileAnimated; };
            d.cook = [](CookContext& ctx) { ctx.setOutput(std::make_shared<Image>(1, 1, Vec4((float)ctx.frame(), 0, 0, 1))); };
            r.add(d);
        }
    }
} registerSubnetTestNodes;

float red(Evaluator& ev, const Node& n, double frame = 0, int output = 0) {
    return std::static_pointer_cast<const Image>(ev.cook(n.id, output, frame))->data[0];
}
Vec4 pixel(Evaluator& ev, const Node& n, int x = 0, double frame = 0) {
    return std::static_pointer_cast<const Image>(ev.cook(n.id, 0, frame))->at(x, 0);
}
std::string cookError(Evaluator& ev, const Node& n, double frame = 0, int output = 0) {
    try {
        ev.cook(n.id, output, frame);
    } catch (const CookError& e) {
        return std::string(e.nodeName) + ": " + e.what();
    }
    return {};
}
std::string graphError(const std::function<void()>& fn) {
    try {
        fn();
    } catch (const GraphError& e) {
        return e.what();
    }
    return {};
}

// value -> [sub: in -> add(+offset) -> out] ; returns the pieces.
struct Simple {
    Graph graph;
    Evaluator eval{&graph};
    Node* value = nullptr;
    Node* sub = nullptr;
    Node* in = nullptr;
    Node* add = nullptr;
    Node* out = nullptr;
    Simple() {
        value = &graph.addNode("test.value", "value");
        sub = &graph.addNode("test.subnet", "sub");
        Graph& g = *sub->sub;
        in = &g.addNode("test.in", "a");
        add = &g.addNode("test.add", "add");
        out = &g.addNode("test.out", "result");
        g.connect(in->id, 0, add->id, 0);
        g.connect(add->id, 0, out->id, 0);
        graph.connect(value->id, 0, sub->id, 0);
    }
    Graph& inner() { return *sub->sub; }
};

} // namespace

TEST_CASE("REQ-SUBNET-001: a container's ports come from its interface nodes and outer links follow them") {
    Simple s;
    REQUIRE(s.sub->def->inputs.size() == 1);
    REQUIRE(s.sub->def->outputs.size() == 1);
    CHECK(s.sub->def->inputs[0].name == "a");
    CHECK(s.sub->def->outputs[0].name == "result");
    CHECK(s.sub->def->inputs[0].type == DataType::Image);
    CHECK(s.sub->def != s.sub->baseDef); // per-instance definition
    CHECK(s.sub->graph == &s.graph);
    CHECK(s.in->graph == s.sub->sub.get());
    CHECK(s.inner().owner() == s.sub);
    CHECK(s.inner().parent() == &s.graph);

    // A second input placed before the first one: the existing connection stays on "a".
    const uint64_t rev = s.graph.revision();
    Node& b = s.inner().addNode("test.in", "b");
    CHECK(s.graph.revision() > rev); // inner edits bump the outer revision
    s.inner().setParam(b.id, "index", -1);
    s.inner().setParam(b.id, "optional", true);
    s.inner().setParam(b.id, "description", "second");
    REQUIRE(s.sub->def->inputs.size() == 2);
    CHECK(s.sub->def->inputs[0].name == "b");
    CHECK(s.sub->def->inputs[0].optional);
    CHECK(s.sub->def->inputs[0].help == "second");
    CHECK(s.sub->def->inputs[1].name == "a");
    CHECK(s.sub->inputs[0].empty());
    REQUIRE(s.sub->inputs[1].size() == 1);
    CHECK(s.sub->inputs[1][0].node == s.value->id);
    CHECK(red(s.eval, *s.sub) == doctest::Approx(1));

    // Renaming an interface node renames the port.
    s.inner().rename(b.id, "mask");
    CHECK(s.sub->def->inputs[0].name == "mask");

    // Two outputs; a consumer of the second keeps its link when the order changes and loses it when the port goes.
    Node& out2 = s.inner().addNode("test.out", "second");
    s.inner().connect(s.in->id, 0, out2.id, 0);
    Node& down = s.graph.addNode("test.add", "down");
    s.graph.connect(s.sub->id, 1, down.id, 0);
    s.inner().setParam(out2.id, "index", -5); // now output 0
    REQUIRE(s.sub->def->outputs.size() == 2);
    CHECK(s.sub->def->outputs[0].name == "second");
    REQUIRE(down.inputs[0].size() == 1);
    CHECK(down.inputs[0][0].output == 0);
    CHECK(red(s.eval, down) == doctest::Approx(1));
    s.inner().removeNode(out2.id);
    CHECK(s.sub->def->outputs.size() == 1);
    CHECK(down.inputs[0].empty());
    // Removing an input node drops only that port's outer link.
    s.inner().removeNode(b.id);
    REQUIRE(s.sub->inputs.size() == 1);
    CHECK(s.sub->inputs[0].size() == 1);
}

TEST_CASE("REQ-SUBNET-002: nested graphs round-trip through project JSON and old files still load") {
    Simple s;
    s.graph.setInterfaceParams(s.sub->id, {P::Float("amp", 2).range(0, 8).tip("Amount."), P::Menu("shape", {"soft", "hard"}, 1)});
    s.inner().setParam(s.add->id, "offset", json{{"expr", "ch(\"../amp\") * 10"}});
    Node& nested = s.inner().addNode("test.subnet", "deep");
    Node& nv = nested.sub->addNode("test.value", "nv");
    Node& nout = nested.sub->addNode("test.out", "o");
    nested.sub->connect(nv.id, 0, nout.id, 0);
    nested.sub->displayNode = nv.id;
    s.inner().connect(nested.id, 0, s.add->id, 1);
    s.inner().displayNode = s.add->id;
    s.add->bypass = false;
    s.graph.setParam(s.sub->id, "amp", 3);
    const float before = red(s.eval, *s.sub);
    CHECK(before == doctest::Approx(1 + 1 + 30));

    const json j = s.graph.toJson();
    CHECK(j["version"] == 2);
    Graph g2;
    g2.fromJson(j);
    CHECK(g2.toJson() == j);
    Evaluator e2(&g2);
    const Node& sub2 = g2.resolve("sub");
    CHECK(red(e2, sub2) == doctest::Approx(before));
    REQUIRE(sub2.sub);
    CHECK(sub2.sub->find(sub2.sub->displayNode)->name == "add");
    CHECK(g2.resolve("sub/deep").sub->find(g2.resolve("sub/deep").sub->displayNode)->name == "nv");
    CHECK(sub2.def->findParam("amp")->help == "Amount.");
    CHECK(sub2.def->findParam("shape")->menu.size() == 2);
    CHECK(sub2.param("shape").s == "hard");
    // Every node keeps its id and all ids are distinct across the levels.
    CHECK(g2.resolve("sub/add").id == s.add->id);
    CHECK(g2.resolve("sub/deep/nv").id == nv.id);
    CHECK(g2.findDeep(nv.id) == &g2.resolve("sub/deep/nv"));

    // A version 1 file (no containers) loads unchanged.
    const json v1 = json::parse(R"({"vfxtool":"project","version":1,"nodes":[
        {"id":3,"name":"v","type":"test.value","pos":[0,0],"params":{"value":4},"inputs":{}},
        {"id":9,"name":"sum","type":"test.add","pos":[0,0],"params":{},"inputs":{"a":[{"node":"v","output":"image"}]}}]})");
    Graph g1;
    g1.fromJson(v1);
    Evaluator e1(&g1);
    CHECK(red(e1, g1.resolve("sum")) == doctest::Approx(4));
    CHECK(g1.resolve("sum").id == 9);

    // Loading is atomic: an unknown type deep inside leaves the graph as it was.
    json bad = j;
    bad["nodes"][1]["subgraph"]["nodes"][3]["subgraph"]["nodes"][0]["type"] = "test.nope";
    const std::string err = graphError([&] { g2.fromJson(bad); });
    CHECK(err.find("test.nope") != std::string::npos);
    CHECK(g2.toJson() == j);

    // Duplicate ids across levels are repaired; a graph never hands out an id twice.
    json dup = j;
    dup["nodes"][1]["subgraph"]["nodes"][0]["id"] = dup["nodes"][0]["id"];
    Graph g3;
    g3.fromJson(dup);
    std::vector<NodeId> ids;
    std::function<void(const Graph&)> collect = [&](const Graph& g) {
        for (const auto& n : g.nodes()) {
            ids.push_back(n->id);
            if (n->sub) collect(*n->sub);
        }
    };
    collect(g3);
    std::vector<NodeId> sorted = ids;
    std::sort(sorted.begin(), sorted.end());
    CHECK(std::adjacent_find(sorted.begin(), sorted.end()) == sorted.end());
    const NodeId maxId = sorted.back();
    Node& fresh = g3.resolve("sub/deep").sub->addNode("test.value");
    CHECK(fresh.id > maxId);
    g3.fromJson(dup); // "undo": the id of `fresh` is not reused, inside or outside
    CHECK(g3.addNode("test.value").id > maxId + 1);
    CHECK(g3.resolve("sub").sub->addNode("test.value").id > maxId + 2);
}

TEST_CASE("REQ-SUBNET-003: node paths resolve through containers") {
    Simple s;
    Node& nested = s.inner().addNode("test.subnet", "deep");
    Node& nv = nested.sub->addNode("test.value", "nv");
    CHECK(&s.graph.resolve("sub/add") == s.add);
    CHECK(&s.graph.resolve("/sub/deep/nv") == &nv);
    CHECK(&s.inner().resolve("/sub/deep/nv") == &nv); // a leading slash starts at the top
    CHECK(&s.inner().resolve("deep/nv") == &nv);       // relative to the graph it is asked on
    CHECK(&s.graph.resolve(std::to_string(nv.id)) == &nv); // ids are project-wide
    CHECK(Graph::pathOf(nv) == "sub/deep/nv");
    CHECK(Graph::pathOf(*s.value) == "value");
    CHECK(&s.graph.resolve(Graph::pathOf(nv)) == &nv);
    CHECK(s.graph.findDeep(nv.id) == &nv);
    CHECK(nested.sub->depth() == 2);
    CHECK(&nested.sub->root() == &s.graph);

    std::string e = graphError([&] { s.graph.resolve("sub/nope/x"); });
    CHECK(e.find("no node 'nope' inside 'sub'") != std::string::npos);
    CHECK(e.find("add") != std::string::npos); // lists what is there
    e = graphError([&] { s.graph.resolve("value/x"); });
    CHECK(e.find("'value' (test.value) is not a subnet") != std::string::npos);
    e = graphError([&] { s.graph.resolve("nope/x"); });
    CHECK(e.find("no node 'nope' at the start of path") != std::string::npos);
}

TEST_CASE("REQ-SUBNET-009: nesting depth, export nodes and malformed interfaces are rejected") {
    Graph graph;
    Graph* g = &graph;
    for (int level = 0; level < kMaxSubnetDepth; ++level) g = graph.resolve(Graph::pathOf(g->addNode("test.subnet", "s"))).sub.get();
    std::string e = graphError([&] { g->addNode("test.subnet"); });
    CHECK(e.find("nested at most 16 levels") != std::string::npos);
    g->addNode("test.value"); // ordinary nodes are fine at the deepest level

    // A file nested deeper than the limit fails as a whole.
    json node = {{"name", "s"}, {"type", "test.subnet"}};
    for (int level = 0; level < kMaxSubnetDepth + 2; ++level) node = {{"name", "s"}, {"type", "test.subnet"}, {"subgraph", {{"nodes", json::array({node})}}}};
    Graph fresh;
    fresh.addNode("test.value", "keep");
    e = graphError([&] { fresh.fromJson({{"vfxtool", "project"}, {"version", 2}, {"nodes", json::array({node})}}); });
    CHECK(e.find("nested at most 16 levels") != std::string::npos);
    CHECK(fresh.findByName("keep"));

    Node& sub = fresh.addNode("test.subnet", "sub");
    e = graphError([&] { sub.sub->addNode("test.export"); });
    CHECK(e.find("export nodes only work at the top level") != std::string::npos);
    CHECK(sub.sub->nodes().empty());
    fresh.addNode("test.export"); // fine at the top level

    auto load = [&](const json& subnetEntry) {
        return graphError([&] { fresh.fromJson({{"vfxtool", "project"}, {"version", 2}, {"nodes", json::array({subnetEntry})}}); });
    };
    CHECK(load({{"name", "s"}, {"type", "test.subnet"}, {"subgraph", 5}}).find("\"subgraph\" must be an object") != std::string::npos);
    CHECK(load({{"name", "s"}, {"type", "test.subnet"}, {"interface", {{"params", 3}}}}).find("must be an array") != std::string::npos);
    CHECK(load({{"name", "s"}, {"type", "test.subnet"}, {"interface", {{"params", json::array({{{"name", "x"}}})}}}}).find("needs a \"type\"") != std::string::npos);
    const json fl = {{"name", "x"}, {"type", "float"}};
    CHECK(load({{"name", "s"}, {"type", "test.subnet"}, {"interface", {{"params", json::array({fl, fl})}}}}).find("duplicate promoted parameter 'x'") != std::string::npos);
    const json gain = {{"name", "gain"}, {"type", "float"}};
    CHECK(load({{"name", "s"}, {"type", "test.subnet"}, {"interface", {{"params", json::array({gain})}}}}).find("built-in parameter") != std::string::npos);
    CHECK(load({{"name", "s"}, {"type", "test.subnet"}, {"interface", {{"params", json::array({{{"name", "m"}, {"type", "menu"}}})}}}}).find("needs \"items\"") != std::string::npos);
    CHECK(fresh.findByName("keep")); // nothing of the failed loads stuck
    CHECK(graphError([&] { fresh.setInterfaceParams(sub.id, {P::Float("gain")}); }).find("built-in parameter") != std::string::npos);
    CHECK(graphError([&] { fresh.setInterfaceParams(sub.id, {P::Float("a"), P::Int("a")}); }).find("duplicate") != std::string::npos);
}

TEST_CASE("REQ-SUBNET-004: a container cooks its inner graph in the outer context") {
    Simple s;
    s.graph.setParam(s.value->id, "value", 5);
    s.inner().setParam(s.add->id, "offset", 2);
    CHECK(red(s.eval, *s.sub) == doctest::Approx(7));

    SUBCASE("inputs are pulled lazily") {
        Node& unused = s.inner().addNode("test.in", "unused");
        (void)unused;
        Node& fail = s.graph.addNode("test.fail", "boom");
        s.graph.connect(fail.id, 0, s.sub->id, 1);
        CHECK(red(s.eval, *s.sub) == doctest::Approx(7)); // the failing input is never cooked
        CHECK(s.eval.status(fail.id) == nullptr);
    }
    SUBCASE("a request for another frame reaches the outer input") {
        Node& shift = s.inner().addNode("test.shift", "shift");
        s.inner().setParam(shift.id, "frame", 7);
        s.inner().connect(s.in->id, 0, shift.id, 0);
        s.inner().connect(shift.id, 0, s.add->id, 0);
        s.graph.setParam(s.value->id, "value", json{{"expr", "$F"}});
        CHECK(red(s.eval, *s.sub, 2) == doctest::Approx(7 + 2)); // the outer value at frame 7, whatever the current frame
        CHECK_FALSE(s.eval.isTimeDependent(s.sub->id));
    }
    SUBCASE("inner errors carry the path, outer input errors keep the outer name") {
        Node& bad = s.inner().addNode("test.fail", "bad");
        s.inner().connect(bad.id, 0, s.add->id, 1);
        Node& down = s.graph.addNode("test.add", "down");
        s.graph.connect(s.sub->id, 0, down.id, 0);
        CHECK(cookError(s.eval, down) == "sub/bad: deliberate failure");
        CHECK(s.eval.status(s.sub->id)->error == "error in 'sub/bad': deliberate failure");
        CHECK(s.eval.status(down.id)->error == "input error in 'sub/bad': deliberate failure");
        Evaluator* in = s.eval.scopeOf(s.inner());
        REQUIRE(in);
        CHECK(in->status(bad.id)->error == "deliberate failure");
        CHECK(in->status(s.add->id)->error == "input error in 'bad': deliberate failure");

        s.inner().disconnect(s.add->id, 1);
        Node& outerFail = s.graph.addNode("test.fail", "outer_fail");
        s.graph.connect(outerFail.id, 0, s.sub->id, 0);
        CHECK(cookError(s.eval, down) == "outer_fail: deliberate failure");
        CHECK(s.eval.status(s.sub->id)->error == "input error in 'outer_fail': deliberate failure");
        CHECK(s.eval.scopeOf(s.inner())->status(s.in->id)->error == "input error in '../outer_fail': deliberate failure");
    }
    SUBCASE("an unconnected optional port behaves as not connected inside") {
        Node& opt = s.inner().addNode("test.in", "extra");
        s.inner().setParam(opt.id, "optional", true);
        s.inner().connect(opt.id, 0, s.add->id, 1); // test.add's b is optional
        CHECK(red(s.eval, *s.sub) == doctest::Approx(7));
        // A required inner input wired to it reports the missing connection.
        Node& out2 = s.inner().addNode("test.out", "second");
        s.inner().connect(opt.id, 0, out2.id, 0);
        CHECK(cookError(s.eval, *s.sub, 0, 1).find("sub/second: required input 'image' is not connected") == 0);
        Node& v = s.graph.addNode("test.value", "nine");
        s.graph.setParam(v.id, "value", 9);
        s.graph.connect(v.id, 0, s.sub->id, 1);
        CHECK(red(s.eval, *s.sub) == doctest::Approx(16));
        CHECK(red(s.eval, *s.sub, 0, 1) == doctest::Approx(9));
    }
    SUBCASE("inner warnings surface on the container; bypass passes input 0 through") {
        struct Warner {
            Warner() {
                if (NodeRegistry::instance().find("test.warn")) return;
                NodeTypeDef d;
                d.name = "test.warn";
                d.inputs = {imageIn()};
                d.outputs = {imageOut()};
                d.cook = [](CookContext& ctx) { ctx.warn("careful"); ctx.setOutput(ctx.input(0)); };
                NodeRegistry::instance().add(d);
            }
        } warner;
        Node& w = s.inner().addNode("test.warn", "w");
        s.inner().connect(s.add->id, 0, w.id, 0);
        s.inner().connect(w.id, 0, s.out->id, 0);
        CHECK(red(s.eval, *s.sub) == doctest::Approx(7));
        REQUIRE(s.eval.status(s.sub->id)->warnings.size() == 1);
        CHECK(s.eval.status(s.sub->id)->warnings[0] == "in 'w': careful");
        s.sub->bypass = true;
        s.graph.touch();
        CHECK(red(s.eval, *s.sub) == doctest::Approx(5));
    }
}

TEST_CASE("REQ-SUBNET-005: inner results are cached per dependency") {
    Simple s;
    // Two inputs, each with its own inner chain, and a promoted parameter read by one node.
    Node& other = s.graph.addNode("test.value", "other");
    Node& inB = s.inner().addNode("test.in", "b");
    s.inner().setParam(inB.id, "index", 1);
    Node& addB = s.inner().addNode("test.add", "addb");
    s.inner().connect(inB.id, 0, addB.id, 0);
    s.inner().connect(addB.id, 0, s.add->id, 1);
    s.graph.connect(other.id, 0, s.sub->id, 1);
    s.graph.setInterfaceParams(s.sub->id, {P::Float("amp", 0)});
    s.inner().setParam(addB.id, "offset", json{{"expr", "ch(\"../amp\")"}});
    Node& down = s.graph.addNode("test.add", "down");
    s.graph.connect(s.sub->id, 0, down.id, 0);

    CHECK(red(s.eval, down) == doctest::Approx(2));
    Evaluator* in = s.eval.scopeOf(s.inner());
    REQUIRE(in);
    const uint64_t first = in->cookCount();
    CHECK(first == 5); // a, b, addb, add, result

    // Nothing changed: no cooks at all.
    const uint64_t outer0 = s.eval.cookCount();
    CHECK(red(s.eval, down) == doctest::Approx(2));
    CHECK(s.eval.scopeOf(s.inner())->cookCount() == first);
    CHECK(s.eval.cookCount() == outer0);

    // Editor-only changes (position, comment, inner node name that is not a port) do not invalidate.
    s.add->x = 100;
    s.inner().rename(s.add->id, "sum");
    CHECK(red(s.eval, down) == doctest::Approx(2));
    CHECK(s.eval.scopeOf(s.inner())->cookCount() == first);
    CHECK(s.eval.cookCount() == outer0);

    // Editing one inner node recooks it and what is downstream of it, not its upstream.
    s.inner().setParam(s.add->id, "offset", 10);
    CHECK(red(s.eval, down) == doctest::Approx(12));
    CHECK(s.eval.scopeOf(s.inner())->cookCount() == first + 2); // sum, result
    CHECK(s.eval.cookCount() == outer0 + 2);                    // sub, down

    // Changing input B leaves the chain of input A alone.
    uint64_t base = s.eval.scopeOf(s.inner())->cookCount();
    s.graph.setParam(other.id, "value", 4);
    CHECK(red(s.eval, down) == doctest::Approx(15));
    CHECK(s.eval.scopeOf(s.inner())->cookCount() == base + 4); // b, addb, sum, result (not a)

    // Changing the promoted parameter recooks only its readers and their downstream.
    base = s.eval.scopeOf(s.inner())->cookCount();
    s.graph.setParam(s.sub->id, "amp", 100);
    CHECK(red(s.eval, down) == doctest::Approx(115));
    CHECK(s.eval.scopeOf(s.inner())->cookCount() == base + 3); // addb, sum, result

    // Going back to an earlier state is a cache hit (content addressed, also after the graph object is rebuilt).
    base = s.eval.scopeOf(s.inner())->cookCount();
    const json snapshot = s.graph.toJson(true);
    s.graph.setParam(s.sub->id, "amp", 0);
    red(s.eval, down); // amp = 0 was cooked before: a hit as well
    s.graph.fromJson(snapshot);
    const uint64_t afterUndoBase = s.eval.scopeOf(*s.graph.resolve("sub").sub)->cookCount();
    CHECK(red(s.eval, s.graph.resolve("down")) == doctest::Approx(115));
    CHECK(s.eval.scopeOf(*s.graph.resolve("sub").sub)->cookCount() == afterUndoBase);
    CHECK(afterUndoBase == base);
}

TEST_CASE("REQ-SUBNET-006: time dependence comes from the inner graph and inner simulations keep their state") {
    Simple s;
    CHECK_FALSE(s.eval.isTimeDependent(s.sub->id));
    red(s.eval, *s.sub, 0);
    const uint64_t c0 = s.eval.totalCookCount();
    for (int f = 1; f < 5; ++f) red(s.eval, *s.sub, f);
    CHECK(s.eval.totalCookCount() == c0); // a static subnet cooks once for all frames

    SUBCASE("an inner expression using time") {
        s.inner().setParam(s.add->id, "offset", json{{"expr", "$F"}});
        CHECK(s.eval.isTimeDependent(s.sub->id));
        CHECK(red(s.eval, *s.sub, 3) == doctest::Approx(4));
        CHECK(red(s.eval, *s.sub, 6) == doctest::Approx(7));
    }
    SUBCASE("a time-dependent outer input counts only when it is read") {
        s.graph.setParam(s.value->id, "value", json{{"expr", "$F"}});
        CHECK(s.eval.isTimeDependent(s.sub->id));
        // A second, unused, animated input does not make the subnet time dependent.
        s.graph.setParam(s.value->id, "value", 1);
        Node& anim = s.graph.addNode("test.value", "anim");
        s.graph.setParam(anim.id, "value", json{{"expr", "$F"}});
        s.inner().addNode("test.in", "unused");
        s.graph.connect(anim.id, 0, s.sub->id, 1);
        CHECK_FALSE(s.eval.isTimeDependent(s.sub->id));
        // Read through a node that freezes time: still static.
        Node& shift = s.inner().addNode("test.shift", "freeze");
        s.inner().connect(s.inner().resolve("unused").id, 0, shift.id, 0);
        s.inner().connect(shift.id, 0, s.add->id, 1);
        CHECK_FALSE(s.eval.isTimeDependent(s.sub->id));
    }
    SUBCASE("an animated promoted parameter makes only its readers time dependent") {
        s.graph.setInterfaceParams(s.sub->id, {P::Float("amp", 0), P::Float("idle", 0)});
        s.graph.setParam(s.sub->id, "idle", json{{"expr", "$F"}});
        CHECK_FALSE(s.eval.isTimeDependent(s.sub->id)); // nothing reads it
        s.graph.setParam(s.sub->id, "amp", json{{"expr", "$F * 2"}});
        s.inner().setParam(s.add->id, "offset", json{{"expr", "ch(\"../amp\")"}});
        CHECK(s.eval.isTimeDependent(s.sub->id));
        Evaluator* in = s.eval.scopeOf(s.inner());
        CHECK(in->isTimeDependent(s.add->id));
        CHECK_FALSE(in->isTimeDependent(s.in->id));
        CHECK(red(s.eval, *s.sub, 4) == doctest::Approx(9));
    }
    SUBCASE("a simulation inside continues instead of restarting") {
        Node& sim = s.inner().addNode("test.stepsim", "sim");
        s.inner().connect(s.in->id, 0, sim.id, 0);
        s.inner().connect(sim.id, 0, s.out->id, 0);
        CHECK(s.eval.isTimeDependent(s.sub->id));
        gSimSteps = 0;
        CHECK(red(s.eval, *s.sub, 5) == doctest::Approx(5));
        CHECK(gSimSteps == 5);
        CHECK(red(s.eval, *s.sub, 8) == doctest::Approx(8));
        CHECK(gSimSteps == 8); // three more steps, not a restart from frame 0
        // An undo snapshot rebuilds the Graph objects; the state belongs to the same node ids and survives.
        s.graph.fromJson(s.graph.toJson(true));
        CHECK(red(s.eval, s.graph.resolve("sub"), 9) == doctest::Approx(9));
        CHECK(gSimSteps == 9);
    }
}

TEST_CASE("REQ-SUBNET-007: promoted parameters are full definitions read with ch(\"../name\")") {
    // Definitions of every type survive JSON.
    Ramp ramp = Ramp::linear01();
    const std::vector<ParamDef> defs = {
        P::Float("f", 1.5).hardRange(-2, 4).tip("float help"), P::Int("i", 3).range(0, 9).minHard(0), P::Bool("b", true),
        P::Vec2("v2", 1, 2).range(-5, 5), P::Vec3("v3", 1, 2, 3), P::Vec4("v4", 1, 2, 3, 4), P::Color("col", 0.1, 0.2, 0.3, 0.4),
        P::String("s", "text"), P::Menu("m", {"x", "y", "z"}, 2).showIf("b==true"), P::Ramp("r", ramp), P::ColorRamp("cr"),
        P::Code("code", "@P.y += 1;"), P::File("file", "a.png"), P::Float("ex", 0).expr("$F * 2").named("Custom Label")};
    for (const ParamDef& d : defs) {
        const json j = paramDefToJson(d, true);
        const ParamDef back = paramDefFromJson(j);
        CAPTURE(d.name);
        CHECK(paramDefToJson(back, true) == j);
        CHECK(back.type == d.type);
        CHECK(back.hardMin == d.hardMin);
        CHECK(back.hardMax == d.hardMax);
        CHECK(back.menu == d.menu);
        CHECK(back.help == d.help);
        CHECK(back.visibleWhen == d.visibleWhen);
        CHECK(back.defExpr == d.defExpr);
        CHECK(back.label == d.label);
        CHECK(paramToJson(back, paramDefault(back)) == paramToJson(d, paramDefault(d)));
    }
    auto defError = [](const json& j) {
        try {
            paramDefFromJson(j);
        } catch (const std::exception& e) {
            return std::string(e.what());
        }
        return std::string();
    };
    CHECK(defError({{"name", "x"}, {"type", "matrix"}}).find("unknown type 'matrix'") != std::string::npos);
    CHECK(defError({{"name", "9x"}, {"type", "float"}}).find("invalid parameter name") != std::string::npos);
    CHECK(defError({{"name", "x"}, {"type", "float"}, {"min", 3}, {"max", 1}}).find("max is smaller than min") != std::string::npos);
    CHECK(defError({{"name", "x"}, {"type", "menu"}, {"items", json::array({"a", "a"})}}).find("duplicate item") != std::string::npos);
    CHECK(defError({{"name", "x"}, {"type", "menu"}, {"items", json::array({"a"})}, {"default", "b"}}).find("not a valid item") != std::string::npos);

    Simple s;
    s.graph.setInterfaceParams(s.sub->id, {P::Float("amp", 2).hardRange(0, 5), P::Vec3("offset", 10, 20, 30), P::Menu("shape", {"soft", "hard"}, 0)});
    CHECK(s.sub->def->params.size() == 4); // gain (built in) + 3
    CHECK(s.sub->baseParamCount == 1);
    s.inner().setParam(s.add->id, "offset", json{{"expr", "ch(\"../amp\") * 2 + ch(\"../offset\").y + ch(\"../offset.z\")"}});
    CHECK(red(s.eval, *s.sub) == doctest::Approx(1 + 4 + 20 + 30));
    // The hard range applies to the container's value, constants and expressions alike.
    s.graph.setParam(s.sub->id, "amp", 99);
    CHECK(red(s.eval, *s.sub) == doctest::Approx(1 + 10 + 50));
    s.graph.setParam(s.sub->id, "amp", json{{"expr", "$F * 100"}});
    CHECK(red(s.eval, *s.sub, 1) == doctest::Approx(1 + 10 + 50));
    CHECK(red(s.eval, *s.sub, 0) == doctest::Approx(1 + 0 + 50));

    // Two levels up.
    Node& deep = s.inner().addNode("test.subnet", "deep");
    Node& dv = deep.sub->addNode("test.value", "dv");
    Node& dout = deep.sub->addNode("test.out", "o");
    deep.sub->connect(dv.id, 0, dout.id, 0);
    deep.sub->setParam(dv.id, "value", json{{"expr", "ch(\"../../amp\") + ch(\"../gain\")"}});
    s.inner().setParam(deep.id, "gain", 0.5);
    s.inner().connect(deep.id, 0, s.add->id, 1);
    s.inner().setParam(s.add->id, "offset", 0);
    s.graph.setParam(s.sub->id, "amp", 3);
    CHECK(red(s.eval, *s.sub) == doctest::Approx(1 + 3.5));
    s.graph.setParam(s.sub->id, "amp", 4); // the deep reader follows a change two levels up
    CHECK(red(s.eval, *s.sub) == doctest::Approx(1 + 4.5));
    s.inner().setParam(deep.id, "gain", 1.5);
    CHECK(red(s.eval, *s.sub) == doctest::Approx(1 + 5.5));

    // Errors name the problem.
    s.inner().disconnect(s.add->id, 1);
    s.inner().setParam(s.add->id, "offset", json{{"expr", "ch(\"../nope\")"}});
    std::string e = cookError(s.eval, *s.sub);
    CHECK(e.find("sub/add: ") == 0);
    CHECK(e.find("'sub' has no parameter 'nope'") != std::string::npos);
    CHECK(e.find("amp") != std::string::npos);
    s.inner().setParam(s.add->id, "offset", json{{"expr", "ch(\"../shape\")"}});
    e = cookError(s.eval, *s.sub);
    CHECK(e.find("'shape' is a menu parameter") != std::string::npos);
    CHECK(e.find("\"link\"") != std::string::npos);
    s.inner().setParam(s.add->id, "offset", json{{"expr", "ch(\"../../amp\")"}});
    CHECK(cookError(s.eval, *s.sub).find("there are only 1 container(s) around this node") != std::string::npos);
    s.graph.setParam(s.value->id, "value", json{{"expr", "ch(\"../amp\")"}});
    s.inner().setParam(s.add->id, "offset", 0);
    CHECK(cookError(s.eval, *s.sub).find("this node is not inside a subnet") != std::string::npos);
}

TEST_CASE("REQ-SUBNET-008: non-numeric parameters follow a container parameter through a link") {
    Graph graph;
    Evaluator eval(&graph);
    Node& sub = graph.addNode("test.subnet", "sub");
    Node& show = sub.sub->addNode("test.show", "show");
    Node& out = sub.sub->addNode("test.out", "o");
    sub.sub->connect(show.id, 0, out.id, 0);
    Ramp flat = Ramp::linear01();
    graph.setInterfaceParams(sub.id, {P::Menu("mode", {"a", "b", "c"}, 1), P::String("label", "hello"), P::Ramp("curve"), P::Bool("on", true),
                                      P::Vec3("dir", 1, 2, 3), P::Code("snippet", "abc"), P::Float("amount", 4), P::Menu("other", {"a", "zz"}, 1)});
    const json link = [](const char* to) { return json{{"link", to}}; }("../mode");
    sub.sub->setParam(show.id, "mode", link);
    sub.sub->setParam(show.id, "text", json{{"link", "../label"}});
    sub.sub->setParam(show.id, "ramp", json{{"link", "../curve"}});
    sub.sub->setParam(show.id, "flag", json{{"link", "../on"}});
    sub.sub->setParam(show.id, "vec", json{{"link", "../dir"}});
    sub.sub->setParam(show.id, "code", json{{"link", "../snippet"}});
    sub.sub->setParam(show.id, "num", json{{"link", "../amount"}});
    CHECK(pixel(eval, sub, 0).x == 1);                     // menu item b
    CHECK(pixel(eval, sub, 0).y == 5);                     // "hello"
    CHECK(pixel(eval, sub, 0).z == doctest::Approx(0.5));  // ramp
    CHECK(pixel(eval, sub, 0).w == 1);                     // bool
    CHECK(pixel(eval, sub, 1).y == 2);                     // vec
    CHECK(pixel(eval, sub, 1).w == doctest::Approx(304));  // float 4 + code length 3 * 100

    // Changing the container value recooks the inner node; not changing it is a cache hit.
    Evaluator* in = eval.scopeOf(*sub.sub);
    const uint64_t c0 = in->cookCount();
    pixel(eval, sub, 0);
    CHECK(eval.scopeOf(*sub.sub)->cookCount() == c0);
    graph.setParam(sub.id, "mode", "c");
    graph.setParam(sub.id, "label", "hi");
    graph.setParam(sub.id, "amount", 99); // the inner hard range (0..10) applies to the linked value
    CHECK(pixel(eval, sub, 0).x == 2);
    CHECK(pixel(eval, sub, 0).y == 2);
    CHECK(pixel(eval, sub, 1).w == doctest::Approx(310));
    CHECK(eval.scopeOf(*sub.sub)->cookCount() == c0 + 2);

    // A linked Code parameter that uses time makes the reader time dependent.
    CHECK_FALSE(eval.isTimeDependent(sub.id));
    graph.setParam(sub.id, "snippet", "@x = $F;");
    CHECK(eval.isTimeDependent(sub.id));
    graph.setParam(sub.id, "snippet", "abc");

    // JSON round trip keeps the links.
    const json j = graph.toJson();
    CHECK(j["nodes"][0]["subgraph"]["nodes"][0]["params"]["mode"] == json{{"link", "../mode"}});
    Graph g2;
    g2.fromJson(j);
    CHECK(g2.toJson() == j);
    CHECK(g2.resolve("sub/show").param("text").link == "../label");

    // A link can itself be linked further out.
    Node& outer = graph.addNode("test.subnet", "outer");
    outer.sub->importNodes(graph.nodesToJson({sub.id}));
    graph.setInterfaceParams(outer.id, {P::String("title", "four")});
    Node& moved = outer.sub->resolve("sub");
    outer.sub->setParam(moved.id, "label", json{{"link", "../title"}});
    Node& oo = outer.sub->addNode("test.out", "o");
    outer.sub->connect(moved.id, 0, oo.id, 0);
    CHECK(pixel(eval, outer, 0).y == 4);
    graph.setParam(outer.id, "title", "longer!");
    CHECK(pixel(eval, outer, 0).y == 7);

    // Setting a plain value removes the link.
    sub.sub->setParam(show.id, "text", "plain text");
    CHECK(show.param("text").link.empty());
    CHECK(pixel(eval, sub, 0).y == 10);

    // Errors: incompatible type, value that is not an item of the inner menu, missing target, link at the top level.
    sub.sub->setParam(show.id, "text", json{{"link", "../amount"}});
    std::string e = cookError(eval, sub);
    CHECK(e.find("sub/show: parameter 'text' (string) is linked to '../amount' (float) which is not compatible") == 0);
    sub.sub->setParam(show.id, "text", "x");
    sub.sub->setParam(show.id, "mode", json{{"link", "../other"}});
    e = cookError(eval, sub);
    CHECK(e.find("'zz' is not an item of this menu (a, b, c)") != std::string::npos);
    sub.sub->setParam(show.id, "mode", json{{"link", "../missing"}});
    e = cookError(eval, sub);
    CHECK(e.find("parameter 'mode' is linked to \"../missing\"") != std::string::npos);
    CHECK(e.find("has no parameter 'missing'") != std::string::npos);
    Node& top = graph.addNode("test.show", "top");
    CHECK(graphError([&] { graph.setParam(top.id, "text", json{{"link", "../label"}}); }).find("the node is at the top level") != std::string::npos);
    CHECK(graphError([&] { sub.sub->setParam(show.id, "text", json{{"link", "label"}}); }).find("must be \"../name\"") != std::string::npos);
}

TEST_CASE("REQ-EVAL-012: a node type can report time dependence per node") {
    Graph graph;
    Evaluator eval(&graph);
    Node& n = graph.addNode("test.filetime", "file");
    Node& down = graph.addNode("test.add", "down");
    graph.connect(n.id, 0, down.id, 0);
    gFileAnimated = false;
    CHECK_FALSE(eval.isTimeDependent(n.id)); // TimeBehavior::Independent and a constant parameter
    CHECK(red(eval, down, 3) == doctest::Approx(3));
    CHECK(red(eval, down, 5) == doctest::Approx(3)); // cached: nothing says it changes with time
    gFileAnimated = true;
    graph.touch(); // the hook is asked once per graph revision
    CHECK(eval.isTimeDependent(n.id));
    CHECK(eval.isTimeDependent(down.id));
    CHECK(red(eval, down, 5) == doctest::Approx(5));
    CHECK(red(eval, down, 6) == doctest::Approx(6));
    gFileAnimated = false;
}

namespace {

// `levels` nested test.subnet, each with a chain of `chain` test.add nodes between its input and the next
// subnet (the pattern of a review repro): the nodes that cook at once add up over the levels.
json nestedChain(int levels, int chain) {
    std::function<json(int)> level = [&](int k) {
        json nodes = json::array({{{"name", "i"}, {"type", "test.in"}}});
        std::string prev = "i";
        for (int c = 0; c < chain; ++c) {
            const std::string name = "x" + std::to_string(c);
            nodes.push_back({{"name", name}, {"type", "test.add"}, {"inputs", {{"a", json::array({{{"node", prev}, {"output", 0}}})}}}});
            prev = name;
        }
        if (k < levels) {
            json sub = level(k + 1);
            sub["inputs"] = {{"i", json::array({{{"node", prev}, {"output", 0}}})}};
            nodes.push_back(sub);
            prev = sub["name"].get<std::string>();
        }
        nodes.push_back({{"name", "o"}, {"type", "test.out"}, {"inputs", {{"image", json::array({{{"node", prev}, {"output", 0}}})}}}});
        return json{{"name", "s" + std::to_string(k)}, {"type", "test.subnet"}, {"subgraph", {{"nodes", nodes}}}};
    };
    json top = level(1);
    top["inputs"] = {{"i", json::array({{{"node", "v"}, {"output", 0}}})}};
    return {{"vfxtool", "project"}, {"version", 2}, {"nodes", json::array({{{"name", "v"}, {"type", "test.value"}}, top})}};
}

} // namespace

TEST_CASE("REQ-SUBNET-009: the cook depth limit of 2000 is shared by the whole nesting") {
    // 4 levels x 600 = 2400 nodes cooking at once: over the limit although each level alone is not.
    Graph g;
    g.fromJson(nestedChain(4, 600));
    Evaluator ev(&g);
    const Node& top = *g.findByName("s1");
    const std::string e = cookError(ev, top);
    CHECK(e.find("graph is too deep to cook") != std::string::npos);
    // 16 levels x 600 crashed with a stack overflow before; now it is the same error.
    Graph deep;
    deep.fromJson(nestedChain(16, 600));
    Evaluator ev2(&deep);
    CHECK(cookError(ev2, *deep.findByName("s1")).find("graph is too deep to cook") != std::string::npos);
    // Below the limit in total it cooks: 3 levels x 600.
    Graph ok;
    ok.fromJson(nestedChain(3, 600));
    Evaluator ev3(&ok);
    CHECK(cookError(ev3, *ok.findByName("s1")).empty());
    // The counter goes back to zero after a failure: a small graph in the same evaluator still cooks.
    CHECK(cookError(ev, top).find("too deep") != std::string::npos);
    CHECK(cookError(ev, *g.findByName("v")).empty());
}

TEST_CASE("REQ-ASSET-007: nested asset definitions that expand to too many nodes fail fast with a reason") {
    // a0 holds 6 instances of a1, a1 6 of a2, ... : a few KB of JSON, 6^8 (1.7 million) instances.
    auto def = [](int k, int depth) {
        json nodes = json::array();
        if (k == depth - 1) nodes.push_back({{"name", "v"}, {"type", "test.value"}});
        else
            for (int i = 0; i < 6; ++i) nodes.push_back({{"name", "n" + std::to_string(i)}, {"type", "asset.a" + std::to_string(k + 1)}});
        return json{{"vfxtool", "asset"}, {"version", 1}, {"name", "a" + std::to_string(k)}, {"kind", "test.subnet"}, {"subgraph", {{"nodes", nodes}}}};
    };
    const int depth = 9;
    json assets = json::object();
    for (int k = 0; k < depth; ++k) assets["a" + std::to_string(k)] = def(k, depth);
    const json project = {{"vfxtool", "project"}, {"version", 2}, {"assets", assets}, {"nodes", json::array({{{"name", "x"}, {"type", "asset.a0"}}})}};
    CHECK(project.dump().size() < 8000);

    Graph g;
    g.addNode("test.value", "keep");
    const auto t0 = std::chrono::steady_clock::now();
    std::string e = graphError([&] { g.fromJson(project); });
    CHECK(e.find("more than " + std::to_string(kMaxProjectNodes) + " nodes") != std::string::npos);
    CHECK(e.find("asset 'a0'") != std::string::npos);
    CHECK(g.findByName("keep")); // the open project is unchanged
    // validateAssetDefinition (install_asset, the library scan) builds the definition with the same limit.
    json top = def(0, depth);
    json bundled = assets;
    bundled.erase("a0");
    top["assets"] = bundled;
    e = graphError([&] { validateAssetDefinition(top); });
    CHECK(e.find("more than " + std::to_string(kMaxProjectNodes) + " nodes") != std::string::npos);
    // Adding one instance at runtime counts what the project already has.
    for (auto it = assets.begin(); it != assets.end(); ++it) g.assets[it.key()] = it.value();
    e = graphError([&] { g.addNode("asset.a0"); });
    CHECK(e.find("nodes") != std::string::npos);
    CHECK(g.nodes().size() == 1);
    CHECK(std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() < 10.0);
    // A definition of a reasonable size still loads.
    Graph small;
    json smallAssets = json::object();
    for (int k = 0; k < 4; ++k) smallAssets["a" + std::to_string(k)] = def(k, 4);
    small.fromJson({{"vfxtool", "project"}, {"version", 2}, {"assets", smallAssets}, {"nodes", json::array({{{"name", "x"}, {"type", "asset.a0"}}})}});
    CHECK(small.findByName("x"));
}

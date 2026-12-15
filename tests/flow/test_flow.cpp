// flow.* nodes: subnets, interface nodes, repeat and for-each loops.
// Spec: docs/spec/16-subnets-assets-loops.md §2, §3.2, §5.
#include "test_util.h"

#include "core/sim.h"

#include <chrono>
#include <set>

using namespace vfxtest;

namespace {

int gCounterSteps = 0;

struct RegisterFlowTestNodes {
    RegisterFlowTestNodes() {
        NodeRegistry& r = NodeRegistry::instance();
        {
            // One point at `pos`.
            NodeTypeDef d;
            d.name = "test.pt";
            d.outputs = {geoOut()};
            d.params = {P::Vec3("pos", 0, 0, 0), P::Float("mark", 0)};
            d.cook = [](CookContext& ctx) {
                auto g = std::make_shared<Geometry>();
                g->addPoint(ctx.v3("pos"));
                g->points.addFloat("mark").setFloat(0, ctx.f("mark"));
                ctx.setOutput(g);
            };
            r.add(d);
        }
        {
            // `count` separate quads. Quad k: x in [2k, 2k+1]; prim int piece = (count-1-k)*10, prim string
            // name = "n<count-1-k>", point int ptpiece = k, point float w = k. `loose` adds one unused point.
            NodeTypeDef d;
            d.name = "test.pieces";
            d.outputs = {geoOut()};
            d.params = {P::Int("count", 3), P::Bool("loose", false), P::Float("shift", 0)};
            d.cook = [](CookContext& ctx) {
                auto g = std::make_shared<Geometry>();
                const int n = ctx.i("count");
                Attribute& w = g->points.addFloat("w");
                Attribute& pp = g->points.addInt("ptpiece");
                for (int k = 0; k < n; ++k) {
                    const float x = 2.0f * (float)k + ctx.f("shift");
                    const int a = g->addPoint({x, 0, 0}), b = g->addPoint({x + 1, 0, 0}), c = g->addPoint({x + 1, 0, 1}), e = g->addPoint({x, 0, 1});
                    for (int p : {a, b, c, e}) {
                        w.setFloat((size_t)p, (float)k);
                        pp.i[(size_t)p] = k;
                    }
                    g->addQuad(a, b, c, e);
                }
                Attribute& piece = g->prims.addInt("piece");
                Attribute& name = g->prims.addString("name");
                Attribute& uvw = g->vertices.addFloat("vw");
                for (int k = 0; k < n; ++k) {
                    piece.i[(size_t)k] = (n - 1 - k) * 10;
                    name.s[(size_t)k] = "n" + std::to_string(n - 1 - k);
                    for (int c = 0; c < 4; ++c) uvw.setFloat((size_t)(k * 4 + c), (float)(k * 4 + c));
                }
                g->detail.addFloat("tag").setFloat(0, 7);
                if (ctx.b("loose")) g->addPoint({-5, 0, 0});
                ctx.setOutput(g);
            };
            r.add(d);
        }
        {
            NodeTypeDef d;
            d.name = "test.img";
            d.inputs = {imageIn("a", true)};
            d.outputs = {imageOut()};
            d.params = {P::Float("value", 1), P::Float("alpha", 1), P::Int("size", 2), P::Float("add", 0)};
            d.cook = [](CookContext& ctx) {
                ImagePtr a = ctx.image(0);
                if (a) {
                    auto out = cloneImage(a);
                    for (size_t i = 0; i < out->pixelCount(); ++i) out->data[i * 4] += ctx.f("add");
                    ctx.setOutput(out);
                    return;
                }
                ctx.setOutput(std::make_shared<Image>(ctx.i("size"), ctx.i("size"), Vec4(ctx.f("value"), 0, 0, ctx.f("alpha"))));
            };
            r.add(d);
        }
        {
            NodeTypeDef d;
            d.name = "test.vol";
            d.outputs = {volumeOut()};
            d.params = {P::Float("value", 1), P::Int("res", 2)};
            d.cook = [](CookContext& ctx) {
                auto v = std::make_shared<Volume>(ctx.i("res"), ctx.i("res"), ctx.i("res"), 1, Vec3(0), Vec3(1));
                std::fill(v->data.begin(), v->data.end(), ctx.f("value"));
                ctx.setOutput(v);
            };
            r.add(d);
        }
        {
            NodeTypeDef d;
            d.name = "test.scene";
            d.outputs = {sceneOut()};
            d.params = {P::Int("items", 1)};
            d.cook = [](CookContext& ctx) {
                auto s = std::make_shared<Scene>();
                s->items.resize((size_t)ctx.i("items"));
                ctx.setOutput(s);
            };
            r.add(d);
        }
        {
            // Simulation: one point at x = number of steps taken. Counts steps globally.
            NodeTypeDef d;
            d.name = "test.counter";
            d.inputs = {geoIn("geometry", true)};
            d.outputs = {geoOut()};
            d.time = TimeBehavior::Dependent;
            d.cook = [](CookContext& ctx) {
                struct S { int steps = 0; };
                const S& s = simulate<S>(ctx, 0, [](S& st) { st = S(); }, [](S& st, int) { ++st.steps; ++gCounterSteps; });
                auto g = std::make_shared<Geometry>();
                g->addPoint({(float)s.steps, 0, 0});
                ctx.setOutput(g);
            };
            r.add(d);
        }
    }
} registerFlowTestNodes;

// TestGraph plus helpers for nodes inside containers.
struct Flow : TestGraph {
    Node& in(Node& container, const std::string& type, std::initializer_list<std::pair<std::string, json>> params = {}, const std::string& name = {}) {
        Node& n = container.sub->addNode(type, name);
        for (const auto& [k, v] : params) container.sub->setParam(n.id, k, v);
        return n;
    }
    void wire(Node& from, Node& to, int in = 0, int out = 0) { from.graph->connect(from.id, out, to.id, in); }
    uint64_t innerCooks(Node& container) { return eval.scopeOf(*container.sub)->cookCount(); }
    std::string error(const Node& n, double frame = 0, int output = 0) {
        try {
            eval.cook(n.id, output, frame);
        } catch (const CookError& e) {
            return e.nodeName + ": " + e.what();
        }
        return {};
    }
    std::vector<NodeId> path(const Node& n) {
        std::vector<NodeId> p{n.id};
        for (const Graph* g = n.graph; g && g->owner(); g = g->parent()) p.insert(p.begin(), g->owner()->id);
        return p;
    }
    GeometryPtr geoAt(const Node& n, std::vector<int> iterations, double frame = 0) {
        return std::static_pointer_cast<const Geometry>(eval.cookPath(path(n), 0, frame, iterations));
    }
};

json expr(const std::string& e) { return json{{"expr", e}}; }
json vec(json x, json y, json z) { return json::array({std::move(x), std::move(y), std::move(z)}); }

// A flow.repeat whose body moves its geometry +1 in x per iteration:  in -> transform -> out.
struct MoveLoop {
    Node* loop;
    Node* in;
    Node* move;
    Node* out;
    MoveLoop(Flow& t, const std::string& type = "flow.repeat") {
        loop = &t.add(type);
        in = &t.in(*loop, "flow.input_geo", {}, "geometry");
        move = &t.in(*loop, "geo.transform", {{"translate", vec(1, 0, 0)}}, "move");
        out = &t.in(*loop, "flow.output_geo", {}, "geometry");
        t.wire(*in, *move);
        t.wire(*move, *out);
    }
};

} // namespace

TEST_CASE("REQ-SUBNET-010: flow node types are registered with complete metadata") {
    const std::set<std::string> expected = {"flow.subnet", "flow.repeat", "flow.foreach", "flow.input_geo", "flow.input_image", "flow.input_volume",
                                            "flow.input_scene", "flow.output_geo", "flow.output_image", "flow.output_volume", "flow.output_scene"};
    std::set<std::string> found;
    for (const NodeTypeDef* d : NodeRegistry::instance().all()) {
        if (d->name.rfind("flow.", 0) != 0) continue;
        found.insert(d->name);
        CAPTURE(d->name);
        CHECK_FALSE(d->label.empty());
        CHECK(d->category.rfind("Flow/", 0) == 0);
        CHECK(d->description.size() >= 40);
        for (const ParamDef& p : d->params) {
            CAPTURE(p.name);
            CHECK_FALSE(p.help.empty());
            if (p.type == ParamType::Menu) CHECK_FALSE(p.menu.empty());
        }
        const bool container = d->container != ContainerKind::None;
        CHECK(container == (d->name == "flow.subnet" || d->name == "flow.repeat" || d->name == "flow.foreach"));
        if (!container) CHECK(d->interfaceRole != InterfaceRole::None);
        if (d->container == ContainerKind::Loop) CHECK(d->loopPlan);
    }
    CHECK(found == expected);
}

TEST_CASE("REQ-SUBNET-010: flow.subnet wraps a graph of each data type") {
    Flow t;
    Node& sub = t.add("flow.subnet");
    CHECK(sub.def->inputs.empty()); // empty when created
    CHECK(sub.def->outputs.empty());
    CHECK(t.error(sub).find("has no outputs yet") != std::string::npos);

    // Geometry: grid -> [transform] is the same inside and outside.
    Node& grid = t.add("geo.grid", {{"rows", 2}, {"columns", 3}});
    Node& flat = t.add("geo.transform", {{"translate", vec(1, 2, 3)}, {"uniform_scale", 2}});
    t.link(grid, flat);
    Node& gin = t.in(sub, "flow.input_geo", {}, "mesh");
    Node& gx = t.in(sub, "geo.transform", {{"translate", vec(1, 2, 3)}, {"uniform_scale", 2}});
    Node& gout = t.in(sub, "flow.output_geo", {}, "result");
    t.wire(gin, gx);
    t.wire(gx, gout);
    t.link(grid, sub);
    GeometryPtr a = t.geo(flat), b = t.geo(sub);
    REQUIRE(a->pointCount() == b->pointCount());
    for (size_t i = 0; i < a->pointCount(); ++i) CHECK(length(a->P(i) - b->P(i)) < 1e-6f);
    CHECK(b->primCount() == 6);

    // Image, volume and scene ports on the same subnet.
    Node& iin = t.in(sub, "flow.input_image", {{"index", 1}}, "tex");
    Node& iproc = t.in(sub, "test.img", {{"add", 0.25}});
    Node& iout = t.in(sub, "flow.output_image", {{"index", 1}}, "tex_out");
    t.wire(iin, iproc);
    t.wire(iproc, iout);
    Node& vin = t.in(sub, "flow.input_volume", {{"index", 2}}, "field");
    Node& vout = t.in(sub, "flow.output_volume", {{"index", 2}}, "field_out");
    t.wire(vin, vout);
    Node& sin = t.in(sub, "flow.input_scene", {{"index", 3}}, "world");
    Node& sout = t.in(sub, "flow.output_scene", {{"index", 3}}, "world_out");
    t.wire(sin, sout);
    REQUIRE(sub.def->inputs.size() == 4);
    REQUIRE(sub.def->outputs.size() == 4);
    const char* inNames[] = {"mesh", "tex", "field", "world"};
    const DataType types[] = {DataType::Geometry, DataType::Image, DataType::Volume, DataType::Scene};
    for (int k = 0; k < 4; ++k) {
        CHECK(sub.def->inputs[(size_t)k].name == inNames[k]);
        CHECK(sub.def->inputs[(size_t)k].type == types[k]);
        CHECK(sub.def->outputs[(size_t)k].type == types[k]);
    }
    Node& img = t.add("test.img", {{"value", 0.5}});
    Node& vol = t.add("test.vol", {{"value", 3}});
    Node& scene = t.add("test.scene", {{"items", 4}});
    t.link(img, sub, 1);
    t.link(vol, sub, 2);
    t.link(scene, sub, 3);
    CHECK(t.image(sub, 0, 1)->at(0, 0).x == doctest::Approx(0.75));
    CHECK(t.volume(sub, 0, 2)->data[0] == doctest::Approx(3));
    CHECK(std::static_pointer_cast<const Scene>(t.eval.cook(sub.id, 3, 0))->items.size() == 4);
    // Data types are checked on the container's ports like on any node.
    CHECK_THROWS_AS(t.link(img, sub, 0), GraphError);
}

TEST_CASE("REQ-SUBNET-011: input nodes pull the outer connection lazily, in order, at the requested frame") {
    Flow t;
    Node& sub = t.add("flow.subnet");
    Node& b = t.in(sub, "flow.input_geo", {{"index", 2}, {"description", "second"}}, "b");
    Node& a = t.in(sub, "flow.input_geo", {{"index", 1}}, "a");
    Node& opt = t.in(sub, "flow.input_geo", {{"index", 3}, {"optional", true}}, "extra");
    Node& merge = t.in(sub, "geo.merge");
    Node& out = t.in(sub, "flow.output_geo", {}, "out");
    t.wire(a, merge);
    t.wire(opt, merge);
    t.wire(merge, out);
    (void)b;
    REQUIRE(sub.def->inputs.size() == 3);
    CHECK(sub.def->inputs[0].name == "a");
    CHECK(sub.def->inputs[1].name == "b");
    CHECK(sub.def->inputs[1].help == "second");
    CHECK(sub.def->inputs[2].optional);

    Node& p1 = t.add("test.pt", {{"pos", vec(expr("$F"), 0, 0)}});
    Node& bad = t.add("geo.transform"); // no input: fails when cooked
    t.link(p1, sub, 0);
    t.link(bad, sub, 1); // "b" is not used inside, so this never cooks
    GeometryPtr g = t.geo(sub, 4);
    REQUIRE(g->pointCount() == 1); // the optional input is not connected: geo.merge sees one input
    CHECK(g->P(0).x == doctest::Approx(4));
    CHECK(t.eval.status(bad.id) == nullptr);
    CHECK(t.eval.isTimeDependent(sub.id));

    // An inner time shift reads the outer input at its own frame.
    Node& shift = t.in(sub, "geo.timeshift", {{"frame", 9}});
    t.wire(a, shift);
    sub.sub->disconnect(merge.id, 0);
    t.wire(shift, merge);
    t.wire(opt, merge);
    CHECK(t.geo(sub, 2)->P(0).x == doctest::Approx(9));
    CHECK_FALSE(t.eval.isTimeDependent(sub.id));

    // Connecting the optional input adds its geometry; an input node cooked on its own without a connection says so.
    Node& p2 = t.add("test.pt", {{"pos", vec(-1, 0, 0)}});
    Node& lone = t.in(sub, "flow.output_geo", {{"index", 5}}, "direct");
    t.wire(opt, lone);
    CHECK(t.error(sub).find("node/direct: required input 'geometry' is not connected") == std::string::npos); // message carries the container name below
    CHECK(t.error(sub).find("/direct: required input 'geometry' is not connected") != std::string::npos);
    CHECK_THROWS_AS(t.eval.cookPath(t.path(opt), 0, 0), CookError);
    try {
        t.eval.cookPath(t.path(opt), 0, 0);
    } catch (const CookError& e) {
        CHECK(std::string(e.what()).find("input 'extra' of '" + sub.name + "' is not connected") != std::string::npos);
    }
    t.link(p2, sub, 2);
    CHECK(t.geo(sub, 0)->pointCount() == 2);
    // At the top level an input node has nothing to stand for.
    Node& stray = t.add("flow.input_geo");
    CHECK(t.error(stray).find("only works inside a subnet") != std::string::npos);
}

TEST_CASE("REQ-SUBNET-012: output nodes expose inner results and pass their input through") {
    Flow t;
    Node& sub = t.add("flow.subnet", {}, "tool");
    Node& p = t.in(sub, "test.pt", {{"pos", vec(3, 0, 0)}});
    Node& q = t.in(sub, "test.pt", {{"pos", vec(7, 0, 0)}});
    Node& o1 = t.in(sub, "flow.output_geo", {{"index", 0}}, "first");
    Node& o2 = t.in(sub, "flow.output_geo", {{"index", 1}}, "second");
    t.wire(p, o1);
    t.wire(q, o2);
    CHECK(t.geo(sub, 0, 0)->P(0).x == 3);
    CHECK(t.geo(sub, 0, 1)->P(0).x == 7);
    CHECK(sub.def->outputs[1].name == "second");
    // The output node itself can be cooked (displayed) inside.
    CHECK(t.geoAt(o2, {})->P(0).x == 7);
    sub.sub->disconnect(o2.id, 0);
    CHECK(t.error(sub) == "tool/second: required input 'geometry' is not connected");
}

TEST_CASE("REQ-LOOP-001: flow.repeat feeds each iteration's output back into the next") {
    Flow t;
    MoveLoop l(t);
    Node& start = t.add("test.pt", {{"pos", vec(10, 0, 0)}});
    t.link(start, *l.loop);
    CHECK(t.geo(*l.loop)->P(0).x == doctest::Approx(14)); // 4 iterations by default
    t.set(*l.loop, "iterations", 7);
    CHECK(t.geo(*l.loop)->P(0).x == doctest::Approx(17));
    t.set(*l.loop, "iterations", 1);
    CHECK(t.geo(*l.loop)->P(0).x == doctest::Approx(11));
    t.set(*l.loop, "iterations", 0);
    CHECK(t.geo(*l.loop)->P(0).x == doctest::Approx(10)); // passes the input through
    CHECK(t.eval.status(l.loop->id)->warnings.empty());

    // A second, constant input is the same in every iteration: add one copy of it per iteration.
    t.set(*l.loop, "iterations", 3);
    Node& stamp = t.in(*l.loop, "flow.input_geo", {{"index", 1}}, "stamp");
    Node& merge = t.in(*l.loop, "geo.merge");
    t.wire(*l.move, merge);
    t.wire(stamp, merge);
    t.wire(merge, *l.out);
    Node& s = t.add("test.pt", {{"pos", vec(0, 5, 0)}});
    t.link(s, *l.loop, 1);
    GeometryPtr g = t.geo(*l.loop);
    REQUIRE(g->pointCount() == 4); // the travelling point + 3 stamps
    CHECK(g->P(0).x == doctest::Approx(13));
    CHECK(g->P(1).x == doctest::Approx(2)); // stamped in iteration 0, moved twice since
    CHECK(g->P(3).x == doctest::Approx(0)); // stamped last
    CHECK(g->P(3).y == doctest::Approx(5));

    // Two feedback pairs advance independently; an output without a pair cannot pass through at 0 iterations.
    Flow u;
    Node& loop = u.add("flow.repeat", {{"iterations", 3}});
    Node& ia = u.in(loop, "flow.input_geo", {{"index", 0}}, "a");
    Node& ib = u.in(loop, "flow.input_geo", {{"index", 1}}, "b");
    Node& ma = u.in(loop, "geo.transform", {{"translate", vec(1, 0, 0)}});
    Node& mb = u.in(loop, "geo.transform", {{"translate", vec(0, 10, 0)}});
    Node& oa = u.in(loop, "flow.output_geo", {{"index", 0}}, "a_out");
    Node& ob = u.in(loop, "flow.output_geo", {{"index", 1}}, "b_out");
    u.wire(ia, ma);
    u.wire(ma, oa);
    u.wire(ib, mb);
    u.wire(mb, ob);
    Node& origin = u.add("test.pt");
    u.link(origin, loop, 0);
    u.link(origin, loop, 1);
    CHECK(u.geo(loop, 0, 0)->P(0).x == doctest::Approx(3));
    CHECK(u.geo(loop, 0, 1)->P(0).y == doctest::Approx(30));
    Node& extra = u.in(loop, "flow.output_geo", {{"index", 2}}, "extra");
    u.wire(ma, extra);
    u.set(loop, "iterations", 0);
    CHECK(u.error(loop).find("0 iterations and output 'extra' has no feedback input") != std::string::npos);
    // An unconnected geometry feedback starts empty.
    Flow w;
    MoveLoop m(w);
    CHECK(w.geo(*m.loop)->pointCount() == 0);
}

TEST_CASE("REQ-LOOP-002: $ITER, $NUMITER and $VALUE are defined inside loops") {
    Flow t;
    Node& loop = t.add("flow.foreach", {{"method", "number"}, {"count", 5}});
    Node& pt = t.in(loop, "test.pt", {{"pos", vec(expr("$ITER"), expr("$NUMITER"), expr("$VALUE * 2"))}});
    Node& out = t.in(loop, "flow.output_geo", {}, "out");
    t.wire(pt, out);
    GeometryPtr g = t.geo(loop);
    REQUIRE(g->pointCount() == 5);
    for (int k = 0; k < 5; ++k) {
        CHECK(g->P((size_t)k).x == doctest::Approx(k));
        CHECK(g->P((size_t)k).y == doctest::Approx(5));
        CHECK(g->P((size_t)k).z == doctest::Approx(2 * k));
    }
    // Snippets see them too, and so does a subnet placed inside the loop.
    Node& wr = t.in(loop, "geo.wrangle", {{"code", "@P.y = $ITER * 100 + $NUMITER;"}});
    Node& sub = t.in(loop, "flow.subnet", {}, "inner");
    Node& sin = t.in(sub, "flow.input_geo", {}, "g");
    Node& smove = t.in(sub, "geo.transform", {{"translate", vec(0, 0, expr("$ITER * 1000"))}});
    Node& sout = t.in(sub, "flow.output_geo", {}, "g_out");
    t.wire(sin, smove);
    t.wire(smove, sout);
    t.wire(pt, wr);
    t.wire(wr, sub);
    t.wire(sub, out);
    g = t.geo(loop);
    REQUIRE(g->pointCount() == 5);
    for (int k = 0; k < 5; ++k) {
        CHECK(g->P((size_t)k).y == doctest::Approx(k * 100 + 5));
        CHECK(g->P((size_t)k).z == doctest::Approx(2 * k + 1000 * k));
    }
    // $VALUE is the piece's attribute value for attribute loops.
    Flow u;
    Node& pieces = u.add("test.pieces", {{"count", 3}});
    Node& each = u.add("flow.foreach");
    Node& in = u.in(each, "flow.input_geo", {}, "piece");
    Node& lift = u.in(each, "geo.transform", {{"translate", vec(0, expr("$VALUE"), 0)}});
    Node& eout = u.in(each, "flow.output_geo", {}, "out");
    u.wire(in, lift);
    u.wire(lift, eout);
    u.link(pieces, each);
    g = u.geo(each);
    REQUIRE(g->pointCount() == 12);
    CHECK(g->P(0).y == doctest::Approx(0));  // value 0 first (ascending) ...
    CHECK(g->P(0).x == doctest::Approx(4));  // ... which is the last quad of the input
    CHECK(g->P(4).y == doctest::Approx(10));
    CHECK(g->P(8).y == doctest::Approx(20));
    // Outside a loop the variables do not exist.
    Node& top = u.add("test.pt", {{"pos", vec(expr("$ITER"), 0, 0)}});
    CHECK(u.error(top).find("$ITER is only defined inside a loop (flow.repeat / flow.foreach)") != std::string::npos);
}

TEST_CASE("REQ-LOOP-003: flow.foreach runs once per value of the piece attribute") {
    Flow t;
    Node& pieces = t.add("test.pieces", {{"count", 4}});
    Node& each = t.add("flow.foreach");
    Node& in = t.in(each, "flow.input_geo", {}, "piece");
    // Mark every element with the iteration and move the piece up by it.
    Node& mark = t.in(each, "geo.wrangle", {{"code", "f@it = $ITER; @P.y = $ITER + 1;"}});
    Node& out = t.in(each, "flow.output_geo", {}, "out");
    t.wire(in, mark);
    t.wire(mark, out);
    t.link(pieces, each);
    GeometryPtr g = t.geo(each);
    CHECK(g->pointCount() == 16);
    CHECK(g->primCount() == 4);
    const Attribute* it = g->points.find("it");
    const Attribute* w = g->points.find("w");
    const Attribute* piece = g->prims.find("piece");
    const Attribute* name = g->prims.find("name");
    const Attribute* vw = g->vertices.find("vw");
    REQUIRE((it && w && piece && name && vw));
    for (int k = 0; k < 4; ++k) {
        // Iteration k handled the piece with value k*10, i.e. input quad 3-k, and kept its attributes.
        CHECK(piece->i[(size_t)k] == k * 10);
        CHECK(name->s[(size_t)k] == "n" + std::to_string(k));
        for (int c = 0; c < 4; ++c) {
            const size_t p = (size_t)(k * 4 + c);
            CHECK(it->getFloat(p) == doctest::Approx(k));
            CHECK(w->getFloat(p) == doctest::Approx(3 - k));
            CHECK(g->P(p).y == doctest::Approx(k + 1));
            CHECK(vw->getFloat(p) == doctest::Approx((3 - k) * 4 + c));
        }
    }
    CHECK(g->detail.find("tag") != nullptr);
    // Each iteration received exactly one piece.
    GeometryPtr second = t.geoAt(in, {1});
    CHECK(second->pointCount() == 4);
    CHECK(second->primCount() == 1);
    CHECK(second->prims.find("piece")->i[0] == 10);
    CHECK(second->detail.find("tag")->getFloat(0) == 7);
    CHECK(second->validate().empty());
}

TEST_CASE("REQ-LOOP-004: for-each by connectivity, by point, by number and by string or point attributes") {
    Flow t;
    Node& pieces = t.add("test.pieces", {{"count", 3}, {"loose", true}});
    Node& each = t.add("flow.foreach", {{"method", "connected"}});
    Node& in = t.in(each, "flow.input_geo", {}, "piece");
    Node& mark = t.in(each, "geo.wrangle", {{"code", "f@it = $ITER; f@n = $NUMITER; f@val = $VALUE;"}});
    Node& out = t.in(each, "flow.output_geo", {}, "out");
    t.wire(in, mark);
    t.wire(mark, out);
    t.link(pieces, each);

    GeometryPtr g = t.geo(each);
    CHECK(g->pointCount() == 13);
    CHECK(g->points.find("n")->getFloat(0) == 4); // three quads and the loose point
    CHECK(g->points.find("it")->getFloat(12) == 3);
    CHECK(g->P(12).x == doctest::Approx(-5)); // the loose point is the last piece (largest first point index)
    CHECK(t.geoAt(in, {0})->primCount() == 1);
    CHECK(t.geoAt(in, {3})->primCount() == 0);
    CHECK(t.geoAt(in, {3})->pointCount() == 1);

    t.set(each, "method", "point");
    g = t.geo(each);
    CHECK(g->pointCount() == 13);
    CHECK(g->primCount() == 0); // every piece is a single point
    CHECK(g->points.find("n")->getFloat(0) == 13);
    for (size_t i = 0; i < 13; ++i) CHECK(g->points.find("val")->getFloat(i) == doctest::Approx((float)i));
    CHECK(t.geoAt(in, {5})->pointCount() == 1);
    CHECK(t.geoAt(in, {5})->points.find("w")->getFloat(0) == 1);

    // String attribute: one iteration per distinct string, in lexical order; $VALUE is the piece number.
    t.set(pieces, "loose", false);
    t.set(each, "method", "attribute");
    t.set(each, "attribute", "name");
    g = t.geo(each);
    CHECK(g->primCount() == 3);
    CHECK(g->prims.find("name")->s[0] == "n0");
    CHECK(g->prims.find("name")->s[2] == "n2");
    CHECK(g->points.find("val")->getFloat(8) == 2);
    // Point attribute: the points with that value and the primitives made only of them.
    t.set(each, "attribute", "ptpiece");
    g = t.geo(each);
    CHECK(g->primCount() == 3);
    CHECK(g->points.find("val")->getFloat(4) == 1);
    CHECK(t.geoAt(in, {2})->P(0).x == doctest::Approx(4));

    // Errors name what is available.
    t.set(each, "attribute", "w");
    CHECK(t.error(each).find("attribute 'w' is a float attribute") != std::string::npos);
    t.set(each, "attribute", "nope");
    std::string e = t.error(each);
    CHECK(e.find("no attribute 'nope'") != std::string::npos);
    CHECK(e.find("piece (primitive)") != std::string::npos);
    CHECK(e.find("ptpiece (point)") != std::string::npos);
    each.graph->disconnect(each.id, 0);
    CHECK(t.error(each).find("required input 'piece' is not connected") != std::string::npos);

    // By number: no piece input needed; an explicit piece input is a configuration error.
    Flow u;
    Node& num = u.add("flow.foreach", {{"method", "number"}, {"count", 6}});
    Node& pt = u.in(num, "test.pt", {{"pos", vec(expr("$ITER"), 0, 0)}});
    Node& nout = u.in(num, "flow.output_geo", {}, "out");
    u.wire(pt, nout);
    CHECK(u.geo(num)->pointCount() == 6);
    u.set(num, "count", 0);
    CHECK(u.geo(num)->pointCount() == 0);
    u.set(num, "method", "attribute");
    CHECK(u.error(num).find("no geometry input to take pieces from") != std::string::npos);
    u.set(num, "method", "number");
    u.in(num, "flow.input_geo", {{"loop", "piece"}}, "p");
    CHECK(u.error(num).find("has loop = piece, but method = number has no pieces") != std::string::npos);
}

TEST_CASE("REQ-LOOP-005: gathering merges geometry, combines images and volumes, or feeds back") {
    auto imageLoop = [](Flow& t, const char* combine, const json& value, const json& alpha = 1) -> Node& {
        Node& loop = t.add("flow.foreach", {{"method", "number"}, {"count", 4}, {"combine", combine}});
        Node& img = t.in(loop, "test.img", {{"value", value}, {"alpha", alpha}});
        Node& out = t.in(loop, "flow.output_image", {}, "out");
        t.wire(img, out);
        return loop;
    };
    {
        Flow t;
        CHECK(t.image(imageLoop(t, "add", expr("$ITER + 1")))->at(0, 0).x == doctest::Approx(10));
        CHECK(t.image(imageLoop(t, "max", expr("$ITER + 1")))->at(1, 1).x == doctest::Approx(4));
        CHECK(t.image(imageLoop(t, "min", expr("$ITER + 1")))->at(0, 0).x == doctest::Approx(1));
        CHECK(t.image(imageLoop(t, "average", expr("$ITER + 1")))->at(0, 0).x == doctest::Approx(2.5));
        CHECK(t.image(imageLoop(t, "multiply", expr("$ITER + 1")))->at(0, 0).x == doctest::Approx(24));
        // over: each iteration covers half of what is below it. 1, 2, 3, 4 with alpha 0.5 -> ((1*.5+2*.5)*.5+3*.5)*.5+4*.5
        ImagePtr over = t.image(imageLoop(t, "over", expr("$ITER + 1"), 0.5));
        CHECK(over->at(0, 0).x == doctest::Approx(3.125));
        CHECK(over->at(0, 0).w == doctest::Approx(0.9375));
        // Images of different sizes cannot be combined.
        Node& bad = imageLoop(t, "add", 1);
        bad.sub->setParam(bad.sub->resolve("img1").id, "size", expr("$ITER + 1"));
        CHECK(t.error(bad).find("images are combined pixel by pixel and must have one size") != std::string::npos);
        // Nothing to combine.
        Node& none = imageLoop(t, "add", 1);
        t.set(none, "count", 0);
        CHECK(t.error(none).find("0 iterations, so there is nothing to combine for output 'out' (image)") != std::string::npos);
    }
    {
        Flow t; // volumes and scenes
        Node& loop = t.add("flow.foreach", {{"method", "number"}, {"count", 3}, {"combine", "max"}});
        Node& vol = t.in(loop, "test.vol", {{"value", expr("$ITER * 2")}});
        Node& vout = t.in(loop, "flow.output_volume", {{"index", 0}}, "v");
        Node& scene = t.in(loop, "test.scene", {{"items", expr("$ITER + 1")}});
        Node& sout = t.in(loop, "flow.output_scene", {{"index", 1}}, "s");
        t.wire(vol, vout);
        t.wire(scene, sout);
        CHECK(t.volume(loop, 0, 0)->data[3] == doctest::Approx(4));
        CHECK(std::static_pointer_cast<const Scene>(t.eval.cook(loop.id, 1, 0))->items.size() == 6);
        t.set(loop, "combine", "average");
        CHECK(t.volume(loop, 0, 0)->data[0] == doctest::Approx(2));
        t.set(loop, "combine", "over");
        CHECK(t.error(loop).find("combine = over works on images only") != std::string::npos);
    }
    {
        Flow t; // merged geometry keeps the union of attributes, in iteration order
        Node& loop = t.add("flow.foreach", {{"method", "number"}, {"count", 3}});
        Node& pt = t.in(loop, "test.pt", {{"pos", vec(expr("$ITER"), 0, 0)}, {"mark", expr("$ITER * 5")}});
        Node& out = t.in(loop, "flow.output_geo", {}, "out");
        t.wire(pt, out);
        GeometryPtr g = t.geo(loop);
        REQUIRE(g->pointCount() == 3);
        CHECK(g->points.find("mark")->getFloat(2) == 10);
        CHECK(g->P(1).x == 1);
    }
    {
        Flow t; // gather = feedback: pieces arrive one by one, the accumulated geometry travels through the loop
        Node& pieces = t.add("test.pieces", {{"count", 3}});
        Node& base = t.add("test.pt", {{"pos", vec(0, 9, 0)}});
        Node& loop = t.add("flow.foreach", {{"gather", "feedback"}});
        Node& acc = t.in(loop, "flow.input_geo", {{"index", 0}, {"loop", "feedback"}}, "acc");
        Node& piece = t.in(loop, "flow.input_geo", {{"index", 1}, {"loop", "piece"}}, "piece");
        Node& lift = t.in(loop, "geo.transform", {{"translate", vec(0, 1, 0)}});
        Node& merge = t.in(loop, "geo.merge");
        Node& out = t.in(loop, "flow.output_geo", {}, "acc_out");
        t.wire(acc, lift);
        t.wire(lift, merge);
        t.wire(piece, merge);
        t.wire(merge, out);
        t.link(base, loop, 0);
        t.link(pieces, loop, 1);
        GeometryPtr g = t.geo(loop);
        REQUIRE(g->pointCount() == 13);
        CHECK(g->P(0).y == doctest::Approx(12)); // lifted in each of the 3 iterations
        CHECK(g->P(1).y == doctest::Approx(2));  // first piece: lifted twice after it joined
        CHECK(g->P(9).y == doctest::Approx(0));  // last piece
        // Without the explicit roles: the first geometry input would be the piece input.
        loop.sub->setParam(acc.id, "loop", "auto");
        loop.sub->setParam(piece.id, "loop", "auto");
        // The base point is now the piece input, and it has no piece attribute.
        CHECK(t.error(loop).find("the piece input has no attribute 'piece'") != std::string::npos);
        t.set(loop, "method", "connected"); // one piece (the base point, lifted once); the quads feed back unchanged
        CHECK(t.geo(loop)->pointCount() == 1 + 12);
        CHECK(t.geo(loop)->P(0).y == doctest::Approx(10));
        CHECK(t.geo(loop)->P(1).y == doctest::Approx(0));
        t.set(loop, "method", "attribute");
        // Explicit roles that cannot work are reported.
        loop.sub->setParam(piece.id, "loop", "feedback");
        loop.sub->setParam(acc.id, "loop", "piece");
        CHECK(t.error(loop).find("input 'piece' has loop = feedback, but there is no output at the same position") == std::string::npos);
        t.set(loop, "gather", "merge");
        CHECK(t.error(loop).find("has loop = feedback, but the loop gathers with merge") != std::string::npos);
        loop.sub->setParam(piece.id, "loop", "piece");
        CHECK(t.error(loop).find("both have loop = piece") != std::string::npos);
        // loop = input keeps an input constant even when a pair would exist.
        Flow u;
        MoveLoop m(u);
        Node& start = u.add("test.pt");
        u.link(start, *m.loop);
        m.loop->sub->setParam(m.in->id, "loop", "input");
        CHECK(u.geo(*m.loop)->P(0).x == doctest::Approx(1));
        REQUIRE(u.eval.status(m.loop->id)->warnings.size() == 1);
        CHECK(u.eval.status(m.loop->id)->warnings[0].find("no input feeds back") != std::string::npos);
        m.loop->sub->setParam(m.in->id, "loop", "piece");
        CHECK(u.error(*m.loop).find("has loop = piece, but flow.repeat has no pieces") != std::string::npos);
        // feedback without a matching output
        Node& img = u.in(*m.loop, "flow.input_image", {{"index", -1}, {"loop", "feedback"}, {"optional", true}}, "tex");
        (void)img;
        m.loop->sub->setParam(m.in->id, "loop", "auto");
        CHECK(u.error(*m.loop).find("input 'tex' has loop = feedback, but output 'geometry1' at the same position has another data type") != std::string::npos);
    }
}

TEST_CASE("REQ-LOOP-006: loops and subnets nest") {
    Flow t;
    // outer: 3 iterations (number), inner: 4 iterations (number): 12 points at (inner, outer).
    Node& outer = t.add("flow.foreach", {{"method", "number"}, {"count", 3}}, "outer");
    Node& inner = t.in(outer, "flow.foreach", {{"method", "number"}, {"count", 4}}, "inner");
    Node& pt = t.in(inner, "test.pt", {{"pos", vec(expr("$ITER"), expr("ch(\"../row\")"), expr("$NUMITER"))}});
    Node& iout = t.in(inner, "flow.output_geo", {}, "out");
    t.wire(pt, iout);
    outer.sub->setInterfaceParams(inner.id, {P::Float("row", 0)});
    outer.sub->setParam(inner.id, "row", expr("$ITER")); // the outer iteration, handed to the inner loop
    Node& oout = t.in(outer, "flow.output_geo", {}, "out");
    t.wire(inner, oout);
    GeometryPtr g = t.geo(outer);
    REQUIRE(g->pointCount() == 12);
    for (int row = 0; row < 3; ++row)
        for (int col = 0; col < 4; ++col) {
            const Vec3 p = g->P((size_t)(row * 4 + col));
            CHECK(p.x == doctest::Approx(col));
            CHECK(p.y == doctest::Approx(row)); // not the stale result of an earlier outer iteration
            CHECK(p.z == doctest::Approx(4));
        }
    // Inspect one inner iteration of one outer iteration.
    CHECK(t.geoAt(pt, {2, 3})->P(0).x == doctest::Approx(3));
    CHECK(t.geoAt(pt, {2, 3})->P(0).y == doctest::Approx(2));
    CHECK(t.geoAt(pt, {1})->P(0).y == doctest::Approx(1)); // missing entries mean iteration 0
    CHECK(t.geoAt(pt, {1})->P(0).x == doctest::Approx(0));

    // A loop inside a subnet, and a repeat inside a for-each that works on the piece.
    Flow u;
    Node& pieces = u.add("test.pieces", {{"count", 3}});
    Node& sub = u.add("flow.subnet");
    Node& sin = u.in(sub, "flow.input_geo", {}, "g");
    Node& each = u.in(sub, "flow.foreach", {}, "each");
    Node& piece = u.in(each, "flow.input_geo", {}, "piece");
    Node& rep = u.in(each, "flow.repeat", {{"iterations", expr("$ITER + 1")}}, "rep"); // piece k is lifted k+1 times
    Node& rin = u.in(rep, "flow.input_geo", {}, "g");
    Node& rlift = u.in(rep, "geo.transform", {{"translate", vec(0, 1, 0)}});
    Node& rout = u.in(rep, "flow.output_geo", {}, "g");
    u.wire(rin, rlift);
    u.wire(rlift, rout);
    Node& eout = u.in(each, "flow.output_geo", {}, "out");
    u.wire(piece, rep);
    u.wire(rep, eout);
    Node& sout = u.in(sub, "flow.output_geo", {}, "g_out");
    u.wire(sin, each);
    u.wire(each, sout);
    u.link(pieces, sub);
    g = u.geo(sub);
    REQUIRE(g->pointCount() == 12);
    CHECK(g->P(0).y == doctest::Approx(1));
    CHECK(g->P(4).y == doctest::Approx(2));
    CHECK(g->P(8).y == doctest::Approx(3));
    CHECK(g->P(8).x == doctest::Approx(0)); // piece value 20 = first quad
    // The inner repeat's feedback of outer iteration 2, inner iteration 1: lifted once so far.
    CHECK(u.geoAt(rin, {2, 1})->P(0).y == doctest::Approx(1));
    CHECK(u.geoAt(rin, {2, 1})->P(0).x == doctest::Approx(0));
}

TEST_CASE("REQ-LOOP-007: iteration limit, cancellation and misuse are reported") {
    Flow t;
    MoveLoop l(t);
    Node& start = t.add("test.pt");
    t.link(start, *l.loop);
    t.set(*l.loop, "iterations", 5000);
    const uint64_t before = t.eval.totalCookCount();
    std::string e = t.error(*l.loop);
    CHECK(e.find("the loop would run 5000 iterations (iterations = 5000), more than max_iterations = 1000") != std::string::npos);
    CHECK(e.find("raise max_iterations") != std::string::npos);
    CHECK(t.eval.totalCookCount() == before); // refused before any iteration
    t.set(*l.loop, "max_iterations", 6000);
    CHECK(t.geo(*l.loop)->P(0).x == doctest::Approx(5000));

    Node& pieces = t.add("test.pieces", {{"count", 30}});
    Node& each = t.add("flow.foreach", {{"max_iterations", 10}});
    Node& in = t.in(each, "flow.input_geo", {}, "piece");
    Node& out = t.in(each, "flow.output_geo", {}, "out");
    t.wire(in, out);
    t.link(pieces, each);
    CHECK(t.error(each).find("30 iterations (30 values of attribute 'piece'), more than max_iterations = 10") != std::string::npos);
    t.set(each, "method", "point");
    CHECK(t.error(each).find("120 iterations (120 points)") != std::string::npos);

    // Cancelling stops the loop; afterwards it cooks normally.
    t.set(*l.loop, "iterations", 300);
    int polls = 0;
    t.eval.cancelCheck = [&] { return ++polls > 50; };
    CHECK(t.error(*l.loop).find("cancelled") != std::string::npos);
    t.eval.cancelCheck = nullptr;
    CHECK(t.geo(*l.loop)->P(0).x == doctest::Approx(300));

    // The feedback and the piece exist only at the loop's frame.
    Node& shift = t.in(*l.loop, "geo.timeshift", {{"frame", 3}});
    t.wire(*l.in, shift);
    t.wire(shift, *l.move);
    e = t.error(*l.loop, 0);
    CHECK(e.find("a loop's feedback / piece input cannot be read at another frame") != std::string::npos);
    CHECK(e.find("shift time outside the loop") != std::string::npos);
}

TEST_CASE("REQ-LOOP-008: loops recook only what an edit or an iteration changes") {
    Flow t;
    Node& pieces = t.add("test.pieces", {{"count", 5}});
    Node& each = t.add("flow.foreach");
    Node& in = t.in(each, "flow.input_geo", {}, "piece");
    Node& lift = t.in(each, "geo.transform", {{"translate", vec(0, 1, 0)}}, "lift");
    Node& tint = t.in(each, "geo.transform", {{"translate", vec(0, 0, 1)}}, "tint");
    Node& constant = t.in(each, "test.pt", {{"pos", vec(0, 50, 0)}}, "constant"); // does not depend on the iteration
    Node& merge = t.in(each, "geo.merge");
    Node& out = t.in(each, "flow.output_geo", {}, "out");
    t.wire(in, lift);
    t.wire(lift, tint);
    t.wire(tint, merge);
    t.wire(constant, merge);
    t.wire(merge, out);
    t.link(pieces, each);
    CHECK(t.geo(each)->pointCount() == 5 * 5);
    // 5 iterations x (piece, lift, tint, merge, out) + the constant once.
    CHECK(t.innerCooks(each) == 5 * 5 + 1);

    // No change: nothing cooks.
    uint64_t base = t.innerCooks(each);
    const uint64_t outer = t.eval.cookCount();
    t.geo(each);
    CHECK(t.innerCooks(each) == base);
    CHECK(t.eval.cookCount() == outer);

    // Editing a node downstream in the body keeps the per-piece results upstream of it.
    each.sub->setParam(tint.id, "translate", vec(0, 0, 2));
    t.geo(each);
    CHECK(t.innerCooks(each) == base + 5 * 3); // tint, merge, out per iteration; piece and lift are reused

    // Editing the iteration-independent node cooks it once, plus what follows it.
    base = t.innerCooks(each);
    each.sub->setParam(constant.id, "pos", vec(0, 60, 0));
    t.geo(each);
    CHECK(t.innerCooks(each) == base + 1 + 5 * 2);

    // A new outer input recooks everything that depends on the pieces, not the constant.
    base = t.innerCooks(each);
    t.set(pieces, "shift", 0.5);
    t.geo(each);
    CHECK(t.innerCooks(each) == base + 5 * 5);

    // Repeat: the same, and raising the count reuses nothing wrong (results are right).
    Flow u;
    MoveLoop m(u);
    Node& start = u.add("test.pt");
    u.link(start, *m.loop);
    Node& k = u.in(*m.loop, "test.pt", {{"pos", vec(0, 3, 0)}}, "k");
    Node& mg = u.in(*m.loop, "geo.merge");
    u.wire(*m.move, mg);
    u.wire(k, mg);
    u.wire(mg, *m.out);
    CHECK(u.geo(*m.loop)->pointCount() == 5);
    CHECK(u.innerCooks(*m.loop) == 4 * 4 + 1); // (in, move, merge, out) x 4 + k once
    base = u.innerCooks(*m.loop);
    u.geo(*m.loop);
    CHECK(u.innerCooks(*m.loop) == base);
    u.set(*m.loop, "iterations", 6);
    GeometryPtr g = u.geo(*m.loop);
    CHECK(g->pointCount() == 7);
    CHECK(g->P(0).x == doctest::Approx(6));
}

TEST_CASE("REQ-LOOP-009: simulations cannot depend on an iteration but may sit inside a loop") {
    Flow t;
    Node& pieces = t.add("test.pieces", {{"count", 2}});
    Node& each = t.add("flow.foreach");
    Node& in = t.in(each, "flow.input_geo", {}, "piece");
    Node& sim = t.in(each, "test.counter", {}, "sim");
    Node& out = t.in(each, "flow.output_geo", {}, "out");
    t.wire(in, sim);
    t.wire(sim, out);
    t.link(pieces, each);
    std::string e = t.error(each, 3);
    CHECK(e.find("/sim: simulations cannot depend on a loop iteration") != std::string::npos);
    CHECK(e.find("Move the simulation outside the loop") != std::string::npos);
    // Also when the dependence arrives through a subnet's input.
    Node& sub = t.in(each, "flow.subnet", {}, "wrap");
    Node& sin = t.in(sub, "flow.input_geo", {}, "g");
    Node& ssim = t.in(sub, "test.counter", {}, "deep_sim");
    Node& sout = t.in(sub, "flow.output_geo", {}, "g_out");
    t.wire(sin, ssim);
    t.wire(ssim, sout);
    each.sub->disconnect(out.id, 0);
    t.wire(in, sub);
    t.wire(sub, out);
    CHECK(t.error(each, 3).find("/wrap/deep_sim: simulations cannot depend on a loop iteration") != std::string::npos);

    // A simulation that is the same in every iteration runs once and keeps its state across frames.
    Node& free = t.in(each, "test.counter", {}, "free");
    Node& merge = t.in(each, "geo.merge");
    each.sub->disconnect(out.id, 0);
    t.wire(in, merge);
    t.wire(free, merge);
    t.wire(merge, out);
    gCounterSteps = 0;
    GeometryPtr g = t.geo(each, 4);
    CHECK(g->pointCount() == 2 * 5);
    CHECK(g->P(4).x == doctest::Approx(4));
    CHECK(gCounterSteps == 4);
    g = t.geo(each, 6);
    CHECK(g->P(9).x == doctest::Approx(6));
    CHECK(gCounterSteps == 6); // stepped on from frame 4, once for both iterations
}

TEST_CASE("REQ-LOOP-010: an inner node can be cooked for a chosen iteration") {
    Flow t;
    MoveLoop l(t);
    Node& start = t.add("test.pt", {{"pos", vec(100, 0, 0)}});
    t.link(start, *l.loop);
    t.set(*l.loop, "iterations", 5);
    CHECK(t.geoAt(*l.in, {})->P(0).x == doctest::Approx(100)); // iteration 0 by default: the outer input
    CHECK(t.geoAt(*l.in, {3})->P(0).x == doctest::Approx(103));
    CHECK(t.geoAt(*l.move, {3})->P(0).x == doctest::Approx(104));
    CHECK(t.geoAt(*l.out, {4})->P(0).x == doctest::Approx(105));
    CHECK(t.geo(*l.loop)->P(0).x == doctest::Approx(105)); // probing did not disturb the normal result
    try {
        t.geoAt(*l.in, {5});
        FAIL("iteration 5 should not exist");
    } catch (const CookError& e) {
        CHECK(std::string(e.what()).find("iteration 5 does not exist: the loop ran 5 iterations") != std::string::npos);
        CHECK(e.nodeName == l.loop->name);
    }
    // Works before the loop has ever been cooked, and for a loop without outputs.
    Flow u;
    Node& loop = u.add("flow.foreach", {{"method", "number"}, {"count", 3}});
    Node& pt = u.in(loop, "test.pt", {{"pos", vec(expr("$ITER * 10"), 0, 0)}});
    CHECK(u.geoAt(pt, {2})->P(0).x == doctest::Approx(20));
    // Errors inside carry the path.
    Node& bad = u.in(loop, "geo.transform", {}, "bad");
    try {
        u.geoAt(bad, {1});
        FAIL("should fail");
    } catch (const CookError& e) {
        CHECK(e.nodeName == loop.name + "/bad");
    }
}

TEST_CASE("REQ-LOOP-011: a loop is time dependent only when its body, inputs or count are") {
    Flow t;
    MoveLoop l(t);
    Node& start = t.add("test.pt");
    t.link(start, *l.loop);
    CHECK_FALSE(t.eval.isTimeDependent(l.loop->id));
    t.geo(*l.loop, 0);
    const uint64_t cooks = t.eval.totalCookCount();
    for (int f = 1; f < 6; ++f) t.geo(*l.loop, f);
    CHECK(t.eval.totalCookCount() == cooks); // one cook for all frames

    // Time in the body: every frame matches the unrolled graph.
    l.loop->sub->setParam(l.move->id, "translate", vec(expr("$F"), 0, 0));
    CHECK(t.eval.isTimeDependent(l.loop->id));
    Node* prev = &start;
    for (int k = 0; k < 4; ++k) {
        Node& x = t.add("geo.transform", {{"translate", vec(expr("$F"), 0, 0)}});
        t.link(*prev, x);
        prev = &x;
    }
    for (int f : {0, 2, 5, 2}) CHECK(t.geo(*l.loop, f)->P(0).x == doctest::Approx(t.geo(*prev, f)->P(0).x));
    CHECK(t.geo(*l.loop, 5)->P(0).x == doctest::Approx(20));

    // Time in the iteration count.
    l.loop->sub->setParam(l.move->id, "translate", vec(1, 0, 0));
    CHECK_FALSE(t.eval.isTimeDependent(l.loop->id));
    t.set(*l.loop, "iterations", expr("$F"));
    CHECK(t.eval.isTimeDependent(l.loop->id));
    CHECK(t.geo(*l.loop, 3)->P(0).x == doctest::Approx(3));
    CHECK(t.geo(*l.loop, 7)->P(0).x == doctest::Approx(7));
    CHECK(t.geo(*l.loop, 3)->P(0).x == doctest::Approx(3));

    // A time-dependent input: for-each pieces follow it.
    Flow u;
    Node& pieces = u.add("test.pieces", {{"count", 2}, {"shift", expr("$F")}});
    Node& each = u.add("flow.foreach");
    Node& in = u.in(each, "flow.input_geo", {}, "piece");
    Node& out = u.in(each, "flow.output_geo", {}, "out");
    u.wire(in, out);
    u.link(pieces, each);
    CHECK(u.eval.isTimeDependent(each.id));
    CHECK(u.geo(each, 3)->bounds().min.x == doctest::Approx(3));
    CHECK(u.geo(each, 8)->bounds().min.x == doctest::Approx(8));
}

TEST_CASE("REQ-LOOP-012: the per-iteration overhead of a loop is small") {
    Flow t;
    Node& loop = t.add("flow.repeat", {{"iterations", 2000}, {"max_iterations", 5000}});
    Node& in = t.in(loop, "flow.input_geo", {}, "g");
    Node& out = t.in(loop, "flow.output_geo", {}, "g");
    t.wire(in, out);
    Node& start = t.add("test.pt");
    t.link(start, loop);
    auto t0 = std::chrono::steady_clock::now();
    CHECK(t.geo(loop)->pointCount() == 1);
    const double repeatMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    CHECK(repeatMs < 2000);
    CHECK(t.innerCooks(loop) == 2 * 2000); // every iteration really cooked both nodes
    MESSAGE("flow.repeat: " << repeatMs * 1000.0 / 2000.0 << " us per iteration (2 inner nodes)");

    Node& pieces = t.add("test.pieces", {{"count", 2000}});
    Node& each = t.add("flow.foreach", {{"max_iterations", 5000}});
    Node& piece = t.in(each, "flow.input_geo", {}, "piece");
    Node& eout = t.in(each, "flow.output_geo", {}, "out");
    t.wire(piece, eout);
    t.link(pieces, each);
    t.geo(pieces);
    t0 = std::chrono::steady_clock::now();
    GeometryPtr g = t.geo(each);
    const double eachMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    CHECK(g->pointCount() == 8000);
    CHECK(g->primCount() == 2000);
    CHECK(eachMs < 5000);
    CHECK(t.innerCooks(each) == 2 * 2000);
    MESSAGE("flow.foreach: " << eachMs * 1000.0 / 2000.0 << " us per piece (split + 2 inner nodes + merge, 2000 quads)");
}

TEST_CASE("REQ-SUBNET-013: a geo.wrangle inside a flow.subnet reads promoted parameters with ch(\"../name\")") {
    Flow t;
    Node& pt = t.add("test.pt", {{"pos", vec(1, 2, 3)}});
    Node& sub = t.add("flow.subnet", {}, "fx");
    t.graph.setInterfaceParams(sub.id, {P::Float("lift", 0.5), P::Vec3("offset", 10, 20, 30)});
    Node& gin = t.in(sub, "flow.input_geo", {}, "geometry");
    Node& w = t.in(sub, "geo.wrangle", {{"code", "@P.y += ch(\"../lift\");\n@P.x += ch(\"../offset\").x;\n@P.z += ch(\"../offset.z\");\nf@mark = ch(\"../offset\").y;"}}, "lift_points");
    Node& other = t.in(sub, "geo.transform", {}, "untouched");
    Node& gout = t.in(sub, "flow.output_geo", {}, "result");
    t.wire(gin, w);
    t.wire(w, other);
    t.wire(other, gout);
    t.link(pt, sub);

    GeometryPtr g = t.geo(sub);
    REQUIRE(g->pointCount() == 1);
    CHECK(g->P(0).x == doctest::Approx(11));
    CHECK(g->P(0).y == doctest::Approx(2.5));
    CHECK(g->P(0).z == doctest::Approx(33));
    CHECK(g->points.find("mark")->f[0] == doctest::Approx(20));

    // Unchanged container: everything comes from the cache.
    const uint64_t before = t.innerCooks(sub);
    t.geo(sub);
    CHECK(t.innerCooks(sub) == before);
    // Changing the float and the vector on the container recooks the wrangle.
    t.set(sub, "lift", 2.0);
    CHECK(t.geo(sub)->P(0).y == doctest::Approx(4));
    t.set(sub, "offset", vec(-1, 7, 0));
    g = t.geo(sub);
    CHECK(g->P(0).x == doctest::Approx(0));
    CHECK(g->P(0).z == doctest::Approx(3));
    CHECK(g->points.find("mark")->f[0] == doctest::Approx(7));
    CHECK(t.innerCooks(sub) > before);

    // A time-dependent container value makes the wrangle time dependent.
    CHECK_FALSE(t.eval.isTimeDependent(sub.id));
    t.set(sub, "lift", expr("$F"));
    CHECK(t.eval.isTimeDependent(sub.id));
    CHECK(t.geo(sub, 5)->P(0).y == doctest::Approx(7));
    CHECK(t.geo(sub, 1)->P(0).y == doctest::Approx(3));

    // Two levels up: a subnet inside the subnet.
    Node& deep = t.in(sub, "flow.subnet", {}, "deep");
    Node& din = deep.sub->addNode("flow.input_geo", "geometry");
    Node& dw = deep.sub->addNode("geo.wrangle", "deep_wrangle");
    deep.sub->setParam(dw.id, "code", json("@P.y = ch(\"../../offset\").y * 2;"));
    Node& dout = deep.sub->addNode("flow.output_geo", "result");
    t.wire(din, dw);
    t.wire(dw, dout);
    sub.sub->disconnect(other.id, 0, 0); // feed the deep subnet instead of the transform
    t.wire(w, deep);
    t.wire(deep, other);
    t.set(sub, "offset", vec(0, 4, 0));
    CHECK(t.geo(sub, 0)->P(0).y == doctest::Approx(8));

    // Errors: unknown names and snippets outside any container.
    sub.sub->setParam(w.id, "code", json("@P.y += ch(\"../nope\");"));
    CHECK(t.error(sub).find("unknown channel") != std::string::npos);
    Node& top = t.add("geo.wrangle", {{"code", "@P.y += ch(\"../lift\");"}});
    t.link(pt, top);
    CHECK(t.error(top).find("unknown channel") != std::string::npos);
}

namespace {

// `count` loose points (each its own connected part) with a distinct int point attribute `id`.
struct RegisterCloud {
    RegisterCloud() {
        NodeTypeDef d;
        d.name = "test.cloud";
        d.outputs = {geoOut()};
        d.params = {P::Int("count", 10)};
        d.cook = [](CookContext& ctx) {
            auto g = std::make_shared<Geometry>();
            const size_t n = (size_t)std::max(0, ctx.i("count"));
            g->addPoints(n);
            Attribute& id = g->points.addInt("id");
            for (size_t i = 0; i < n; ++i) id.i[i] = (int32_t)i;
            ctx.setOutput(g);
        };
        NodeRegistry::instance().add(d);
    }
} registerCloud;

} // namespace

TEST_CASE("REQ-LOOP-007: flow.foreach checks max_iterations before it builds the pieces") {
    // 300000 pieces: building them first took ~0.6 s and 1.4 GB just to report the error.
    Flow t;
    Node& cloud = t.add("test.cloud", {{"count", 300000}});
    Node& each = t.add("flow.foreach", {{"method", "connected"}, {"max_iterations", 10}});
    Node& in = t.in(each, "flow.input_geo", {}, "piece");
    Node& out = t.in(each, "flow.output_geo", {}, "out");
    t.wire(in, out);
    t.link(cloud, each);
    REQUIRE(t.geo(cloud)->pointCount() == 300000); // cached: only the split is timed below
    auto timed = [&](std::string& e) {
        const auto t0 = std::chrono::steady_clock::now();
        e = t.error(each);
        return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    };
    std::string e;
    double s = timed(e);
    CHECK(e.find("300000 iterations (300000 connected pieces), more than max_iterations = 10") != std::string::npos);
    CHECK(s < 0.25);
    t.set(each, "method", "attribute");
    t.set(each, "attribute", "id");
    s = timed(e);
    CHECK(e.find("300000 iterations (300000 values of attribute 'id'), more than max_iterations = 10") != std::string::npos);
    CHECK(s < 0.25);
    // Under the limit the pieces are still built and iterated.
    t.set(cloud, "count", 7);
    CHECK(t.geo(each)->pointCount() == 7);
    t.set(each, "method", "connected");
    CHECK(t.geo(each)->pointCount() == 7);
}

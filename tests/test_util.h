// Shared helpers for node tests: build a graph, set parameters, cook, and inspect the result.
#pragma once
#include <doctest.h>

#include "core/evaluator.h"

#include <initializer_list>
#include <string>
#include <utility>

namespace vfxtest {

using namespace vfx;

// A graph plus its evaluator. Typical use:
//   TestGraph t;
//   Node& grid = t.add("geo.grid", {{"rows", 4}, {"columns", 4}});
//   Node& xf = t.add("geo.transform", {{"translate", json::array({0, 1, 0})}});
//   t.link(grid, xf);
//   auto geo = t.geo(xf);
struct TestGraph {
    Graph graph;
    Evaluator eval{&graph};

    Node& add(const std::string& type, std::initializer_list<std::pair<std::string, json>> params = {}, const std::string& name = {}) {
        Node& n = graph.addNode(type, name);
        for (const auto& [k, v] : params) graph.setParam(n.id, k, v);
        return n;
    }
    void set(Node& n, const std::string& param, const json& value) { graph.setParam(n.id, param, value); }
    // Connect output `out` of `from` to input `in` of `to` (ports by index).
    void link(Node& from, Node& to, int in = 0, int out = 0) { graph.connect(from.id, out, to.id, in); }
    // Connect by port names.
    void link(Node& from, const std::string& out, Node& to, const std::string& in) {
        int o = from.def->outputIndex(out), i = to.def->inputIndex(in);
        REQUIRE_MESSAGE(o >= 0, "no output '" << out << "' on " << from.def->name);
        REQUIRE_MESSAGE(i >= 0, "no input '" << in << "' on " << to.def->name);
        graph.connect(from.id, o, to.id, i);
    }

    GeometryPtr geo(const Node& n, double frame = 0, int output = 0) {
        DataPtr d = eval.cook(n.id, output, frame);
        REQUIRE(d->type() == DataType::Geometry);
        auto g = std::static_pointer_cast<const Geometry>(d);
        const std::string problem = g->validate();
        REQUIRE_MESSAGE(problem.empty(), n.def->name << " produced invalid geometry: " << problem);
        return g;
    }
    ImagePtr image(const Node& n, double frame = 0, int output = 0) {
        DataPtr d = eval.cook(n.id, output, frame);
        REQUIRE(d->type() == DataType::Image);
        return std::static_pointer_cast<const Image>(d);
    }
    VolumePtr volume(const Node& n, double frame = 0, int output = 0) {
        DataPtr d = eval.cook(n.id, output, frame);
        REQUIRE(d->type() == DataType::Volume);
        return std::static_pointer_cast<const Volume>(d);
    }
    // Returns the error message of a cook that is expected to fail ("" if it unexpectedly succeeds).
    std::string cookError(const Node& n, double frame = 0, int output = 0) {
        try {
            eval.cook(n.id, output, frame);
        } catch (const CookError& e) {
            return e.what();
        }
        return {};
    }
};

// Largest absolute difference between the left/right and top/bottom edge pixels and their wrapped
// neighbours, relative to the typical neighbour difference inside the image. Close to 1 for a
// seamlessly tileable image, much larger when there is a visible seam.
inline float seamRatio(const Image& img) {
    double edge = 0, inner = 0;
    size_t ne = 0, ni = 0;
    for (int y = 0; y < img.height; ++y) {
        edge += std::abs(img.at(0, y).x - img.at(img.width - 1, y).x);
        ++ne;
        for (int x = 1; x < img.width; ++x) { inner += std::abs(img.at(x, y).x - img.at(x - 1, y).x); ++ni; }
    }
    for (int x = 0; x < img.width; ++x) {
        edge += std::abs(img.at(x, 0).x - img.at(x, img.height - 1).x);
        ++ne;
        for (int y = 1; y < img.height; ++y) { inner += std::abs(img.at(x, y).x - img.at(x, y - 1).x); ++ni; }
    }
    double e = ne ? edge / (double)ne : 0, i = ni ? inner / (double)ni : 0;
    return i > 1e-9 ? (float)(e / i) : (e > 1e-9 ? 1e9f : 1.0f);
}

// Every registered node type must describe itself well enough for the UI and for agents.
inline void checkNodeMetadata(const std::string& prefix) {
    int count = 0;
    for (const NodeTypeDef* d : NodeRegistry::instance().all()) {
        if (d->name.rfind(prefix, 0) != 0) continue;
        ++count;
        CAPTURE(d->name);
        CHECK(!d->label.empty());
        CHECK(!d->category.empty());
        CHECK(d->description.size() >= 20);
        CHECK(!d->outputs.empty());
        for (const ParamDef& p : d->params) {
            CAPTURE(p.name);
            CHECK(!p.name.empty());
            CHECK(p.name.find(' ') == std::string::npos);
            if (p.type == ParamType::Menu) CHECK(!p.menu.empty());
        }
    }
    CHECK(count > 0);
}

} // namespace vfxtest

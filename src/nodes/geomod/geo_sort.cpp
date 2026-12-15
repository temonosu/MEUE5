// geo.sort — reorder point or primitive numbers without changing the shape. Spec: docs/spec/06-nodes-geometry.md
#include "core/hash.h"
#include "nodes/geomod/geomod_util.h"

#include <algorithm>
#include <numeric>

namespace vfx {
namespace {

// Reorder the elements of `set` so that new element k is old element order[k].
void permute(AttributeSet& set, const std::vector<int>& order) {
    const AttributeSet old = set;
    for (size_t a = 0; a < set.all().size(); ++a) {
        Attribute& dst = set.all()[a];
        const Attribute& src = old.all()[a];
        for (size_t k = 0; k < order.size(); ++k) dst.copyFrom(src, (size_t)order[k], k);
    }
}

void cookSort(CookContext& ctx) {
    auto g = cloneGeo(ctx.geo(0));
    const bool prims = ctx.menuIs("class", "primitive");
    const size_t n = prims ? g->primCount() : g->pointCount();
    if (n < 2) { ctx.setOutput(g); return; }
    const int axis = ctx.menu("axis");
    const uint32_t seed = (uint32_t)ctx.i("seed");

    std::vector<float> key(n, 0.0f);
    std::vector<int> order(n);
    std::iota(order.begin(), order.end(), 0);
    if (ctx.menuIs("mode", "reverse")) {
        std::reverse(order.begin(), order.end());
    } else {
        if (ctx.menuIs("mode", "axis")) {
            for (size_t i = 0; i < n; ++i) key[i] = prims ? geomod::polyCentroid(*g, i)[axis] : g->P(i)[axis];
        } else if (ctx.menuIs("mode", "random")) {
            for (size_t i = 0; i < n; ++i) key[i] = rand01((uint32_t)i, seed, 7);
        } else {
            const std::string& name = ctx.s("attribute");
            const Attribute* a = (prims ? g->prims : g->points).find(name);
            if (!a || a->type == AttribType::String)
                ctx.fail("sort attribute '" + name + "' must be a numeric " + (prims ? "primitive" : "point") + " attribute");
            for (size_t i = 0; i < n; ++i) key[i] = a->type == AttribType::Float ? a->getFloat(i) : (float)a->i[i];
        }
        std::stable_sort(order.begin(), order.end(), [&](int x, int y) { return key[(size_t)x] < key[(size_t)y]; });
    }

    if (!prims) {
        std::vector<int> remap(n);
        for (size_t k = 0; k < n; ++k) remap[(size_t)order[k]] = (int)k;
        permute(g->points, order);
        for (auto& vp : g->vertexPoint) vp = remap[(size_t)vp];
    } else {
        // Rebuild the prim/vertex arrays in the new order.
        std::vector<int> vorder;
        std::vector<int32_t> vp, start{0};
        std::vector<uint8_t> closed;
        for (int r : order) {
            for (int v = g->primStart[(size_t)r]; v < g->primStart[(size_t)r + 1]; ++v) { vorder.push_back(v); vp.push_back(g->vertexPoint[(size_t)v]); }
            start.push_back((int32_t)vp.size());
            closed.push_back(g->primClosed[(size_t)r]);
        }
        permute(g->prims, order);
        permute(g->vertices, vorder);
        g->vertexPoint = std::move(vp);
        g->primStart = std::move(start);
        g->primClosed = std::move(closed);
    }
    ctx.setOutput(g);
}

NodeTypeDef makeSort() {
    NodeTypeDef d;
    d.name = "geo.sort";
    d.label = "Sort";
    d.category = "Geometry/Topology";
    d.description = "Renumber points or primitives (by position along an axis, randomly, by an attribute, or reversed). "
                    "Topology and shape are unchanged; useful before effects that depend on element order.";
    d.inputs = {geoIn()};
    d.outputs = {geoOut()};
    d.params = {
        P::Menu("class", {"point", "primitive"}, 0).tip("Which elements to renumber."),
        P::Menu("mode", {"axis", "random", "attribute", "reverse"}, 0).tip("Sort key: position along axis, random, attribute value, or reverse order."),
        P::Menu("axis", {"x", "y", "z"}, 1).tip("Axis for mode = axis (primitives use their centroid).").showIf("mode==axis"),
        P::String("attribute", "").tip("Numeric attribute (on the sorted class) for mode = attribute; ascending.").showIf("mode==attribute"),
        P::Int("seed", 0).range(0, 100).tip("Random seed for mode = random.").showIf("mode==random"),
    };
    d.cook = cookSort;
    return d;
}
VFX_REGISTER_NODE(makeSort);

} // namespace
} // namespace vfx

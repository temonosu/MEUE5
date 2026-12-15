// geo.connectpoints — join points into one polyline by point number or by an attribute.
// Spec: docs/spec/06-nodes-geometry.md §A1 REQ-GEO-026
#include "geo_common.h"

#include <numeric>

namespace vfx {
namespace {

void cookConnectPoints(CookContext& ctx) {
    GeometryPtr in = ctx.geo(0);
    auto g = std::make_shared<Geometry>();
    g->points = in->points; // points keep their numbers and attributes; input primitives are dropped
    g->detail = in->detail;
    std::vector<int> order(g->pointCount());
    std::iota(order.begin(), order.end(), 0);
    const std::string& key = ctx.s("sort_attribute");
    if (!key.empty()) {
        const Attribute* a = in->points.find(key);
        if (!a || a->type == AttribType::String) {
            ctx.warn("sort_attribute '" + key + "' is not a numeric point attribute; using point order");
        } else {
            auto val = [&](int p) { return a->type == AttribType::Int ? (double)a->i[p] : (double)a->getFloat(p); };
            std::stable_sort(order.begin(), order.end(), [&](int x, int y) { return val(x) < val(y); });
        }
    }
    if (order.size() >= 2) {
        const bool closed = ctx.b("closed");
        g->addPrim(order, closed);
        geoutil::writeCurveu(*g, order, closed);
    }
    ctx.setOutput(g);
}

NodeTypeDef makeConnectPoints() {
    NodeTypeDef d;
    d.name = "geo.connectpoints";
    d.label = "Connect Points";
    d.category = "Geometry/Curve";
    d.description = "Connects all input points into one polyline in point-number order, or ascending by sort_attribute. "
                    "Input primitives are discarded; writes curveu.";
    d.inputs = {geoIn("points")};
    d.outputs = {geoOut()};
    d.params = {
        P::Bool("closed", false).tip("Close the loop (outputs a closed primitive)."),
        P::String("sort_attribute", "").tip("Numeric point attribute to order by (ascending, first component); empty = point number."),
    };
    d.cook = cookConnectPoints;
    return d;
}
VFX_REGISTER_NODE(makeConnectPoints);

} // namespace
} // namespace vfx

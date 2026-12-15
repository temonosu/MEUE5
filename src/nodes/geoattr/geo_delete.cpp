// geo.delete — delete points or primitives by expression, index range or random fraction. Spec: docs/spec/06-nodes-geometry.md (REQ-GEO-081)
#include "core/hash.h"
#include "core/wrangle.h"
#include "geoattr_common.h"

#include <cmath>

namespace vfx {
namespace {

void cookDelete(CookContext& ctx) {
    GeometryPtr in = ctx.geo(0);
    const bool prims = ctx.menu("class") == 1;
    const int mode = ctx.menu("mode"); // expression, range, random
    const bool invert = ctx.b("invert");
    const AttribOwner owner = prims ? AttribOwner::Primitive : AttribOwner::Point;
    const size_t n = prims ? in->primCount() : in->pointCount();
    if (n == 0) { ctx.setOutput(in); return; }

    std::vector<uint8_t> del(n, 0);
    if (mode == 0) {
        const std::string& expr = ctx.s("expression");
        if (expr.find_first_not_of(" \t\r\n;") == std::string::npos) ctx.fail("expression is empty (e.g. @P.y < 0)");
        const std::vector<float> r = evalAttribExpression(ctx, *in, owner, expr);
        for (size_t i = 0; i < n; ++i) del[i] = r[i] != 0.0f;
    } else if (mode == 1) {
        const Vec3 rg = ctx.v3("range"); // start, end (inclusive, 0 = last element), step
        const int64_t last = (int64_t)n - 1;
        const int64_t start = clampT<int64_t>(std::llround(clampT(rg.x, -1e15f, 1e15f)), 0, last + 1);
        int64_t end = std::llround(clampT(rg.y, -1e15f, 1e15f));
        end = end <= 0 ? last : std::min(end, last);
        const int64_t step = std::max<int64_t>(1, std::llround(clampT(rg.z, 1.0f, 1e15f)));
        for (int64_t i = start; i <= end; i += step) del[(size_t)i] = 1;
    } else {
        const float frac = ctx.f("fraction");
        const uint32_t seed = (uint32_t)ctx.i("seed");
        // Particles keep their decision when the point order changes: use the stable `id` if present.
        const Attribute* id = prims ? nullptr : in->points.find("id");
        if (id && id->type != AttribType::Int) id = nullptr;
        for (size_t i = 0; i < n; ++i) del[i] = rand01(id ? (uint32_t)id->i[i] : (uint32_t)i, seed, 7) < frac;
    }
    if (invert)
        for (auto& d : del) d = !d;

    auto g = cloneGeo(in);
    if (!prims) {
        g->deletePoints(del);
    } else {
        // Delete the prims, then the points only they used (loose points of the input are kept).
        std::vector<uint8_t> usedBefore(g->pointCount(), 0), usedAfter(g->pointCount(), 0);
        for (int32_t p : g->vertexPoint) usedBefore[(size_t)p] = 1;
        g->deletePrims(del, false);
        for (int32_t p : g->vertexPoint) usedAfter[(size_t)p] = 1;
        std::vector<uint8_t> orphan(g->pointCount());
        for (size_t i = 0; i < orphan.size(); ++i) orphan[i] = usedBefore[i] && !usedAfter[i];
        g->deletePoints(orphan);
    }
    ctx.setOutput(g);
}

NodeTypeDef makeDelete() {
    NodeTypeDef d;
    d.name = "geo.delete";
    d.label = "Delete";
    d.category = "Geometry/Topology";
    d.description =
        "Delete points or primitives: where an expression is non-zero (e.g. @P.y < 0), every step-th element of an index range, or a "
        "seeded random fraction. invert keeps the selection instead. Deleting points removes the prims that use them.";
    d.inputs = {geoIn()};
    d.outputs = {geoOut()};
    d.params = {
        P::Menu("class", {"point", "primitive"}, 0).tip("Delete points or primitives."),
        P::Menu("mode", {"expression", "range", "random"}, 0).tip("How the elements to delete are selected."),
        P::Code("expression", "@P.y < 0").tip("Per-element expression; elements where it is non-zero are deleted (@ptnum/@primnum, attributes, $F).").showIf("mode==expression"),
        P::Vec3("range", 0, 0, 2).range(0, 100).tip("start, end (inclusive, 0 = last element), step: deletes start, start+step, ... up to end.").showIf("mode==range"),
        P::Float("fraction", 0.5).hardRange(0, 1).tip("Probability that each element is deleted.").showIf("mode==random"),
        P::Int("seed", 0).range(0, 100).tip("Random seed (uses the point attribute id when present).").showIf("mode==random"),
        P::Bool("invert", false).tip("Delete the elements that are NOT selected."),
    };
    d.cook = cookDelete;
    return d;
}
VFX_REGISTER_NODE(makeDelete);

} // namespace
} // namespace vfx

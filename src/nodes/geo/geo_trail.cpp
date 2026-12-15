// geo.trail — one polyline per point through its positions at earlier frames.
// Spec: docs/spec/06-nodes-geometry.md §A1 REQ-GEO-028
#include "geo_common.h"

#include <unordered_map>

namespace vfx {
namespace {

void cookTrail(CookContext& ctx) {
    const int length = clampT(ctx.i("length"), 1, 1000);
    const double step = std::max(0.001f, ctx.f("step"));
    const std::string& idName = ctx.s("id_attribute");
    const double frame = ctx.frame();
    const double first = std::min(frame, (double)ctx.frameStart()); // samples before the start frame are clamped

    // Sample k is the input at frame - k * step (k = 0 is the current frame).
    std::vector<GeometryPtr> samples(length + 1);
    std::vector<std::unordered_map<int, int>> lookup(length + 1);
    auto idOf = [&](const Geometry& geo) -> const Attribute* {
        const Attribute* a = idName.empty() ? nullptr : geo.points.find(idName);
        return a && a->type == AttribType::Int ? a : nullptr;
    };
    for (int k = 0; k <= length; ++k) {
        if (ctx.cancelled()) ctx.fail("cancelled");
        samples[k] = ctx.geoAt(0, std::max(first, frame - k * step));
        if (const Attribute* ids = idOf(*samples[k]))
            for (size_t p = 0; p < samples[k]->pointCount(); ++p) lookup[k].emplace(ids->i[p], (int)p);
    }
    const Geometry& cur = *samples[0];
    const Attribute* curIds = idOf(cur);

    auto g = std::make_shared<Geometry>();
    g->points.matchAttributes(cur.points);
    Attribute& cu = g->points.addFloat("curveu", 1);
    for (size_t p = 0; p < cur.pointCount(); ++p) {
        std::vector<int> pts;
        for (int k = 0; k <= length; ++k) {
            int src = (int)p;
            if (curIds) { // match by id; a point that did not exist yet ends its trail
                auto it = lookup[k].find(curIds->i[p]);
                if (it == lookup[k].end()) break;
                src = it->second;
            } else if (p >= samples[k]->pointCount()) {
                break;
            }
            const int dst = g->addPoints(1);
            g->points.copyElement(samples[k]->points, src, dst);
            pts.push_back(dst);
        }
        if (pts.size() < 2) { // nothing to connect: drop the lone point
            g->points.resize(g->pointCount() - pts.size());
            continue;
        }
        for (size_t k = 0; k < pts.size(); ++k) cu.setFloat(pts[k], (float)k / (float)length); // 0 = now, 1 = oldest
        g->addPrim(pts, false);
    }
    ctx.setOutput(g);
}

NodeTypeDef makeTrail() {
    NodeTypeDef d;
    d.name = "geo.trail";
    d.label = "Trail";
    d.category = "Geometry/Curve";
    d.description = "Builds one polyline per input point through its positions over the previous `length` samples (every `step` "
                    "frames). curveu = 0 at the current frame to 1 at the oldest sample. Points are matched by id_attribute.";
    d.inputs = {geoIn("points")};
    d.outputs = {geoOut()};
    d.params = {
        P::Int("length", 10).hardRange(1, 1000).tip("Number of past samples per trail (the trail has length + 1 points)."),
        P::Float("step", 1).range(0.1, 10).minHard(0.001).tip("Frames between samples."),
        P::String("id_attribute", "id").tip("Int point attribute that identifies points across frames; point number when missing."),
    };
    d.time = TimeBehavior::Dependent;
    d.cook = cookTrail;
    return d;
}
VFX_REGISTER_NODE(makeTrail);

} // namespace
} // namespace vfx

// geo.attribtransfer — copy point attributes from the nearest source point. Spec: docs/spec/06-nodes-geometry.md (REQ-GEO-079)
#include "core/parallel.h"
#include "geoattr_common.h"

#include <numeric>

namespace vfx {
namespace {

using namespace geoattr;

// Minimal static k-d tree over points (median split, implicit layout in `order`).
class KdTree {
public:
    explicit KdTree(std::vector<Vec3> pts) : p_(std::move(pts)), order_(p_.size()) {
        std::iota(order_.begin(), order_.end(), 0);
        build(0, (int)order_.size(), 0);
    }
    // Index of the nearest point (-1 when empty) and its squared distance.
    int nearest(Vec3 q, float& d2) const {
        int best = -1;
        d2 = 1e38f;
        search(q, 0, (int)order_.size(), 0, best, d2);
        return best;
    }

private:
    void build(int b, int e, int axis) {
        if (e - b <= 1) return;
        const int m = (b + e) / 2;
        std::nth_element(order_.begin() + b, order_.begin() + m, order_.begin() + e,
                         [&](int x, int y) { return p_[(size_t)x][axis] < p_[(size_t)y][axis] || (p_[(size_t)x][axis] == p_[(size_t)y][axis] && x < y); });
        build(b, m, (axis + 1) % 3);
        build(m + 1, e, (axis + 1) % 3);
    }
    void search(Vec3 q, int b, int e, int axis, int& best, float& d2) const {
        if (b >= e) return;
        const int m = (b + e) / 2, id = order_[(size_t)m];
        const float d = length2(p_[(size_t)id] - q);
        if (d < d2 || (d == d2 && id < best)) { d2 = d; best = id; } // ties resolve to the lower index (deterministic)
        const float diff = q[axis] - p_[(size_t)id][axis];
        const int next = (axis + 1) % 3;
        if (diff < 0) { search(q, b, m, next, best, d2); if (diff * diff <= d2) search(q, m + 1, e, next, best, d2); }
        else { search(q, m + 1, e, next, best, d2); if (diff * diff <= d2) search(q, b, m, next, best, d2); }
    }
    std::vector<Vec3> p_;
    std::vector<int> order_;
};

void cookAttribTransfer(CookContext& ctx) {
    GeometryPtr in = ctx.geo(0);
    GeometryPtr src = ctx.geo(1);
    const std::vector<std::string> patterns = splitNames(ctx.s("names"));
    const float maxDist = std::max(0.0f, ctx.f("max_distance"));
    const float blendW = std::max(0.0f, ctx.f("blend_width"));
    if (src->pointCount() == 0) { ctx.warn("source geometry has no points; nothing transferred"); ctx.setOutput(in); return; }

    std::vector<const Attribute*> attrs;
    for (const Attribute& a : src->points.all())
        if (a.name != "P" && matchesAny(patterns, a.name)) attrs.push_back(&a);
    for (const auto& p : patterns)
        if (p == "P") ctx.warn("'P' is never transferred (positions stay where they are)");
    if (attrs.empty()) {
        ctx.warn("no source point attribute matches '" + ctx.s("names") + "'");
        ctx.setOutput(in);
        return;
    }

    auto g = cloneGeo(in);
    const size_t n = g->pointCount();
    std::vector<Vec3> sp(src->pointCount());
    for (size_t i = 0; i < sp.size(); ++i) sp[i] = src->P(i);
    const KdTree tree(std::move(sp));

    // Nearest source point and blend weight per destination point.
    std::vector<int> nearest(n);
    std::vector<float> weight(n);
    parallelFor(0, (int64_t)n, 256, [&](int64_t b, int64_t e) {
        for (int64_t i = b; i < e; ++i) {
            float d2;
            nearest[(size_t)i] = tree.nearest(g->P((size_t)i), d2);
            const float d = std::sqrt(d2);
            float w = 1.0f;
            if (maxDist > 0) w = d > maxDist ? 0.0f : blendW > 0 ? saturate((maxDist - d) / blendW) : 1.0f;
            weight[(size_t)i] = w;
        }
    });

    for (const Attribute* sa : attrs) {
        Attribute& da = g->points.add(sa->name, sa->type, sa->tupleSize, sa->defF);
        if (!in->points.has(sa->name) && sa->type == AttribType::Int) std::fill(da.i.begin(), da.i.end(), sa->defI);
        for (size_t i = 0; i < n; ++i) {
            const float w = weight[i];
            if (w <= 0) continue;
            const size_t s = (size_t)nearest[i];
            if (sa->type == AttribType::Float) {
                for (int c = 0; c < sa->tupleSize; ++c) {
                    float& v = da.f[i * (size_t)da.tupleSize + c];
                    v = lerp(v, sa->f[s * (size_t)sa->tupleSize + c], w);
                }
            } else if (w >= 0.5f) {
                da.copyFrom(*sa, s, i); // ints and strings cannot blend: copy above half weight
            }
        }
    }
    ctx.setOutput(g);
}

NodeTypeDef makeAttribTransfer() {
    NodeTypeDef d;
    d.name = "geo.attribtransfer";
    d.label = "Attribute Transfer";
    d.category = "Geometry/Attribute";
    d.description =
        "Copy point attributes from the nearest point of the source geometry. With max_distance, points farther away keep their "
        "values and blend_width fades the transfer near that limit (e.g. paint Cd from a moving sphere).";
    d.inputs = {geoIn("geometry"), geoIn("source")};
    d.outputs = {geoOut()};
    d.params = {
        P::String("names", "Cd").tip("Space-separated source point attribute names or patterns ('*' wildcard). P is never transferred."),
        P::Float("max_distance", 0).minHard(0).range(0, 10).tip("Only points within this distance receive values (0 = unlimited)."),
        P::Float("blend_width", 0).minHard(0).range(0, 5).tip("Distance inside max_distance over which the transferred value fades into the existing one."),
    };
    d.cook = cookAttribTransfer;
    return d;
}
VFX_REGISTER_NODE(makeAttribTransfer);

} // namespace
} // namespace vfx

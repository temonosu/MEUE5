// geo.smooth — Laplacian smoothing of a point attribute over mesh connectivity. Spec: docs/spec/06-nodes-geometry.md
#include "core/parallel.h"
#include "nodes/geomod/geomod_util.h"

#include <algorithm>

namespace vfx {
namespace {

void cookSmooth(CookContext& ctx) {
    GeometryPtr in = ctx.geo(0);
    const int iters = clampT(ctx.i("iterations"), 0, 1000);
    const float strength = saturate(ctx.f("strength"));
    const std::string& name = ctx.s("attribute");
    if (iters == 0 || strength == 0.0f || in->pointCount() == 0) { ctx.setOutput(in); return; }
    auto g = cloneGeo(in);
    Attribute* attr = g->points.find(name);
    if (!attr || attr->type != AttribType::Float) ctx.fail("attribute '" + name + "' must be an existing float point attribute");
    const size_t n = g->pointCount();
    const int ts = attr->tupleSize;

    // Unique neighbour lists (CSR) from polygon and polyline edges.
    std::vector<std::vector<int>> nb(n);
    for (size_t r = 0; r < g->primCount(); ++r) {
        const int c = g->primVertexCount(r);
        const int edges = g->primClosed[r] ? c : c - 1;
        for (int k = 0; k < edges && c > 1; ++k) {
            const int p = g->primPoint(r, k), q = g->primPoint(r, (k + 1) % c);
            if (p == q) continue;
            nb[p].push_back(q);
            nb[q].push_back(p);
        }
    }
    for (auto& l : nb) { std::sort(l.begin(), l.end()); l.erase(std::unique(l.begin(), l.end()), l.end()); }

    std::vector<float> cur = attr->f, next(cur.size());
    for (int it = 0; it < iters; ++it) {
        if (ctx.cancelled()) ctx.fail("cancelled");
        parallelFor(0, (int64_t)n, 2048, [&](int64_t b, int64_t e) {
            for (int64_t i = b; i < e; ++i) {
                const auto& l = nb[(size_t)i];
                for (int c = 0; c < ts; ++c) {
                    const float x = cur[(size_t)i * ts + c];
                    if (l.empty()) { next[(size_t)i * ts + c] = x; continue; }
                    float avg = 0;
                    for (int q : l) avg += cur[(size_t)q * ts + c];
                    avg /= (float)l.size();
                    next[(size_t)i * ts + c] = x + strength * (avg - x);
                }
            }
        });
        std::swap(cur, next);
    }
    attr->f = std::move(cur);
    if (name == "P" && g->points.has("N") && g->primCount() > 0) g->computePointNormals();
    if (name == "N") geomod::normalizeNormals(*g);
    ctx.setOutput(g);
}

NodeTypeDef makeSmooth() {
    NodeTypeDef d;
    d.name = "geo.smooth";
    d.label = "Smooth";
    d.category = "Geometry/Deform";
    d.description = "Laplacian smoothing: each iteration moves a float point attribute (P by default) toward the average of "
                    "its edge-connected neighbours. Smoothing P recomputes point normals.";
    d.inputs = {geoIn()};
    d.outputs = {geoOut()};
    d.params = {
        P::Int("iterations", 10).hardRange(0, 1000).tip("Number of smoothing passes (0 = unchanged)."),
        P::Float("strength", 0.5).hardRange(0, 1).tip("Fraction of the way toward the neighbour average per pass."),
        P::String("attribute", "P").tip("Float point attribute to smooth (P, Cd, uv, ...)."),
    };
    d.cook = cookSmooth;
    return d;
}
VFX_REGISTER_NODE(makeSmooth);

} // namespace
} // namespace vfx

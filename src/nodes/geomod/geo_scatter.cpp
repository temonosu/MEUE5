// geo.scatter — random points on polygon surfaces, proportional to area (x density). Spec: docs/spec/06-nodes-geometry.md
#include "core/hash.h"
#include "core/parallel.h"
#include "nodes/geomod/geomod_util.h"

#include <algorithm>

namespace vfx {
namespace {

void cookScatter(CookContext& ctx) {
    GeometryPtr in = ctx.geo(0);
    const int count = clampT(ctx.i("count"), 0, 10'000'000);
    const uint32_t seed = (uint32_t)ctx.i("seed");
    const std::string& densName = ctx.s("density_attribute");

    // Density attribute: point (averaged over the triangle) or primitive float.
    const Attribute* dp = nullptr;
    const Attribute* dr = nullptr;
    if (!densName.empty()) {
        dp = in->points.find(densName);
        dr = in->prims.find(densName);
        if (dp && dp->type != AttribType::Float) dp = nullptr;
        if (dr && dr->type != AttribType::Float) dr = nullptr;
        if (!dp && !dr) ctx.warn("density attribute '" + densName + "' not found (float point or primitive); using 1");
    }
    std::vector<int32_t> tv; // triangle corner vertex indices
    in->triangleVertices(tv);
    const size_t nt = tv.size() / 3;
    std::vector<int32_t> triPrim(nt);
    {
        size_t t = 0;
        for (size_t r = 0; r < in->primCount(); ++r)
            if (in->primClosed[r])
                for (int k = 1; k + 1 < in->primVertexCount(r); ++k) triPrim[t++] = (int32_t)r;
    }
    std::vector<double> cdf(nt + 1, 0.0);
    for (size_t t = 0; t < nt; ++t) {
        const int a = in->vertexPoint[tv[t * 3]], b = in->vertexPoint[tv[t * 3 + 1]], c = in->vertexPoint[tv[t * 3 + 2]];
        double w = 0.5 * length(cross(in->P(b) - in->P(a), in->P(c) - in->P(a)));
        if (dp) w *= std::max(0.0f, (dp->getFloat(a) + dp->getFloat(b) + dp->getFloat(c)) / 3.0f);
        if (dr) w *= std::max(0.0f, dr->getFloat((size_t)triPrim[t]));
        cdf[t + 1] = cdf[t] + w;
    }
    auto g = std::make_shared<Geometry>();
    g->detail = in->detail;
    if (count == 0 || nt == 0 || cdf[nt] <= 0) {
        if (count > 0) ctx.warn("input has no polygon area to scatter on");
        ctx.setOutput(g);
        return;
    }
    // Output attributes: point attributes, then vertex attributes (override), then primitive attributes as points.
    struct Src { Attribute* dst; const Attribute* src; AttribOwner owner; };
    std::vector<Src> srcs;
    for (AttribOwner o : {AttribOwner::Vertex, AttribOwner::Point, AttribOwner::Primitive})
        for (const Attribute& a : in->attribs(o).all()) {
            if (a.name == "P" || g->points.has(a.name)) continue;
            Attribute& d = g->points.add(a.name, a.type, a.tupleSize, a.defF);
            d.defI = a.defI;
            srcs.push_back({&d, &a, o});
        }
    Attribute& srcPrim = g->points.addInt("sourceprim", 0);
    const bool hasN = g->points.has("N");
    Attribute& N = g->points.addFloat("N", 3);
    g->addPoints((size_t)count);

    parallelFor(0, count, 4096, [&](int64_t b, int64_t e) {
        for (int64_t i = b; i < e; ++i) {
            const double x = rand01((uint32_t)i, seed, 0) * cdf[nt];
            size_t t = (size_t)(std::upper_bound(cdf.begin(), cdf.end(), x) - cdf.begin());
            t = clampT<size_t>(t == 0 ? 0 : t - 1, 0, nt - 1);
            while (cdf[t + 1] <= cdf[t] && t + 1 < nt) ++t; // skip zero-weight triangles
            // Uniform barycentric sample.
            const float r1 = std::sqrt(rand01((uint32_t)i, seed, 1)), r2 = rand01((uint32_t)i, seed, 2);
            const float w[3] = {1 - r1, r1 * (1 - r2), r1 * r2};
            const int vtx[3] = {tv[t * 3], tv[t * 3 + 1], tv[t * 3 + 2]};
            const int pts[3] = {in->vertexPoint[vtx[0]], in->vertexPoint[vtx[1]], in->vertexPoint[vtx[2]]};
            const size_t pi = (size_t)i;
            g->setP(pi, in->P(pts[0]) * w[0] + in->P(pts[1]) * w[1] + in->P(pts[2]) * w[2]);
            const int prim = triPrim[t];
            for (const Src& s : srcs) {
                if (s.owner == AttribOwner::Point) s.dst->blendFrom(*s.src, pts, w, pi);
                else if (s.owner == AttribOwner::Vertex) s.dst->blendFrom(*s.src, vtx, w, pi);
                else s.dst->copyFrom(*s.src, (size_t)prim, pi);
            }
            srcPrim.i[pi] = prim;
            if (hasN) N.setVec3(pi, normalize(N.getVec3(pi)));
            else N.setVec3(pi, normalize(geomod::polyNormalRaw(*in, (size_t)prim)));
        }
    });
    ctx.setOutput(g);
}

NodeTypeDef makeScatter() {
    NodeTypeDef d;
    d.name = "geo.scatter";
    d.label = "Scatter";
    d.category = "Geometry/Generate";
    d.description = "Scatter `count` random points over polygon surfaces with probability proportional to area (times an "
                    "optional density attribute). Interpolates N, uv, Cd and all other attributes; writes int sourceprim.";
    d.inputs = {geoIn()};
    d.outputs = {geoOut()};
    d.params = {
        P::Int("count", 1000).hardRange(0, 10'000'000).tip("Number of points to generate."),
        P::Int("seed", 0).range(0, 100).tip("Random seed; the same seed gives the same points."),
        P::String("density_attribute", "").tip("Optional float point or primitive attribute multiplying the local density."),
    };
    d.cook = cookScatter;
    return d;
}
VFX_REGISTER_NODE(makeScatter);

} // namespace
} // namespace vfx

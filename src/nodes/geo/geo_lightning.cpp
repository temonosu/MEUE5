// geo.lightning — midpoint-displacement lightning bolt with branches.
// Spec: docs/spec/06-nodes-geometry.md §A1 REQ-GEO-024
#include "core/hash.h"
#include "geo_common.h"

namespace vfx {
namespace {

// Midpoint displacement between a and b. Offsets are perpendicular to a->b, amplitude scaled by roughness per level.
std::vector<Vec3> displace(Vec3 a, Vec3 b, int levels, float amp, float rough, uint32_t seed, uint32_t stream) {
    std::vector<Vec3> pts = {a, b};
    Vec3 x, y, z;
    orthoFrame(b - a, Vec3(0, 0, 1), x, y, z);
    for (int l = 0; l < levels; ++l) {
        std::vector<Vec3> next;
        next.reserve(pts.size() * 2 - 1);
        for (size_t k = 0; k + 1 < pts.size(); ++k) {
            const uint32_t id = (uint32_t)(l * 1000003 + (int)k);
            const float ang = rand01(id, seed, stream * 2) * kTwoPi, mag = rand01(id, seed, stream * 2 + 1) * 2.0f - 1.0f;
            next.push_back(pts[k]);
            next.push_back((pts[k] + pts[k + 1]) * 0.5f + (x * std::cos(ang) + y * std::sin(ang)) * (amp * mag));
        }
        next.push_back(pts.back());
        pts.swap(next);
        amp *= rough;
    }
    return pts;
}

void cookLightning(CookContext& ctx) {
    const Vec3 start = ctx.v3("start"), end = ctx.v3("end");
    const int sub = clampT(ctx.i("subdivisions"), 0, 14);
    const float amplitude = std::max(0.0f, ctx.f("amplitude")), rough = clampT(ctx.f("roughness"), 0.0f, 1.0f);
    const int branches = clampT(ctx.i("branches"), 0, 256);
    const float blen = std::max(0.0f, ctx.f("branch_length")), bang = ctx.f("branch_angle") * kDegToRad;
    const uint32_t seed = (uint32_t)ctx.i("seed");
    const float L = distance(start, end);

    auto g = std::make_shared<Geometry>();
    Attribute& width = g->points.addFloat("width", 1, 1.0f);
    Attribute& branch = g->prims.addInt("branch");
    auto addCurve = [&](const std::vector<Vec3>& p, float w, int b) {
        std::vector<int> pts(p.size());
        for (size_t k = 0; k < p.size(); ++k) {
            pts[k] = g->addPoint(p[k]);
            width.setFloat(pts[k], w);
        }
        const int prim = g->addPrim(pts, false);
        branch.i[prim] = b;
        geoutil::writeCurveu(*g, pts);
    };
    // Amplitude is relative to the bolt length so the shape scales with start/end.
    const std::vector<Vec3> trunk = displace(start, end, sub, amplitude * L, rough, seed, 0);
    addCurve(trunk, 1.0f, 0);
    for (int b = 0; b < branches; ++b) {
        const uint32_t bs = (uint32_t)b + 1;
        // Branch from an interior trunk point, deviating from the local direction by branch_angle around a random axis.
        const int last = (int)trunk.size() - 1;
        const int k = last >= 2 ? 1 + std::min(last - 2, (int)(rand01(bs, seed, 101) * (float)(last - 1))) : 0;
        const Vec3 p0 = trunk[k];
        Vec3 dir = normalize(trunk[std::min(k + 1, last)] - p0);
        if (length(dir) < 0.5f) dir = normalize(end - start);
        if (length(dir) < 0.5f) dir = Vec3(0, -1, 0);
        Vec3 x, y, z;
        orthoFrame(dir, Vec3(0, 0, 1), x, y, z);
        const float spin = rand01(bs, seed, 102) * kTwoPi;
        dir = rotateAround(dir, x * std::cos(spin) + y * std::sin(spin), bang);
        const float len = blen * L * (0.5f + 0.5f * rand01(bs, seed, 103));
        const std::vector<Vec3> bp = displace(p0, p0 + dir * len, std::max(0, sub - 2), amplitude * len, rough, seed, 10 + bs);
        addCurve(bp, 0.5f, b + 1);
    }
    ctx.setOutput(g);
}

NodeTypeDef makeLightning() {
    NodeTypeDef d;
    d.name = "geo.lightning";
    d.label = "Lightning";
    d.category = "Geometry/Effect";
    d.description = "Lightning bolt polylines by midpoint displacement: a trunk from start to end plus branches. Writes curveu, "
                    "point width (trunk 1, branches 0.5) and prim int branch (0 = trunk). Put $F in seed to animate.";
    d.outputs = {geoOut()};
    d.params = {
        P::Vec3("start", 0, 2, 0).range(-10, 10).tip("Start point of the trunk (kept exactly)."),
        P::Vec3("end", 0, 0, 0).range(-10, 10).tip("End point of the trunk (kept exactly)."),
        P::Int("subdivisions", 6).hardRange(0, 14).tip("Midpoint-displacement passes; the trunk has 2^n + 1 points."),
        P::Float("amplitude", 0.3).range(0, 1).minHard(0).tip("First displacement as a fraction of the start-end distance (0 = straight)."),
        P::Float("roughness", 0.55).hardRange(0, 1).tip("Amplitude multiplier per pass; higher is more jagged."),
        P::Int("branches", 3).hardRange(0, 256).tip("Number of side branches."),
        P::Float("branch_length", 0.4).range(0, 1).minHard(0).tip("Branch length as a fraction of the trunk length (randomised 50-100%)."),
        P::Float("branch_angle", 30).range(0, 90).tip("Angle between a branch and the trunk direction in degrees."),
        P::Int("seed", 0).range(0, 100).tip("Random seed; use $F for a new bolt every frame."),
    };
    d.cook = cookLightning;
    return d;
}
VFX_REGISTER_NODE(makeLightning);

} // namespace
} // namespace vfx

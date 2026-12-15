// geo.streamlines — polylines that follow a vector field (RK2). Spec: docs/spec/08-nodes-sim-volume.md REQ-VOL-014
#include "core/hash.h"
#include "nodes/vol/vol_common.h"

namespace vfx {
namespace {
using namespace volnode;

// Largest t in [0, 1] such that a + (b - a) t stays inside the bounds of `v` (a must be inside).
float clipToBounds(const Volume& v, Vec3 a, Vec3 b) {
    float t = 1.0f;
    for (int k = 0; k < 3; ++k) {
        const float d = b[k] - a[k];
        if (d > 0 && b[k] > v.bmax[k]) t = std::min(t, (v.bmax[k] - a[k]) / d);
        if (d < 0 && b[k] < v.bmin[k]) t = std::min(t, (v.bmin[k] - a[k]) / d);
    }
    return clampT(t, 0.0f, 1.0f);
}

void cookStreamlines(CookContext& ctx) {
    GeometryPtr seedsGeo = ctx.geo(0);
    VolumePtr field = ctx.volume(1);
    requireVector(ctx, field, "streamline field");
    auto out = std::make_shared<Geometry>();
    if (field->empty()) { ctx.setOutput(out); return; }
    const int steps = clampT(ctx.i("steps"), 1, 100000);
    const float h = ctx.f("step_size");
    if (!(h > 0) || !std::isfinite(h)) ctx.fail("step_size must be > 0");
    const uint32_t seed = (uint32_t)ctx.i("seed");

    std::vector<Vec3> seeds;
    if (seedsGeo) {
        for (size_t i = 0; i < seedsGeo->pointCount(); ++i) seeds.push_back(seedsGeo->P(i));
    } else {
        const int count = clampT(ctx.i("count"), 0, 1000000);
        const Vec3 size = field->bmax - field->bmin;
        for (int i = 0; i < count; ++i)
            seeds.push_back(field->bmin + Vec3(rand01((uint32_t)i, seed, 0), rand01((uint32_t)i, seed, 1), rand01((uint32_t)i, seed, 2)) * size);
    }

    // Integrate every line independently (arc-length parametrised: each step advances step_size metres).
    std::vector<std::vector<Vec3>> lines(seeds.size());
    auto dir = [&](Vec3 p) { return normalize(field->sampleVector(p)); };
    parallelFor(0, (int64_t)seeds.size(), 16, [&](int64_t i0, int64_t i1) {
        for (int64_t i = i0; i < i1; ++i) {
            Vec3 p = seeds[(size_t)i];
            if (!insideBounds(*field, p)) continue;
            std::vector<Vec3>& line = lines[(size_t)i];
            line.push_back(p);
            for (int s = 0; s < steps; ++s) {
                const Vec3 k1 = dir(p);
                if (length2(k1) == 0) break;
                const Vec3 k2 = dir(p + k1 * (0.5f * h)); // RK2 (midpoint)
                if (length2(k2) == 0) break;
                const Vec3 next = p + k2 * h;
                if (!insideBounds(*field, next)) { // stop exactly on the boundary
                    const float t = clipToBounds(*field, p, next);
                    if (t > 1e-3f) line.push_back(p + (next - p) * t);
                    else line.back() = p + (next - p) * t; // tiny remainder: snap the last point instead
                    break;
                }
                p = next;
                line.push_back(p);
            }
        }
    });

    Attribute& curveu = out->points.addFloat("curveu");
    Attribute& speed = out->points.addFloat("speed");
    Attribute& vel = out->points.addFloat("v", 3);
    std::vector<int> idx;
    for (const std::vector<Vec3>& line : lines) {
        if (line.size() < 2) continue;
        float total = 0;
        for (size_t k = 1; k < line.size(); ++k) total += distance(line[k - 1], line[k]);
        const int first = out->addPoints(line.size());
        idx.clear();
        float run = 0;
        for (size_t k = 0; k < line.size(); ++k) {
            if (k) run += distance(line[k - 1], line[k]);
            const size_t pi = (size_t)first + k;
            const Vec3 v = field->sampleVector(line[k]);
            out->setP(pi, line[k]);
            curveu.setFloat(pi, total > 0 ? run / total : 0.0f);
            speed.setFloat(pi, length(v));
            vel.setVec3(pi, v);
            idx.push_back((int)pi);
        }
        out->addPrim(idx, false);
    }
    ctx.setOutput(out);
}

NodeTypeDef makeStreamlines() {
    NodeTypeDef d;
    d.name = "geo.streamlines";
    d.label = "Streamlines";
    d.category = "Geometry/Volume";
    d.description =
        "Trace polylines through a vector field (RK2, fixed step length) from seed points or from random points inside the "
        "field. Lines stop at the field bounds or where the field is zero. Outputs curveu, speed and v per point. Combine "
        "with geo.sweep to build swirl / vortex ribbon and tube meshes, or preview a vector field before .fga export.";
    d.inputs = {geoIn("seeds", true), volumeIn("field")};
    d.outputs = {geoOut()};
    d.params = {
        P::Int("count", 100).range(1, 2000).hardRange(0, 1000000).tip("Number of random seeds inside the field bounds (used when seeds is not connected)."),
        P::Int("steps", 64).range(1, 1000).hardRange(1, 100000).tip("Maximum number of integration steps per line."),
        P::Float("step_size", 0.05).range(0.001, 1).minHard(0).tip("Length of one step in metres (line length = steps * step_size unless it leaves the field)."),
        P::Int("seed", 0).range(0, 1000).tip("Random seed for the automatic seed points."),
    };
    d.cook = cookStreamlines;
    return d;
}
VFX_REGISTER_NODE(makeStreamlines);

} // namespace
} // namespace vfx

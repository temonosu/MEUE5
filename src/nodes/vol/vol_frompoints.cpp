// vol.frompoints — splats points into a density or velocity volume. Spec: docs/spec/08-nodes-sim-volume.md REQ-VOL-008
#include "nodes/vol/vol_common.h"

namespace vfx {
namespace {
using namespace volnode;

void cookFromPoints(CookContext& ctx) {
    GeometryPtr geo = ctx.geo(0);
    const float padding = std::max(0.0f, ctx.f("padding"));
    const bool velocity = ctx.menuIs("mode", "velocity");
    const Attribute* attr = nullptr;
    int comps = 1;
    if (velocity) {
        attr = geo->points.find(ctx.s("attribute"));
        if (!attr || attr->type != AttribType::Float)
            ctx.fail("point attribute '" + ctx.s("attribute") + "' not found or not a float attribute (velocity mode averages a float/vector point attribute, e.g. v)");
        comps = attr->tupleSize == 1 ? 1 : 3;
    }
    const size_t n = geo->pointCount();
    if (n == 0) {
        ctx.warn("no input points: output is a single empty voxel");
        auto vol = newGrid(1, Vec3(std::max(2 * padding, 1e-3f)), Vec3(0), comps);
        ctx.setOutput(vol);
        return;
    }
    const BBox b = geo->bounds();
    auto vol = newGrid(ctx.i("resolution"), b.size() + Vec3(2 * padding), b.center(), comps);
    vol->name = velocity ? ctx.s("attribute") : "density";
    const Vec3 cs = vol->cellSize();
    const float minR = std::max(cs.x, std::max(cs.y, cs.z)); // smaller splats could fall between cell centres
    const float rscale = std::max(0.0f, ctx.f("radius_scale"));
    const Attribute* pscale = geo->points.find("pscale");
    const Attribute* alpha = geo->points.find("Alpha");
    if (pscale && pscale->type != AttribType::Float) pscale = nullptr;
    if (alpha && alpha->type != AttribType::Float) alpha = nullptr;

    // Per-point splat radius and the z-slices each point touches (built serially for determinism).
    std::vector<float> radius(n);
    std::vector<std::vector<int>> slices((size_t)vol->nz);
    for (size_t i = 0; i < n; ++i) {
        const float base = pscale ? pscale->getFloat(i) : 2.0f * minR;
        radius[i] = std::max(base * rscale, minR);
        const Vec3 P = geo->P(i);
        if (!std::isfinite(P.x) || !std::isfinite(P.y) || !std::isfinite(P.z) || !std::isfinite(radius[i])) continue;
        const float pz = P.z;
        const int z0 = clampT((int)std::floor((pz - radius[i] - vol->bmin.z) / cs.z - 0.5f), 0, vol->nz - 1);
        const int z1 = clampT((int)std::ceil((pz + radius[i] - vol->bmin.z) / cs.z - 0.5f), 0, vol->nz - 1);
        for (int z = z0; z <= z1; ++z) slices[(size_t)z].push_back((int)i);
    }
    std::vector<float> wsum(velocity ? vol->voxelCount() : 0, 0.0f);
    parallelFor(0, vol->nz, 1, [&](int64_t za, int64_t zb) {
        for (int z = (int)za; z < (int)zb; ++z)
            for (int i : slices[(size_t)z]) {
                const Vec3 p = geo->P((size_t)i);
                const float r = radius[(size_t)i];
                const float w = alpha ? alpha->getFloat((size_t)i) : 1.0f;
                const Vec3 val = attr ? attr->getVec3((size_t)i) : Vec3(0);
                const int x0 = clampT((int)std::floor((p.x - r - vol->bmin.x) / cs.x - 0.5f), 0, vol->nx - 1);
                const int x1 = clampT((int)std::ceil((p.x + r - vol->bmin.x) / cs.x - 0.5f), 0, vol->nx - 1);
                const int y0 = clampT((int)std::floor((p.y - r - vol->bmin.y) / cs.y - 0.5f), 0, vol->ny - 1);
                const int y1 = clampT((int)std::ceil((p.y + r - vol->bmin.y) / cs.y - 0.5f), 0, vol->ny - 1);
                for (int y = y0; y <= y1; ++y)
                    for (int x = x0; x <= x1; ++x) {
                        const float q = length2(vol->cellCenter(x, y, z) - p) / (r * r);
                        if (q >= 1) continue;
                        const float k = w * (1 - q) * (1 - q); // smooth compact kernel, 1 at the point
                        const size_t idx = vol->index(x, y, z);
                        if (!velocity) { vol->data[idx] += k; continue; }
                        wsum[idx / (size_t)comps] += k;
                        for (int c = 0; c < comps; ++c) vol->data[idx + (size_t)c] += k * val[c];
                    }
            }
    });
    if (velocity) // weighted average of the attribute
        for (size_t v = 0; v < wsum.size(); ++v)
            if (wsum[v] != 0)
                for (int c = 0; c < comps; ++c) vol->data[v * (size_t)comps + (size_t)c] /= wsum[v];
    ctx.setOutput(vol);
}

NodeTypeDef makeFromPoints() {
    NodeTypeDef d;
    d.name = "vol.frompoints";
    d.label = "Volume From Points";
    d.category = "Volume/Generate";
    d.description =
        "Convert points (e.g. particles from sim.particles) into a volume: density mode splats soft spheres of radius "
        "pscale * radius_scale weighted by Alpha; velocity mode stores the weighted average of a point attribute (v) as a "
        "vector field. The grid covers the point bounds plus padding. Use to bake particle motion into a Niagara vector field.";
    d.inputs = {geoIn("geometry")};
    d.outputs = {volumeOut()};
    d.params = {
        P::Int("resolution", 32).hardRange(1, kMaxRes).tip("Cells along the longest axis of the point bounds (max 256)."),
        P::Float("padding", 0.2).range(0, 2).minHard(0).tip("Extra space around the point bounds on every side (metres)."),
        P::Menu("mode", {"density", "velocity"}, 0).tip("density = sum of soft splats; velocity = weighted average of the attribute."),
        P::Float("radius_scale", 1).range(0, 10).minHard(0).tip("Splat radius = pscale * radius_scale (without pscale: two cells). Never smaller than one cell."),
        P::String("attribute", "v").tip("Point attribute averaged in velocity mode (vector -> vector volume, float -> scalar volume)."),
    };
    d.cook = cookFromPoints;
    return d;
}
VFX_REGISTER_NODE(makeFromPoints);

} // namespace
} // namespace vfx

// geo.advect — moves points along a vector field (RK2). Spec: docs/spec/08-nodes-sim-volume.md REQ-VOL-015
#include "nodes/vol/vol_common.h"

namespace vfx {
namespace {
using namespace volnode;

void cookAdvect(CookContext& ctx) {
    GeometryPtr in = ctx.geo(0);
    VolumePtr field = ctx.volume(1);
    requireVector(ctx, field, "advection field");
    const float time = ctx.f("time");
    const int substeps = clampT(ctx.i("substeps"), 1, 10000);
    if (time == 0 || field->empty() || in->pointCount() == 0 || !std::isfinite(time)) { ctx.setOutput(in); return; }
    auto g = cloneGeo(in);
    const float dt = time / (float)substeps;
    auto vel = [&](Vec3 p) { return sampleOrZero(*field, p); };
    parallelFor(0, (int64_t)g->pointCount(), 256, [&](int64_t i0, int64_t i1) {
        for (int64_t i = i0; i < i1; ++i) {
            Vec3 p = g->P((size_t)i);
            for (int s = 0; s < substeps; ++s) {
                const Vec3 k1 = vel(p);
                p += vel(p + k1 * (0.5f * dt)) * dt; // RK2 (midpoint)
            }
            g->setP((size_t)i, p);
        }
    });
    ctx.setOutput(g);
}

NodeTypeDef makeAdvect() {
    NodeTypeDef d;
    d.name = "geo.advect";
    d.label = "Advect By Volume";
    d.category = "Geometry/Volume";
    d.description =
        "Move points along a vector field for `time` seconds (RK2 with substeps); points outside the field stop. Animate "
        "time (e.g. $T) to make meshes, curves or particles drift through curl noise or a vortex, e.g. to preview how a "
        "Niagara vector field will move particles.";
    d.inputs = {geoIn("geometry"), volumeIn("field")};
    d.outputs = {geoOut()};
    d.params = {
        P::Float("time", 1).range(0, 10).tip("Advection time in seconds (expressions allowed, e.g. $T). Negative values advect backwards."),
        P::Int("substeps", 8).range(1, 64).hardRange(1, 10000).tip("Integration steps; more follows curved flow more accurately."),
    };
    d.cook = cookAdvect;
    return d;
}
VFX_REGISTER_NODE(makeAdvect);

} // namespace
} // namespace vfx

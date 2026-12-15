// vol.curlnoise — divergence-free curl-noise vector field. Spec: docs/spec/08-nodes-sim-volume.md REQ-VOL-001
#include "core/noise.h"
#include "nodes/base/noise_limits.h"
#include "nodes/vol/vol_common.h"

namespace vfx {
namespace {
using namespace volnode;

void cookCurlNoise(CookContext& ctx) {
    auto vol = newGrid(ctx, 3);
    const NoiseLattice lat = noiseLattice(*vol, ctx.f("frequency"), ctx.v3("offset"), ctx.b("tileable"));
    NoiseParams np;
    np.octaves = clampT(ctx.i("octaves"), 1, 8);
    np.seed = (uint32_t)ctx.i("seed");
    for (int a = 0; a < 3; ++a) np.period[a] = lat.period[a];
    if (!limitNoise(np, latticeExtent(*vol, lat)))
        ctx.fail("frequency or offset is too large: the noise coordinates exceed 1e9; lower frequency or offset, or move the box closer to the origin");
    const float amplitude = ctx.f("amplitude");
    // The vector potential A(q) lives in lattice space q = S p (S diagonal). Its world-space curl uses
    // dA/dp_j = s_j dA/dq_j, which keeps the field divergence-free even when tileable makes S anisotropic.
    // The result is divided by the mean scale so the magnitude does not grow with frequency.
    const Vec3 s = lat.scale;
    const float sbar = (s.x + s.y + s.z) / 3.0f;
    const float norm = sbar > 0 ? amplitude / sbar : 0.0f;
    const float e = 1e-2f; // finite-difference step in lattice units
    fillVoxels(*vol, [&](int, int, int, Vec3 p) {
        if (norm == 0) return Vec3(0);
        const Vec3 q = lat.map(p);
        Vec3 d[3]; // d[j] = dA/dq_j
        for (int j = 0; j < 3; ++j) {
            Vec3 o(0);
            o[j] = e;
            d[j] = (fractalNoise3v(np, q + o) - fractalNoise3v(np, q - o)) / (2 * e);
        }
        const Vec3 c(s.y * d[1].z - s.z * d[2].y, s.z * d[2].x - s.x * d[0].z, s.x * d[0].y - s.y * d[1].x);
        return c * norm;
    });
    ctx.setOutput(vol);
}

NodeTypeDef makeCurlNoise() {
    NodeTypeDef d;
    d.name = "vol.curlnoise";
    d.label = "Curl Noise Field";
    d.category = "Volume/Generate";
    d.description =
        "Divergence-free curl-noise vector field: swirling, incompressible motion without sinks or sources. The standard "
        "turbulence field for Niagara vector fields (.fga export) and for driving particles or advecting geometry. "
        "Enable tileable for a field that wraps seamlessly at the box faces.";
    d.outputs = {volumeOut()};
    d.params = withParams(gridParams(), {
        P::Float("frequency", 1).range(0.05, 10).minHard(0).tip("Noise features per metre (rounded to whole periods per box size when tileable)."),
        P::Float("amplitude", 1).range(0, 10).tip("Scale of the velocity vectors (m/s)."),
        P::Int("octaves", 2).hardRange(1, 8).tip("Fractal octaves; more adds finer swirls."),
        P::Vec3("offset", 0, 0, 0).range(-10, 10).tip("Shift in noise space; animate (e.g. z = $T * 0.2) to evolve the field."),
        P::Int("seed", 0).range(0, 1000).tip("Random seed; the same seed always gives the same field."),
        P::Bool("tileable", false).tip("Make the field periodic over the box so opposite faces match (looping vector fields)."),
    });
    d.cook = cookCurlNoise;
    return d;
}
VFX_REGISTER_NODE(makeCurlNoise);

} // namespace
} // namespace vfx

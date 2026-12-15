// vol.gradient — gradient of a scalar volume. Spec: docs/spec/08-nodes-sim-volume.md REQ-VOL-012
#include "nodes/vol/vol_common.h"

namespace vfx {
namespace {
using namespace volnode;

void cookGradient(CookContext& ctx) {
    VolumePtr in = ctx.volume(0);
    requireScalar(ctx, in, "vol.gradient input");
    auto out = gridLike(*in, 3);
    const bool norm = ctx.b("normalize");
    fillVoxels(*out, [&](int x, int y, int z, Vec3) {
        const Vec3 g(derivative(*in, x, y, z, 0).x, derivative(*in, x, y, z, 1).x, derivative(*in, x, y, z, 2).x);
        return norm ? normalize(g) : g;
    });
    ctx.setOutput(out);
}

NodeTypeDef makeGradient() {
    NodeTypeDef d;
    d.name = "vol.gradient";
    d.label = "Volume Gradient";
    d.category = "Volume/Operate";
    d.description =
        "Gradient of a scalar volume (central differences, one-sided at the borders): a vector field pointing towards "
        "increasing density. Use to make particles flow up or down a density/SDF slope, or to build attraction fields for "
        "Niagara (.fga).";
    d.inputs = {volumeIn()};
    d.outputs = {volumeOut()};
    d.params = {
        P::Bool("normalize", false).tip("Output unit-length directions instead of the raw gradient."),
    };
    d.cook = cookGradient;
    return d;
}
VFX_REGISTER_NODE(makeGradient);

} // namespace
} // namespace vfx

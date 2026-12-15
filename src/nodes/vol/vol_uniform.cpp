// vol.uniform — constant scalar or vector volume. Spec: docs/spec/08-nodes-sim-volume.md REQ-VOL-004
#include "nodes/vol/vol_common.h"

namespace vfx {
namespace {
using namespace volnode;

void cookUniform(CookContext& ctx) {
    const bool vec = ctx.menuIs("type", "vector");
    auto vol = newGrid(ctx, vec ? 3 : 1);
    const Vec3 value = ctx.v3("value");
    fillVoxels(*vol, [&](int, int, int, Vec3) { return value; });
    ctx.setOutput(vol);
}

NodeTypeDef makeUniform() {
    NodeTypeDef d;
    d.name = "vol.uniform";
    d.label = "Uniform Volume";
    d.category = "Volume/Generate";
    d.description =
        "Volume filled with one constant value: a constant wind or gravity vector field for Niagara (.fga), or a constant "
        "density to combine with other volumes (vol.combine) as a base layer or mask.";
    d.outputs = {volumeOut()};
    d.params = withParams(gridParams(), {
        P::Menu("type", {"scalar", "vector"}, 1).tip("scalar = density volume (uses value.x), vector = velocity field."),
        P::Vec3("value", 0, 1, 0).range(-10, 10).tip("Value of every voxel (scalar volumes use x)."),
    });
    d.cook = cookUniform;
    return d;
}
VFX_REGISTER_NODE(makeUniform);

} // namespace
} // namespace vfx

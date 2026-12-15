// vol.wrangle — runs a VEXpr snippet per voxel. Spec: docs/spec/08-nodes-sim-volume.md REQ-VOL-007
#include "core/wrangle.h"
#include "nodes/vol/vol_common.h"

namespace vfx {
namespace {
using namespace volnode;

void cookVolWrangle(CookContext& ctx) {
    VolumePtr in = ctx.volume(0);
    std::shared_ptr<Volume> vol = in ? cloneVolume(in) : newGrid(ctx, ctx.menuIs("type", "vector") ? 3 : 1);
    runVolumeWrangle(ctx, *vol, ctx.s("code"));
    ctx.setOutput(vol);
}

NodeTypeDef makeVolWrangle() {
    NodeTypeDef d;
    d.name = "vol.wrangle";
    d.label = "Volume Wrangle";
    d.category = "Volume/Generate";
    d.description =
        "Run a VEX-like snippet once per voxel to build or edit any field by formula. @P is the voxel centre, @ix/@iy/@iz the "
        "voxel indices; write @density (scalar) or @v (vector). Without an input a new grid of the chosen type is created; "
        "with an input its grid and type are kept. ch(\"a\") / chramp(\"ramp\", t) read the parameters below.";
    d.inputs = {volumeIn("volume", true)};
    d.outputs = {volumeOut()};
    d.params = withParams(gridParams(), {
        P::Menu("type", {"scalar", "vector"}, 0).tip("Type of the new volume when there is no input: scalar (@density) or vector (@v)."),
        P::Code("code", "@density = 1 - length(@P);").tip("Snippet run per voxel. Scalar volumes: @density; vector volumes: @v. $F / $T make it animated."),
        P::Float("a", 0).range(-1, 1).tip("Free parameter, read with ch(\"a\")."),
        P::Float("b", 0).range(-1, 1).tip("Free parameter, read with ch(\"b\")."),
        P::Float("c", 0).range(-1, 1).tip("Free parameter, read with ch(\"c\")."),
        P::Float("d", 0).range(-1, 1).tip("Free parameter, read with ch(\"d\")."),
        P::Vec3("va", 0, 0, 0).range(-1, 1).tip("Free vector parameter, read with ch(\"va\")."),
        P::Ramp("ramp").tip("Free ramp, read with chramp(\"ramp\", t)."),
    });
    d.cook = cookVolWrangle;
    return d;
}
VFX_REGISTER_NODE(makeVolWrangle);

} // namespace
} // namespace vfx

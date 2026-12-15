// vol.resample — changes the resolution and/or bounds of a volume. Spec: docs/spec/08-nodes-sim-volume.md REQ-VOL-011
#include "nodes/vol/vol_common.h"

namespace vfx {
namespace {
using namespace volnode;

void cookResample(CookContext& ctx) {
    VolumePtr in = ctx.volume(0);
    if (in->empty()) { ctx.setOutput(in); return; }
    float scale = std::abs(ctx.f("scale_bounds"));
    if (!(scale > 1e-4f)) scale = 1e-4f;
    const Vec3 center = (in->bmin + in->bmax) * 0.5f;
    auto out = newGrid(ctx.i("resolution"), (in->bmax - in->bmin) * scale, center, in->components);
    out->name = in->name;
    fillVoxels(*out, [&](int, int, int, Vec3 p) { return sampleOrZero(*in, p); });
    ctx.setOutput(out);
}

NodeTypeDef makeResample() {
    NodeTypeDef d;
    d.name = "vol.resample";
    d.label = "Resample Volume";
    d.category = "Volume/Operate";
    d.description =
        "Resample a volume to a new resolution (trilinear) and optionally grow or shrink its bounds around the centre. "
        "Use to fit a vector field to the size budget of a Niagara .fga or a volume texture atlas; regions outside the "
        "original bounds become zero.";
    d.inputs = {volumeIn()};
    d.outputs = {volumeOut()};
    d.params = {
        P::Int("resolution", 32).hardRange(1, kMaxRes).tip("Cells along the longest axis of the new grid (max 256); other axes keep the aspect ratio."),
        P::Float("scale_bounds", 1).range(0.1, 4).minHard(0).tip("Scale of the bounds around their centre (1 = same box)."),
    };
    d.cook = cookResample;
    return d;
}
VFX_REGISTER_NODE(makeResample);

} // namespace
} // namespace vfx

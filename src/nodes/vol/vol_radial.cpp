// vol.radial — radial (explode / attract) vector field. Spec: docs/spec/08-nodes-sim-volume.md REQ-VOL-003
#include "nodes/vol/vol_common.h"

namespace vfx {
namespace {
using namespace volnode;

void cookRadial(CookContext& ctx) {
    auto vol = newGrid(ctx, 3);
    const Vec3 origin = ctx.v3("origin");
    const float strength = ctx.f("strength");
    const float falloff = clampT(ctx.f("falloff"), -8.0f, 8.0f);
    const Vec3 cs = vol->cellSize();
    const float minDist = 0.5f * std::min(cs.x, std::min(cs.y, cs.z)); // avoids the singularity at the origin
    fillVoxels(*vol, [&](int, int, int, Vec3 p) {
        const Vec3 d = p - origin;
        const float r = length(d);
        if (r < 1e-7f) return Vec3(0);
        return d / r * (strength / std::pow(std::max(r, minDist), falloff));
    });
    ctx.setOutput(vol);
}

NodeTypeDef makeRadial() {
    NodeTypeDef d;
    d.name = "vol.radial";
    d.label = "Radial Field";
    d.category = "Volume/Generate";
    d.description =
        "Radial vector field pointing away from (strength > 0) or towards (strength < 0) an origin. Use for explosions, "
        "shockwaves, implosions and attractors in Niagara vector fields (.fga) or for advecting particles.";
    d.outputs = {volumeOut()};
    d.params = withParams(gridParams(), {
        P::Vec3("origin", 0, 0, 0).range(-10, 10).tip("Centre of the radial field in world space."),
        P::Float("strength", 1).range(-10, 10).tip("Speed at 1 m from the origin. Positive = outwards (explode), negative = inwards (attract)."),
        P::Float("falloff", 0).range(0, 3).hardRange(-8, 8).tip("Power of distance: speed = strength / distance^falloff. 0 = constant speed, 2 = inverse square."),
    });
    d.cook = cookRadial;
    return d;
}
VFX_REGISTER_NODE(makeRadial);

} // namespace
} // namespace vfx

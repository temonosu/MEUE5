// vol.vortex — tornado-like vortex vector field. Spec: docs/spec/08-nodes-sim-volume.md REQ-VOL-002
#include "nodes/vol/vol_common.h"

namespace vfx {
namespace {
using namespace volnode;

void cookVortex(CookContext& ctx) {
    auto vol = newGrid(ctx, 3);
    Vec3 axis(0);
    axis[clampT(ctx.menu("axis"), 0, 2)] = 1.0f;
    const Vec3 center = ctx.v3("center");
    const float strength = ctx.f("strength"), pull = ctx.f("pull"), lift = ctx.f("lift");
    const float radius = std::max(std::abs(ctx.f("radius")), 1e-4f);
    const float falloff = clampT(ctx.f("falloff"), 0.0f, 16.0f);
    fillVoxels(*vol, [&](int, int, int, Vec3 p) {
        const Vec3 rel = p - center;
        const Vec3 d = rel - axis * dot(rel, axis); // radial vector from the axis
        const float r = length(d);
        // Outside the core everything decays as (radius / r)^falloff; inside, the tangential and
        // pull speeds grow linearly from the axis (Rankine vortex: solid-body core, no singularity).
        const float decay = r > radius ? std::pow(radius / r, falloff) : 1.0f;
        const float core = r > radius ? decay : r / radius;
        Vec3 v = axis * (lift * decay);
        if (r > 1e-7f) {
            const Vec3 radial = d / r;
            v += cross(axis, radial) * (strength * core); // counter-clockwise seen from +axis
            v -= radial * (pull * core);
        }
        return v;
    });
    ctx.setOutput(vol);
}

NodeTypeDef makeVortex() {
    NodeTypeDef d;
    d.name = "vol.vortex";
    d.label = "Vortex Field";
    d.category = "Volume/Generate";
    d.description =
        "Vortex (tornado) vector field around an axis through center: tangential swirl, pull towards the axis and lift along "
        "it. Use for tornadoes, whirlpools, magic swirls and portal effects, or export as a Niagara vector field (.fga).";
    d.outputs = {volumeOut()};
    d.params = withParams(gridParams(), {
        P::Menu("axis", {"x", "y", "z"}, 1).tip("Vortex axis (passes through center)."),
        P::Float("strength", 1).range(-10, 10).tip("Tangential speed at radius (m/s). Positive = counter-clockwise seen from the +axis end."),
        P::Float("pull", 0).range(-10, 10).tip("Speed towards the axis (negative pushes outwards)."),
        P::Float("lift", 0).range(-10, 10).tip("Speed along the axis (positive = +axis direction)."),
        P::Float("radius", 1).range(0.01, 10).minHard(0).tip("Core radius: speeds peak here and decay beyond it."),
        P::Float("falloff", 1).range(0, 4).hardRange(0, 16).tip("Decay exponent outside the core: speed * (radius / r)^falloff. 0 = no decay, 1 = classic Rankine vortex."),
    });
    d.cook = cookVortex;
    return d;
}
VFX_REGISTER_NODE(makeVortex);

} // namespace
} // namespace vfx

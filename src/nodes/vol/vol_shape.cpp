// vol.shape — SDF-based density primitive. Spec: docs/spec/08-nodes-sim-volume.md REQ-VOL-005
#include "nodes/vol/vol_common.h"

namespace vfx {
namespace {
using namespace volnode;

void cookShape(CookContext& ctx) {
    auto vol = newGrid(ctx, 1);
    const int shape = ctx.menu("shape");
    const Vec3 center = ctx.v3("center");
    const float r = std::abs(ctx.f("radius"));
    const float tube = std::abs(ctx.f("tube_radius"));
    const float soft = std::abs(ctx.f("softness"));
    const float density = ctx.f("density");
    auto sdf = [&](Vec3 p) -> float {
        switch (shape) {
            case 1: { // box with half-extent r
                const Vec3 q(std::abs(p.x) - r, std::abs(p.y) - r, std::abs(p.z) - r);
                return length(vmax(q, Vec3(0))) + std::min(std::max(q.x, std::max(q.y, q.z)), 0.0f);
            }
            case 2: { // Y-axis cylinder, radius r, half-height r
                const float dx = std::sqrt(p.x * p.x + p.z * p.z) - r, dy = std::abs(p.y) - r;
                return std::min(std::max(dx, dy), 0.0f) + length(Vec2(std::max(dx, 0.0f), std::max(dy, 0.0f)));
            }
            case 3: { // torus in the XZ plane, major radius r, minor radius tube_radius
                const float q = std::sqrt(p.x * p.x + p.z * p.z) - r;
                return std::sqrt(q * q + p.y * p.y) - tube;
            }
            default: return length(p) - r;
        }
    };
    // Density falls from full to zero across a band of width `softness` centred on the surface, so the
    // integrated volume matches the hard shape.
    fillVoxels(*vol, [&](int, int, int, Vec3 p) {
        return Vec3(density * (1.0f - smoothstep(-0.5f * soft, 0.5f * soft, sdf(p - center))));
    });
    ctx.setOutput(vol);
}

NodeTypeDef makeShape() {
    NodeTypeDef d;
    d.name = "vol.shape";
    d.label = "Shape Volume";
    d.category = "Volume/Generate";
    d.description =
        "Soft-edged density shape (sphere, box, cylinder, torus) built from a signed distance field. Use as a smoke source, "
        "as a mask for noise (vol.noise mode=multiply/erode) or to build cloud and explosion density for volume textures.";
    d.outputs = {volumeOut()};
    d.params = withParams(gridParams(), {
        P::Menu("shape", {"sphere", "box", "cylinder", "torus"}, 0).tip("sphere; box (half-size = radius); cylinder along Y (radius and half-height = radius); torus in the XZ plane."),
        P::Float("radius", 0.8).range(0, 5).minHard(0).tip("Radius / half-size of the shape in metres (torus: ring radius)."),
        P::Float("softness", 0.2).range(0, 1).minHard(0).tip("Width of the soft edge band around the surface (metres). 0 = hard edge."),
        P::Float("density", 1).range(0, 10).tip("Density inside the shape."),
        P::Float("tube_radius", 0.2).range(0, 2).minHard(0).tip("Torus only: radius of the tube (metres)."),
    });
    d.cook = cookShape;
    return d;
}
VFX_REGISTER_NODE(makeShape);

} // namespace
} // namespace vfx

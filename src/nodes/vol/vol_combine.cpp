// vol.combine — combines two volumes on the grid of the first. Spec: docs/spec/08-nodes-sim-volume.md REQ-VOL-009
#include "nodes/vol/vol_common.h"

namespace vfx {
namespace {
using namespace volnode;

void cookCombine(CookContext& ctx) {
    VolumePtr a = ctx.volume(0), b = ctx.volume(1);
    const int comps = std::max(a->components, b->components); // a scalar is broadcast to all components
    auto out = gridLike(*a, comps);
    out->name = a->name;
    const int op = ctx.menu("operation");
    const float w = ctx.f("weight");
    const bool sameGrid = a->nx == b->nx && a->ny == b->ny && a->nz == b->nz && a->bmin.x == b->bmin.x && a->bmin.y == b->bmin.y &&
                          a->bmin.z == b->bmin.z && a->bmax.x == b->bmax.x && a->bmax.y == b->bmax.y && a->bmax.z == b->bmax.z;
    fillVoxels(*out, [&](int x, int y, int z, Vec3 p) {
        const Vec3 va = a->vector(x, y, z); // Volume::vector broadcasts scalars
        // b is resampled trilinearly onto a's grid; outside b's bounds it contributes zero.
        const Vec3 vb = b->empty() ? Vec3(0) : sameGrid ? b->vector(x, y, z) : sampleOrZero(*b, p);
        const Vec3 bw = vb * w;
        switch (op) {
            case 1: return va - bw;
            case 2: return va * bw; // component-wise for vector * vector
            case 3: return vmax(va, bw);
            case 4: return vmin(va, bw);
            case 5: return lerp(va, vb, w);
            default: return va + bw;
        }
    });
    ctx.setOutput(out);
}

NodeTypeDef makeCombine() {
    NodeTypeDef d;
    d.name = "vol.combine";
    d.label = "Combine Volumes";
    d.category = "Volume/Operate";
    d.description =
        "Combine volume b into volume a (add, subtract, multiply, max, min, blend). b is resampled trilinearly onto a's grid "
        "(zero outside b's bounds); a scalar combined with a vector is broadcast to all components. Use to layer vector "
        "fields (curl noise + vortex) before a Niagara .fga export, or to mask density with a shape.";
    d.inputs = {volumeIn("a"), volumeIn("b")};
    d.outputs = {volumeOut()};
    d.params = {
        P::Menu("operation", {"add", "subtract", "multiply", "max", "min", "blend"}, 0)
            .tip("add: a + w*b; subtract: a - w*b; multiply: a * w*b (component-wise); max/min: of a and w*b; blend: lerp(a, b, w)."),
        P::Float("weight", 1).range(0, 2).tip("Multiplier for b, or the blend factor (0 = a, 1 = b) for blend."),
    };
    d.cook = cookCombine;
    return d;
}
VFX_REGISTER_NODE(makeCombine);

} // namespace
} // namespace vfx

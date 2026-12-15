// vol.math — per-voxel unary operations. Spec: docs/spec/08-nodes-sim-volume.md REQ-VOL-010
#include "nodes/vol/vol_common.h"

namespace vfx {
namespace {
using namespace volnode;

enum Op { Multiply, Add, Clamp, Abs, Power, Fit, Normalize, Length, RampOp, Invert };

void cookVolMath(CookContext& ctx) {
    VolumePtr in = ctx.volume(0);
    const int op = ctx.menu("operation");
    if (op == Normalize) requireVector(ctx, in, "operation 'normalize' input");
    const bool vec = in->components == 3;
    auto out = gridLike(*in, op == Length ? 1 : in->components);
    out->name = in->name;
    const float value = ctx.f("value"), lo = ctx.f("min"), hi = ctx.f("max");
    const Ramp& ramp = ctx.ramp("ramp");
    auto unary = [&](float x) -> float {
        switch (op) {
            case Multiply: return x * value;
            case Add: return x + value;
            case Clamp: return clampT(x, std::min(lo, hi), std::max(lo, hi));
            case Abs: return std::abs(x);
            case Power: return x < 0 ? -std::pow(-x, value) : std::pow(x, value); // sign-preserving
            case Fit: return fit(x, lo, hi, 0.0f, 1.0f);
            case Invert: return 1.0f - x;
            default: return x;
        }
    };
    fillVoxels(*out, [&](int x, int y, int z, Vec3) -> Vec3 {
        const Vec3 v = in->vector(x, y, z);
        switch (op) {
            case Normalize: return normalize(v);
            case Length: return Vec3(vec ? length(v) : std::abs(v.x));
            case Invert: return vec ? -v : Vec3(1.0f - v.x);
            case RampOp: {
                if (!vec) return Vec3(ramp.evalFloat(v.x));
                const float l = length(v); // vectors: the ramp remaps the speed, direction is kept
                return l > 1e-20f ? v * (ramp.evalFloat(l) / l) : Vec3(0);
            }
            default: return Vec3(unary(v.x), unary(v.y), unary(v.z));
        }
    });
    ctx.setOutput(out);
}

NodeTypeDef makeVolMath() {
    NodeTypeDef d;
    d.name = "vol.math";
    d.label = "Volume Math";
    d.category = "Volume/Operate";
    d.description =
        "Per-voxel math on a scalar or vector volume: scale, offset, clamp, power, fit, ramp remap, invert; normalize turns "
        "a velocity field into unit directions and length converts it to a scalar speed volume. Use to tune vector field "
        "strength before .fga export or to shape density falloff.";
    d.inputs = {volumeIn()};
    d.outputs = {volumeOut()};
    d.params = {
        P::Menu("operation", {"multiply", "add", "clamp", "abs", "power", "fit", "normalize", "length", "ramp", "invert"}, 0)
            .tip("multiply/add: by value; clamp: to [min, max]; abs; power: x^value (sign kept); fit: [min, max] -> [0, 1]; "
                 "normalize: unit vectors (vector only); length: vector -> scalar magnitude; ramp: remap values (vectors: remap speed); "
                 "invert: 1 - x for scalars, -v for vectors. Vector volumes apply component-wise unless noted."),
        P::Float("value", 1).range(-10, 10).tip("Operand for multiply, add and power."),
        P::Float("min", 0).range(-10, 10).tip("Lower bound for clamp and fit."),
        P::Float("max", 1).range(-10, 10).tip("Upper bound for clamp and fit."),
        P::Ramp("ramp").tip("Remap curve for operation=ramp (input value or speed on the horizontal axis)."),
    };
    d.cook = cookVolMath;
    return d;
}
VFX_REGISTER_NODE(makeVolMath);

} // namespace
} // namespace vfx

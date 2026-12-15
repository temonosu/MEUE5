// img.math — per-channel arithmetic with a second image or a constant. Spec: docs/spec/07-nodes-image.md (REQ-IMG-020)
#include "nodes/img/img_util.h"

namespace vfx {
namespace {

const std::vector<std::string> kOps = {"add", "subtract", "multiply", "divide", "power", "min", "max", "abs", "sqrt",
                                       "floor", "fract", "mod", "step", "smoothstep", "one_minus", "average"};
enum Op { Add, Sub, Mul, Div, Pow, Min, Max, Abs, Sqrt, Floor, Fract, Mod, Step, Smooth, OneMinus, Average };

float apply(int op, float a, float b, float v2) {
    switch (op) {
        case Add: return a + b;
        case Sub: return a - b;
        case Mul: return a * b;
        case Div: return b != 0.0f ? a / b : 0.0f;
        case Pow: return std::pow(a, b); // NaN for negative bases with fractional exponents -> 0 below
        case Min: return std::min(a, b);
        case Max: return std::max(a, b);
        case Abs: return std::abs(a);
        case Sqrt: return std::sqrt(std::max(a, 0.0f));
        case Floor: return std::floor(a);
        case Fract: return fract(a);
        case Mod: return b != 0.0f ? a - b * std::floor(a / b) : 0.0f;
        case Step: return a >= b ? 1.0f : 0.0f;
        case Smooth: return smoothstep(b, v2, a);
        case OneMinus: return 1.0f - a;
        default: return 0.5f * (a + b);
    }
}

void cookMath(CookContext& ctx) {
    ImagePtr a = ctx.image(0);
    const ImagePtr b = matchSize(ctx.image(1), a->width, a->height);
    const int op = ctx.menu("operation");
    const float value = ctx.f("value"), value2 = ctx.f("value2");
    const imgutil::ChannelMask mask = imgutil::channelMask(ctx.s("channels"));
    auto out = imgutil::mapPixels(*a, [&](Vec4 ca, int x, int y) {
        const Vec4 cb = b ? b->at(x, y) : Vec4(value);
        for (int k = 0; k < 4; ++k)
            if (mask[k]) ca[k] = imgutil::finiteOr0(apply(op, ca[k], cb[k], value2));
        return ca;
    });
    ctx.setOutput(out);
}

NodeTypeDef makeMath() {
    NodeTypeDef d;
    d.name = "img.math";
    d.label = "Math";
    d.category = "Image/Color";
    d.description =
        "Per-channel arithmetic: a op b when b is connected, otherwise a op value (division by 0 gives 0). Use it to "
        "combine masks, scale intensities, or build step/smoothstep thresholds without writing a wrangle.";
    d.inputs = {imageIn("a"), imageIn("b", true)};
    d.outputs = {imageOut()};
    d.params = {
        P::Menu("operation", kOps, 2)
            .tip("Operation. Unary ops (abs, sqrt, floor, fract, one_minus) ignore b/value. step: a >= b ? 1 : 0. "
                 "smoothstep: smoothstep(b, value2, a)."),
        P::Float("value", 1).range(-2, 2).tip("Second operand when input b is not connected (smoothstep: lower edge)."),
        P::Float("value2", 1).range(-2, 2).tip("Upper edge for smoothstep."),
        imgutil::channelsParam(0),
    };
    d.cook = cookMath;
    return d;
}
VFX_REGISTER_NODE(makeMath);

} // namespace
} // namespace vfx

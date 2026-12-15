// img.threshold / img.histogramscan — value-to-mask operations. Spec: docs/spec/07-nodes-image.md (REQ-IMG-021, 022)
#include "nodes/img/img_util.h"

namespace vfx {
namespace {

NodeTypeDef makeThreshold() {
    NodeTypeDef d;
    d.name = "img.threshold";
    d.label = "Threshold";
    d.category = "Image/Color";
    d.description =
        "Turns a greyscale value into a (soft) 0/1 mask: smoothstep(threshold - softness/2, threshold + softness/2, x). "
        "Animate the threshold over a noise or threshold map to preview dissolve / erosion effects.";
    d.inputs = {imageIn()};
    d.outputs = {imageOut()};
    d.params = {
        P::Float("threshold", 0.5).range(0, 1).tip("Values above become 1, below 0."),
        P::Float("softness", 0).range(0, 1).minHard(0).tip("Width of the smooth transition around the threshold."),
        P::Menu("source", imgutil::sourceItems(), 0).tip("Which value of the input is compared."),
        P::Bool("invert", false).tip("Output 1 below the threshold instead."),
    };
    d.cook = [](CookContext& ctx) {
        const float t = ctx.f("threshold"), h = 0.5f * std::max(0.0f, ctx.f("softness"));
        const int source = ctx.menu("source");
        const bool inv = ctx.b("invert");
        ctx.setOutput(imgutil::mapPixels(*ctx.image(0), [&](Vec4 c, int, int) {
            float m = smoothstep(t - h, t + h, imgutil::sourceValue(c, source));
            if (inv) m = 1.0f - m;
            return Vec4(m, m, m, 1.0f);
        }));
    };
    return d;
}
VFX_REGISTER_NODE(makeThreshold);

NodeTypeDef makeHistogramScan() {
    NodeTypeDef d;
    d.name = "img.histogramscan";
    d.label = "Histogram Scan";
    d.category = "Image/Color";
    d.description =
        "Substance-style histogram scan: position sweeps a threshold through the value range (0 = all black, 1 = all "
        "white) and contrast sets how sharp the transition is. Use it to grow/shrink masks from height or noise maps.";
    d.inputs = {imageIn()};
    d.outputs = {imageOut()};
    d.params = {
        P::Float("position", 0.5).hardRange(0, 1).tip("Brightness sweep: 0 = black everywhere, 1 = white everywhere (for 0-1 input)."),
        P::Float("contrast", 0.8).hardRange(0, 1).tip("Transition sharpness: 1 = hard threshold, 0 = linear ramp over the full range."),
    };
    d.cook = [](CookContext& ctx) {
        const float pos = std::clamp(ctx.f("position"), 0.0f, 1.0f);
        const float width = std::max(1.0f - std::clamp(ctx.f("contrast"), 0.0f, 1.0f), 1e-4f);
        const float lo = 1.0f - pos * (1.0f + width); // window [lo, lo + width] slides from [1, 1+w] to [-w, 0]
        ctx.setOutput(imgutil::mapPixels(*ctx.image(0), [&](Vec4 c, int, int) {
            for (int k = 0; k < 3; ++k) c[k] = saturate((c[k] - lo) / width);
            return c;
        }));
    };
    return d;
}
VFX_REGISTER_NODE(makeHistogramScan);

} // namespace
} // namespace vfx

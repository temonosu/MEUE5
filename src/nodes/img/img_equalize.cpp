// img.equalize — histogram equalisation. Spec: docs/spec/07-nodes-image.md (REQ-IMG-062)
#include "nodes/img/img_util.h"

#include <algorithm>
#include <limits>
#include <vector>

namespace vfx {
namespace {

constexpr int kBins = 4096;

// Replaces the given channels of `out` by their rank in the distribution of `in` over those channels
// (fraction of samples <= the value), blended with the original by `amount`.
void equalise(const Image& in, Image& out, const std::vector<int>& channels, float amount) {
    const size_t n = in.pixelCount();
    float lo = std::numeric_limits<float>::max(), hi = std::numeric_limits<float>::lowest();
    for (size_t k = 0; k < n; ++k)
        for (int c : channels) {
            const float v = imgutil::finiteOr0(in.data[k * 4 + (size_t)c]);
            lo = std::min(lo, v);
            hi = std::max(hi, v);
        }
    if (!(hi > lo)) return; // a constant image has nothing to spread
    const float scale = (float)kBins / (hi - lo);
    std::vector<double> cdf((size_t)kBins + 1, 0.0);
    for (size_t k = 0; k < n; ++k)
        for (int c : channels) {
            const float v = imgutil::finiteOr0(in.data[k * 4 + (size_t)c]);
            cdf[(size_t)std::min(kBins - 1, (int)((v - lo) * scale)) + 1] += 1.0;
        }
    for (int b = 0; b < kBins; ++b) cdf[(size_t)b + 1] += cdf[(size_t)b];
    const double total = cdf[(size_t)kBins];
    for (size_t k = 0; k < n; ++k)
        for (int c : channels) {
            const float v = imgutil::finiteOr0(in.data[k * 4 + (size_t)c]);
            const float t = (v - lo) * scale;
            const int b = std::clamp((int)t, 0, kBins - 1);
            const float f = saturate(t - (float)b);
            // linear inside the bin: continuous and monotone in v
            const float rank = (float)((cdf[(size_t)b] + (double)f * (cdf[(size_t)b + 1] - cdf[(size_t)b])) / total);
            out.data[k * 4 + (size_t)c] = v + (rank - v) * amount;
        }
}

void cookEqualize(CookContext& ctx) {
    ImagePtr in = ctx.image(0);
    const imgutil::ChannelMask mask = imgutil::channelMask(ctx.s("channels"));
    const float amount = saturate(ctx.f("amount"));
    auto out = std::make_shared<Image>(*in);
    if (in->pixelCount() > 0 && amount > 0) {
        std::vector<int> selected;
        for (int c = 0; c < 4; ++c)
            if (mask[(size_t)c]) selected.push_back(c);
        if (ctx.b("linked")) equalise(*in, *out, selected, amount);
        else
            for (int c : selected) equalise(*in, *out, {c}, amount);
    }
    ctx.setOutput(out);
}

NodeTypeDef makeEqualize() {
    NodeTypeDef d;
    d.name = "img.equalize";
    d.label = "Equalize";
    d.category = "Image/Color";
    d.description =
        "Histogram equalisation: remaps the values so that they are spread evenly over 0-1 (every value range then covers the "
        "same share of the pixels, the order of the values is kept). Turns any noise into a dissolve / erosion threshold map that "
        "burns away at a constant rate (opacity = step(threshold, map) reveals exactly `threshold` of the area), and gives a mask "
        "the full contrast range whatever its source.";
    d.inputs = {imageIn()};
    d.outputs = {imageOut()};
    d.params = {
        imgutil::channelsParam(0),
        P::Bool("linked", true).tip("On: one curve from all selected channels together (colours keep their hue balance). Off: every channel is equalised on its own."),
        P::Float("amount", 1).hardRange(0, 1).tip("Blend between the input (0) and the fully equalised result (1)."),
    };
    d.cook = cookEqualize;
    return d;
}
VFX_REGISTER_NODE(makeEqualize);

} // namespace
} // namespace vfx

// img.accumulate — aggregates a frame range into one image (max/add/average/threshold time).
// Spec: docs/spec/07-nodes-image.md §B2 (REQ-IMG-058)
#include "nodes/imgfx/imgfx_common.h"

namespace vfx {
namespace {

void cookAccumulate(CookContext& ctx) {
    const int s = (int)std::lround(clampT(ctx.params().d("start_frame"), -1e6, 1e6));
    const int e = std::max(s, (int)std::lround(clampT(ctx.params().d("end_frame"), -1e6, 1e6)));
    if (e - s > 100000) ctx.fail("frame range too long (max 100000 frames)");
    const std::string mode = ctx.s("mode");
    const float threshold = ctx.f("threshold");
    ImagePtr first = ctx.imageAt(0, s);
    const int W = first->width, H = first->height;
    const size_t N = (size_t)W * H;
    std::vector<float> acc(N * 4, mode == "max" ? -1e30f : 0.0f);
    std::vector<float> hit(N, -1.0f); // threshold_time: first frame index above threshold
    for (int f = s; f <= e; ++f) {
        if (ctx.cancelled()) ctx.fail("cancelled");
        ImagePtr img = f == s ? first : matchSize(ctx.imageAt(0, f), W, H);
        const float* p = img->data.data();
        if (mode == "threshold_time") {
            for (size_t i = 0; i < N; ++i)
                if (hit[i] < 0 && 0.2126f * p[i * 4] + 0.7152f * p[i * 4 + 1] + 0.0722f * p[i * 4 + 2] > threshold) hit[i] = (float)(f - s);
        } else if (mode == "max") {
            for (size_t i = 0; i < N * 4; ++i) acc[i] = std::max(acc[i], p[i]);
        } else {
            for (size_t i = 0; i < N * 4; ++i) acc[i] += p[i];
        }
    }
    auto out = std::make_shared<Image>(W, H);
    const float span = (float)std::max(1, e - s);
    for (size_t i = 0; i < N; ++i) {
        if (mode == "threshold_time") {
            const float t = hit[i] < 0 ? 1.0f : hit[i] / span;
            for (int c = 0; c < 3; ++c) out->data[i * 4 + c] = t;
            out->data[i * 4 + 3] = 1.0f;
        } else {
            for (int c = 0; c < 4; ++c) out->data[i * 4 + c] = mode == "average" ? acc[i * 4 + c] / (float)(e - s + 1) : acc[i * 4 + c];
        }
    }
    if (ctx.b("invert"))
        for (size_t i = 0; i < N; ++i)
            for (int c = 0; c < 3; ++c) out->data[i * 4 + c] = 1.0f - out->data[i * 4 + c];
    ctx.setOutput(out);
}

NodeTypeDef makeAccumulate() {
    NodeTypeDef d;
    d.name = "img.accumulate";
    d.label = "Accumulate Frames";
    d.category = "Image/Time";
    d.description = "Bakes a frame range of an animated input into one image. threshold_time outputs when each pixel first exceeds the threshold: a dissolve/erosion threshold map for UE materials.";
    d.inputs = {imageIn("image")};
    d.outputs = {imageOut()};
    d.params = {
        P::Menu("mode", {"max", "add", "average", "threshold_time"}, 3)
            .tip("max/add/average: per channel over all frames; threshold_time: normalised time (0-1, 1 = never) when the luminance first exceeds threshold."),
        P::Float("start_frame", 0).range(0, 240).expr("$FSTART").tip("First frame (rounded). Default: project start."),
        P::Float("end_frame", 63).range(0, 240).expr("$FEND").tip("Last frame, inclusive (rounded). Default: project end."),
        P::Float("threshold", 0.5).range(0, 1).tip("Luminance level for threshold_time."),
        P::Bool("invert", false).tip("Output 1 - result on RGB (e.g. last-reached pixels bright)."),
    };
    d.time = TimeBehavior::Independent;
    d.cook = cookAccumulate;
    return d;
}
VFX_REGISTER_NODE(makeAccumulate);

} // namespace
} // namespace vfx

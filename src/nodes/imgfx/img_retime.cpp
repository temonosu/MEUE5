// img.retime — retimes an animation (slow motion / speed-up) with optical-flow frame interpolation, plus optional
// temporal smoothing. Spec: docs/spec/07-nodes-image.md REQ-IMG-074; design: docs/spec/21-quality.md §6.
#include "nodes/imgfx/imgfx_common.h"

#include <cmath>

namespace vfx {
namespace {

// Image between source frames a = floor(s) and a + 1 at fraction t.
Image interpolate(CookContext& ctx, double s, int mode, const imgfx::FlowSettings& fs, int W, int H) {
    const double a = std::floor(s);
    const float t = (float)(s - a);
    auto fetch = [&](double f) {
        ImagePtr img = ctx.imageAt(0, f);
        if (!img || img->empty()) ctx.fail("input image is empty at frame " + std::to_string(f));
        return matchSize(img, W, H);
    };
    ImagePtr A = fetch(a);
    if (mode == 0 || t < 1e-4f) return t < 0.5f || mode != 0 ? *A : *fetch(a + 1);
    ImagePtr B = fetch(a + 1);
    Image out(W, H);
    if (mode == 1) {
        for (size_t i = 0; i < out.data.size(); ++i) out.data[i] = lerp(A->data[i], B->data[i], t);
        return out;
    }
    // Flow: A(p) moves to p + fab(p) in B. The intermediate frame at t samples A at p - t*fab and B at
    // p - (1 - t)*fba (fba ~ -fab), then blends, so moving features are displaced instead of double-exposed.
    auto cancelled = [&] { return ctx.cancelled(); };
    const std::vector<Vec2> fab = imgfx::opticalFlow(*A, *B, fs, cancelled);
    const std::vector<Vec2> fba = imgfx::opticalFlow(*B, *A, fs, cancelled);
    if (ctx.cancelled()) ctx.fail("cancelled");
    parallelFor(0, H, 8, [&](int64_t y0, int64_t y1) {
        for (int y = (int)y0; y < (int)y1; ++y)
            for (int x = 0; x < W; ++x) {
                const size_t i = (size_t)y * W + x;
                const Vec4 ca = imgfx::samplePx(*A, x - t * fab[i].x, y - t * fab[i].y, WrapMode::Clamp);
                const Vec4 cb = imgfx::samplePx(*B, x - (1 - t) * fba[i].x, y - (1 - t) * fba[i].y, WrapMode::Clamp);
                out.set(x, y, lerp(ca, cb, t));
            }
    });
    return out;
}

void cookRetime(CookContext& ctx) {
    const double start = ctx.params().d("start_frame");
    const double speed = clampT((double)ctx.f("speed"), -100.0, 100.0);
    const double offset = ctx.params().d("offset");
    const int mode = ctx.menu("mode");
    const int smooth = clampT(ctx.i("smoothing"), 0, 16);
    imgfx::FlowSettings fs{ctx.i("levels"), ctx.i("iterations"), ctx.f("smoothness")};
    const double src = start + offset + (ctx.frame() - start) * speed;
    if (!std::isfinite(src) || std::abs(src) > 1e6) ctx.fail("the retimed source frame is out of range (|frame| must stay below 1e6)");
    ImagePtr ref = ctx.imageAt(0, std::floor(src));
    if (!ref || ref->empty()) { ctx.setOutput(std::make_shared<Image>()); return; }
    const int W = ref->width, H = ref->height;
    if (smooth == 0) {
        ctx.setOutput(std::make_shared<Image>(interpolate(ctx, src, mode, fs, W, H)));
        return;
    }
    // Temporal smoothing: tent-weighted average of the retimed images at output frames -smooth..+smooth.
    auto out = std::make_shared<Image>(W, H);
    float wsum = 0;
    for (int k = -smooth; k <= smooth; ++k) {
        if (ctx.cancelled()) ctx.fail("cancelled");
        const float w = (float)(smooth + 1 - std::abs(k));
        const Image img = interpolate(ctx, src + k * speed, mode, fs, W, H);
        for (size_t i = 0; i < out->data.size(); ++i) out->data[i] += w * img.data[i];
        wsum += w;
    }
    for (float& v : out->data) v /= wsum;
    ctx.setOutput(out);
}

NodeTypeDef makeRetime() {
    NodeTypeDef d;
    d.name = "img.retime";
    d.label = "Retime";
    d.category = "Image/Time";
    d.description =
        "Plays an animated image at another speed: output frame F shows source frame start + offset + (F - start) * speed. "
        "In-between frames are made by optical-flow interpolation (features move instead of cross-fading), linear blending "
        "or nearest frame. smoothing averages neighbouring retimed frames (temporal smoothing / motion blur). Use it to slow "
        "down a fast simulation for a 64-frame flipbook without re-simulating.";
    d.inputs = {imageIn()};
    d.outputs = {imageOut()};
    d.params = {
        P::Float("speed", 0.5).range(0.1, 4).hardRange(-100, 100).tip("Source frames per output frame (0.5 = half speed)."),
        P::Float("start_frame", 0).range(0, 240).expr("$FSTART").tip("Output frame that shows source frame start_frame + offset."),
        P::Float("offset", 0).range(-100, 100).tip("Source frame offset (frames)."),
        P::Menu("mode", {"nearest", "blend", "flow"}, 2).tip("How fractional source frames are made: nearest frame, linear blend, or optical-flow interpolation."),
        P::Int("smoothing", 0).hardRange(0, 16).tip("Temporal smoothing radius in output frames (tent filter); 0 = off."),
        P::Int("levels", 4).hardRange(1, 10).tip("Optical flow pyramid levels (flow mode)."),
        P::Int("iterations", 30).range(5, 200).hardRange(1, 1000).tip("Optical flow iterations per level (flow mode)."),
        P::Float("smoothness", 1).range(0.1, 10).hardRange(0, 1000).tip("Optical flow regularisation (flow mode)."),
    };
    d.time = TimeBehavior::Dependent;
    d.cook = cookRetime;
    return d;
}
VFX_REGISTER_NODE(makeRetime);

} // namespace
} // namespace vfx

// img.feedback — trails / echo: state = max(input, advect(state) * decay). Spec: docs/spec/07-nodes-image.md §B2 (REQ-IMG-059)
#include "core/sim.h"
#include "nodes/imgfx/imgfx_common.h"

namespace vfx {
namespace {

struct FeedbackState {
    ImagePtr img; // replaced (never modified) every step so earlier outputs stay valid
};

void cookFeedback(CookContext& ctx) {
    const int start = (int)std::lround(clampT(ctx.params().d("start_frame"), -1e9, 1e9));
    if (ctx.frame() < start) { ctx.setOutput(ctx.image(0)); return; }
    // Every frame since start_frame is replayed: refuse absurd ranges instead of cooking for hours.
    if (ctx.frame() - start > 100000) ctx.fail("frame range too long (max 100000 frames after start_frame); move start_frame closer to the current frame");
    const float decay = ctx.f("decay");
    const bool add = ctx.menuIs("mode", "add");
    const float flowStrength = ctx.f("flow_strength");
    const FeedbackState& st = simulate<FeedbackState>(
        ctx, start, [&](FeedbackState& s) { s.img = ctx.imageAt(0, start); },
        [&](FeedbackState& s, int frame) {
            ImagePtr in = ctx.imageAt(0, frame);
            const int W = in->width, H = in->height;
            ImagePtr prev = matchSize(s.img, W, H);
            ImagePtr flow = ctx.hasInput(1) ? matchSize(ctx.imageAt(1, frame), W, H) : nullptr;
            auto next = std::make_shared<Image>(W, H);
            fillPixels(*next, [&](int x, int y, float, float) {
                Vec4 old = prev->at(x, y);
                if (flow) { // semi-Lagrangian advection: fetch the state from upstream
                    const Vec4 f = flow->at(x, y);
                    const float dx = imgfx::decodeVec(f.x) * flowStrength * W, dy = imgfx::decodeVec(f.y) * flowStrength * H;
                    old = imgfx::samplePx(*prev, x - dx, y - dy, WrapMode::Repeat);
                }
                old = old * decay;
                const Vec4 c = in->at(x, y);
                return add ? c + old : Vec4(std::max(c.x, old.x), std::max(c.y, old.y), std::max(c.z, old.z), std::max(c.w, old.w));
            });
            s.img = next;
        });
    ctx.setOutput(st.img);
}

NodeTypeDef makeFeedback() {
    NodeTypeDef d;
    d.name = "img.feedback";
    d.label = "Feedback";
    d.category = "Image/Time";
    d.description = "Frame-to-frame feedback: keeps a fading copy of previous frames (optionally carried along a flow map). Use it for trails, echoes, smears and light painting.";
    d.inputs = {imageIn(), imageIn("flow", true)};
    d.outputs = {imageOut()};
    d.params = {
        P::Float("decay", 0.9).range(0, 1).tip("Multiplier applied to the previous state each frame (0 = no trail, 1 = never fades)."),
        P::Menu("mode", {"max", "add"}, 0).tip("max: state = max(input, old); add: state = input + old (accumulates, may exceed 1)."),
        P::Float("flow_strength", 0.01).range(0, 0.1).tip("UV distance per frame that the state moves along a fully saturated flow vector (flow input RG)."),
        P::Float("start_frame", 0).range(0, 240).tip("Frame where the feedback starts (state resets here). Every frame from here to the current one is replayed (at most 100000)."),
    };
    d.time = TimeBehavior::Dependent;
    d.cook = cookFeedback;
    return d;
}
VFX_REGISTER_NODE(makeFeedback);

} // namespace
} // namespace vfx

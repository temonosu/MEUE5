// img.gradient — linear / radial / angular / diamond / square gradients. Spec: docs/spec/07-nodes-image.md (REQ-IMG-010)
#include "nodes/img/img_util.h"

namespace vfx {
namespace {

void cookGradient(CookContext& ctx) {
    const int type = ctx.menu("type"); // linear, radial, angular, diamond, square
    const int rep = ctx.menu("repeat"); // clamp, repeat, mirror
    const Vec2 s = ctx.v2("start"), e = ctx.v2("end");
    const Vec2 dir = e - s;
    float len = length(dir);
    if (len < 1e-6f) {
        if (type != 2) ctx.warn("start and end are (almost) the same point; the gradient degenerates to a step");
        len = 1e-6f;
    }
    // Local frame: x along start->end, y perpendicular (so diamond/square follow the direction).
    const Vec2 ax = len > 1e-6f ? dir / len : Vec2(1, 0), ay(-ax.y, ax.x);
    const float baseAngle = std::atan2(dir.y, dir.x);
    const Ramp& ramp = ctx.ramp("ramp");

    auto img = newImage(ctx);
    fillPixels(*img, [&](int, int, float u, float v) {
        const Vec2 p = Vec2(u, v) - s;
        const float lx = dot(p, ax), ly = dot(p, ay);
        float t = 0;
        switch (type) {
            case 0: t = lx / len; break;
            case 1: t = length(p) / len; break;
            case 2: t = wrapf(std::atan2(p.y, p.x) - baseAngle, kTwoPi) / kTwoPi; break; // clockwise on screen
            case 3: t = (std::abs(lx) + std::abs(ly)) / len; break;
            default: t = std::max(std::abs(lx), std::abs(ly)) / len; break;
        }
        if (rep == 0) t = saturate(t);
        else if (rep == 1) t = fract(t);
        else t = 1.0f - std::abs(fract(t * 0.5f) * 2.0f - 1.0f);
        const float val = ramp.evalFloat(t);
        return Vec4(val, val, val, 1.0f);
    });
    ctx.setOutput(img);
}

NodeTypeDef makeGradient() {
    NodeTypeDef d;
    d.name = "img.gradient";
    d.label = "Gradient";
    d.category = "Image/Generate";
    d.description =
        "Greyscale gradient (linear, radial, angular, diamond, square) shaped by a ramp. Use it as a base for masks, "
        "vignettes, falloffs, radial dissolves or as input to a gradient map (img.ramp).";
    d.outputs = {imageOut()};
    d.params = resolutionParams();
    for (ParamDef p : {
             P::Menu("type", {"linear", "radial", "angular", "diamond", "square"}, 0)
                 .tip("linear: 0 at start, 1 at end. radial/diamond/square: start is the centre, |end-start| the radius. "
                      "angular: one full turn (clockwise on screen) starting in the start->end direction."),
             P::Vec2("start", 0, 0.5).range(0, 1).tip("Start point / centre in UV (0,0 = top-left)."),
             P::Vec2("end", 1, 0.5).range(0, 1).tip("End point in UV; for radial types its distance from start is the radius."),
             P::Menu("repeat", {"clamp", "repeat", "mirror"}, 0).tip("What happens beyond the 0-1 range: clamp, saw-tooth repeat or ping-pong mirror."),
             P::Ramp("ramp").tip("Remaps the gradient value (0-1) to the output value."),
         })
        d.params.push_back(std::move(p));
    d.cook = cookGradient;
    return d;
}
VFX_REGISTER_NODE(makeGradient);

} // namespace
} // namespace vfx

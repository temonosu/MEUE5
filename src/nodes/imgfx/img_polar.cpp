// img.polar — rectangular <-> polar coordinate conversion. Spec: docs/spec/07-nodes-image.md §B2 (REQ-IMG-046)
#include "nodes/imgfx/imgfx_common.h"

namespace vfx {
namespace {

void cookPolar(CookContext& ctx) {
    ImagePtr in = ctx.image(0);
    if (in->empty()) { ctx.setOutput(in); return; }
    const bool toPolar = ctx.menuIs("mode", "rect_to_polar");
    const Vec2 c = ctx.v2("center");
    const float radius = std::max(1e-4f, ctx.f("radius"));
    const float W = (float)in->width, H = (float)in->height;
    auto out = std::make_shared<Image>(in->width, in->height);
    fillPixels(*out, [&](int, int, float u, float v) {
        float su, sv; // source UV
        if (toPolar) { // output pixel -> (angle, radius) -> input (u, v)
            const Vec2 d(u - c.x, v - c.y);
            su = wrapf(std::atan2(d.y, d.x) / kTwoPi, 1.0f);
            sv = length(d) / radius;
        } else { // output (u = angle, v = radius) -> input position around the centre
            const float a = u * kTwoPi, r = v * radius;
            su = c.x + r * std::cos(a);
            sv = c.y + r * std::sin(a);
        }
        // Angle wraps around; the radius clamps at the rim.
        return toPolar ? imgfx::samplePx(*in, su * W - 0.5f, sv * H - 0.5f, WrapMode::Repeat, WrapMode::Clamp)
                       : imgfx::samplePx(*in, su * W - 0.5f, sv * H - 0.5f, WrapMode::Clamp);
    });
    ctx.setOutput(out);
}

NodeTypeDef makePolar() {
    NodeTypeDef d;
    d.name = "img.polar";
    d.label = "Polar Coordinates";
    d.category = "Image/Warp";
    d.description = "Converts between rectangular and polar coordinates. rect_to_polar wraps horizontal noise or gradients into rings, shockwaves, portals and swirls.";
    d.inputs = {imageIn()};
    d.outputs = {imageOut()};
    d.params = {
        P::Menu("mode", {"rect_to_polar", "polar_to_rect"}, 0).tip("rect_to_polar: input u becomes the angle, v the radius (0 = centre); polar_to_rect is the inverse."),
        P::Vec2("center", 0.5, 0.5).range(0, 1).tip("Centre of the polar mapping in UV."),
        P::Float("radius", 0.5).range(0.01, 1).hardRange(1e-4, 100).tip("Radius in UV that corresponds to v = 1 of the rectangular image."),
    };
    d.cook = cookPolar;
    return d;
}
VFX_REGISTER_NODE(makePolar);

} // namespace
} // namespace vfx

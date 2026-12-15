// img.swirl — twists the image around a centre, strongest at the centre. Spec: docs/spec/07-nodes-image.md §B2 (REQ-IMG-047)
#include "nodes/imgfx/imgfx_common.h"

namespace vfx {
namespace {

void cookSwirl(CookContext& ctx) {
    ImagePtr in = ctx.image(0);
    const float angle = clampT(ctx.f("angle"), -36000.0f, 36000.0f) * kDegToRad;
    const float radius = ctx.f("radius");
    if (in->empty() || angle == 0.0f || radius <= 0.0f) { ctx.setOutput(in); return; }
    const Vec2 c = ctx.v2("center");
    const float W = (float)in->width, H = (float)in->height;
    auto out = std::make_shared<Image>(in->width, in->height);
    fillPixels(*out, [&](int x, int y, float u, float v) {
        const Vec2 d(u - c.x, v - c.y);
        const float r = length(d);
        if (r >= radius) return in->at(x, y); // outside the radius: untouched
        const float t = 1.0f - r / radius;
        const float a = angle * t * t, ca = std::cos(a), sa = std::sin(a);
        const Vec2 p(c.x + d.x * ca - d.y * sa, c.y + d.x * sa + d.y * ca);
        return imgfx::samplePx(*in, p.x * W - 0.5f, p.y * H - 0.5f, WrapMode::Repeat);
    });
    ctx.setOutput(out);
}

NodeTypeDef makeSwirl() {
    NodeTypeDef d;
    d.name = "img.swirl";
    d.label = "Swirl";
    d.category = "Image/Warp";
    d.description = "Twists the image around a centre, strongest in the middle and fading to zero at the radius. Use it for vortices, portals and whirlpools.";
    d.inputs = {imageIn()};
    d.outputs = {imageOut()};
    d.params = {
        P::Float("angle", 180).range(-720, 720).hardRange(-36000, 36000).tip("Rotation at the centre in degrees (falls off smoothly to 0 at the radius)."),
        P::Float("radius", 0.5).range(0, 1).hardRange(0, 100).tip("Radius of the affected disc in UV; pixels outside are unchanged."),
        P::Vec2("center", 0.5, 0.5).range(0, 1).tip("Swirl centre in UV."),
    };
    d.cook = cookSwirl;
    return d;
}
VFX_REGISTER_NODE(makeSwirl);

} // namespace
} // namespace vfx

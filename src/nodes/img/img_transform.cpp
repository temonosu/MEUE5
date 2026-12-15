// img.transform — affine transform in UV space. Spec: docs/spec/07-nodes-image.md (REQ-IMG-027)
#include "nodes/img/img_util.h"

namespace vfx {
namespace {

void cookTransform(CookContext& ctx) {
    ImagePtr in = ctx.image(0);
    const Vec2 t = ctx.v2("translate"), pivot = ctx.v2("pivot");
    const float rot = ctx.f("rotate");
    Vec2 s = ctx.v2("scale");
    auto safe = [](float v) { return std::abs(v) < 1e-6f ? (v < 0 ? -1e-6f : 1e-6f) : v; };
    s = Vec2(safe(s.x), safe(s.y));
    const WrapMode wrap = imgutil::wrapMode(ctx);
    const FilterMode filter = ctx.menuIs("filter", "nearest") ? FilterMode::Nearest : FilterMode::Bilinear;
    // Forward: p' = pivot + R(rot) * (S * (p - pivot)) + t.  Each output pixel samples the inverse.
    auto out = std::make_shared<Image>(in->width, in->height);
    fillPixels(*out, [&](int, int, float u, float v) {
        const Vec2 q = imgutil::rotateScreen(Vec2(u, v) - t - pivot, -rot);
        const Vec2 p = pivot + Vec2(q.x / s.x, q.y / s.y);
        return in->sample(p.x, p.y, wrap, filter);
    });
    ctx.setOutput(out);
}

NodeTypeDef makeTransform() {
    NodeTypeDef d;
    d.name = "img.transform";
    d.label = "Transform";
    d.category = "Image/Transform";
    d.description =
        "Translates, rotates and scales the image in UV space around a pivot. Animate translate to bake UV scrolling, "
        "or offset a tileable texture to check its seams (wrap = repeat keeps it tileable).";
    d.inputs = {imageIn()};
    d.outputs = {imageOut()};
    d.params = {
        P::Vec2("translate", 0, 0).range(-1, 1).tip("Offset in UV; positive moves the image right / down."),
        P::Float("rotate", 0).range(-180, 180).tip("Rotation in degrees around the pivot (counter-clockwise on screen)."),
        P::Vec2("scale", 1, 1).range(0.1, 4).tip("Scale around the pivot (2 = twice as large)."),
        P::Vec2("pivot", 0.5, 0.5).range(0, 1).tip("Pivot of rotation and scale in UV."),
        imgutil::wrapParam(),
        P::Menu("filter", {"bilinear", "nearest"}, 0).tip("Sampling filter: bilinear (smooth) or nearest (exact pixels)."),
    };
    d.cook = cookTransform;
    return d;
}
VFX_REGISTER_NODE(makeTransform);

} // namespace
} // namespace vfx

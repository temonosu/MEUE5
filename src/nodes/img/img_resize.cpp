// img.resize / img.crop — resolution changes. Spec: docs/spec/07-nodes-image.md (REQ-IMG-031, 032)
#include "nodes/img/img_util.h"

namespace vfx {
namespace {

NodeTypeDef makeResize() {
    NodeTypeDef d;
    d.name = "img.resize";
    d.label = "Resize";
    d.category = "Image/Transform";
    d.description =
        "Changes the resolution: area-average when shrinking, bilinear when enlarging (tileable images stay tileable). "
        "Use it to match texture budgets before export or to work at low resolution for speed.";
    d.inputs = {imageIn()};
    d.outputs = {imageOut()};
    d.params = {
        P::Int("width", 256).hardRange(1, 8192).tip("Output width in pixels."),
        P::Int("height", 256).hardRange(1, 8192).tip("Output height in pixels."),
        P::Menu("filter", {"auto", "nearest"}, 0).tip("auto: area average when shrinking, bilinear when enlarging. nearest: pixel copy."),
    };
    d.cook = [](CookContext& ctx) {
        const int w = std::clamp(ctx.i("width"), 1, imgutil::kMaxImageSize), h = std::clamp(ctx.i("height"), 1, imgutil::kMaxImageSize);
        ImagePtr in = ctx.image(0);
        if (in->width == w && in->height == h) return ctx.setOutput(in);
        ctx.setOutput(std::make_shared<Image>(imgutil::resample(*in, w, h, ctx.menuIs("filter", "nearest"))));
    };
    return d;
}
VFX_REGISTER_NODE(makeResize);

NodeTypeDef makeCrop() {
    NodeTypeDef d;
    d.name = "img.crop";
    d.label = "Crop";
    d.category = "Image/Transform";
    d.description =
        "Cuts out a rectangle given in UV (offset = top-left corner, size = extent); the output has the cropped pixel "
        "size. Use it to extract a region of a loaded texture or one cell of an atlas.";
    d.inputs = {imageIn()};
    d.outputs = {imageOut()};
    d.params = {
        P::Vec2("offset", 0, 0).range(0, 1).tip("Top-left corner of the crop in UV (pixels outside wrap around)."),
        P::Vec2("size", 0.5, 0.5).range(0, 1).tip("Size of the crop in UV (at least one pixel)."),
    };
    d.cook = [](CookContext& ctx) {
        ImagePtr in = ctx.image(0);
        const Vec2 off = ctx.v2("offset"), size = ctx.v2("size");
        const double sw = std::round((double)size.x * in->width), sh = std::round((double)size.y * in->height);
        if (!(sw <= imgutil::kMaxImageSize && sh <= imgutil::kMaxImageSize)) ctx.fail("crop size exceeds 8192 pixels; reduce size");
        const int w = std::max(1, (int)sw), h = std::max(1, (int)sh);
        const double ox = std::round((double)off.x * in->width), oy = std::round((double)off.y * in->height);
        if (!(std::abs(ox) < 1e9 && std::abs(oy) < 1e9)) ctx.fail("crop offset is out of range");
        const int x0 = (int)ox, y0 = (int)oy;
        auto out = std::make_shared<Image>(w, h);
        fillPixels(*out, [&](int x, int y, float, float) { return in->fetch(x0 + x, y0 + y, WrapMode::Repeat); });
        ctx.setOutput(out);
    };
    return d;
}
VFX_REGISTER_NODE(makeCrop);

} // namespace
} // namespace vfx

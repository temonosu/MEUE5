// img.tile / img.maketileable / img.mirror — repetition, seam removal and mirroring.
// Spec: docs/spec/07-nodes-image.md (REQ-IMG-028, 029, 030)
#include "nodes/img/img_util.h"

namespace vfx {
namespace {

void cookTile(CookContext& ctx) {
    ImagePtr in = ctx.image(0);
    const int cols = std::clamp(ctx.i("columns"), 1, 256), rows = std::clamp(ctx.i("rows"), 1, 256);
    const float offset = ctx.f("offset");
    const bool keep = ctx.b("keep_size");
    int w = in->width, h = in->height;
    Image src;
    if (keep) {
        // Pre-shrink with an area filter so the repeated copies are not aliased.
        src = imgutil::resample(*in, std::max(1, (int)std::lround((double)w / cols)), std::max(1, (int)std::lround((double)h / rows)));
    } else {
        if ((int64_t)w * cols > imgutil::kMaxImageSize || (int64_t)h * rows > imgutil::kMaxImageSize)
            ctx.fail("tiled size " + std::to_string((int64_t)w * cols) + "x" + std::to_string((int64_t)h * rows) +
                     " exceeds 8192; reduce columns/rows or enable keep_size");
        src = *in;
        w *= cols;
        h *= rows;
    }
    auto out = std::make_shared<Image>(w, h);
    fillPixels(*out, [&](int, int, float u, float v) {
        const float V = v * rows;
        const float U = u * cols + offset * std::floor(V); // each row shifted by `offset` tiles
        return src.sample(fract(U), fract(V), WrapMode::Repeat, FilterMode::Bilinear);
    });
    ctx.setOutput(out);
}

NodeTypeDef makeTile() {
    NodeTypeDef d;
    d.name = "img.tile";
    d.label = "Tile";
    d.category = "Image/Transform";
    d.description =
        "Repeats the input columns x rows times, optionally shifting every row (brick offset). Use it to increase the "
        "detail frequency of a tileable texture or to preview how it repeats.";
    d.inputs = {imageIn()};
    d.outputs = {imageOut()};
    d.params = {
        P::Int("columns", 2).hardRange(1, 256).tip("Horizontal repetitions."),
        P::Int("rows", 2).hardRange(1, 256).tip("Vertical repetitions."),
        P::Float("offset", 0).range(0, 1).tip("Horizontal shift per row in tiles (0.5 = brick layout)."),
        P::Bool("keep_size", true).tip("Keep the input resolution (copies are downscaled); off = output is columns x rows times larger."),
    };
    d.cook = cookTile;
    return d;
}
VFX_REGISTER_NODE(makeTile);

void cookMakeTileable(CookContext& ctx) {
    ImagePtr in = ctx.image(0);
    const float bw = std::clamp(ctx.f("blend_width"), 0.001f, 0.5f);
    const int w = in->width, h = in->height;
    // Weight of the original image: 1 in the centre, 0 at the borders. At the borders the image shifted by half
    // its size (whose own seam lies in the centre, where it is hidden) is shown instead, so opposite edges match.
    auto weight = [&](int i, int n) {
        const float t = ((float)i + 0.5f) / (float)n;
        return smoothstep(0.0f, bw, std::min(t, 1.0f - t));
    };
    Image tmp(w, h);
    fillPixels(tmp, [&](int x, int y, float, float) {
        return lerp(in->at((x + w / 2) % w, y), in->at(x, y), weight(x, w));
    });
    auto out = std::make_shared<Image>(w, h);
    fillPixels(*out, [&](int x, int y, float, float) {
        return lerp(tmp.at(x, (y + h / 2) % h), tmp.at(x, y), weight(y, h));
    });
    ctx.setOutput(out);
}

NodeTypeDef makeMakeTileable() {
    NodeTypeDef d;
    d.name = "img.maketileable";
    d.label = "Make Tileable";
    d.category = "Image/Transform";
    d.description =
        "Makes any image seamless by cross-fading its borders with the half-offset image; the centre stays unchanged. "
        "Use it on photos, loaded textures or non-tileable generators before tiling or scrolling them.";
    d.inputs = {imageIn()};
    d.outputs = {imageOut()};
    d.params = {P::Float("blend_width", 0.15).hardRange(0.001, 0.5).tip("Width of the cross-fade band at each border, as a fraction of the image size.")};
    d.cook = cookMakeTileable;
    return d;
}
VFX_REGISTER_NODE(makeMakeTileable);

void cookMirror(CookContext& ctx) {
    ImagePtr in = ctx.image(0);
    const std::string& mode = ctx.s("mode");
    const int w = in->width, h = in->height;
    const bool symX = mode == "x" || mode == "xy", symY = mode == "y" || mode == "xy";
    const bool flipX = mode == "flip_x", flipY = mode == "flip_y";
    auto out = std::make_shared<Image>(w, h);
    fillPixels(*out, [&](int x, int y, float, float) {
        int sx = x, sy = y;
        if (flipX || (symX && x >= (w + 1) / 2)) sx = w - 1 - x; // right half copies the left half
        if (flipY || (symY && y >= (h + 1) / 2)) sy = h - 1 - y;                   // bottom half copies the top half
        return in->at(sx, sy);
    });
    ctx.setOutput(out);
}

NodeTypeDef makeMirror() {
    NodeTypeDef d;
    d.name = "img.mirror";
    d.label = "Mirror";
    d.category = "Image/Transform";
    d.description =
        "Mirrors the left half onto the right (x), the top half onto the bottom (y) or both, or simply flips the image. "
        "Use it to make symmetric masks, emblems or sprite shapes from noise.";
    d.inputs = {imageIn()};
    d.outputs = {imageOut()};
    d.params = {P::Menu("mode", {"x", "y", "xy", "flip_x", "flip_y"}, 0)
                    .tip("x: left half mirrored to the right. y: top half to the bottom. xy: both. flip_x/flip_y: plain flips.")};
    d.cook = cookMirror;
    return d;
}
VFX_REGISTER_NODE(makeMirror);

} // namespace
} // namespace vfx

// img.normalmap — height map to tangent-space normal map (Sobel). Spec: docs/spec/07-nodes-image.md §B2 (REQ-IMG-048)
#include "nodes/imgfx/imgfx_common.h"

namespace vfx {
namespace {

void cookNormalMap(CookContext& ctx) {
    ImagePtr in = ctx.image(0);
    const int W = in->width, H = in->height;
    const float strength = clampT(ctx.f("strength"), -10000.0f, 10000.0f);
    const bool directx = ctx.menuIs("format", "directx");
    std::vector<float> height((size_t)W * H);
    if (ctx.b("height_in_alpha"))
        for (size_t i = 0; i < height.size(); ++i) height[i] = in->data[i * 4 + 3];
    else
        height = imgfx::luminancePlane(*in);
    std::vector<Vec2> g;
    imgfx::sobel(height, W, H, imgfx::wrapMode(ctx), g);
    auto out = std::make_shared<Image>(W, H);
    fillPixels(*out, [&](int x, int y, float, float) {
        const Vec2 d = g[(size_t)y * W + x] * strength;
        // OpenGL (Y up): n = (-dh/dx, -dh/dy_up, 1) with dy_up = -dy_image. DirectX flips green.
        const Vec3 n = normalize(Vec3(-d.x, directx ? -d.y : d.y, 1.0f));
        return Vec4(0.5f + 0.5f * n.x, 0.5f + 0.5f * n.y, 0.5f + 0.5f * n.z, 1.0f);
    });
    ctx.setOutput(out);
}

NodeTypeDef makeNormalMap() {
    NodeTypeDef d;
    d.name = "img.normalmap";
    d.label = "Normal Map";
    d.category = "Image/Convert";
    d.description = "Converts a height map (luminance or alpha) into a tangent-space normal map (RGB = 0.5 + 0.5n). Use it for lit smoke, refraction and distortion materials in UE (DirectX format by default).";
    d.inputs = {imageIn("image")};
    d.outputs = {imageOut()};
    d.params = {
        P::Float("strength", 4).range(0, 32).hardRange(-10000, 10000).tip("Bump strength (height units per pixel). Negative inverts the relief."),
        P::Menu("format", {"directx", "opengl"}, 0).tip("directx: green points down (UE default); opengl: green points up."),
        imgfx::wrapParam(),
        P::Bool("height_in_alpha", false).tip("Read the height from the alpha channel instead of the luminance."),
    };
    d.cook = cookNormalMap;
    return d;
}
VFX_REGISTER_NODE(makeNormalMap);

} // namespace
} // namespace vfx

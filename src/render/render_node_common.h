// Camera parameters shared by img.render and img.rendervolume. Spec: docs/spec/09-render-preview.md §2
#pragma once
#include "core/node.h"
#include "render/render.h"

namespace vfx {

inline std::vector<ParamDef> renderCameraParams() {
    return {
        P::Int("width", 512).hardRange(1, 8192).tip("Output width in pixels."),
        P::Int("height", 512).hardRange(1, 8192).tip("Output height in pixels."),
        P::Menu("camera", {"auto", "manual"}, 0)
            .tip("auto: frame the bounds of the current frame (yaw, pitch, fov and projection are still used). manual: use target and "
                 "distance as given. Use manual when baking a flipbook of an input whose bounds change every frame (particles), "
                 "otherwise the camera jumps between frames."),
        P::Float("yaw", 35).range(-180, 180).tip("Camera angle around +Y in degrees. 0 looks from +Z toward -Z; positive moves the camera toward +X."),
        P::Float("pitch", 20).hardRange(-89, 89).tip("Camera elevation in degrees. Positive looks down on the target; 90 = top view (clamped to 89)."),
        P::Float("distance", 5).range(0.1, 100).minHard(0.001).tip("Distance from the target in metres (manual camera, perspective)."),
        P::Vec3("target", 0, 0, 0).range(-10, 10).tip("Point the camera looks at (manual camera)."),
        P::Float("fov", 35).hardRange(1, 170).tip("Vertical field of view in degrees (perspective)."),
        P::Menu("projection", {"perspective", "orthographic"}, 0)
            .tip("perspective for previews; orthographic for impostors, sprite sheets and six-way textures (no perspective distortion)."),
        P::Float("ortho_height", 2).range(0.01, 100).minHard(0.0001).tip("Visible world height in metres (orthographic, manual camera)."),
        P::Float("margin", 1.15).hardRange(0.5, 4).tip("Auto camera: framing margin factor; 1 = bounds touch the image edge."),
    };
}

// Builds the camera from the shared parameters. When camera == auto the result frames `bounds`.
inline Camera renderCameraFromParams(const CookContext& ctx, const BBox& bounds, float aspect) {
    Camera c;
    c.yaw = ctx.f("yaw");
    c.pitch = clampT(ctx.f("pitch"), -89.0f, 89.0f);
    c.distance = std::max(ctx.f("distance"), 0.001f);
    c.target = ctx.v3("target");
    c.fovY = clampT(ctx.f("fov"), 1.0f, 170.0f);
    c.ortho = ctx.menuIs("projection", "orthographic");
    c.orthoHeight = std::max(ctx.f("ortho_height"), 0.0001f);
    if (ctx.menuIs("camera", "auto")) c = Camera::framing(bounds, c, aspect, clampT(ctx.f("margin"), 0.5f, 4.0f));
    return c;
}

} // namespace vfx

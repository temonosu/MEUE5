// img.render — renders geometry to an image (sprite flipbooks, mesh impostors, previews).
// Spec: docs/spec/09-render-preview.md (REQ-RENDER-011)
#include "render/render_node_common.h"

namespace vfx {
namespace {

void cookRender(CookContext& ctx) {
    GeometryPtr geo = ctx.geo(0);
    ImagePtr tex = ctx.hasInput(1) ? ctx.image(1) : nullptr;

    GeoRenderOptions o;
    o.width = clampT(ctx.i("width"), 1, 8192);
    o.height = clampT(ctx.i("height"), 1, 8192);
    if (!parseShadeMode(ctx.s("shading"), o.shading)) ctx.fail("unknown shading '" + ctx.s("shading") + "' (use lit, unlit, uv or normals)");
    if (!parseBlendMode(ctx.s("blend"), o.blend)) ctx.fail("unknown blend '" + ctx.s("blend") + "' (use opaque, alpha or additive)");
    o.doubleSided = ctx.b("double_sided");
    o.wireframe = ctx.b("wireframe");
    o.showGrid = false;
    o.sprites = ctx.menuIs("points", "sprites");
    o.pointSize = std::max(0.0f, ctx.f("point_size"));
    o.lineWidth = std::max(0.0f, ctx.f("line_width"));
    o.texture = tex && !tex->empty() ? tex.get() : nullptr;
    o.background = ctx.v4("background");
    o.lightDir = ctx.v3("light_dir");
    o.ambient = ctx.f("ambient");
    o.exposure = ctx.f("exposure");
    o.supersample = clampT(ctx.i("supersample"), 1, 2);
    const float aspect = (float)o.width / (float)o.height;
    o.camera = renderCameraFromParams(ctx, geometryRenderBounds(*geo, o.sprites), aspect);
    o.autoFrame = false; // framing (with the margin parameter) is already applied
    if (ctx.cancelled()) ctx.fail("cancelled");
    ctx.setOutput(renderGeometry(*geo, o));
}

NodeTypeDef makeRender() {
    NodeTypeDef d;
    d.name = "img.render";
    d.label = "Render Geometry";
    d.category = "Image/Render";
    d.description =
        "Renders geometry (polygons, polylines, loose points as sprites) to an RGBA image with a CPU rasteriser. Use it to bake "
        "sprite-particle flipbooks (animate the input with $F, set camera = manual, blend = additive or alpha, transparent "
        "background) or mesh impostors / previews. Reads Cd, Alpha, uv, N, pscale and width; the optional texture is sampled with uv.";
    d.inputs = {geoIn("geometry"), imageIn("texture", true)};
    d.outputs = {imageOut()};
    d.params = renderCameraParams();
    for (ParamDef p : {
             P::Menu("shading", {"lit", "unlit", "uv", "normals"}, 0)
                 .tip("lit: Cd x texture with Lambert + ambient; unlit: Cd x texture; uv: UV checker (layout check); normals: world normal as colour."),
             P::Menu("blend", {"opaque", "alpha", "additive"}, 0)
                 .tip("opaque: depth tested; alpha: sorted back-to-front with the Alpha attribute; additive: colour x alpha summed (glow)."),
             P::Bool("double_sided", true).tip("Off: faces seen from the back (clockwise) are culled."),
             P::Bool("wireframe", false).tip("Overlay polygon edges."),
             P::Menu("points", {"sprites", "pixels"}, 0)
                 .tip("Loose points: sprites = camera-facing soft discs with world radius pscale (default 0.05); pixels = dots of point_size."),
             P::Float("point_size", 3).range(0.5, 20).minHard(0).tip("Dot radius in pixels when points = pixels."),
             P::Float("line_width", 1.5).range(0.5, 20).minHard(0).tip("Polyline width in pixels (multiplied by the width attribute)."),
             P::Color("background", 0, 0, 0, 0).tip("Background colour; alpha 0 gives a transparent background whose alpha is coverage."),
             P::Vec3("light_dir", -0.4, -0.8, -0.45).range(-1, 1).tip("Direction the light travels (world space), used by lit shading."),
             P::Float("ambient", 0.35).hardRange(0, 1).tip("Ambient light level for lit shading."),
             P::Float("exposure", 0).hardRange(-32, 32).tip("Exposure in stops applied to the final colour (-32..32)."),
             P::Int("supersample", 2).hardRange(1, 2).tip("1 = off, 2 = 2x2 supersampling (anti-aliased edges)."),
         })
        d.params.push_back(std::move(p));
    d.cook = cookRender;
    return d;
}
VFX_REGISTER_NODE(makeRender);

// img.renderscene — renders a complete effect (Scene) to an image. Spec: docs/spec/19-effect-preview.md (REQ-FX-028)
void cookRenderScene(CookContext& ctx) {
    ScenePtr scene = ctx.scene(0);
    SceneRenderOptions o;
    o.width = clampT(ctx.i("width"), 1, 8192);
    o.height = clampT(ctx.i("height"), 1, 8192);
    o.supersample = clampT(ctx.i("supersample"), 1, 2);
    o.applyPost = ctx.b("post");
    o.overrideBackground = ctx.b("override_background");
    o.background = ctx.v4("background");
    const float aspect = (float)o.width / (float)o.height;
    if (ctx.menuIs("camera", "scene") && scene->camera.valid) {
        o.autoFrame = true;
        o.useSceneCamera = true;
        o.camera.ortho = ctx.menuIs("projection", "orthographic");
    } else {
        // "scene" without a camera suggestion falls back to auto framing.
        o.camera = renderCameraFromParams(ctx, sceneRenderBounds(*scene), aspect);
        if (ctx.menuIs("camera", "scene")) o.camera = Camera::framing(sceneRenderBounds(*scene), o.camera, aspect, clampT(ctx.f("margin"), 0.5f, 4.0f));
        o.autoFrame = false;
    }
    if (ctx.cancelled()) ctx.fail("cancelled");
    ctx.setOutput(renderScene(*scene, o));
}

NodeTypeDef makeRenderScene() {
    NodeTypeDef d;
    d.name = "img.renderscene";
    d.label = "Render Scene";
    d.category = "Image/Render";
    d.description =
        "Renders a complete effect (an fx.* scene: sprites, meshes, particles and lights with their VFX materials, ground, bloom and "
        "tone mapping) to an RGBA image, so a composed effect can be checked frame by frame, compared, or baked into a flipbook with "
        "out.flipbook (use a transparent background, camera = manual and post off for baking).";
    d.inputs = {sceneIn()};
    d.outputs = {imageOut()};
    d.params = renderCameraParams();
    for (ParamDef& p : d.params)
        if (p.name == "camera") {
            p.menu = {"scene", "auto", "manual"};
            p.defString = "scene";
            p.help = "scene: the camera suggested by fx.scene (auto framing when the scene has none); auto: frame the bounds of the "
                     "current frame (yaw, pitch, fov, projection used); manual: target and distance as given. Use scene or manual for "
                     "animations so the camera does not jump between frames.";
        }
    for (ParamDef p : {
             P::Bool("post", true).tip("Apply the scene's exposure, bloom and tone mapping (off: linear HDR, e.g. for baking)."),
             P::Bool("override_background", false).tip("Replace the scene background with `background` (no gradient)."),
             P::Color("background", 0, 0, 0, 0).tip("Background when override_background is on; alpha 0 = transparent (alpha = coverage)."),
             P::Int("supersample", 2).hardRange(1, 2).tip("1 = off, 2 = 2x2 supersampling (anti-aliased edges)."),
         })
        d.params.push_back(std::move(p));
    d.cook = cookRenderScene;
    return d;
}
VFX_REGISTER_NODE(makeRenderScene);

} // namespace
} // namespace vfx

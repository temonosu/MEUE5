// fx.mesh — an effect mesh (shockwave ring, dome, slash) with a VFX material: scrolling texture, erosion
// with glowing edge, UV distortion, fresnel, depth fade, refraction. Spec: docs/spec/19-effect-preview.md §3 (REQ-FX-022)
#include "nodes/fx/fx_common.h"

namespace vfx {
namespace {

void cookMesh(CookContext& ctx) {
    const fx::LayerTime lt = fx::layerTime(ctx);
    auto scene = fx::emptyScene();
    if (!lt.visible) {
        ctx.setOutput(scene);
        return;
    }
    GeometryPtr geo = ctx.geo(0);
    ImagePtr tex = fx::optImage(ctx, 1), ero = fx::optImage(ctx, 2), dist = fx::optImage(ctx, 3), mv = fx::optImage(ctx, 4);
    if (geo->primCount() == 0) ctx.warn("the geometry has no polygons; fx.mesh draws polygons only (use fx.particles for points)");

    SceneItem item;
    item.name = ctx.node().name;
    item.layerType = "mesh";
    item.kind = SceneItemKind::Mesh;
    item.geometry = geo;
    item.life = lt.t;
    item.age = lt.age;
    const float s = ctx.f("uniform_scale") * ctx.ramp("scale_over_life").evalFloat(lt.t);
    item.transform = Mat4::trs(ctx.v3("translate"), ctx.v3("rotate"), ctx.v3("scale") * s);
    item.sortPriority = ctx.i("sort_priority");

    SceneMaterial& m = item.material;
    m.blend = fx::blendFromMenu(ctx);
    m.lit = ctx.b("lit");
    m.doubleSided = ctx.b("two_sided");
    m.useVertexColor = ctx.b("use_vertex_color");
    const Vec4 col = ctx.ramp("color_over_life").eval(lt.t);
    m.tint = ctx.v4("tint") * col;
    m.tint.w *= ctx.ramp("alpha_over_life").evalFloat(lt.t);
    m.emissive = std::max(0.0f, ctx.f("emissive") * ctx.ramp("emissive_over_life").evalFloat(lt.t));
    m.texture = tex;
    fx::applyFlipbook(ctx, m);
    m.frame = fx::flipbookFrame(ctx, m.subUVColumns * m.subUVRows, lt.t, lt.age);
    if (mv && tex) m.motionVectors = mv;
    m.uvScale = ctx.v2("uv_scale");
    m.uvScroll = ctx.v2("uv_scroll");
    m.uvOffset = ctx.v2("uv_offset") + m.uvScroll * lt.age;
    if (ero) {
        m.erosionTexture = ero;
        fx::applyErosion(ctx, m, lt.t, lt.age);
    }
    if (dist) {
        m.distortionTexture = dist;
        m.distortionStrength = ctx.f("distortion_strength");
        m.distortionUvScale = ctx.v2("distortion_uv_scale");
        m.distortionUvScroll = ctx.v2("distortion_uv_scroll");
        m.distortionUvOffset = m.distortionUvScroll * lt.age;
    }
    m.fresnelPower = std::max(0.0f, ctx.f("fresnel_power"));
    m.fresnelStrength = std::clamp(ctx.f("fresnel_strength"), -1.0f, 1.0f);
    m.depthFade = std::max(0.0f, ctx.f("depth_fade"));
    m.refraction = std::max(0.0f, ctx.f("refraction"));
    m.sources.geometry = fx::upstreamName(ctx, 0);
    m.sources.texture = tex ? fx::upstreamName(ctx, 1) : "";
    m.sources.erosion = ero ? fx::upstreamName(ctx, 2) : "";
    m.sources.distortion = dist ? fx::upstreamName(ctx, 3) : "";
    m.sources.motionVectors = mv ? fx::upstreamName(ctx, 4) : "";
    fx::applyFlow(ctx, m, lt, 5);
    scene->items.push_back(std::move(item));
    ctx.setOutput(scene);
}

NodeTypeDef makeMesh() {
    NodeTypeDef d;
    d.name = "fx.mesh";
    d.label = "FX Mesh";
    d.category = "Effect/Layer";
    d.description =
        "Effect layer: a (possibly animated) mesh such as a shockwave ring or dome, slash or beam with a VFX material: base texture "
        "or flipbook, tint / emissive over life, UV tiling and scrolling, erosion (dissolve) with soft and glowing edge, UV "
        "distortion by a scrolling noise texture, a flow map that moves the texture (fluid motion), vertex colour / alpha, fresnel, "
        "blend mode, two-sided, depth fade and refraction (heat haze). Reads P, N, uv, Cd and Alpha. Outputs a scene.";
    d.inputs = {geoIn("geometry"), imageIn("texture", true), imageIn("erosion", true), imageIn("distortion", true), imageIn("motion_vectors", true),
                imageIn("flowmap", true)};
    d.inputs[1].help = "Base colour (RGBA) texture or flipbook; unconnected = white.";
    d.inputs[2].help = "Erosion (dissolve) texture; R is compared with erosion_over_life.";
    d.inputs[3].help = "Distortion texture: RG (0.5 = none) offsets the base and erosion UVs.";
    d.inputs[4].help = "Motion-vector atlas of a flipbook texture.";
    d.inputs[5].help = "Flow map (RG = 0.5 + 0.5 v, +G = down; optional B = phase noise 0..1, img.flowmap): moves the base and / or erosion texture along the vectors (two-phase flow, flow_* parameters). Flipbooks and six-way maps are not flowed.";
    d.outputs = {sceneOut()};
    d.params = fx::timeParams(30);
    for (ParamDef p : {
             P::Vec3("translate", 0, 0, 0).range(-10, 10).tip("Position offset in metres."),
             P::Vec3("rotate", 0, 0, 0).range(-180, 180).tip("Rotation in degrees (XYZ order)."),
             P::Vec3("scale", 1, 1, 1).range(0, 10).tip("Scale per axis."),
             P::Float("uniform_scale", 1).range(0, 10).tip("Uniform scale."),
             P::Ramp("scale_over_life", Ramp::constant(1)).tip("Uniform scale multiplier over the life (a shockwave grows: 0.2 -> 1)."),
             fx::blendParam(2),
             P::Bool("two_sided", true).tip("Off: back faces (clockwise seen from the camera) are culled."),
             P::Bool("use_vertex_color", true).tip("Multiply colour and alpha by the Cd / Alpha attributes (edge fades authored on the mesh)."),
             P::Vec2("uv_scale", 1, 1).range(0.1, 8).tip("Base texture tiling (uv x scale)."),
             P::Vec2("uv_offset", 0, 0).range(-1, 1).tip("Base texture UV offset."),
             P::Vec2("uv_scroll", 0, 0).range(-4, 4).tip("Base texture scroll speed in UV per second (UE Panner)."),
             P::Float("distortion_strength", 0.05).range(0, 0.3).hardRange(-10, 10).tip("UV offset at full distortion (RG = 0 or 1)."),
             P::Vec2("distortion_uv_scale", 1, 1).range(0.1, 8).tip("Distortion texture tiling."),
             P::Vec2("distortion_uv_scroll", 0, 0.5).range(-4, 4).tip("Distortion scroll speed in UV per second."),
             P::Float("fresnel_power", 0).range(0, 8).hardRange(0, 64).tip("> 0 enables fresnel: f = (1 - |N.V|)^power."),
             P::Float("fresnel_strength", 0).hardRange(-1, 1)
                 .tip("Positive: alpha *= lerp(1, f, strength) (rim glow, centre fades); negative: soft silhouette (rim fades)."),
             P::Float("refraction", 0).range(0, 0.5).hardRange(0, 10)
                 .tip("Heat haze / shockwave distortion of the scene behind (offset = refraction x alpha x normal x 0.1 image heights)."),
         })
        d.params.push_back(std::move(p));
    for (ParamDef& p : fx::lookParams()) d.params.push_back(std::move(p));
    for (ParamDef& p : fx::flipbookParams(false)) d.params.push_back(std::move(p));
    for (ParamDef& p : fx::erosionParams()) d.params.push_back(std::move(p));
    for (ParamDef& p : fx::flowParams()) d.params.push_back(std::move(p));
    d.time = TimeBehavior::Dependent; // visibility and every *_over_life ramp follow the current frame
    d.cook = cookMesh;
    return d;
}
VFX_REGISTER_NODE(makeMesh);

} // namespace
} // namespace vfx

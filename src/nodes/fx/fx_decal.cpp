// fx.decal — a projected decal layer (scorch, cracks, splatter, burnt-in magic circle).
// Spec: docs/spec/24-decals.md §3.4 (REQ-DECAL-010), rendering §4
#include "nodes/fx/fx_common.h"

#include <cmath>

namespace vfx {
namespace {

void cookDecal(CookContext& ctx) {
    const fx::LayerTime lt = fx::layerTime(ctx);
    auto scene = fx::emptyScene();
    if (!lt.visible) {
        ctx.setOutput(scene);
        return;
    }
    ImagePtr tex = fx::optImage(ctx, 0), nrm = fx::optImage(ctx, 1), emis = fx::optImage(ctx, 2), ero = fx::optImage(ctx, 3);

    SceneItem item;
    item.name = ctx.node().name;
    item.layerType = "decal";
    item.kind = SceneItemKind::Decal;
    item.life = lt.t;
    item.age = lt.age;
    SceneMaterial& m = item.material;
    m.blend = SceneBlend::Alpha; // DBuffer blend (BLEND_Translucent decal); the renderer does not use it
    m.lit = true;

    // Fade in / out in frames (UE DecalComponent: LifetimeAlpha = min of both ramps).
    const double duration = std::max(1e-3, ctx.params().d("duration"));
    const double ageF = ctx.frame() - ctx.params().d("start_frame");
    const float fadeIn = std::max(0.0f, ctx.f("fade_in")), fadeOut = std::max(0.0f, ctx.f("fade_out"));
    const double fin = fadeIn > 0 ? ageF / fadeIn : 1.0, fout = fadeOut > 0 ? (duration - ageF) / fadeOut : 1.0;
    const float fade = (float)std::clamp(std::min(fin, fout), 0.0, 1.0);

    const Vec4 col = ctx.ramp("color_over_life").eval(lt.t);
    const Vec4 tint = ctx.v4("tint");
    m.tint = Vec4(tint.xyz() * col.xyz(), tint.w * col.w * ctx.ramp("alpha_over_life").evalFloat(lt.t) * fade);
    m.emissive = std::max(0.0f, ctx.f("glow") * ctx.ramp("glow_over_life").evalFloat(lt.t));
    m.emissionColor = ctx.v4("glow_color").xyz();
    m.texture = tex;
    const bool grow = ctx.menuIs("erosion_mode", "grow");
    if (ero) {
        m.erosionTexture = ero;
        fx::applyErosion(ctx, m, lt.t, lt.age);
        if (grow) m.erosionThreshold = 1.0f - m.erosionThreshold;
    }

    SceneDecal& d = item.decal;
    d.normal = nrm;
    d.emissive = emis;
    d.normalStrength = std::clamp(ctx.f("normal_strength"), 0.0f, 8.0f);
    d.affectColor = ctx.b("affect_color");
    d.roughness = ctx.f("roughness");
    d.fadeIn = fadeIn;
    d.fadeOut = fadeOut;
    d.grow = grow;

    m.sources.texture = fx::upstreamName(ctx, 0);
    m.sources.decalNormal = fx::upstreamName(ctx, 1);
    m.sources.decalEmissive = fx::upstreamName(ctx, 2);
    m.sources.erosion = ero ? fx::upstreamName(ctx, 3) : "";
    item.sortPriority = ctx.i("sort_priority");

    // transform = T(position) * Rot(n, rotation) * Basis(X', n, Z') * S(size*s, depth, size*aspect*s)
    Vec3 n = ctx.v3("normal");
    n = length(n) > 1e-12f && std::isfinite(length(n)) ? normalize(n) : Vec3(0, 1, 0);
    const Vec3 ref = std::abs(n.x) > 0.99f ? Vec3(0, 0, 1) : Vec3(1, 0, 0);
    const Vec3 X = normalize(ref - n * dot(ref, n));
    const Vec3 Z = cross(X, n);
    Mat4 basis;
    basis.m[0] = X.x; basis.m[1] = X.y; basis.m[2] = X.z;
    basis.m[4] = n.x; basis.m[5] = n.y; basis.m[6] = n.z;
    basis.m[8] = Z.x; basis.m[9] = Z.y; basis.m[10] = Z.z;
    const float s = std::max(0.0f, ctx.f("size")) * std::max(0.0f, ctx.ramp("size_over_life").evalFloat(lt.t));
    const float aspect = std::max(1e-3f, ctx.f("aspect"));
    const float depth = std::clamp(ctx.f("projection_depth"), 0.001f, 1e4f);
    item.transform = Mat4::translate(ctx.v3("position")) * Mat4::rotateAxis(n, ctx.f("rotation") * kPi / 180.0f) * basis *
                     Mat4::scale(Vec3(s, depth, s * aspect));

    scene->items.push_back(std::move(item));
    ctx.setOutput(scene);
}

NodeTypeDef makeDecal() {
    NodeTypeDef d;
    d.name = "fx.decal";
    d.label = "FX Decal";
    d.category = "Effect/Layer";
    d.description =
        "Effect layer: a projected decal (UE Deferred Decal) — a box of size x size*aspect x projection_depth that paints its texture, "
        "normal map and glow onto the opaque surfaces inside it (ground, fx.mesh): scorch marks, cracks, splatter, burnt-in magic "
        "circles. Fade in / out in frames as UE's DecalComponent, erosion with a dissolve or grow (img.cracks growth) mode. Exports "
        "a Deferred Decal material plus placement and Niagara Decal Renderer steps (docs/spec/24-decals.md).";
    d.inputs = {imageIn("texture", true), imageIn("normal", true), imageIn("emissive", true), imageIn("erosion", true)};
    d.inputs[0].help = "Colour (RGB) and coverage (A); unconnected = soft disc. Use address clamp on its out.texture.";
    d.inputs[1].help = "Tangent-space normal map (DirectX, +G = +v, e.g. img.normalmap of img.cracks height).";
    d.inputs[2].help = "RGB multiplier of the glow (glow_color x glow); unconnected = 1.";
    d.inputs[3].help = "Erosion texture (R); with erosion_mode grow use img.cracks growth so the decal spreads from the centre.";
    d.outputs = {sceneOut()};
    d.params = fx::timeParams(60);
    for (ParamDef p : {
             P::Vec3("position", 0, 0, 0).range(-10, 10).tip("Centre of the decal box in metres (put it on the receiving surface)."),
             P::Vec3("normal", 0, 1, 0).range(-1, 1).tip("Surface the decal faces; it projects along -normal (0,1,0 = onto the ground)."),
             P::Float("rotation", 0).range(-180, 180).tip("Rotation about the normal in degrees (same sense as a horizontal sprite)."),
             P::Float("size", 2).range(0, 10).minHard(0).tip("Width (texture u) in metres."),
             P::Float("aspect", 1).range(0.1, 10).minHard(0.001).tip("Height (texture v) / width."),
             P::Ramp("size_over_life", Ramp::constant(1)).tip("Footprint scale over the normalised life (not the projection depth)."),
             P::Float("projection_depth", 1).range(0.05, 5).hardRange(0.001, 10000)
                 .tip("Full extent of the box along the normal in metres; receivers fade out towards both ends (UE depth fade)."),
             P::Color("tint", 1, 1, 1, 1).tip("Multiplies colour and opacity (linear; UE DecalColor)."),
             P::ColorRamp("color_over_life", Ramp::colorKeys({{0.0f, Vec4(1, 1, 1, 1)}, {1.0f, Vec4(1, 1, 1, 1)}}))
                 .tip("Colour multiplier over the normalised life (its alpha multiplies the opacity)."),
             P::Ramp("alpha_over_life", Ramp::constant(1)).tip("Opacity multiplier over the normalised life."),
             P::Float("fade_in", 0).range(0, 60).minHard(0).tip("Frames over which the decal fades in after start_frame (UE FadeInDuration)."),
             P::Float("fade_out", 10).range(0, 60).minHard(0).tip("Frames over which it fades out before the end of its life (UE FadeDuration)."),
             P::Bool("affect_color", true).tip("Off: the decal only changes the normal and adds glow (base colour untouched)."),
             P::Float("normal_strength", 1).range(0, 4).hardRange(0, 8).tip("Scales the normal map's x / y."),
             P::Float("roughness", -1).range(-1, 1).hardRange(-1, 1).tip("Export only: material Roughness (< 0: not written; the preview has no specular)."),
             P::Color("glow_color", 1, 0.35, 0.08, 1).tip("Colour of the emissive glow (lava, embers, magic)."),
             P::Float("glow", 0).range(0, 20).hardRange(0, 10000).tip("HDR glow strength (emissive = glow_color x glow x emissive texture)."),
             P::Ramp("glow_over_life", Ramp::constant(1)).tip("Glow multiplier over the normalised life (cooling: 1 -> 0)."),
         })
        d.params.push_back(std::move(p));
    for (ParamDef& p : fx::erosionParams()) d.params.push_back(std::move(p));
    d.params.push_back(P::Menu("erosion_mode", {"dissolve", "grow"}, 0)
                           .tip("dissolve: threshold = erosion_over_life (texels disappear); grow: threshold = 1 - erosion_over_life "
                                "(texels appear, e.g. cracks spreading along img.cracks growth)."));
    d.params.push_back(P::Int("sort_priority", 0).range(-10, 10).hardRange(-1000, 1000)
                           .tip("Overlapping decals with a higher priority draw later (on top; UE SortOrder)."));
    d.time = TimeBehavior::Dependent;
    d.cook = cookDecal;
    return d;
}
VFX_REGISTER_NODE(makeDecal);

} // namespace
} // namespace vfx

// fx.sprite — one or more billboards with an image or flipbook (fireball, flash, smoke puff).
// Spec: docs/spec/19-effect-preview.md §3 (REQ-FX-020)
#include "nodes/fx/fx_common.h"

namespace vfx {
namespace {

void cookSprite(CookContext& ctx) {
    const fx::LayerTime lt = fx::layerTime(ctx);
    auto scene = fx::emptyScene();
    if (!lt.visible) {
        ctx.setOutput(scene);
        return;
    }
    ImagePtr tex = fx::optImage(ctx, 0), mv = fx::optImage(ctx, 1), ero = fx::optImage(ctx, 2), sixP = fx::optImage(ctx, 3), sixN = fx::optImage(ctx, 4);
    if ((sixP != nullptr) != (sixN != nullptr)) ctx.warn("six-way lighting needs both sixway_positive and sixway_negative; ignoring the one connected");

    SceneItem item;
    item.name = ctx.node().name;
    item.layerType = "sprite";
    item.kind = SceneItemKind::Sprites;
    item.life = lt.t;
    item.age = lt.age;
    SceneMaterial& m = item.material;
    m.blend = fx::blendFromMenu(ctx);
    m.lit = ctx.b("lit");
    const Vec4 col = ctx.ramp("color_over_life").eval(lt.t);
    m.tint = ctx.v4("tint");
    m.emissive = std::max(0.0f, ctx.f("emissive") * ctx.ramp("emissive_over_life").evalFloat(lt.t));
    m.texture = tex;
    fx::applyFlipbook(ctx, m);
    if (mv && tex) m.motionVectors = mv;
    if (ero) {
        m.erosionTexture = ero;
        fx::applyErosion(ctx, m, lt.t, lt.age);
    }
    if (sixP && sixN) {
        m.sixWayPositive = sixP;
        m.sixWayNegative = sixN;
        m.emissionColor = ctx.v4("emission_color").xyz();
    }
    m.depthFade = std::max(0.0f, ctx.f("depth_fade"));
    m.refraction = std::max(0.0f, ctx.f("refraction"));
    m.sources.texture = fx::upstreamName(ctx, 0);
    m.sources.motionVectors = mv ? fx::upstreamName(ctx, 1) : "";
    m.sources.erosion = ero ? fx::upstreamName(ctx, 2) : "";
    m.sources.sixWayPositive = fx::upstreamName(ctx, 3);
    m.sources.sixWayNegative = fx::upstreamName(ctx, 4);
    fx::applyFlow(ctx, m, lt, 5);
    item.sortPriority = ctx.i("sort_priority");
    item.aspect = std::max(1e-3f, ctx.f("aspect"));
    if (ctx.menuIs("facing", "velocity")) item.facing = SpriteFacing::Velocity;
    else if (ctx.menuIs("facing", "horizontal")) item.facing = SpriteFacing::Horizontal;
    item.stretch = std::max(0.0f, ctx.f("stretch"));

    const int count = std::clamp(ctx.i("count"), 0, 100000);
    const int seed = ctx.i("seed");
    const Vec3 pos = ctx.v3("position"), spread = ctx.v3("spread"), vel = ctx.v3("velocity");
    const float size = std::max(0.0f, ctx.f("size")) * ctx.ramp("size_over_life").evalFloat(lt.t);
    const float sizeRand = std::clamp(ctx.f("size_random"), 0.0f, 1.0f);
    const float rot = ctx.f("rotation"), rotRand = ctx.f("rotation_random"), spin = ctx.f("rotation_speed");
    const float alpha = col.w * ctx.ramp("alpha_over_life").evalFloat(lt.t);
    const float cellOffset = ctx.f("frame_random");
    const int cells = m.subUVColumns * m.subUVRows;
    const float baseFrame = fx::flipbookFrame(ctx, cells, lt.t, lt.age);

    auto g = std::make_shared<Geometry>();
    Attribute &ps = g->points.addFloat("pscale"), &cd = g->points.addFloat("Cd", 3), &al = g->points.addFloat("Alpha"),
              &vv = g->points.addFloat("v", 3), &sr = g->points.addFloat("spriterot"), &fr = g->points.addFloat("frame");
    for (int i = 0; i < count; ++i) {
        const uint32_t s = (uint32_t)seed;
        const Vec3 off((rand01(i, s, 1) - 0.5f) * spread.x, (rand01(i, s, 2) - 0.5f) * spread.y, (rand01(i, s, 3) - 0.5f) * spread.z);
        const int p = g->addPoint(pos + off + vel * lt.age);
        ps.setFloat((size_t)p, 0.5f * size * (1.0f + sizeRand * (2.0f * rand01(i, s, 4) - 1.0f)));
        cd.setVec3((size_t)p, col.xyz());
        al.setFloat((size_t)p, alpha);
        vv.setVec3((size_t)p, vel);
        sr.setFloat((size_t)p, rot + rotRand * (2.0f * rand01(i, s, 5) - 1.0f) + spin * lt.age);
        float f = baseFrame + std::floor(cellOffset * rand01(i, s, 6));
        if (cells > 0 && cellOffset > 0) f = ctx.menuIs("frame_mode", "rate") && ctx.b("loop_frames") ? wrapf(f, (float)cells) : std::min(f, (float)(cells - 1));
        fr.setFloat((size_t)p, f);
    }
    item.geometry = g;
    scene->items.push_back(std::move(item));
    ctx.setOutput(scene);
}

NodeTypeDef makeSprite() {
    NodeTypeDef d;
    d.name = "fx.sprite";
    d.label = "FX Sprite";
    d.category = "Effect/Layer";
    d.description =
        "Effect layer: one or more billboards showing an image or a SubUV flipbook (fireball, flash, smoke puff, glow) with size, "
        "colour, alpha and emissive over the layer's life, blend mode, soft-particle depth fade and optional erosion, motion-vector "
        "frame blending, six-way lighting and a flow map that moves the texture (fluid motion). Outputs a scene; combine layers with fx.merge, time them with start_frame / "
        "fx.timeshift and view them with fx.scene or img.renderscene.";
    d.inputs = {imageIn("texture", true), imageIn("motion_vectors", true), imageIn("erosion", true), imageIn("sixway_positive", true),
                imageIn("sixway_negative", true), imageIn("flowmap", true)};
    d.inputs[0].help = "Colour (RGBA) image or flipbook atlas; unconnected = soft disc.";
    d.inputs[1].help = "Motion-vector atlas of the flipbook (out.flipbook layout) for motion-vector frame blending.";
    d.inputs[2].help = "Erosion (dissolve) texture; its R channel is compared with erosion_over_life.";
    d.inputs[3].help = "Six-way lightmap (R right, G up, B back, A opacity), img.rendervolume sixway_positive flipbook.";
    d.inputs[4].help = "Six-way lightmap (R left, G down, B front, A emission), img.rendervolume sixway_negative flipbook.";
    d.inputs[5].help = "Flow map (RG = 0.5 + 0.5 v, +G = down; optional B = phase noise 0..1, img.flowmap): moves the base and / or erosion texture along the vectors (two-phase flow, flow_* parameters). Flipbooks and six-way maps are not flowed.";
    d.outputs = {sceneOut()};
    d.params = fx::timeParams(30);
    for (ParamDef p : {
             P::Int("count", 1).range(1, 64).hardRange(0, 100000).tip("Number of billboards."),
             P::Int("seed", 0).range(0, 100).tip("Random seed for spread, size, rotation and frame variation."),
             P::Vec3("position", 0, 1, 0).range(-10, 10).tip("Centre in metres."),
             P::Vec3("spread", 0, 0, 0).range(0, 10).minHard(0).tip("Size of the box (metres) the billboards are scattered in."),
             P::Vec3("velocity", 0, 0, 0).range(-10, 10).tip("Drift in m/s over the life (also the direction for facing = velocity)."),
             P::Float("size", 1).range(0, 10).minHard(0).tip("Width in metres (pscale = size / 2)."),
             P::Ramp("size_over_life", Ramp::constant(1)).tip("Size multiplier over the normalised life (e.g. 0.3 -> 1 expands)."),
             P::Float("size_random", 0).hardRange(0, 1).tip("Random size variation per billboard (fraction)."),
             P::Float("aspect", 1).range(0.1, 10).minHard(0.001).tip("Height / width of the quad."),
             P::Float("rotation", 0).range(-180, 180).tip("Rotation in degrees (counter-clockwise on screen)."),
             P::Float("rotation_random", 0).range(0, 180).minHard(0).tip("Random rotation range +- degrees per billboard."),
             P::Float("rotation_speed", 0).range(-360, 360).tip("Spin in degrees per second."),
             P::Menu("facing", {"camera", "velocity", "horizontal"}, 0)
                 .tip("camera: faces the view; velocity: long axis along velocity (stretched); horizontal: flat on the ground (decals, ground rings)."),
             P::Float("stretch", 0).range(0, 1).minHard(0).tip("facing = velocity: extra half length = 0.5 x stretch x speed (seconds)."),
             fx::blendParam(1),
         })
        d.params.push_back(std::move(p));
    for (ParamDef& p : fx::lookParams()) d.params.push_back(std::move(p));
    for (ParamDef& p : fx::flipbookParams(false)) d.params.push_back(std::move(p));
    d.params.push_back(P::Float("frame_random", 0).range(0, 64).minHard(0).tip("Random whole-cell offset per billboard (0..value cells)."));
    for (ParamDef& p : fx::erosionParams()) d.params.push_back(std::move(p));
    for (ParamDef& p : fx::flowParams()) d.params.push_back(std::move(p));
    d.params.push_back(P::Color("emission_color", 1, 0.45, 0.1, 1).tip("Six-way: colour of the emission stored in sixway_negative.A."));
    d.params.push_back(P::Float("refraction", 0).range(0, 0.5).hardRange(0, 10)
                           .tip("Heat haze: shifts the opaque scene behind the sprite (fraction of 0.1 x image height per unit)."));
    d.time = TimeBehavior::Dependent; // visibility and every *_over_life ramp follow the current frame
    d.cook = cookSprite;
    return d;
}
VFX_REGISTER_NODE(makeSprite);

} // namespace
} // namespace vfx

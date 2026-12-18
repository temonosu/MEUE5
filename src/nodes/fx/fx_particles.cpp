// fx.particles — draws an animated point cloud (sim.particles) as sprites, velocity streaks or mesh copies.
// Spec: docs/spec/19-effect-preview.md §3 (REQ-FX-021)
#include "nodes/fx/fx_common.h"

namespace vfx {
namespace {

const Attribute* floatAttr(const Geometry& g, const char* name, int minTuple = 1) {
    const Attribute* a = g.points.find(name);
    return a && a->type == AttribType::Float && !a->f.empty() && a->tupleSize >= minTuple ? a : nullptr;
}

void cookParticles(CookContext& ctx) {
    const fx::LayerTime lt = fx::layerTime(ctx);
    auto scene = fx::emptyScene();
    if (!lt.visible) {
        ctx.setOutput(scene);
        return;
    }
    GeometryPtr src = ctx.geo(0);
    ImagePtr tex = fx::optImage(ctx, 1), mv = fx::optImage(ctx, 2);
    const bool meshMode = ctx.menuIs("render", "mesh");
    GeometryPtr inst = meshMode && ctx.hasInput(3) ? ctx.geo(3) : nullptr;
    if (meshMode && (!inst || inst->primCount() == 0)) ctx.fail("render = mesh needs a mesh with polygons on the 'mesh' input (debris pieces)");

    SceneItem item;
    item.name = ctx.node().name;
    item.layerType = "particles";
    item.life = lt.t;
    item.age = lt.age;
    SceneMaterial& m = item.material;
    m.blend = fx::blendFromMenu(ctx);
    m.lit = ctx.b("lit");
    m.tint = ctx.v4("tint");
    const Vec4 layerCol = ctx.ramp("color_over_life").eval(lt.t);
    m.tint = m.tint * layerCol;
    m.tint.w *= ctx.ramp("alpha_over_life").evalFloat(lt.t);
    m.emissive = std::max(0.0f, ctx.f("emissive") * ctx.ramp("emissive_over_life").evalFloat(lt.t));
    m.texture = tex;
    fx::applyFlipbook(ctx, m);
    if (mv && tex) m.motionVectors = mv;
    m.depthFade = std::max(0.0f, ctx.f("depth_fade"));
    m.doubleSided = true;
    m.sources.geometry = fx::upstreamName(ctx, 0);
    m.sources.texture = fx::upstreamName(ctx, 1);
    m.sources.motionVectors = mv ? fx::upstreamName(ctx, 2) : "";
    m.sources.instanceMesh = meshMode ? fx::upstreamName(ctx, 3) : "";
    item.sortPriority = ctx.i("sort_priority");
    item.aspect = std::max(1e-3f, ctx.f("aspect"));
    item.stretch = std::max(0.0f, ctx.f("stretch"));
    if (ctx.menuIs("facing", "velocity")) item.facing = SpriteFacing::Velocity;
    else if (ctx.menuIs("facing", "horizontal")) item.facing = SpriteFacing::Horizontal;

    const Geometry& g = *src;
    const size_t np = g.pointCount();
    const Attribute *Cd = floatAttr(g, "Cd"), *Alpha = floatAttr(g, "Alpha"), *pscale = floatAttr(g, "pscale"), *vel = floatAttr(g, "v", 3),
                    *nage = floatAttr(g, "nage"), *age = floatAttr(g, "age"), *life = floatAttr(g, "life"), *frameA = floatAttr(g, "frame");
    const Attribute* idA = g.points.find("id");
    if (idA && (idA->type != AttribType::Int || idA->i.empty())) idA = nullptr;
    const Ramp &sizeR = ctx.ramp("size_over_life"), &colR = ctx.ramp("particle_color"), &alphaR = ctx.ramp("particle_alpha");
    const float sizeScale = std::max(0.0f, ctx.f("size_scale")), defSize = std::max(0.0f, ctx.f("default_size"));
    const bool usePointColor = ctx.b("use_point_color");
    const float rotRand = ctx.f("rotation_random"), spin = ctx.f("spin");
    const int seed = ctx.i("seed");
    const int cells = m.subUVColumns * m.subUVRows;
    const float last = (float)std::max(0, cells - 1);
    const float off = ctx.f("frame"), rate = std::max(0.0f, ctx.f("frame_rate"));
    const bool loopFrames = ctx.b("loop_frames");
    const int fmode = ctx.menu("frame_mode"); // over_life, rate, fixed, random, attribute

    struct Pt {
        Vec3 p, v;
        float ps, a, rot, frame, ageS;
        Vec3 c;
        uint32_t id;
    };
    std::vector<Pt> pts;
    pts.reserve(np);
    for (size_t i = 0; i < np; ++i) {
        Pt q;
        q.p = g.P(i);
        q.id = idA ? (uint32_t)idA->i[i] : (uint32_t)i;
        float n = 0.0f;
        q.ageS = age ? age->getFloat(i) : 0.0f;
        if (nage) n = nage->getFloat(i);
        else if (age && life) n = q.ageS / std::max(1e-6f, life->getFloat(i));
        n = saturate(std::isfinite(n) ? n : 0.0f);
        q.ps = (pscale ? pscale->getFloat(i) : defSize) * sizeScale * sizeR.evalFloat(n);
        const Vec4 rc = colR.eval(n);
        q.c = (usePointColor && Cd ? (Cd->tupleSize >= 3 ? Cd->getVec3(i) : Vec3(Cd->getFloat(i))) : Vec3(1.0f)) * rc.xyz();
        q.a = (usePointColor && Alpha ? Alpha->getFloat(i) : 1.0f) * rc.w * alphaR.evalFloat(n);
        q.v = vel ? vel->getVec3(i) : Vec3(0);
        q.rot = rotRand * (2.0f * rand01(q.id, (uint32_t)seed, 11) - 1.0f) + spin * q.ageS;
        float f;
        switch (fmode) {
            case 1: f = off + q.ageS * rate; f = loopFrames && cells > 0 ? wrapf(f, (float)cells) : std::clamp(f, 0.0f, last); break;
            case 2: f = std::clamp(off, 0.0f, last); break;
            case 3: f = std::min(last, std::floor(rand01(q.id, (uint32_t)seed, 12) * (float)cells)); break;
            case 4: f = frameA ? frameA->getFloat(i) : off; break;
            default: f = std::clamp(off + n * last, 0.0f, last); break;
        }
        q.frame = f;
        if (!(q.ps > 0) || !(q.a > 0)) continue;
        pts.push_back(q);
    }

    if (!meshMode) {
        item.kind = SceneItemKind::Sprites;
        auto out = std::make_shared<Geometry>();
        out->addPoints(pts.size());
        Attribute &ps = out->points.addFloat("pscale"), &cd = out->points.addFloat("Cd", 3), &al = out->points.addFloat("Alpha"),
                  &vv = out->points.addFloat("v", 3), &sr = out->points.addFloat("spriterot"), &fr = out->points.addFloat("frame");
        Attribute& id = out->points.addInt("id");
        for (size_t k = 0; k < pts.size(); ++k) {
            out->setP(k, pts[k].p);
            ps.setFloat(k, pts[k].ps);
            cd.setVec3(k, pts[k].c);
            al.setFloat(k, pts[k].a);
            vv.setVec3(k, pts[k].v);
            sr.setFloat(k, pts[k].rot);
            fr.setFloat(k, pts[k].frame);
            id.i[k] = (int32_t)pts[k].id;
        }
        item.geometry = out;
    } else {
        item.kind = SceneItemKind::Mesh;
        const size_t maxInst = (size_t)std::clamp(ctx.i("max_instances"), 0, 200000);
        if (pts.size() > maxInst) ctx.warn("drawing only " + std::to_string(maxInst) + " of " + std::to_string(pts.size()) + " instances (max_instances)");
        const float instScale = ctx.f("instance_scale");
        auto out = std::make_shared<Geometry>();
        Geometry piece = *inst;
        piece.points.addFloat("Cd", 3, 1.0f);
        piece.points.addFloat("Alpha", 1, 1.0f);
        if (!piece.findPointOrVertex("N")) piece.computePointNormals();
        for (size_t k = 0; k < std::min(maxInst, pts.size()); ++k) {
            const Pt& q = pts[k];
            Vec3 axis(2 * rand01(q.id, (uint32_t)seed, 13) - 1, 2 * rand01(q.id, (uint32_t)seed, 14) - 1, 2 * rand01(q.id, (uint32_t)seed, 15) - 1);
            if (length(axis) < 1e-3f) axis = Vec3(0, 1, 0);
            const float ang = (rand01(q.id, (uint32_t)seed, 16) * 360.0f + spin * q.ageS) * kDegToRad;
            const float s = q.ps * instScale;
            const Mat4 M = Mat4::translate(q.p) * Mat4::rotateAxis(normalize(axis), ang) * Mat4::scale(Vec3(s));
            Geometry c = piece;
            c.transform(M);
            Attribute* cd = c.points.find("Cd");
            Attribute* al = c.points.find("Alpha");
            for (size_t i = 0; i < c.pointCount(); ++i) {
                cd->setVec3(i, cd->getVec3(i) * q.c);
                al->setFloat(i, al->getFloat(i) * q.a);
            }
            out->merge(c);
        }
        item.geometry = out;
    }
    scene->items.push_back(std::move(item));
    ctx.setOutput(scene);
}

NodeTypeDef makeParticles() {
    NodeTypeDef d;
    d.name = "fx.particles";
    d.label = "FX Particles";
    d.category = "Effect/Layer";
    d.description =
        "Effect layer: draws an animated point cloud (sim.particles: P, v, Cd, Alpha, pscale, age/life/nage, id) as textured or "
        "soft-dot sprites, velocity-aligned streaks (sparks) or instanced copies of a mesh (debris), with per-particle flipbook "
        "frame and size / colour / alpha multipliers over each particle's normalised age. Outputs a scene.";
    d.inputs = {geoIn("points"), imageIn("texture", true), imageIn("motion_vectors", true), geoIn("mesh", true)};
    d.inputs[0].help = "Particles (points). Usually an animated simulation.";
    d.inputs[1].help = "Sprite image or flipbook; unconnected = soft dot.";
    d.inputs[2].help = "Motion-vector atlas of the flipbook.";
    d.inputs[3].help = "Mesh copied onto every particle when render = mesh.";
    d.outputs = {sceneOut()};
    d.params = fx::timeParams(100000);
    for (ParamDef p : {
             P::Menu("render", {"sprites", "mesh"}, 0).tip("sprites: one billboard per particle; mesh: a copy of the mesh input per particle (debris)."),
             P::Menu("facing", {"camera", "velocity", "horizontal"}, 0)
                 .tip("camera: billboards; velocity: streaks along v (sparks), length grows with speed x stretch; horizontal: flat on the ground."),
             P::Float("stretch", 0.04).range(0, 0.5).minHard(0).tip("facing = velocity: extra half length = 0.5 x stretch x speed (seconds of travel)."),
             P::Float("aspect", 1).range(0.05, 10).minHard(0.001).tip("Quad height / width (velocity: width / length of the streak)."),
             P::Float("size_scale", 1).range(0, 10).minHard(0).tip("Multiplies pscale (pscale = half width in metres)."),
             P::Float("default_size", 0.05).range(0, 1).minHard(0).tip("pscale used when the points have none."),
             P::Ramp("size_over_life", Ramp::constant(1)).tip("Size multiplier over each particle's normalised age (nage)."),
             P::ColorRamp("particle_color", Ramp::colorKeys({{0.0f, Vec4(1, 1, 1, 1)}, {1.0f, Vec4(1, 1, 1, 1)}}))
                 .tip("Colour multiplier over each particle's nage (alpha multiplies too), e.g. white-hot -> orange -> red."),
             P::Ramp("particle_alpha", Ramp::constant(1)).tip("Alpha multiplier over each particle's nage."),
             P::Bool("use_point_color", true).tip("Multiply by the points' Cd and Alpha."),
             P::Float("rotation_random", 180).range(0, 180).minHard(0).tip("Random sprite / instance rotation +- degrees (by id)."),
             P::Float("spin", 0).range(-720, 720).tip("Rotation speed in degrees per second of particle age."),
             P::Int("seed", 0).range(0, 100).tip("Seed of the per-particle random rotation and frame."),
             P::Float("instance_scale", 1).range(0, 20).minHard(0).tip("render = mesh: instance scale = pscale x instance_scale."),
             P::Int("max_instances", 20000).hardRange(0, 200000).tip("render = mesh: at most this many copies are drawn."),
             fx::blendParam(2),
         })
        d.params.push_back(std::move(p));
    for (ParamDef& p : fx::lookParams()) d.params.push_back(std::move(p));
    for (ParamDef& p : fx::flipbookParams(true)) d.params.push_back(std::move(p));
    d.time = TimeBehavior::Dependent; // visibility and every *_over_life ramp follow the current frame
    d.cook = cookParticles;
    return d;
}
VFX_REGISTER_NODE(makeParticles);

} // namespace
} // namespace vfx

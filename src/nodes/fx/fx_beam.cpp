// fx.beam — a beam between two points (laser, energy beam, electric arc): time-coherent noise jitter with
// pinned endpoints, several strands, sag and held flicker, drawn as ribbons (Niagara Dynamic Beam).
// Spec: docs/spec/23-ribbons.md §3.5, §4.2 (REQ-RIB-017)
#include "core/noise.h"
#include "nodes/fx/fx_ribbon_common.h"

namespace vfx {
namespace {

void cookBeam(CookContext& ctx) {
    const fx::LayerTime lt = fx::layerTime(ctx);
    auto scene = fx::emptyScene();
    if (!lt.visible) {
        ctx.setOutput(0, scene);
        ctx.setOutput(1, std::make_shared<Geometry>());
        return;
    }
    const fx::RibbonFacingDefaults fd = fx::ribbonFacingDefaults(ctx);
    const Vec3 start = ctx.v3("start"), end = ctx.v3("end");
    const int points = std::clamp(ctx.i("points"), 2, 4096);
    const int strands = std::clamp(ctx.i("strands"), 1, 64);
    const uint32_t seed = (uint32_t)ctx.i("seed");
    const float amp = std::max(0.0f, ctx.f("jitter_amplitude")), freq = ctx.f("jitter_frequency"), speed = ctx.f("jitter_speed");
    const float sag = ctx.f("sag");
    const bool flicker = ctx.menuIs("jitter_mode", "flicker");
    // Noise time: seconds x speed (smooth), or a new shape every flicker_rate frames (held in between).
    float tau;
    if (flicker) {
        const double rate = std::max(1e-3f, ctx.f("flicker_rate"));
        tau = (float)std::floor((ctx.frame() - ctx.params().d("start_frame")) / rate + 1e-6) * 7.13f;
    } else {
        tau = lt.age * speed;
    }
    const Vec3 dir = end - start;
    Vec3 e1 = cross(dir, Vec3(0, 1, 0));
    e1 = length(e1) > 1e-6f ? normalize(e1) : Vec3(1, 0, 0);
    Vec3 e2 = normalize(cross(e1, dir));
    if (length2(e2) < 0.25f) e2 = Vec3(0, 0, 1);

    std::vector<RibbonPath> paths((size_t)strands);
    for (int j = 0; j < strands; ++j) {
        RibbonPath& path = paths[(size_t)j];
        path.resize((size_t)points);
        for (int i = 0; i < points; ++i) {
            const float t = (float)i / (float)(points - 1);
            Vec3 p = lerp(start, end, t) - Vec3(0, 1, 0) * (sag * 4.0f * t * (1.0f - t));
            if (amp > 0) {
                const float x = t * freq + 17.3f * (float)j;
                Vec3 off = e1 * perlin2(x, tau, 0, 0, seed) + e2 * perlin2(x + 101.0f, tau, 0, 0, seed);
                const float l = length(off);
                if (l > 1.0f) off = off / l; // the deviation never exceeds the amplitude
                p += off * (amp * std::sin(kPi * t));
            }
            RibbonPathPoint& q = path[(size_t)i];
            q.p = p;
            q.n = fd.n;
            q.side = fd.side;
            q.nage = -1.0f;
        }
    }
    fx::RibbonSourceInfo src;
    src.source = "beam";
    src.beamStart = start;
    src.beamEnd = end;
    SceneItem item;
    item.name = ctx.node().name;
    item.layerType = "beam";
    fx::finishRibbons(ctx, paths, lt, src, item);
    fx::applyRibbonMaterial(ctx, item, lt, -1, 0, 1, 2, 3);
    ctx.setOutput(1, fx::bakeRibbonGeometry(item, ctx.v3("bake_view")));
    scene->items.push_back(std::move(item));
    ctx.setOutput(0, scene);
}

NodeTypeDef makeBeam() {
    NodeTypeDef d;
    d.name = "fx.beam";
    d.label = "FX Beam";
    d.category = "Effect/Layer";
    d.description =
        "Effect layer: a beam between two points (laser, energy beam, electric arc; Niagara Dynamic Beam) drawn as camera-facing "
        "ribbons, with time-coherent noise jitter that keeps the endpoints pinned, several strands, sag, and a flicker mode that "
        "holds each random shape for a few frames. Same width / colour / UV / material controls as fx.ribbon, including the flow map (flowing energy).";
    d.inputs = {imageIn("texture", true), imageIn("erosion", true), imageIn("distortion", true), imageIn("flowmap", true)};
    d.inputs[0].help = "Base colour (RGBA) texture; u runs from start to end, v across the beam. Unconnected = soft band.";
    d.inputs[1].help = "Erosion (dissolve) texture; R is compared with erosion_over_life.";
    d.inputs[2].help = "Distortion texture: RG (0.5 = none) offsets the base and erosion UVs.";
    d.inputs[3].help = "Flow map (RG = 0.5 + 0.5 v, +G = down; optional B = phase noise 0..1, img.flowmap): moves the base and / or erosion texture along the vectors (two-phase flow, flow_* parameters). Flipbooks and six-way maps are not flowed.";
    d.outputs = {sceneOut(), geoOut("geometry")};
    d.params = fx::timeParams(60);
    for (ParamDef p : {
             P::Vec3("start", 0, 1, 0).range(-10, 10).tip("Start point of the beam in metres (UE Beam Start)."),
             P::Vec3("end", 3, 1, 0).range(-10, 10).tip("End point of the beam in metres (UE Beam End)."),
             P::Int("points", 32).hardRange(2, 4096).tip("Points per strand from start to end."),
             P::Int("strands", 1).hardRange(1, 64).tip("Number of independent strands (electric arcs: 2-4)."),
             P::Int("seed", 0).range(0, 100).tip("Seed of the jitter noise."),
             P::Float("jitter_amplitude", 0.1).range(0, 1).minHard(0).tip("Largest sideways displacement in metres (at the middle; the endpoints stay pinned)."),
             P::Float("jitter_frequency", 2).range(0, 20).tip("Noise cycles along the beam (higher = more kinks)."),
             P::Float("jitter_speed", 4).range(0, 30).tip("jitter_mode = smooth: noise cycles per second (the shape flows)."),
             P::Menu("jitter_mode", {"smooth", "flicker"}, 0)
                 .tip("smooth: the shape changes continuously; flicker: a new random shape every flicker_rate frames, held in between (electric arcs)."),
             P::Float("flicker_rate", 2).range(1, 10).minHard(0.001).tip("jitter_mode = flicker: frames each shape is held.").showIf("jitter_mode==flicker"),
             P::Float("sag", 0).range(-2, 2).tip("Downward bend of the middle in metres (parabola; cables, heavy energy streams)."),
         })
        d.params.push_back(std::move(p));
    for (ParamDef& p : fx::ribbonShapeParams({}, false)) d.params.push_back(std::move(p));
    for (ParamDef& p : fx::ribbonUvParams()) d.params.push_back(std::move(p));
    for (ParamDef& p : fx::ribbonPathParams()) d.params.push_back(std::move(p));
    for (ParamDef& p : fx::ribbonMaterialParams()) d.params.push_back(std::move(p));
    d.time = TimeBehavior::Dependent;
    d.cook = cookBeam;
    return d;
}
VFX_REGISTER_NODE(makeBeam);

} // namespace
} // namespace vfx

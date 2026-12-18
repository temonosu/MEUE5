// fx.volume — a ray-marched volume layer (smoke, steam, fire from sim.smoke3d) in the composed effect.
// Spec: docs/spec/26-fx-volume.md §3 (REQ-FXVOL-001..003); rendering §4, export §5.
#include "nodes/fx/fx_common.h"
#include "render/volume_params.h"

#include <cmath>

namespace vfx {
namespace {

bool sameGrid(const Volume& a, const Volume& b) {
    return a.nx == b.nx && a.ny == b.ny && a.nz == b.nz && a.components == b.components && a.bmin.x == b.bmin.x &&
           a.bmin.y == b.bmin.y && a.bmin.z == b.bmin.z && a.bmax.x == b.bmax.x && a.bmax.y == b.bmax.y && a.bmax.z == b.bmax.z &&
           a.data.size() == b.data.size();
}

// The input volume at input frame `fin`. A fractional frame with `blend` lerps the voxels of the two neighbouring
// whole frames when their grids match (otherwise the earlier frame is used).
VolumePtr inputAt(CookContext& ctx, int port, double fin, bool blend) {
    if (!ctx.hasInput(port)) return nullptr;
    const double f0 = std::floor(fin);
    if (blend && std::abs(fin - std::round(fin)) > 1e-6) {
        VolumePtr a = ctx.volumeAt(port, f0);
        VolumePtr b = ctx.volumeAt(port, f0 + 1.0);
        if (!a || !b || a->empty() || b->empty() || !sameGrid(*a, *b)) return a;
        auto v = std::make_shared<Volume>(*a);
        const float w = (float)(fin - f0);
        for (size_t i = 0; i < v->data.size(); ++i) v->data[i] = a->data[i] + (b->data[i] - a->data[i]) * w;
        return v;
    }
    return ctx.volumeAt(port, fin);
}

void cookVolume(CookContext& ctx) {
    const fx::LayerTime lt = fx::layerTime(ctx);
    auto scene = fx::emptyScene();
    if (!lt.visible) {
        ctx.setOutput(scene);
        return;
    }
    // Input frame (§3.2): the scene frame, or the layer's own clock.
    double fin = ctx.frame();
    if (ctx.menuIs("input_frame_mode", "layer")) {
        const double speed = std::clamp(ctx.params().d("input_speed"), -100.0, 100.0);
        fin = ctx.params().d("input_start") + (ctx.frame() - ctx.params().d("start_frame")) * speed;
    }
    if (!std::isfinite(fin)) fin = ctx.frame();
    const bool blend = ctx.b("input_blend");
    VolumePtr density = inputAt(ctx, 0, fin, blend);
    VolumePtr temperature = inputAt(ctx, 1, fin, blend);
    VolumePtr flame = inputAt(ctx, 2, fin, blend);
    if (!density || density->empty()) {
        ctx.warn("the density input is empty at input frame " + std::to_string(fin) + " (nothing to draw)");
        ctx.setOutput(scene);
        return;
    }
    if (density->components != 1) ctx.fail("density must be a scalar volume (sim.smoke3d density)");
    if (temperature && temperature->components != 1) {
        ctx.warn("the temperature input is a vector volume and is ignored (connect a scalar temperature)");
        temperature = nullptr;
    }
    if (flame && flame->components != 1) {
        ctx.warn("the flame input is a vector volume and is ignored (connect a scalar flame)");
        flame = nullptr;
    }
    if (temperature && temperature->empty()) temperature = nullptr;
    if (flame && flame->empty()) flame = nullptr;

    SceneItem item;
    item.name = ctx.node().name;
    item.layerType = "volume";
    item.kind = SceneItemKind::Volume;
    item.life = lt.t;
    item.age = lt.age;
    item.material.blend = SceneBlend::Premultiplied; // summaries only: volumes composite as premultiplied radiance

    // Placement (§3.3): T(translate + pivot) R S T(-pivot); identity keeps the volume where it was simulated.
    const Vec3 bmin = density->bmin, bmax = density->bmax;
    Vec3 pivot(0);
    if (ctx.menuIs("pivot", "center")) pivot = (bmin + bmax) * 0.5f;
    else if (ctx.menuIs("pivot", "bottom_center")) pivot = Vec3((bmin.x + bmax.x) * 0.5f, bmin.y, (bmin.z + bmax.z) * 0.5f);
    const float us = ctx.f("uniform_scale");
    item.transform = Mat4::trs(ctx.v3("translate"), ctx.v3("rotate"), ctx.v3("scale") * us, pivot);

    auto vol = std::make_shared<SceneVolume>();
    vol->density = density;
    vol->temperature = temperature;
    vol->flame = flame;
    SceneVolumeShading& sh = vol->shading;
    auto finite = [](float v, float fb) { return std::isfinite(v) ? v : fb; };
    sh.densityScale = std::max(0.0f, finite(ctx.f("density_scale"), 0.0f));
    sh.shadowDensity = std::max(0.0f, finite(ctx.f("shadow_density"), 1.0f));
    sh.steps = clampT(ctx.i("steps"), 1, 1024);
    sh.shadowSteps = clampT(ctx.i("shadow_steps"), 1, 256);
    const Vec4 col = ctx.ramp("color_over_life").eval(lt.t);
    sh.albedo = volparams::nonNeg3(ctx.v4("albedo").xyz() * col.xyz());
    sh.ambientScale = std::max(0.0f, finite(ctx.f("ambient_scale"), 1.0f));
    sh.emissionRamp = ctx.ramp("emission_ramp");
    sh.emissionScale = std::max(0.0f, finite(ctx.f("emission_scale"), 1.0f));
    sh.flameColor = volparams::nonNeg3(ctx.v4("flame_color").xyz());
    sh.flameIntensity = std::max(0.0f, finite(ctx.f("flame_intensity"), 0.0f));
    readVolumeQuality(ctx, sh);
    SceneVolumeToon& t = sh.toon;
    t.enabled = ctx.menuIs("shading", "toon");
    readVolumeToon(ctx, t);
    vol->densityMul = std::max(0.0f, finite(col.w * ctx.ramp("alpha_over_life").evalFloat(lt.t), 0.0f));
    vol->emissiveMul = std::max(0.0f, finite(ctx.f("emissive") * ctx.ramp("emissive_over_life").evalFloat(lt.t), 0.0f));
    vol->inputFrame = fin;
    vol->densitySource = fx::upstreamName(ctx, 0);
    vol->temperatureSource = temperature ? fx::upstreamName(ctx, 1) : "";
    vol->flameSource = flame ? fx::upstreamName(ctx, 2) : "";
    SceneVolumeExport& ex = vol->exportSettings;
    ex.ueOutput = clampT(ctx.menu("ue_output"), 0, 2);
    ex.halfPrecision = ctx.menuIs("vdb_precision", "half");
    ex.clip = std::max(0.0f, finite(ctx.f("vdb_clip"), 0.001f));
    ex.columns = clampT(ctx.i("flipbook_columns"), 1, 16);
    ex.rows = clampT(ctx.i("flipbook_rows"), 1, 16);
    ex.cell = clampT(ctx.i("flipbook_cell"), 16, 1024);
    ex.supersample = clampT(ctx.i("flipbook_supersample"), 1, 4);
    item.volume = vol;

    scene->items.push_back(std::move(item));
    ctx.setOutput(scene);
}

NodeTypeDef makeVolume() {
    NodeTypeDef d;
    d.name = "fx.volume";
    d.label = "FX Volume";
    d.category = "Effect/Layer";
    d.description =
        "Effect layer: a ray-marched density volume (smoke, steam, fire from sim.smoke3d with temperature / flame) composed with "
        "the other layers — lit by the scene's lights (up to 4 per volume, with self-shadowing), held out by opaque geometry, "
        "ordered with translucent layers per fx.scene volume_translucency. Placement (translate / rotate / scale) moves the "
        "simulated volume; extinction is per metre of the volume's own space. out.effect exports it as a Heterogeneous Volume "
        "(OpenVDB sequence + Volume material + placement steps) and / or a SubUV flipbook sprite (ue_output) "
        "(docs/spec/26-fx-volume.md).";
    d.inputs = {volumeIn("density"), volumeIn("temperature", true), volumeIn("flame", true)};
    d.inputs[0].help = "Scalar density (sim.smoke3d density, vol.noise, ...). Its bounds are the volume's local box.";
    d.inputs[1].help = "Scalar temperature: emission through emission_ramp (or black-body); also the fire light.";
    d.inputs[2].help = "Scalar flame (sim.smoke3d combustion): emission flame_color x flame_intensity x flame.";
    d.outputs = {sceneOut()};
    d.params = fx::timeParams(64);
    for (ParamDef p : {
             // ---- input timing (§3.2)
             P::Menu("input_frame_mode", {"scene", "layer"}, 0)
                 .tip("scene: the inputs are cooked at the scene frame (a sim plays in scene time). layer: input frame = input_start + "
                      "(frame - start_frame) x input_speed (replay, slow motion or a held frame of the sim inside the layer's life)."),
             P::Float("input_start", 0).range(0, 120).hardRange(-100000, 100000).tip("layer mode: input frame at start_frame.").showIf("input_frame_mode==layer"),
             P::Float("input_speed", 1).range(-4, 4).hardRange(-100, 100).tip("layer mode: input frames per layer frame (0 = hold, 0.5 = half speed).").showIf("input_frame_mode==layer"),
             P::Bool("input_blend", true).tip("A fractional input frame blends the voxels of the two neighbouring frames (when their grids match)."),
             // ---- placement (§3.3)
             P::Vec3("translate", 0, 0, 0).range(-10, 10).tip("Moves the volume (metres)."),
             P::Vec3("rotate", 0, 0, 0).range(-180, 180).tip("Rotation in degrees (X, then Y, then Z) about the pivot."),
             P::Vec3("scale", 1, 1, 1).range(0, 4).tip("Scale about the pivot. Extinction is per local metre, so scaling keeps the opacity."),
             P::Float("uniform_scale", 1).range(0, 4).tip("Multiplies scale."),
             P::Menu("pivot", {"origin", "center", "bottom_center"}, 0)
                 .tip("Centre of rotation and scale: the world origin, the centre of the density bounds or the centre of their bottom face."),
             // ---- density / march
             P::Float("density_scale", 8).range(0, 64).minHard(0).tip("Extinction per (local) metre for density 1 (higher = thicker smoke)."),
             P::Float("shadow_density", 1).range(0, 4).minHard(0).tip("Multiplier on extinction along shadow rays (lower = brighter, softer self-shadowing)."),
             P::Int("steps", 96).range(8, 256).hardRange(1, 1024).tip("Ray-march steps across the volume's bounds diagonal (quality vs speed)."),
             P::Int("shadow_steps", 24).range(4, 64).hardRange(1, 256).tip("Steps of each shadow (light transmittance) ray."),
             // ---- look
             P::Color("albedo", 1, 1, 1, 1).tip("Scattering colour of the smoke."),
             P::Float("ambient_scale", 1).range(0, 4).minHard(0)
                 .tip("Multiplies the scene ambient on the volume. 0 = UE's Heterogeneous Volume default (no ambient / sky light)."),
             P::ColorRamp("color_over_life", Ramp::colorKeys({{0.0f, Vec4(1, 1, 1, 1)}, {1.0f, Vec4(1, 1, 1, 1)}}))
                 .tip("RGB multiplies the albedo, alpha the density over the normalised life."),
             P::Ramp("alpha_over_life", Ramp::constant(1)).tip("Density multiplier over the normalised life (fade the volume in / out)."),
             P::Float("emissive", 1).range(0, 10).hardRange(0, 1000).tip("Multiplies all emission (temperature and flame)."),
             P::Ramp("emissive_over_life", Ramp::constant(1)).tip("Emission multiplier over the normalised life."),
             // ---- emission
             P::ColorRamp("emission_ramp", defaultFireRamp()).tip("Emission colour by temperature (0-1), as img.rendervolume."),
             P::Float("emission_scale", 1).range(0, 10).minHard(0)
                 .tip("Temperature emission per metre = ramp(temperature) x emission_scale x density_scale (needs the temperature input)."),
             P::Color("flame_color", 1, 0.35, 0.08, 1).tip("Colour of the flame emission (needs the flame input)."),
             P::Float("flame_intensity", 10).range(0, 50).hardRange(0, 1000).tip("Flame emission per metre for flame 1."),
         })
        d.params.push_back(std::move(p));
    appendVolumeQualityParams(d.params, false);
    appendVolumeToonParams(d.params, false,
                           "realistic: lit smoke. toon: cel-shaded (anime) look: stepped light / shadow bands through toon_ramp from the "
                           "key light (the scene's first directional light), crisp alpha, stepped fire bands, outline and inner lines. "
                           "Ambient, point lights, sky, flame and fire_light have no effect in toon. Exports faithfully only as the "
                           "flipbook (a Heterogeneous Volume cannot be cel-shaded).");
    for (ParamDef p : {
             // ---- export (out.effect, §5)
             P::Menu("ue_output", {"vdb", "flipbook", "both"}, 2)
                 .tip("What out.effect writes for this layer: vdb = OpenVDB sequence + Volume material for a Heterogeneous Volume "
                      "actor (import the .vdb files in a Windows / Linux editor); flipbook = the layer rendered into a SubUV atlas on a "
                      "camera-facing sprite (works everywhere, baked lighting); both = both (use one of them in UE)."),
             P::Menu("vdb_precision", {"half", "float"}, 0).tip("Storage of the VDB grids (half = 16-bit floats).").showIf("ue_output!=flipbook"),
             P::Float("vdb_clip", 0.001).range(0, 0.05).minHard(0).tip("VDB voxels with all values below this are left out (smaller files).").showIf("ue_output!=flipbook"),
             P::Int("flipbook_columns", 8).hardRange(1, 16).tip("Flipbook atlas columns.").showIf("ue_output!=vdb"),
             P::Int("flipbook_rows", 8).hardRange(1, 16).tip("Flipbook atlas rows (columns x rows cells over the layer's sampled frames).").showIf("ue_output!=vdb"),
             P::Int("flipbook_cell", 256).range(64, 512).hardRange(16, 1024).tip("Size of one flipbook cell in pixels.").showIf("ue_output!=vdb"),
             P::Int("flipbook_supersample", 1).hardRange(1, 4).tip("Render each cell N x larger and filter it down (cleaner edges).").showIf("ue_output!=vdb"),
         })
        d.params.push_back(std::move(p));
    d.time = TimeBehavior::Dependent;
    d.cook = cookVolume;
    return d;
}
VFX_REGISTER_NODE(makeVolume);

} // namespace
} // namespace vfx

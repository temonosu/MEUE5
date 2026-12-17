// fx.light, fx.merge, fx.transform, fx.timeshift, fx.scene — lights, combining / timing layers and the
// environment + post-process of a complete effect. Spec: docs/spec/19-effect-preview.md §3 (REQ-FX-023..027)
#include "nodes/fx/fx_common.h"

namespace vfx {
namespace {

// ------------------------------------------------------------------ fx.light
void cookLight(CookContext& ctx) {
    const fx::LayerTime lt = fx::layerTime(ctx);
    auto scene = fx::emptyScene();
    if (lt.visible) {
        SceneLight l;
        l.name = ctx.node().name;
        l.type = ctx.menuIs("type", "directional") ? SceneLight::Type::Directional : SceneLight::Type::Point;
        l.position = ctx.v3("position");
        l.direction = ctx.v3("direction");
        l.color = ctx.v4("color").xyz() * ctx.ramp("color_over_life").eval(lt.t).xyz();
        l.intensity = std::max(0.0f, ctx.f("intensity") * ctx.ramp("intensity_over_life").evalFloat(lt.t));
        l.radius = std::max(1e-3f, ctx.f("radius"));
        scene->lights.push_back(l);
    }
    ctx.setOutput(scene);
}

NodeTypeDef makeLight() {
    NodeTypeDef d;
    d.name = "fx.light";
    d.label = "FX Light";
    d.category = "Effect/Layer";
    d.description =
        "Effect layer: a point or directional light with intensity and colour over its life — the flash of an explosion that lights "
        "the ground and lit materials. Outputs a scene with one light while the layer is alive.";
    d.outputs = {sceneOut()};
    d.params = fx::timeParams(12);
    for (ParamDef p : {
             P::Menu("type", {"point", "directional"}, 0).tip("point: falls off to zero at radius; directional: sun-like, no falloff."),
             P::Vec3("position", 0, 1, 0).range(-10, 10).tip("Point light position in metres."),
             P::Vec3("direction", -0.4, -0.8, -0.45).range(-1, 1).tip("Directional light: the direction the light travels."),
             P::Color("color", 1, 0.6, 0.3, 1).tip("Light colour (linear)."),
             P::Float("intensity", 6).range(0, 50).hardRange(0, 100000).tip("Brightness multiplier (Lambert: radiance = color x intensity x falloff)."),
             P::Ramp("intensity_over_life", Ramp::floatKeys({{0.0f, 1.0f}, {1.0f, 0.0f}})).tip("Intensity multiplier over the life (flash: 1 -> 0)."),
             P::ColorRamp("color_over_life", Ramp::colorKeys({{0.0f, Vec4(1, 1, 1, 1)}, {1.0f, Vec4(1, 1, 1, 1)}})).tip("Colour multiplier over the life."),
             P::Float("radius", 6).range(0.1, 50).minHard(0.001).tip("Point light: distance at which it has faded to zero; falloff = (1 - d / radius)^2."),
         })
        d.params.push_back(std::move(p));
    d.time = TimeBehavior::Dependent;
    d.cook = cookLight;
    return d;
}
VFX_REGISTER_NODE(makeLight);

// ------------------------------------------------------------------ fx.merge
void cookMerge(CookContext& ctx) {
    auto out = fx::emptyScene();
    const int n = ctx.inputCount(0);
    for (int k = 0; k < n; ++k) {
        ScenePtr s = ctx.scene(0, k);
        if (!s) continue;
        out->items.insert(out->items.end(), s->items.begin(), s->items.end());
        out->lights.insert(out->lights.end(), s->lights.begin(), s->lights.end());
        if (s->hasEnvironment && !out->hasEnvironment) {
            out->environment = s->environment;
            out->post = s->post;
            out->camera = s->camera;
            out->hasEnvironment = true;
        }
    }
    ctx.setOutput(out);
}

NodeTypeDef makeMerge() {
    NodeTypeDef d;
    d.name = "fx.merge";
    d.label = "FX Merge";
    d.category = "Effect/Combine";
    d.description =
        "Combines effect layers (scenes) into one: items and lights are concatenated in connection order; the environment, post "
        "process and camera come from the first input that has them (an fx.scene).";
    d.inputs = {PortDef{"scenes", DataType::Scene, true, true, "Layers to combine, in order."}};
    d.outputs = {sceneOut()};
    d.cook = cookMerge;
    return d;
}
VFX_REGISTER_NODE(makeMerge);

// ------------------------------------------------------------------ fx.transform
void cookTransform(CookContext& ctx) {
    ScenePtr in = ctx.scene(0);
    auto out = std::make_shared<Scene>(*in);
    const Mat4 M = Mat4::trs(ctx.v3("translate"), ctx.v3("rotate"), ctx.v3("scale") * ctx.f("uniform_scale"));
    const Vec3 ax = M.transformDir(Vec3(1, 0, 0)), ay = M.transformDir(Vec3(0, 1, 0)), az = M.transformDir(Vec3(0, 0, 1));
    const float us = std::cbrt(std::abs(dot(ax, cross(ay, az))));
    for (SceneItem& it : out->items) it.transform = M * it.transform;
    for (SceneLight& l : out->lights) {
        l.position = M.transformPoint(l.position);
        const Vec3 dir = normalize(M.transformDir(l.direction));
        if (length(dir) > 0.5f) l.direction = dir;
        if (std::isfinite(us) && us > 0) l.radius *= us;
    }
    ctx.setOutput(out);
}

NodeTypeDef makeTransform() {
    NodeTypeDef d;
    d.name = "fx.transform";
    d.label = "FX Transform";
    d.category = "Effect/Combine";
    d.description = "Moves, rotates and scales every item and light of a scene (place a layer or the whole effect). Sprite sizes and "
                    "point-light radii scale with the uniform part of the scale.";
    d.inputs = {sceneIn()};
    d.outputs = {sceneOut()};
    d.params = {
        P::Vec3("translate", 0, 0, 0).range(-10, 10).tip("Translation in metres."),
        P::Vec3("rotate", 0, 0, 0).range(-180, 180).tip("Rotation in degrees (XYZ order)."),
        P::Vec3("scale", 1, 1, 1).range(0, 10).tip("Scale per axis."),
        P::Float("uniform_scale", 1).range(0, 10).tip("Uniform scale."),
    };
    d.cook = cookTransform;
    return d;
}
VFX_REGISTER_NODE(makeTransform);

// ------------------------------------------------------------------ fx.timeshift
void cookTimeShift(CookContext& ctx) {
    const double F = ctx.frame(), start = ctx.frameStart();
    double f = start + (F - start - ctx.params().d("delay")) * ctx.params().d("speed");
    const double a = ctx.params().d("range_start"), b = ctx.params().d("range_end");
    const double lo = std::min(a, b), hi = std::max(a, b);
    if (ctx.menuIs("mode", "loop")) {
        const double len = hi - lo + 1.0; // inclusive range of frames
        double r = std::fmod(f - lo, len);
        if (r < 0) r += len;
        f = lo + r;
    } else if (ctx.menuIs("mode", "hold")) {
        f = std::clamp(f, lo, hi);
    } else if (ctx.menuIs("mode", "clip")) {
        if (f < lo - 1e-9 || f > hi + 1e-9) {
            ctx.setOutput(fx::emptyScene());
            return;
        }
    }
    if (ctx.b("integer_frames")) f = std::round(f);
    ctx.setOutput(ctx.sceneAt(0, f));
}

NodeTypeDef makeTimeShift() {
    NodeTypeDef d;
    d.name = "fx.timeshift";
    d.label = "FX Time Shift";
    d.category = "Effect/Combine";
    d.description =
        "Times a layer against the others: evaluates its input at frame' = start + (frame - start - delay) x speed, then loops, holds "
        "or clips frame' to [range_start, range_end]. Use it to delay smoke after the flash, slow a layer down or loop a flipbook layer.";
    d.inputs = {sceneIn()};
    d.outputs = {sceneOut()};
    d.params = {
        P::Float("delay", 0).range(-60, 60).hardRange(-100000, 100000).tip("Frames the input is delayed by (positive = later)."),
        P::Float("speed", 1).range(0, 4).hardRange(-100, 100).tip("Playback speed (0.5 = slow motion, 0 = freeze at the start frame)."),
        P::Menu("mode", {"none", "loop", "hold", "clip"}, 0)
            .tip("What happens outside [range_start, range_end] (input frames): none = nothing; loop = wrap around; hold = clamp to the "
                 "end frames; clip = the layer is empty."),
        P::Float("range_start", 0).range(0, 240).expr("$FSTART").tip("First input frame of the loop / hold / clip range (default: project start)."),
        P::Float("range_end", 63).range(0, 240).expr("$FEND").tip("Last input frame of the range (inclusive, default: project end)."),
        P::Bool("integer_frames", false).tip("Round the evaluated frame to a whole frame (simulations)."),
    };
    d.time = TimeBehavior::Dependent;
    d.cook = cookTimeShift;
    return d;
}
VFX_REGISTER_NODE(makeTimeShift);

// ------------------------------------------------------------------ fx.scene
void cookScene(CookContext& ctx) {
    std::shared_ptr<Scene> out = ctx.hasInput(0) ? std::make_shared<Scene>(*ctx.scene(0)) : fx::emptyScene();
    SceneEnvironment& e = out->environment;
    e.background = ctx.v4("background");
    e.backgroundGradient = ctx.menuIs("background_mode", "gradient");
    e.backgroundTop = ctx.v4("background_top");
    e.ambient = ctx.v4("ambient").xyz();
    e.ground = ctx.b("ground");
    e.groundHeight = ctx.f("ground_height");
    e.groundColor = ctx.v4("ground_color").xyz();
    e.groundSize = std::max(0.01f, ctx.f("ground_size"));
    e.volumeBehindTranslucency = !ctx.menuIs("volume_translucency", "per_pixel"); // docs/spec/26-fx-volume.md §4.5
    ScenePost& p = out->post;
    p.exposure = std::clamp(ctx.f("exposure"), -32.0f, 32.0f);
    p.bloomIntensity = std::max(0.0f, ctx.f("bloom_intensity"));
    p.bloomThreshold = std::max(0.0f, ctx.f("bloom_threshold"));
    p.bloomRadius = std::clamp(ctx.f("bloom_radius"), 0.0f, 0.5f);
    p.tonemap = ctx.menuIs("tonemap", "aces") ? ScenePost::Tonemap::Aces : ctx.menuIs("tonemap", "reinhard") ? ScenePost::Tonemap::Reinhard : ScenePost::Tonemap::None;
    SceneCamera& c = out->camera;
    c.valid = ctx.b("set_camera");
    c.target = ctx.v3("camera_target");
    c.yaw = ctx.f("camera_yaw");
    c.pitch = std::clamp(ctx.f("camera_pitch"), -89.0f, 89.0f);
    c.distance = std::max(0.01f, ctx.f("camera_distance"));
    c.fovY = std::clamp(ctx.f("camera_fov"), 1.0f, 170.0f);
    const float sun = std::max(0.0f, ctx.f("sun_intensity"));
    if (sun > 0) {
        SceneLight l;
        l.name = ctx.node().name + "_sun";
        l.type = SceneLight::Type::Directional;
        l.direction = ctx.v3("sun_direction");
        l.color = ctx.v4("sun_color").xyz();
        l.intensity = sun;
        out->lights.insert(out->lights.begin(), l);
    }
    out->hasEnvironment = true;
    ctx.setOutput(out);
}

NodeTypeDef makeScene() {
    NodeTypeDef d;
    d.name = "fx.scene";
    d.label = "FX Scene";
    d.category = "Effect/Combine";
    d.description =
        "Sets the environment and post process of a complete effect: background colour or gradient, ground plane, ambient and sun "
        "light, exposure, bloom and tone mapping, and a camera suggestion used by the viewport, render_preview and img.renderscene "
        "(camera = scene) so playback does not re-frame every frame.";
    d.inputs = {sceneIn("scene", true)};
    d.outputs = {sceneOut()};
    d.params = {
        P::Menu("background_mode", {"color", "gradient"}, 1).tip("color: flat background; gradient: background_top at the top to background at the bottom."),
        P::Color("background", 0.03, 0.03, 0.035, 1).tip("Background (bottom) colour; alpha 0 gives a transparent background (baking)."),
        P::Color("background_top", 0.08, 0.09, 0.11, 1).tip("Top colour of the gradient background."),
        P::Color("ambient", 0.22, 0.23, 0.26, 1).tip("Ambient light for lit layers and the ground."),
        P::Float("sun_intensity", 0.6).range(0, 4).hardRange(0, 1000).tip("Directional key light (0 = none)."),
        P::Vec3("sun_direction", -0.4, -0.8, -0.45).range(-1, 1).tip("Direction the sun light travels."),
        P::Color("sun_color", 1, 0.97, 0.92, 1).tip("Sun colour."),
        P::Bool("ground", true).tip("Opaque lit ground plane (lit by flashes; sprites with depth_fade fade into it)."),
        P::Float("ground_height", 0).range(-5, 5).tip("Height of the ground plane in metres."),
        P::Color("ground_color", 0.16, 0.16, 0.17, 1).tip("Ground albedo."),
        P::Float("ground_size", 30).range(1, 200).minHard(0.01).tip("Width of the square ground in metres."),
        P::Float("exposure", 0).hardRange(-32, 32).tip("Exposure in stops before bloom and tone mapping."),
        P::Float("bloom_intensity", 0.6).range(0, 4).hardRange(0, 1000).tip("Strength of the bloom glow (0 = off)."),
        P::Float("bloom_threshold", 1).range(0, 4).minHard(0).tip("Linear luminance above which pixels bloom."),
        P::Float("bloom_radius", 0.025).hardRange(0, 0.5).tip("Bloom blur radius (Gaussian sigma) as a fraction of the image height."),
        P::Menu("tonemap", {"aces", "reinhard", "none"}, 0).tip("Tone mapping of the HDR result (aces: filmic, like UE; none: clip at 1 when saved)."),
        P::Bool("set_camera", true).tip("Store a camera suggestion in the scene (used instead of auto framing)."),
        P::Vec3("camera_target", 0, 0.8, 0).range(-10, 10).tip("Point the suggested camera looks at."),
        P::Float("camera_yaw", 25).range(-180, 180).tip("Suggested camera yaw in degrees (0 = from +Z)."),
        P::Float("camera_pitch", 10).hardRange(-89, 89).tip("Suggested camera pitch in degrees (positive looks down)."),
        P::Float("camera_distance", 7).range(0.5, 50).minHard(0.01).tip("Suggested camera distance in metres."),
        P::Float("camera_fov", 40).hardRange(1, 170).tip("Suggested vertical field of view in degrees."),
        P::Menu("volume_translucency", {"behind_translucency", "per_pixel"}, 0)
            .tip("How fx.volume layers order with translucent layers (docs/spec/26-fx-volume.md). behind_translucency = UE's default "
                 "project settings: translucent layers draw over the volumes whatever their depth. per_pixel = each translucent "
                 "pixel is fogged by the volume in front of it; matches UE only with Project Settings > Rendering > Heterogeneous "
                 "Volumes > Composite with Translucency on (r.Translucency.HeterogeneousVolumes=1, restart)."),
    };
    d.cook = cookScene;
    return d;
}
VFX_REGISTER_NODE(makeScene);

} // namespace
} // namespace vfx

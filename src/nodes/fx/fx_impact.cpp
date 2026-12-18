// fx.impact — the weight of a hit: hit stop, camera shake, fov punch, impact frames, flash, radial blur, chromatic
// offset and speed lines. Spec: docs/spec/29-impact.md §3 (REQ-IMP-001..006)
#include "core/impact.h"
#include "nodes/fx/fx_common.h"

namespace vfx {
namespace {

SceneImpactEvent readEvent(const CookContext& ctx) {
    SceneImpactEvent e;
    e.name = ctx.node().name;
    e.center = ctx.v3("center");
    const float k = std::max(0.0f, ctx.f("strength")); // scales amplitudes, never times
    const int seed = ctx.i("seed");
    if (ctx.b("hit_stop")) {
        e.stopDelay = (float)std::max(0.0, ctx.params().d("stop_delay"));
        e.stopFrames = (float)std::max(0, ctx.i("stop_frames"));
        e.stopSpeed = ctx.f("stop_speed");
    }
    e.shakeSeed = seed;
    if (ctx.b("shake")) {
        e.shakeOffset = ctx.f("shake_amplitude") * k;
        e.shakeRotation = ctx.f("shake_rotation") * k;
        e.shakeFrequency = ctx.f("shake_frequency");
        e.shakeDuration = ctx.f("shake_duration");
        e.shakeDecay = ctx.f("shake_decay");
    }
    if (ctx.b("punch")) {
        e.fovPunch = std::clamp(ctx.f("punch_fov") * k, -90.0f, 90.0f);
        e.fovDuration = ctx.f("punch_duration");
        e.fovDecay = ctx.f("punch_decay");
    }
    if (ctx.b("impact_frames")) {
        e.frameCount = std::max(0, ctx.i("frames_count"));
        e.frameHold = std::max(1, ctx.i("frames_hold"));
        e.frameAmount = e.frameCount > 0 ? std::min(1.0f, k) : 0.0f;
        e.frameThreshold = ctx.f("frames_threshold");
        e.frameAlternate = ctx.b("frames_alternate");
        e.frameInvertFirst = ctx.b("frames_invert_first");
        e.frameDark = ctx.v4("frames_dark").xyz();
        e.frameLight = ctx.v4("frames_light").xyz();
    }
    if (ctx.b("flash")) {
        e.flashColor = ctx.v4("flash_color").xyz();
        e.flashAmount = std::min(1.0f, ctx.f("flash_amount") * k);
        e.flashDuration = ctx.f("flash_duration");
        e.flashDecay = ctx.f("flash_decay");
        e.flashFalloff = ctx.f("flash_falloff");
    }
    if (ctx.b("radial_blur")) {
        e.blurAmount = std::min(0.95f, ctx.f("blur_amount") * k);
        e.blurDuration = ctx.f("blur_duration");
        e.blurDecay = ctx.f("blur_decay");
    }
    if (ctx.b("chromatic")) {
        e.chromaAmount = std::min(0.5f, ctx.f("chromatic_amount") * k);
        e.chromaDuration = ctx.f("chromatic_duration");
        e.chromaDecay = ctx.f("chromatic_decay");
    }
    if (ctx.b("speed_lines")) {
        e.linesAmount = std::min(1.0f, ctx.f("lines_amount") * k);
        e.linesDuration = ctx.f("lines_duration");
        e.linesDecay = ctx.f("lines_decay");
        e.lineDensity = (float)std::max(1, ctx.i("lines_density"));
        e.lineInner = std::max(0.0f, ctx.f("lines_inner"));
        e.lineColor = ctx.v4("lines_color").xyz();
    }
    return e;
}

void cookImpact(CookContext& ctx) {
    const double f = ctx.frame(), hit = ctx.params().d("frame");
    SceneImpactEvent own = readEvent(ctx);
    HitStopMap stop;
    stop.start = hit + own.stopDelay;
    stop.frames = own.stopFrames;
    stop.speed = own.stopSpeed;
    const double g = stop.toInput(f);
    auto out = std::make_shared<Scene>(*ctx.sceneAt(0, g));
    for (SceneMarker& m : out->markers) m.frame = stop.toOutput(m.frame);
    // Earlier hits: their camera and screen effects keep running in output time while this one holds the picture.
    std::vector<SceneImpactEvent> events = out->impact.events;
    for (SceneImpactEvent& e : events)
        if (!e.still) e.age = f - stop.toOutput(g - e.age);
    own.age = f - hit;
    events.push_back(own);
    out->impact = evaluateImpactEvents(events, ctx.fps());

    if (const std::string& name = ctx.s("marker"); !name.empty()) {
        SceneMarker m;
        m.name = name;
        m.frame = hit;
        m.color = Vec4(1.0f, 0.25f, 0.1f, 1.0f);
        if (own.stopFrames > 0) m.comment = "hit stop: +" + std::to_string((int)own.stopFrames) + " frames";
        out->markers.push_back(std::move(m));
    }
    // Earlier hits were checked by their own nodes: only what happens around this one is new.
    if (const std::string w = impactFlashWarning(impactFlashesPerSecond(events, ctx.fps(), &events.back())); !w.empty()) ctx.warn(w);
    ctx.setOutput(out);
}

NodeTypeDef makeImpact() {
    NodeTypeDef d;
    d.name = "fx.impact";
    d.label = "FX Impact";
    d.category = "Effect/Combine";
    d.description =
        "Gives a hit its weight: from the impact frame on it holds the effect for a few frames (hit stop), shakes the camera, punches the "
        "field of view in, shows inverted two-tone impact frames, then a flash, radial blur, colour fringes and speed lines around the "
        "hit. Place it after fx.scene and set frame, center and strength. The timeline grows by stop_frames (extend the project's end "
        "frame); chain one fx.impact per hit. Shake and screen effects are part of the preview (viewport, render_preview, "
        "img.renderscene with post on); out.effect exports them for Unreal.";
    d.inputs = {sceneIn()};
    d.outputs = {sceneOut()};
    d.params = {
        P::Float("frame", 20).range(0, 240).hardRange(-100000, 100000)
            .tip("Frame of the impact, on the input's timeline (after the hit stops of earlier fx.impact nodes)."),
        P::Float("strength", 1).range(0, 3).hardRange(0, 100)
            .tip("Master strength: scales the shake, punch, flash, blur, colour fringes and lines (never their times). 0.5 = light hit, 2 = finishing blow."),
        P::Vec3("center", 0, 0.8, 0).range(-10, 10).tip("World position of the hit in metres: blur, colour fringes and speed lines radiate from it."),
        P::String("marker", "impact").tip("Name of the marker added at the impact frame (timeline export, Level Sequence). Empty = none."),
        P::Int("seed", 0).range(0, 100).tip("Random seed of the shake and the speed lines."),

        P::Bool("hit_stop", true).tip("Hold the effect for a few frames; the camera and screen effects keep moving. Everything after it plays stop_frames later."),
        P::Int("stop_frames", 4).range(0, 20).hardRange(0, 1000).tip("Frames the hold adds to the timeline (4 at 30 fps = 0.13 s; heavy hits 5-8).").showIf("hit_stop==1"),
        P::Float("stop_delay", 1).range(0, 5).hardRange(0, 1000)
            .tip("Frames between the impact and the hold, so that the held picture shows the hit itself and not the moment before it.").showIf("hit_stop==1"),
        P::Float("stop_speed", 0.05).range(0, 0.5).hardRange(0, 0.95)
            .tip("Speed of the effect during the hold (0 = frozen). A slow creep keeps it alive; the timeline still grows by exactly stop_frames.").showIf("hit_stop==1"),

        P::Bool("shake", true).tip("Camera shake from the impact on."),
        P::Float("shake_amplitude", 0.08).range(0, 1).hardRange(0, 1000).tip("Camera movement in metres (sideways and up; half of it along the view).").showIf("shake==1"),
        P::Float("shake_rotation", 1.2).range(0, 5).hardRange(0, 45)
            .tip("Camera rotation in degrees (pitch, yaw, roll): the same on screen at any camera distance.").showIf("shake==1"),
        P::Float("shake_frequency", 12).range(1, 30).hardRange(0, 1000).tip("Shakes per second. Above half the frame rate it turns into random jumps.").showIf("shake==1"),
        P::Float("shake_duration", 16).range(1, 60).hardRange(0, 100000).tip("Frames until the shake has faded out.").showIf("shake==1"),
        P::Float("shake_decay", 2).range(0.5, 4).hardRange(0.01, 32).tip("Fade exponent: 1 = linear, 2 = hard kick with a soft tail.").showIf("shake==1"),

        P::Bool("punch", true).tip("Field-of-view punch at the impact."),
        P::Float("punch_fov", -5).range(-20, 20).hardRange(-90, 90).tip("Change of the vertical field of view in degrees at the impact (negative = punch in).").showIf("punch==1"),
        P::Float("punch_duration", 10).range(1, 60).hardRange(0, 100000).tip("Frames until the field of view is back.").showIf("punch==1"),
        P::Float("punch_decay", 2).range(0.5, 4).hardRange(0.01, 32).tip("Fade exponent of the punch.").showIf("punch==1"),

        P::Bool("impact_frames", true).tip("Impact frames: the first pictures of the hit are reduced to two colours, the classic anime hit."),
        P::Int("frames_count", 2).range(0, 6).hardRange(0, 1000)
            .tip("Number of two-tone pictures. Photosensitivity: alternating pictures are full-screen flashes; the defaults stay below 3 per "
                 "second and the node warns when the settings exceed that.").showIf("impact_frames==1"),
        P::Int("frames_hold", 1).range(1, 4).hardRange(1, 1000).tip("Frames each picture stays (2 at 60 fps).").showIf("impact_frames==1"),
        P::Color("frames_dark", 0, 0, 0, 1).tip("Colour of the dark areas.").showIf("impact_frames==1"),
        P::Color("frames_light", 1, 1, 1, 1).tip("Colour of the light areas.").showIf("impact_frames==1"),
        P::Float("frames_threshold", 0.6).hardRange(0, 1).tip("Display brightness (0..1, as seen on screen) that splits dark from light.").showIf("impact_frames==1"),
        P::Bool("frames_alternate", true).tip("Swap dark and light on every second picture.").showIf("impact_frames==1"),
        P::Bool("frames_invert_first", false).tip("Start with the swapped picture (dark effect on a light background).").showIf("impact_frames==1"),

        P::Bool("flash", true).tip("Colour flash over the picture, right after the impact frames."),
        P::Color("flash_color", 1, 1, 1, 1).tip("Flash colour.").showIf("flash==1"),
        P::Float("flash_amount", 0.8).hardRange(0, 1).tip("Opacity of the flash at its start.").showIf("flash==1"),
        P::Float("flash_falloff", 0.85).hardRange(0, 1).tip("0 = the whole picture flashes evenly, 1 = light that comes from the hit and fades outwards.").showIf("flash==1"),
        P::Float("flash_duration", 6).range(1, 30).hardRange(0, 100000).tip("Frames until the flash has faded out.").showIf("flash==1"),
        P::Float("flash_decay", 2).range(0.5, 4).hardRange(0.01, 32).tip("Fade exponent of the flash.").showIf("flash==1"),

        P::Bool("radial_blur", true).tip("Zoom blur away from the hit, right after the impact frames."),
        P::Float("blur_amount", 0.12).range(0, 0.5).hardRange(0, 0.95).tip("Length of the blur as a fraction of the distance to the hit.").showIf("radial_blur==1"),
        P::Float("blur_duration", 10).range(1, 60).hardRange(0, 100000).tip("Frames until the blur is gone.").showIf("radial_blur==1"),
        P::Float("blur_decay", 1.5).range(0.5, 4).hardRange(0.01, 32).tip("Fade exponent of the blur.").showIf("radial_blur==1"),

        P::Bool("chromatic", true).tip("Colour fringes right after the impact frames: red shifts towards the hit, blue away from it."),
        P::Float("chromatic_amount", 0.012).range(0, 0.1).hardRange(0, 0.5).tip("Offset as a fraction of the distance to the hit.").showIf("chromatic==1"),
        P::Float("chromatic_duration", 12).range(1, 60).hardRange(0, 100000).tip("Frames until the fringes are gone.").showIf("chromatic==1"),
        P::Float("chromatic_decay", 1.5).range(0.5, 4).hardRange(0.01, 32).tip("Fade exponent of the fringes.").showIf("chromatic==1"),

        P::Bool("speed_lines", true).tip("Comic speed lines pointing at the hit."),
        P::Float("lines_amount", 0.8).hardRange(0, 1).tip("Opacity of the lines at the impact.").showIf("speed_lines==1"),
        P::Int("lines_density", 110).range(20, 300).hardRange(1, 2000).tip("Possible lines around the hit (about half of them are drawn at a time).").showIf("speed_lines==1"),
        P::Float("lines_inner", 0.45).range(0, 1).hardRange(0, 10)
            .tip("Zone around the hit that stays free of lines, as a fraction of half the picture (an ellipse on wide pictures).").showIf("speed_lines==1"),
        P::Color("lines_color", 1, 1, 1, 1).tip("Line colour (use a dark one over a bright picture).").showIf("speed_lines==1"),
        P::Float("lines_duration", 8).range(1, 60).hardRange(0, 100000).tip("Frames until the lines are gone.").showIf("speed_lines==1"),
        P::Float("lines_decay", 1).range(0.5, 4).hardRange(0.01, 32).tip("Fade exponent of the lines.").showIf("speed_lines==1"),
    };
    d.time = TimeBehavior::Dependent;
    d.cook = cookImpact;
    return d;
}
VFX_REGISTER_NODE(makeImpact);

} // namespace
} // namespace vfx

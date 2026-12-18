// Spec: docs/spec/29-impact.md §5.2-5.4 (REQ-IMP-031..033). UE names checked against 5.9 and 5.8.
#include "export/impact_ue.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <vector>

namespace vfx {

namespace {

// Keep in step with src/render/impact_post.cpp: tests/fx/test_fx_impact_export.cpp compiles this text as C++ and compares.
const std::string kHlsl = R"HLSL(// VFXTool fx.impact: the screen effects of the preview on the tonemapped picture.
// Amounts = the larger of MPC_ (Level Sequence) and the clock Now - ImpactTime (gameplay). Envelopes: peak, start s, duration s, decay.
#if SHADING_PATH_MOBILE
#define VFX_TAP(UV) MobileSceneTextureLookup(Parameters, 14, UV)
#else
#define VFX_TAP(UV) SceneTextureLookup(UV, 14, true)
#endif
#define VFX_SCENE(P) VFX_TAP(ClampSceneTextureUV(ViewportUVToSceneTextureUV((P) / Size, 14), 14))

struct FVfxImpact
{
	float Hash(uint Cell, uint Seed, uint K)
	{
		uint H = Cell * 0x9E3779B1u ^ Seed * 0x85EBCA77u ^ K * 0xC2B2AE3Du;
		H ^= H >> 15;
		H *= 0x2C1B3C6Du;
		H ^= H >> 12;
		H *= 0x297A2D39u;
		H ^= H >> 15;
		return float(H >> 8) * (1.0 / 16777216.0);
	}
	float Envelope(float T, float4 E)
	{
		float S = T - E.y;
		return (S >= -0.0001 && S < E.z) ? E.x * pow(saturate(1.0 - S / max(E.z, 0.0001)), E.w) : 0.0;
	}
	float3 Encode(float3 C)
	{
		C = saturate(C);
		float3 Curve = 1.055 * pow(max(C, 0.0031308), 1.0 / 2.4) - 0.055;
		return lerp(C * 12.92, Curve, step(0.0031308, C));
	}
	// x = coverage, y = opacity of the speed line at offset D (pixels) from the centre.
	float2 SpeedLine(float2 D, float2 Size, float Inner, float Count, float Seed)
	{
		float Rn = length(D / (0.5 * Size));
		if (Rn <= Inner) return float2(0.0, 0.0);
		float U = (atan2(D.y, D.x) / 6.2831853 + 0.5) * Count;
		float Cell = clamp(floor(U), 0.0, Count - 1.0);
		uint C = uint(Cell), N = uint(clamp(Seed, 0.0, 1000000.0));
		if (Hash(C, N, 0u) >= 0.55) return float2(0.0, 0.0);
		float Start = Inner * (1.0 + 0.8 * Hash(C, N, 1u));
		float Grow = saturate((Rn - Start) / 0.7);
		float Half = 0.5 * (0.15 + 0.6 * Hash(C, N, 2u)) * Grow;
		float Px = Count / (6.2831853 * max(length(D), 1.0));
		float Cover = saturate((Half - abs(U - Cell - 0.5)) / Px + 0.5) * saturate(2.0 * Half / Px);
		return float2(Cover, saturate(Grow * 6.0) * (0.55 + 0.45 * Hash(C, N, 3u)));
	}
};
FVfxImpact I;

const float2 Size = GetSceneTextureViewSize(14).xy;
const float2 Pixel = GetViewportUV(Parameters) * Size;
const float T = Now - ImpactTime;
const float Gain = max(Strength, 0.0);

const float Index = floor(T / max(FrameEnvelope.y, 0.0001) + 0.001);
const float Live = (T >= -0.0001 && Index < FrameEnvelope.z) ? min(FrameEnvelope.x * Gain, 1.0) : 0.0;
const float Swaps = (FrameEnvelope.w - 2.0 * floor(FrameEnvelope.w * 0.5)) + (FrameEnvelope.w >= 1.5 ? Index : 0.0);
const float Frame = max(saturate(FrameAmount), Live);
const float Invert = Live > 0.0 ? Swaps - 2.0 * floor(Swaps * 0.5) : FrameInvert;
const float Flash = min(max(FlashAmount, I.Envelope(T, FlashEnvelope) * Gain), 1.0);
const float Blur = min(max(RadialBlur, I.Envelope(T, BlurEnvelope) * Gain), 0.95);
const float Fringe = min(max(Chromatic, I.Envelope(T, FringeEnvelope) * Gain), 0.5);
const float LineClock = I.Envelope(T, LinesEnvelope) * Gain;
const float Lines = min(max(SpeedLines, LineClock), 1.0);
const float Seed = LineSeed + (LineClock > SpeedLines ? floor(T * 15.0 + 0.0001) : 0.0);
if (Frame + Flash + Blur + Fringe + Lines <= 0.0) return VFX_SCENE(Pixel).rgb;

// The hit on screen; behind the camera = middle of the picture.
const float4 Clip = mul(float4(CenterView, 1.0), ResolvedView.ViewToClip);
const float2 Uv = Clip.w > 0.01 ? clamp(0.5 + 0.5 * float2(Clip.x, -Clip.y) / Clip.w, -1.0, 2.0) : float2(0.5, 0.5);
const float2 Middle = Uv * Size;
const float2 D = Pixel - Middle;

// 1. Radial blur towards the hit, red and blue shifted along the same line.
float3 Color = float3(0.0, 0.0, 0.0);
if (Blur + Fringe > 0.0)
{
	float Total = 0.0;
	for (int Tap = 0; Tap < 16; ++Tap)
	{
		const float A = Tap / 15.0;
		const float K = 1.0 - Blur * A;
		const float W = 1.0 - 0.7 * A;
		Color += W * float3(VFX_SCENE(Middle + D * (K + Fringe)).r, VFX_SCENE(Middle + D * K).g, VFX_SCENE(Middle + D * (K - Fringe)).b);
		Total += W;
	}
	Color /= Total;
}
else
{
	Color = VFX_SCENE(Pixel).rgb;
}

// 2. Speed lines, 3. impact frame: two colours split at a display brightness, the lines are solid in it.
const float Value = 0.5 * dot(Color, float3(0.2126, 0.7152, 0.0722)) + 0.5 * max(Color.r, max(Color.g, Color.b));
const float2 Ln = Lines > 0.0 ? I.SpeedLine(D, Size, max(LineInner, 0.0), clamp(floor(LineDensity), 1.0, 4096.0), Seed) : float2(0.0, 0.0);
Color = lerp(Color, I.Encode(LineColor.rgb), Lines * Ln.x * Ln.y);
const float Lit = max(Ln.x, smoothstep(FrameThreshold - 0.03, FrameThreshold + 0.03, Value));
Color = lerp(Color, lerp(I.Encode(FrameDark.rgb), I.Encode(FrameLight.rgb), Invert > 0.5 ? 1.0 - Lit : Lit), Frame);

// 4. Flash: light that comes from the hit.
const float2 R = D / (0.5 * max(Size.x, Size.y));
Color = lerp(Color, I.Encode(FlashColor.rgb), Flash * lerp(1.0, 1.0 / (1.0 + 4.0 * dot(R, R)), saturate(FlashFalloff)));
return Color;
)HLSL";

json enumOf(const char* type, const char* member) { return {{"enum", type}, {"members", json::array({member})}}; }
double num(const json& j, const char* key, double def) { return j.is_object() && j.contains(key) && j[key].is_number() ? j[key].get<double>() : def; }
json color(const json& j, const char* key, std::vector<double> def) {
    json c = j.is_object() && j.contains(key) ? j[key] : json(def);
    while (c.size() < 4) c.push_back(1.0);
    return c;
}
const json& part(const json& event, const char* key) {
    static const json none = json::object();
    return event.contains(key) ? event[key] : none;
}

// Node list of the plan read by create_effect_material() in the import script.
struct Plan {
    json nodes = json::array(), links = json::array();
    std::string add(const char* cls, json props, int x, int y) {
        const std::string id = "n" + std::to_string(nodes.size());
        nodes.push_back({{"id", id}, {"class", cls}, {"props", std::move(props)}, {"x", x}, {"y", y}});
        return id;
    }
    void link(const std::string& from, const char* out, const std::string& to, const std::string& in) {
        links.push_back({{"from", from}, {"out", out}, {"to", to}, {"in", in}});
    }
};

template <class... Args>
std::string text(const char* fmt, Args... args) {
    char buf[900];
    std::snprintf(buf, sizeof(buf), fmt, args...);
    return buf;
}

// The event whose shake and lens punch CS_ plays: the first one that has either. Null when no hit moves the camera.
const json* shakeEvent(const json& impact) {
    for (const json& e : impact["events"])
        if (e.contains("shake") || e.contains("fov_punch")) return &e;
    return nullptr;
}

// The event whose impact frames, flash, blur, fringes and lines PP_ and the defaults of MPC_ play: the first one that has any
// (an earlier hit may be a hit stop or a shake alone). The first event when no hit draws on the screen.
const json& screenEvent(const json& impact) {
    for (const json& e : impact["events"])
        for (const char* k : {"impact_frames", "flash", "radial_blur", "chromatic", "speed_lines"})
            if (e.contains(k)) return e;
    return impact["events"][0];
}

// The steps name only what this export makes: LS_ needs timeline = sequence (meta.timeline), its shake a camera in it, CS_ a shake or punch.
json gameplaySteps(const json& meta, const std::string& shake, const std::string& material, const std::string& collection, const std::string& effect) {
    const json& impact = meta["impact"];
    json s = json::array();
    auto add = [&](std::string t) { s.push_back(std::to_string(s.size() + 1) + ". " + std::move(t)); };
    const bool sequence = meta.contains("timeline") && meta["timeline"].is_object(), camera = sequence && meta["timeline"].contains("camera");
    const json* shaker = shakeEvent(impact);
    if (camera)
        add("Level Sequence: LS_" + effect + " already contains the hit (" + collection + " keys, " + material + " on its camera" +
            (shaker ? ", additive shake and lens punch sections). Do not add a camera shake track with " + shake + " to it: the shake would be doubled." : ")."));
    else if (sequence)
        add("Level Sequence: LS_" + effect + " has the " + collection + " keys of the hit but no camera (fx.scene with set_camera), so it has no " + material +
            ", no shake and no lens punch of its own: the steps below give them to the camera that shows it.");
    add("Gameplay, once per level: add a Post Process Volume, turn on Infinite Extent (Unbound) and add " + material + " under Rendering Features > Post Process Materials "
        "(or add it to the player camera's Post Process Materials). It shows the untouched picture until a hit starts.");
    add("Gameplay, at the hit (Blueprint): Set Vector Parameter Value (collection " + collection + ", Center = the hit location), then Set Scalar Parameter Value (" + collection +
        ", ImpactTime = Get Real Time Seconds). " + material + " then plays the impact frames, flash, blur, colour fringes and speed lines by itself; Strength scales them.");
    if (shaker) add("Camera shake: Get Player Camera Manager > Start Camera Shake, Class " + shake + ", Scale 1 (Play World Camera Shake fades it with the distance).");
    for (const json& e : impact["events"]) {
        if (!e.contains("hit_stop")) continue;
        const json& h = e["hit_stop"];
        const double speed = std::max(0.001, num(h, "speed", 0)), hold = num(h, "hold_seconds", 0), delay = num(h, "delay_seconds", 0);
        add(text("Hit stop '%s': %.3g s %s the hit set Custom Time Dilation = %.3g on the attacker and the target, and back to 1 after %.3g s (Set Timer by Event). Do not "
                 "dilate the effect: its exported curves already contain the hold, so it would hold twice. ",
                 e.value("name", std::string()).c_str(), std::abs(delay), delay < 0 ? "before" : "after", speed, hold) + // negative: played backwards, the hold comes first
            text("Set Global Time Dilation holds everything, the effect included: use it only with an export made with hit_stop off in fx.impact. It also slows the camera shake and "
                 "the timer itself (wait %.3g s of game time); %s and UMG animations run on real time and are not slowed.", hold * speed, material.c_str()));
    }
    if (impact["events"].size() > 1)
        add(text("%d hits are exported; %s plays the screen effects of '%s'", (int)impact["events"].size(), material.c_str(), screenEvent(impact).value("name", std::string()).c_str()) +
            (shaker ? text(", %s the shake of '%s'", shake.c_str(), shaker->value("name", std::string()).c_str()) : std::string()) +
            text(". For another hit's settings use impact.events in FX_%s.json: make a Material Instance of %s and change its envelopes.", effect.c_str(), material.c_str()));
    add(text("Photosensitivity: this effect reaches %.3g full-screen flashes per second (limit %.3g). Hits in quick succession add up: skip the impact frames "
             "(FrameEnvelope Count = 0) for repeated hits, and offer an option to turn %s off.",
             num(impact, "flashes_per_second", 0), num(impact, "flashes_per_second_limit", 3), material.c_str()));
    return s;
}

} // namespace

const std::string& impactPostHlsl() { return kHlsl; }

void addImpactAssets(json& meta) {
    if (!meta.is_object() || !meta.contains("impact") || !meta["impact"].is_object()) return;
    json& impact = meta["impact"];
    if (!impact.contains("events") || impact["events"].empty() || !impact.contains("assets")) return;
    const std::string shake = impact["assets"].value("shake", std::string("CS_Impact")), material = impact["assets"].value("material", std::string("PP_Impact")),
                      collection = impact["assets"].value("collection", std::string("MPC_Impact"));
    const json e = screenEvent(impact); // PP_ plays one hit: the first that draws on the screen (CS_: the first that moves the camera)
    const json &frames = part(e, "impact_frames"), &flash = part(e, "flash"), &blur = part(e, "radial_blur"), &fringe = part(e, "chromatic"), &lines = part(e, "speed_lines");

    // ---- MPC_: what Sequencer or gameplay sets.
    json scalars = json::array(), vectors = json::array();
    auto scalar = [&](const char* name, double v) { scalars.push_back({{"name", name}, {"default", v}}); };
    auto vector = [&](const char* name, json v) { vectors.push_back({{"name", name}, {"default", std::move(v)}}); };
    scalar("ImpactTime", -1000);
    scalar("Strength", 1);
    scalar("FrameAmount", 0);
    scalar("FrameInvert", 0);
    scalar("FrameThreshold", num(frames, "threshold", 0.5));
    scalar("FlashAmount", 0);
    scalar("FlashFalloff", num(flash, "falloff", 0));
    scalar("RadialBlur", 0);
    scalar("Chromatic", 0);
    scalar("SpeedLines", 0);
    scalar("LineSeed", num(lines, "seed", 0));
    scalar("LineDensity", num(lines, "density", 120));
    scalar("LineInner", num(lines, "inner", 0.35));
    vector("Center", color(e, "center_ue_cm", {0, 0, 0}));
    vector("FrameDark", color(frames, "dark", {0, 0, 0}));
    vector("FrameLight", color(frames, "light", {1, 1, 1}));
    vector("FlashColor", color(flash, "color", {1, 1, 1}));
    vector("LineColor", color(lines, "color", {1, 1, 1}));

    // ---- PP_: one Custom node.
    Plan p;
    json inputs = json::array();
    std::vector<std::pair<std::string, const char*>> sources; // node, output
    auto input = [&](const char* name, const std::string& node, const char* out) {
        inputs.push_back(name);
        sources.emplace_back(node, out);
    };
    int y = -900;
    auto next = [&] { return y += 110; };
    input("SceneColor", p.add("MaterialExpressionSceneTexture", {{"scene_texture_id", enumOf("SceneTextureId", "PPI_POST_PROCESS_INPUT0")}, {"filtered", true}}, -900, y), "Color");
    input("Now", p.add("MaterialExpressionTime", {{"ignore_pause", true}}, -900, next()), "");
    auto fromCollection = [&](const std::string& name) {
        return p.add("MaterialExpressionCollectionParameter", {{"collection", {{"vfx_collection", true}}}, {"parameter_name", name}}, -900, next());
    };
    for (const json& s : scalars) input(s["name"].get_ref<const std::string&>().c_str(), fromCollection(s["name"]), "");
    {
        const std::string c = fromCollection("Center");
        const std::string mask = p.add("MaterialExpressionComponentMask", {{"r", true}, {"g", true}, {"b", true}, {"a", false}}, -700, y);
        const std::string view = p.add("MaterialExpressionTransformPosition",
                                       {{"transform_source_type", enumOf("MaterialPositionTransformSource", "TRANSFORMPOSSOURCE_WORLD")},
                                        {"transform_type", enumOf("MaterialPositionTransformSource", "TRANSFORMPOSSOURCE_VIEW")}}, -550, y);
        p.link(c, "", mask, "");
        p.link(mask, "", view, "");
        input("CenterView", view, "");
    }
    for (const json& v : vectors)
        if (v["name"] != "Center") input(v["name"].get_ref<const std::string&>().c_str(), fromCollection(v["name"]), "");
    auto envelope = [&](const char* name, double a, double b, double c, double d, std::vector<std::string> channels, int order) {
        input(name, p.add("MaterialExpressionVectorParameter",
                          {{"parameter_name", name}, {"group", "Impact (gameplay clock)"}, {"sort_priority", order}, {"default_value", {{"linear_color", json::array({a, b, c, d})}}},
                           {"channel_names", {{"vfx_channel_names", channels}}}}, -900, next() + 40), "RGBA");
        y += 60;
    };
    const std::vector<std::string> fade = {"Peak", "Start (s)", "Duration (s)", "Decay"};
    auto fader = [&](const char* name, const json& j, int order) {
        envelope(name, num(j, "amount", 0), num(j, "start_seconds", 0), num(j, "duration_seconds", 0), num(j, "decay", 1), fade, order);
    };
    envelope("FrameEnvelope", num(frames, "amount", 0), num(frames, "hold_seconds", 1.0 / 30), num(frames, "count", 0),
             (frames.value("invert_first", false) ? 1 : 0) + (frames.value("alternate", false) ? 2 : 0), {"Amount", "Hold (s)", "Count", "Pattern (1 inverted, 2 alternate, 3 both)"}, 0);
    fader("FlashEnvelope", flash, 1);
    fader("BlurEnvelope", blur, 2);
    fader("FringeEnvelope", fringe, 3);
    fader("LinesEnvelope", lines, 4);
    const std::string custom = p.add("MaterialExpressionCustom",
                                     {{"code", kHlsl}, {"description", "VFXTool impact"}, {"output_type", enumOf("CustomMaterialOutputType", "CMOT_FLOAT3")},
                                      {"inputs", {{"vfx_custom_inputs", inputs}}}}, -300, 0);
    for (size_t i = 0; i < sources.size(); ++i) p.link(sources[i].first, sources[i].second, custom, inputs[i].get<std::string>());

    json plan = json::object();
    plan["name"] = material;
    plan["blend_mode"] = enumOf("BlendMode", "BLEND_OPAQUE");
    plan["shading_model"] = enumOf("MaterialShadingModel", "MSM_UNLIT");
    plan["material_props"] = {{"material_domain", enumOf("MaterialDomain", "MD_POST_PROCESS")},
                              {"blendable_location", {{"enum", "BlendableLocation"}, {"members", json::array({"BL_SCENE_COLOR_AFTER_TONEMAPPING", "BL_AFTER_TONEMAPPING"})}}}};
    plan["nodes"] = std::move(p.nodes);
    plan["links"] = std::move(p.links);
    plan["outputs"] = json::array({{{"from", custom}, {"out", ""}, {"property", "MP_EMISSIVE_COLOR"}}});
    impact["material_plan"] = std::move(plan);
    impact["collection"] = {{"name", collection}, {"scalars", std::move(scalars)}, {"vectors", std::move(vectors)}};

    // ---- CS_: sine oscillators with a linear blend-out over the whole length. The preview's noise swings between 0.6 and 1 of
    // the amplitude and fades with (1 - t)^decay: the mean amplitude and the area under the fade are matched (§6).
    // Without a shake and a lens punch there is nothing to play: no CS_ is named, made or mentioned.
    const json* shaker = shakeEvent(impact);
    if (!shaker) {
        impact["assets"].erase("shake");
        impact.erase("camera_shake");
        impact["gameplay_steps"] = gameplaySteps(meta, shake, material, collection, meta.value("effect", std::string()));
        return;
    }
    const json &sh = part(*shaker, "shake"), &punch = part(*shaker, "fov_punch");
    json cs = {{"name", shake}, {"event", shaker->value("name", std::string())}, {"duration", 0.0}, {"location_cm", 0.0}, {"rotation_deg", 0.0}};
    auto linearLength = [&](const json& j) { return 2.0 * num(j, "duration_seconds", 0) / (num(j, "decay", 1) + 1.0); };
    if (!sh.empty()) {
        cs["duration"] = linearLength(sh);
        cs["location_cm"] = 0.8 * num(sh, "amplitude_cm", 0);
        cs["rotation_deg"] = 0.8 * num(sh, "rotation_deg", 0);
        const double f = num(sh, "frequency_hz", 12);
        cs["frequency"] = {{"x", 0.71 * f}, {"y", f}, {"z", 1.13 * f}, {"pitch", 1.07 * f}, {"yaw", 0.93 * f}, {"roll", 0.79 * f}}; // kShakeRate in core/impact.cpp
    }
    if (!punch.empty()) {
        const double d = linearLength(punch); // half a sine under a linear fade peaks at 0.58 of its amplitude
        // The preview's degrees are of the vertical field of view; a camera shake adds to the horizontal one (FMinimalViewInfo::FOV).
        // Converted at the exported camera's field of view when the hit starts, for a 16:9 picture.
        double vertical = 40.0; // the preview's field of view without an fx.scene camera
        if (impact.contains("samples") && impact["samples"].contains("camera_fov_deg") && impact["samples"].contains("frames")) {
            const json &frames = impact["samples"]["frames"], &fov = impact["samples"]["camera_fov_deg"];
            for (size_t i = 0; i < frames.size() && i < fov.size(); ++i)
                if (i == 0 || frames[i].get<double>() <= num(*shaker, "frame", 0) + 1e-6) vertical = fov[i].get<double>();
        }
        const double kAspect = 16.0 / 9.0, kRad = 3.14159265358979323846 / 180.0, degrees = num(punch, "degrees", 0);
        const auto horizontal = [&](double v) { return 2.0 * std::atan(std::tan(0.5 * std::clamp(v, 1.0, 170.0) * kRad) * kAspect) / kRad; };
        const double delta = horizontal(vertical + degrees) - horizontal(vertical);
        cs["fov"] = {{"duration", d}, {"amplitude", delta / 0.58}, {"frequency", d > 0 ? 0.5 / d : 0.0}, {"vertical_degrees", degrees}, {"horizontal_degrees", delta},
                     {"camera_fov_deg", vertical}, {"aspect", kAspect}};
    }
    impact["camera_shake"] = std::move(cs);
    impact["gameplay_steps"] = gameplaySteps(meta, shake, material, collection, meta.value("effect", std::string()));
}

const char* impactImportScript() {
    return R"PY(# ----------------------------------------------------------------------------- impact (fx.impact)
import math


def impact_plan_props(plan, collection):
    """Resolve what only exists in the editor: the collection asset, the Custom node's input list and channel names."""
    out = json.loads(json.dumps(plan))
    for n in out.get("nodes", []):
        props = n.get("props") or {}
        for key in list(props):
            v = props[key]
            if not isinstance(v, dict):
                continue
            if "vfx_collection" in v:
                props[key] = collection
            elif "vfx_custom_inputs" in v:
                props[key] = []
                for name in v["vfx_custom_inputs"]:
                    pin = unreal.CustomInput()
                    pin.set_editor_property("input_name", name)
                    props[key].append(pin)
            elif "vfx_channel_names" in v:
                try:
                    names = unreal.ParameterChannelNames()
                    for channel, label in zip("rgba", v["vfx_channel_names"]):
                        names.set_editor_property(channel, unreal.Text(label))
                    props[key] = names
                except Exception:
                    del props[key]  # labels of the material instance editor only
    return out


def create_impact_collection(spec, dest):
    """MPC_<effect>: existing parameters keep their ids, so materials and Blueprints that use them stay connected."""
    path = dest + "/" + spec["name"]
    mpc = existing_asset(path, unreal.MaterialParameterCollection)
    if mpc is None:
        mpc = asset_tools().create_asset(spec["name"], dest, unreal.MaterialParameterCollection, unreal.MaterialParameterCollectionFactoryNew())
    if mpc is None:
        raise RuntimeError("could not create " + path)
    for prop, cls, wanted in (("scalar_parameters", unreal.CollectionScalarParameter, spec["scalars"]),
                              ("vector_parameters", unreal.CollectionVectorParameter, spec["vectors"])):
        params = list(mpc.get_editor_property(prop))
        index = {str(p.get_editor_property("parameter_name")): i for i, p in enumerate(params)}
        for w in wanted:
            value = w["default"]
            value = float(value) if prop == "scalar_parameters" else unreal.LinearColor(*[float(c) for c in value[:4]])
            if w["name"] in index:
                params[index[w["name"]]].set_editor_property("default_value", value)
            else:
                p = cls()
                p.set_editor_property("parameter_name", w["name"])
                p.set_editor_property("default_value", value)
                params.append(p)
        mpc.set_editor_property(prop, params)
    save_asset(mpc)
    return mpc


def impact_oscillators(pattern, spec, random_start):
    kind = unreal.InitialWaveOscillatorOffsetType.RANDOM if random_start else unreal.InitialWaveOscillatorOffsetType.ZERO
    for axis, (amplitude, frequency) in spec.items():
        o = unreal.WaveOscillator()
        o.set_editor_property("amplitude", float(amplitude))
        o.set_editor_property("frequency", float(frequency))
        o.set_editor_property("initial_offset_type", kind)
        pattern.set_editor_property(axis, o)


def create_impact_shake(spec, dest):
    """CS_<effect>: a camera shake Blueprint (Default Camera Shake Base) for Start Camera Shake."""
    path = dest + "/" + spec["name"]
    bp = existing_asset(path, unreal.Blueprint)
    if bp is None:
        factory = unreal.BlueprintFactory()
        factory.set_editor_property("parent_class", unreal.DefaultCameraShakeBase)
        bp = asset_tools().create_asset(spec["name"], dest, unreal.Blueprint, factory)
    if bp is None:
        raise RuntimeError("could not create " + path)
    cdo = unreal.get_default_object(unreal.BlueprintEditorLibrary.generated_class(bp))
    children = []
    # The composite pattern has no Python name. Without it the shake plays alone, without the lens punch.
    composite = unreal.load_class(None, "/Script/EngineCameras.CompositeCameraShakePattern")
    root = unreal.new_object(composite, outer=cdo) if composite is not None else None

    def child(duration):
        p = unreal.new_object(unreal.WaveOscillatorCameraShakePattern, outer=cdo)  # owned by the root they vanish when the Blueprint compiles
        p.set_editor_property("duration", float(duration))
        p.set_editor_property("blend_in_time", 0.0)
        p.set_editor_property("blend_out_time", float(duration))
        children.append(p)
        return p

    if spec.get("duration", 0) > 0:
        hz, cm, deg = spec["frequency"], spec["location_cm"], spec["rotation_deg"]
        p = child(spec["duration"])
        p.set_editor_property("location_amplitude_multiplier", 1.0)
        p.set_editor_property("rotation_amplitude_multiplier", 1.0)
        impact_oscillators(p, {"x": (0.5 * cm, hz["x"]), "y": (cm, hz["y"]), "z": (cm, hz["z"]), "pitch": (deg, hz["pitch"]),
                               "yaw": (deg, hz["yaw"]), "roll": (deg, hz["roll"]), "fov": (0.0, 1.0)}, True)
    fov = spec.get("fov")
    if fov and fov["duration"] > 0:
        p = child(fov["duration"])
        p.set_editor_property("location_amplitude_multiplier", 0.0)
        p.set_editor_property("rotation_amplitude_multiplier", 0.0)
        impact_oscillators(p, {"fov": (fov["amplitude"], fov["frequency"])}, False)
    if root is not None:
        root.set_editor_property("ChildPatterns", children)  # the C++ name: the class is not exposed to Python
    cdo.set_editor_property("root_shake_pattern", root or (children[0] if children else None))
    unreal.BlueprintEditorLibrary.compile_blueprint(bp)
    save_asset(bp)
    return bp


def import_impact(meta, dest, assets, record):
    """out.effect with an fx.impact: MPC_ (parameters), PP_ (post-process material) and CS_ (camera shake), and how to use them in
    gameplay. Problems are warnings in record["impact"]; they never fail the import."""
    impact = meta.get("impact")
    if not impact or "material_plan" not in impact:
        return
    out = record["impact"] = {"status": "created", "assets": {}, "problems": [], "gameplay_steps": list(impact.get("gameplay_steps", []))}

    def guarded(what, fn):
        try:
            asset = fn()
            out["assets"][what] = asset.get_path_name().split(".")[0]
            return asset
        except Exception as e:
            out["problems"].append("%s: %s" % (what, e))
            warn("impact %s failed: %s" % (what, e))
            return None

    mpc = guarded("collection", lambda: create_impact_collection(impact["collection"], dest))

    def material():
        if mpc is None:
            raise RuntimeError("needs the parameter collection")
        mat, problems = create_effect_material(impact_plan_props(impact["material_plan"], mpc), dest, assets)
        for p in problems:
            out["problems"].append("material: " + p)
            warn("  %s: %s" % (impact["material_plan"]["name"], p))
        return mat

    guarded("material", material)
    if impact.get("camera_shake"):  # none without a shake or a lens punch
        guarded("shake", lambda: create_impact_shake(impact["camera_shake"], dest))
    if out["problems"]:
        out["status"] = "created_with_problems" if out["assets"] else "failed"
    log("impact: %s" % ", ".join(sorted(out["assets"].values())))
    for step in out["gameplay_steps"]:
        log("  " + step)
)PY"
           R"PY(

def impact_runs(frames, step):
    """Index ranges [first, last] of consecutive frames."""
    runs = []
    for i, f in enumerate(frames):
        if i and f - frames[i - 1] <= 1.5 * step:
            runs[-1][1] = i
        else:
            runs.append([i, i])
    return runs


def impact_keys(frames, values, neutral, step, stepped):
    """Keys (frame, value, constant) that play the samples: 0 before and after each hit, a rise is a step, a decay is linear."""
    if all(v == neutral for v in values):
        return []
    keys = {}
    for a, b in impact_runs(frames, step):
        keys.setdefault(frames[a] - step, (neutral, True))
        for i in range(a, b + 1):
            follow = values[i + 1] if i < b else neutral
            keys[frames[i]] = (values[i], stepped or follow >= values[i])
        keys[frames[b] + step] = (neutral, True)
    out, last = [], None
    for f in sorted(keys):
        value, constant = keys[f]
        if last is not None and last == (value, True) and constant:
            continue  # nothing changes
        out.append((f, value, constant))
        last = (value, constant)
    return out


def impact_add_section(track, first, last):
    """An additive section on its own row: mute it to see the sequence without the hit."""
    rows = [s.get_row_index() for s in track.get_sections() if hasattr(s, "get_row_index")]
    sec = track.add_section()
    sec.set_blend_type(unreal.MovieSceneBlendType.ADDITIVE)
    sec.set_range(int(first), int(last))
    try:
        sec.set_row_index(max(rows) + 1 if rows else 0)
    except Exception:
        pass
    return sec


def impact_key_channel(channel, frames, values, step, tick):
    linear, constant = unreal.MovieSceneKeyInterpolation.LINEAR, unreal.MovieSceneKeyInterpolation.CONSTANT
    count = 0
    for a, b in impact_runs(frames, step):
        rows = [(frames[a] - step, 0.0, constant)] + [(frames[i], float(values[i]), linear) for i in range(a, b + 1)] + [(frames[b] + step, 0.0, constant)]
        for f, v, mode in rows:
            channel.add_key(tick(f), v, 0.0, unreal.MovieSceneTimeUnit.TICK_RESOLUTION, mode)
            count += 1
    return count


def impact_camera_component(camera_binding):
    """CineCamera component of the spawnable's template. Its components are not registered, so the actor functions do not find them."""
    template = camera_binding.get_object_template()
    comp = template.get_editor_property("camera_component") if template is not None else None
    if comp is None:
        raise RuntimeError("the camera has no template component")
    return comp


def add_impact_tracks(seq, camera_binding, meta, dest, assets, record):
    """The hit on the Level Sequence: MPC_ keys, PP_ on the sequence camera, shake and lens punch as additive sections over the
    camera's own keys. CS_ is not used here (it would double the shake). Called by create_level_sequence."""
    impact = meta.get("impact")
    if not impact or not (impact.get("samples") or {}).get("frames"):
        return
    out = record.setdefault("impact", {})
    info = out["sequence"] = {"status": "added", "collection_keys": 0, "shake_keys": 0, "lens_keys": 0, "material": "", "notes": []}
    s, names = impact["samples"], impact["assets"]
    frames = [float(f) for f in s["frames"]]
    step = min([b - a for a, b in zip(frames, frames[1:])] or [1.0])
    first, last = int(frames[0] - step), int(frames[-1] + 2 * step)
    res, rate = seq.get_tick_resolution(), seq.get_display_rate()
    per_frame = (float(res.numerator) / res.denominator) / (float(rate.numerator) / rate.denominator)

    def tick(frame):
        return unreal.FrameNumber(int(round(frame * per_frame)))

    def note(text):
        info["notes"].append(text)
        info["status"] = "added_with_problems"
        warn("impact on the sequence: " + text)

    # ---- screen effects: the parameter collection
    try:
        mpc = unreal.load_asset(dest + "/" + names["collection"])
        if mpc is None:
            raise RuntimeError(names["collection"] + " is missing")
        track = seq.add_track(unreal.MovieSceneMaterialParameterCollectionTrack)
        track.set_editor_property("mpc", mpc)
        try:
            track.set_display_name(names["collection"])
        except Exception:
            pass
        sec = track.add_section()
        sec.set_range(seq.get_playback_start(), seq.get_playback_end())
        constant_key = unreal.MovieSceneKeyInterpolation.CONSTANT
        for name, column, stepped in (("FrameAmount", "frame_amount", True), ("FrameInvert", "frame_invert", True), ("FlashAmount", "flash_amount", False),
                                      ("RadialBlur", "radial_blur", False), ("Chromatic", "chromatic", False), ("SpeedLines", "speed_lines", False)):
            keys = impact_keys(frames, [float(x) for x in s[column]], 0.0, step, stepped)
            for f, v, constant in keys:
                sec.add_scalar_parameter_key(name, tick(f), v, constant_key)
            info["collection_keys"] += len(keys)
            # add_scalar_parameter_key copies the mode of the key before it: set the linear ones afterwards.
            for channel in (sec.get_all_channels() if keys else []):
                if str(channel.channel_name) == name:
                    for key, (f, v, constant) in zip(channel.get_keys(), keys):
                        if not constant:
                            key.set_interpolation_mode(unreal.RichCurveInterpMode.RCIM_LINEAR)

        def style_key(name, f, v):
            if isinstance(v, list):
                sec.add_color_parameter_key(name, tick(f), unreal.LinearColor(float(v[0]), float(v[1]), float(v[2]), 1.0), constant_key)
            else:
                sec.add_scalar_parameter_key(name, tick(f), float(v), constant_key)
            info["collection_keys"] += 1

        # Style and place: a key per change from the collection's defaults (the first hit), none when nothing changes.
        live = {"frame_threshold": "frame_amount", "flash_falloff": "flash_amount", "line_seed": "speed_lines", "line_density": "speed_lines",
                "line_inner": "speed_lines", "frame_dark": "frame_amount", "frame_light": "frame_amount", "flash_color": "flash_amount", "line_color": "speed_lines"}
        defaults = {p["name"]: p["default"] for p in impact["collection"]["scalars"] + impact["collection"]["vectors"]}
        for name, column in (("FrameThreshold", "frame_threshold"), ("FlashFalloff", "flash_falloff"), ("LineSeed", "line_seed"), ("LineDensity", "line_density"),
                             ("LineInner", "line_inner"), ("Center", "center_ue_cm"), ("FrameDark", "frame_dark"), ("FrameLight", "frame_light"),
                             ("FlashColor", "flash_color"), ("LineColor", "line_color")):
            on = s.get(live.get(column, ""), None)
            current = defaults[name]
            for i, f in enumerate(frames):
                v = s[column][i]
                if (on is not None and not on[i]) or (v == current if not isinstance(v, list) else v[:3] == current[:3]):
                    continue
                if current is defaults[name]:
                    style_key(name, frames[0] - step, current)  # before its first key a curve has that key's value
                current = v
                style_key(name, f, v)
    except Exception as e:
        note("no %s keys: %s" % (names["collection"], e))

    if camera_binding is None:
        note("the sequence has no camera (fx.scene with set_camera): no shake, no lens punch, and %s must be put in a Post Process Volume" % names["material"])
        return

    # ---- PP_ on the camera of the sequence
    try:
        mat = unreal.load_asset(dest + "/" + names["material"])
        if mat is None:
            raise RuntimeError("it was not created")
        comp = impact_camera_component(camera_binding)
        post = comp.get_editor_property("post_process_settings")
        blend = post.get_editor_property("weighted_blendables")
        entries = [b for b in blend.get_editor_property("array") if b.get_editor_property("object") not in (None, mat)]
        entry = unreal.WeightedBlendable()
        entry.set_editor_property("weight", 1.0)
        entry.set_editor_property("object", mat)
        blend.set_editor_property("array", entries + [entry])
        post.set_editor_property("weighted_blendables", blend)
        comp.set_editor_property("post_process_settings", post)
        info["material"] = mat.get_path_name().split(".")[0]
    except Exception as e:
        note("%s is not on the camera (%s): add it under Post Process Materials of the camera or a Post Process Volume" % (names["material"], e))

    # ---- shake
    try:
        tracks = camera_binding.find_tracks_by_exact_type(unreal.MovieScene3DTransformTrack)
        track = tracks[0] if tracks else camera_binding.add_track(unreal.MovieScene3DTransformTrack)
        sec = impact_add_section(track, first, last)
        chan = {str(c.channel_name): c for c in sec.get_all_channels()}
        loc, rot = s["camera_location_delta_cm"], s["camera_rotation_delta_deg"]
        for name, rows, k in (("Location.X", loc, 0), ("Location.Y", loc, 1), ("Location.Z", loc, 2), ("Rotation.X", rot, 2), ("Rotation.Y", rot, 0), ("Rotation.Z", rot, 1)):
            info["shake_keys"] += impact_key_channel(chan[name], frames, [r[k] for r in rows], step, tick)
    except Exception as e:
        note("no camera shake: %s" % e)

    # ---- lens punch, on the focal length the camera is keyed with
    try:
        height = float(impact_camera_component(camera_binding).get_editor_property("filmback").get_editor_property("sensor_height"))
        focal = lambda fov: 0.5 * height / math.tan(math.radians(0.5 * fov))
        delta = [focal(b) - focal(a) for a, b in zip(s["camera_fov_deg"], s["fov_deg"])]
        if any(abs(d) > 1e-6 for d in delta):
            track = None
            for child in camera_binding.get_child_possessables():
                for t in child.find_tracks_by_exact_type(unreal.MovieSceneFloatTrack):
                    if str(t.get_property_name()) == "CurrentFocalLength":
                        track = t
            if track is None:
                raise RuntimeError("the camera has no focal length track")
            sec = impact_add_section(track, first, last)
            info["lens_keys"] += impact_key_channel(sec.get_all_channels()[0], frames, delta, step, tick)
    except Exception as e:
        note("no lens punch: %s" % e)
    log("impact on the sequence: %d collection, %d shake and %d lens keys, material %s" % (info["collection_keys"], info["shake_keys"], info["lens_keys"],
                                                                                          info["material"] or "not set"))


)PY";
}

} // namespace vfx

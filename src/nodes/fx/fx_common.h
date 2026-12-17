// Helpers shared by the fx.* effect-layer nodes. Spec: docs/spec/19-effect-preview.md §3
#pragma once
#include "core/graph.h"
#include "core/hash.h"
#include "core/node.h"

#include <cmath>
#include <string>
#include <vector>

namespace vfx::fx {

inline const std::vector<std::string>& blendItems() {
    static const std::vector<std::string> items{"opaque", "alpha", "additive", "premultiplied"};
    return items;
}
inline SceneBlend blendFromMenu(const CookContext& ctx, const char* name = "blend") {
    if (ctx.menuIs(name, "opaque")) return SceneBlend::Opaque;
    if (ctx.menuIs(name, "additive")) return SceneBlend::Additive;
    if (ctx.menuIs(name, "premultiplied")) return SceneBlend::Premultiplied;
    return SceneBlend::Alpha;
}
inline ParamDef blendParam(int def) {
    return P::Menu("blend", blendItems(), def)
        .tip("opaque: depth written, alpha-tested at 0.5 (UE Masked); alpha: sorted translucency (UE Translucent); additive: "
             "colour x alpha added, order independent (UE Additive, the usual glow); premultiplied: colour added, background "
             "scaled by 1 - alpha (UE AlphaComposite).");
}

// Layer timing: the layer exists from start_frame for `duration` frames; t = (frame - start) / duration
// is its normalised life (0..1), the position at which every *_over_life ramp is evaluated.
struct LayerTime {
    bool visible = false;
    float t = 0;     // normalised life, clamped to 0..1
    float age = 0;   // seconds since start_frame
};
inline std::vector<ParamDef> timeParams(double duration) {
    return {
        P::Float("start_frame", 0).range(0, 120).hardRange(-100000, 100000).tip("Frame on which the layer appears (its life starts)."),
        P::Float("duration", duration).range(1, 120).hardRange(0.001, 1000000)
            .tip("Life of the layer in frames. It is visible while 0 <= (frame - start_frame) / duration <= 1; every *_over_life "
                 "ramp is evaluated at that normalised life."),
    };
}
inline LayerTime layerTime(const CookContext& ctx) {
    LayerTime lt;
    const double dur = std::max(1e-3, ctx.params().d("duration"));
    const double local = ctx.frame() - ctx.params().d("start_frame");
    const double t = local / dur;
    lt.visible = t >= -1e-9 && t <= 1.0 + 1e-9;
    lt.t = (float)std::clamp(t, 0.0, 1.0);
    lt.age = (float)(local / std::max(1e-6, ctx.fps()));
    return lt;
}

// Look parameters every layer shares.
inline std::vector<ParamDef> lookParams() {
    return {
        P::Bool("lit", false).tip("Off: unlit / emissive (colour x emissive). On: Lambert lighting from the scene lights + ambient."),
        P::Color("tint", 1, 1, 1, 1).tip("Multiplies colour and alpha (linear)."),
        P::Float("emissive", 1).range(0, 20).hardRange(0, 10000).tip("HDR brightness of unlit layers; values above bloom_threshold glow (bloom)."),
        P::ColorRamp("color_over_life", Ramp::colorKeys({{0.0f, Vec4(1, 1, 1, 1)}, {1.0f, Vec4(1, 1, 1, 1)}}))
            .tip("Colour multiplier over the normalised life (its alpha multiplies the alpha too)."),
        P::Ramp("alpha_over_life", Ramp::constant(1)).tip("Alpha multiplier over the normalised life."),
        P::Ramp("emissive_over_life", Ramp::constant(1)).tip("Emissive multiplier over the normalised life (a flash: 1 -> 0)."),
        P::Float("depth_fade", 0).range(0, 2).hardRange(0, 1000)
            .tip("Soft particles: metres over which the layer fades out where it meets opaque geometry (ground). 0 = hard intersection."),
        P::Int("sort_priority", 0).range(-10, 10).hardRange(-1000, 1000)
            .tip("Translucent layers with a higher priority draw on top; equal priorities are sorted back to front."),
    };
}

// Flipbook (SubUV) parameters.
inline std::vector<ParamDef> flipbookParams(bool particles) {
    std::vector<std::string> modes = {"over_life", "rate", "fixed"};
    if (particles) {
        modes.push_back("random");
        modes.push_back("attribute");
    }
    return {
        P::Int("columns", 1).range(1, 16).hardRange(1, 256).tip("SubUV columns of the texture atlas (1 x 1 = plain texture)."),
        P::Int("rows", 1).range(1, 16).hardRange(1, 256).tip("SubUV rows (cells are row-major from the top-left, as UE SubUV)."),
        P::Menu("frame_mode", modes, 0)
            .tip(particles ? "over_life: cell = nage x (cells - 1); rate: frame_rate cells per second of particle age; fixed: the frame "
                             "parameter; random: one random cell per particle (id); attribute: the point attribute 'frame'."
                           : "over_life: cell = life x (cells - 1) (the flipbook plays once over the layer's duration); rate: "
                             "frame_rate cells per second; fixed: the frame parameter."),
        P::Float("frame_rate", 30).range(0, 60).hardRange(0, 10000).tip("Cells per second (frame_mode = rate)."),
        P::Float("frame", 0).range(0, 64).hardRange(-100000, 100000).tip("Cell for frame_mode = fixed; offset added in the other modes."),
        P::Bool("loop_frames", true).tip("rate mode: wrap around after the last cell (off: hold the last cell)."),
        P::Bool("frame_blend", true).tip("Cross-fade consecutive cells by the fractional frame (UE SubUV blend)."),
        P::Float("mv_strength", 0.05).range(0, 0.2).hardRange(0, 1)
            .tip("Motion-vector atlas strength: displacement in cell UV at full vector length (out.flipbook mv_max_displacement)."),
    };
}

// Flipbook frame for a normalised life t / age in seconds.
inline float flipbookFrame(const CookContext& ctx, int cells, float t, float age) {
    const float off = ctx.f("frame");
    const float last = (float)std::max(0, cells - 1);
    if (ctx.menuIs("frame_mode", "fixed")) return std::clamp(off, 0.0f, last);
    if (ctx.menuIs("frame_mode", "rate")) {
        const float f = off + age * std::max(0.0f, ctx.f("frame_rate"));
        if (ctx.b("loop_frames") && cells > 0) return wrapf(f, (float)cells);
        return std::clamp(f, 0.0f, last);
    }
    return std::clamp(off + t * last, 0.0f, last);
}

inline void applyFlipbook(const CookContext& ctx, SceneMaterial& m) {
    m.subUVColumns = std::clamp(ctx.i("columns"), 1, 256);
    m.subUVRows = std::clamp(ctx.i("rows"), 1, 256);
    m.frameBlend = ctx.b("frame_blend");
    m.motionVectorScale = std::max(0.0f, ctx.f("mv_strength"));
}

// Erosion parameters (used by fx.mesh and fx.sprite).
inline std::vector<ParamDef> erosionParams() {
    return {
        P::Ramp("erosion_over_life", Ramp::constant(0))
            .tip("Erosion threshold over the normalised life (0 = intact, 1 = gone): texels whose erosion value (R) is below it "
                 "disappear. Typical: 0 -> 1 over the second half of the life."),
        P::Float("erosion_softness", 0.1).range(0, 0.5).hardRange(0, 1).tip("Width of the soft edge above the threshold (0 = hard cut)."),
        P::Color("edge_color", 0, 0, 0, 1).tip("HDR colour added in a band of edge_width above the threshold (burning edge; black = off)."),
        P::Float("edge_width", 0).range(0, 0.3).hardRange(0, 1).tip("Width of the glowing edge band in erosion-value units."),
        P::Menu("edge_mode", {"soft", "hard"}, 0)
            .tip("soft: the edge colour fades out across edge_width; hard: a solid band of edge_color (toon dissolve)."),
        P::Vec2("erosion_uv_scale", 1, 1).range(0.1, 8).tip("Tiling of the erosion texture."),
        P::Vec2("erosion_uv_scroll", 0, 0).range(-2, 2).tip("Erosion UV scroll speed in UV per second."),
    };
}
inline void applyErosion(const CookContext& ctx, SceneMaterial& m, float t, float age) {
    m.erosionThreshold = ctx.ramp("erosion_over_life").evalFloat(t);
    m.erosionSoftness = std::max(0.0f, ctx.f("erosion_softness"));
    m.edgeColor = ctx.v4("edge_color");
    m.edgeWidth = std::max(0.0f, ctx.f("edge_width"));
    m.edgeHard = ctx.menuIs("edge_mode", "hard");
    m.erosionUvScale = ctx.v2("erosion_uv_scale");
    m.erosionUvScroll = ctx.v2("erosion_uv_scroll");
    m.erosionUvOffset = m.erosionUvScroll * age;
}

// Flow-map parameters (fx.sprite, fx.mesh, fx.ribbon, fx.beam; docs/spec/27-flowmap.md §3).
inline std::vector<ParamDef> flowParams() {
    return {
        P::Float("flow_strength", 0.15).range(0, 0.5).hardRange(-10, 10)
            .tip("Flow map: UV distance the texture moves along the flow vectors per flow_period at |v| = 1 (two-phase flow; "
                 "negative reverses it). Needs a texture on the flowmap input; 0 = off."),
        P::Float("flow_period", 1).range(0.25, 8).hardRange(0.01, 10000)
            .tip("Seconds of one flow cycle: each of the two phases moves for one period and restarts, cross-faded with the other."),
        P::Float("flow_phase_noise", 0).range(0, 1).hardRange(0, 16)
            .tip("Phase offset in cycles at B = 1 of the flow map: breaks up the cross-fade pulse (needs a B channel, img.flowmap phase_noise)."),
        P::Menu("flow_target", {"base", "erosion", "both"}, 0)
            .tip("Which lookups the flow moves: the base colour texture, the erosion texture, or both (single images only, not flipbooks)."),
        P::Vec2("flow_uv_scale", 1, 1).range(0.1, 8).tip("Tiling of the flow map lookup."),
        P::Vec2("flow_uv_scroll", 0, 0).range(-2, 2).tip("Flow map scroll speed in UV per second."),
    };
}

// Name of the node connected to input `port` (connection `index`), "" when unconnected.
inline std::string upstreamName(const CookContext& ctx, int port, int index = 0) {
    const Node& n = ctx.node();
    if (port < 0 || (size_t)port >= n.inputs.size() || (size_t)index >= n.inputs[(size_t)port].size()) return {};
    const Node* src = ctx.graph().find(n.inputs[(size_t)port][(size_t)index].node);
    return src ? src->name : std::string();
}

inline ImagePtr optImage(CookContext& ctx, int port) {
    if (!ctx.hasInput(port)) return nullptr;
    ImagePtr im = ctx.image(port);
    return im && !im->empty() ? im : nullptr;
}

// Flow map of a layer (docs/spec/27-flowmap.md §4.1): call after the texture, flipbook grid, six-way maps and
// erosion are set. The phase is frac(age / flow_period) with the layer age in seconds since start_frame (the age
// uv_scroll uses), computed in double from the frame so that it repeats exactly every period.
inline void applyFlow(CookContext& ctx, SceneMaterial& m, const LayerTime& lt, int port) {
    ImagePtr flow = optImage(ctx, port);
    if (!flow) return;
    m.flowTexture = flow;
    m.sources.flow = upstreamName(ctx, port);
    m.flowStrength = ctx.f("flow_strength");
    const double period = std::max(0.01, ctx.params().d("flow_period"));
    m.flowPeriod = (float)period;
    m.flowPhaseNoise = std::max(0.0f, ctx.f("flow_phase_noise"));
    m.flowBase = !ctx.menuIs("flow_target", "erosion");
    m.flowErosion = !ctx.menuIs("flow_target", "base");
    m.flowUvScale = ctx.v2("flow_uv_scale");
    m.flowUvScroll = ctx.v2("flow_uv_scroll");
    m.flowUvOffset = m.flowUvScroll * lt.age;
    const double framesPerCycle = period * std::max(1e-6, ctx.fps());
    double r = std::fmod(ctx.frame() - ctx.params().d("start_frame"), framesPerCycle);
    if (!std::isfinite(r)) r = 0;
    if (r < 0) r += framesPerCycle;
    m.flowPhase = (float)(r / framesPerCycle);
    if (!(m.flowPhase < 1.0f) || !(m.flowPhase >= 0.0f)) m.flowPhase = 0.0f; // 0.99999999 rounds to 1.0f
    if (!std::isfinite(m.flowStrength) || m.flowStrength == 0.0f) return; // off on purpose: no warnings
    const SceneFlowUse u = sceneFlowUse(m);
    const bool sixWay = m.sixWayPositive && m.sixWayNegative;
    if (m.flowBase && !u.base) {
        if (sixWay) ctx.warn("flow map: six-way lightmaps are not flowed; use flow_target: erosion");
        else if (m.texture) ctx.warn("flow map: flipbook textures are not flowed; use a single image or flow_target: erosion");
        else if (!u.erosion) ctx.warn("flow map has nothing to move: connect a texture or set flow_target: erosion");
    }
    if (m.flowErosion && !m.flowBase && !u.erosion) ctx.warn("flow_target erosion needs an erosion texture");
}

inline std::shared_ptr<Scene> emptyScene() { return std::make_shared<Scene>(); }

} // namespace vfx::fx

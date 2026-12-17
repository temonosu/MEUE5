// Parameter lists and readers shared by the volume renderers' nodes: img.rendervolume (src/render/img_rendervolume.cpp)
// and the fx.volume scene layer (src/nodes/fx/fx_volume.cpp). One definition, so both nodes offer the same quality
// and toon options with the same names, defaults, ranges and clamps.
// Spec: docs/spec/09-render-preview.md §3 (REQ-RENDER-039), docs/spec/25-toon.md §3.4, docs/spec/26-fx-volume.md §3.
#pragma once
#include "core/node.h"
#include "core/ramp.h"
#include "core/toon.h"

#include <algorithm>
#include <cmath>
#include <vector>

namespace vfx {

// Default emission ramp of the volume nodes: black -> red -> orange -> white.
inline Ramp defaultFireRamp() {
    return Ramp::colorKeys({{0.0f, Vec4(0, 0, 0, 1)},
                            {0.35f, Vec4(0.8f, 0.08f, 0.01f, 1)},
                            {0.65f, Vec4(1.0f, 0.45f, 0.05f, 1)},
                            {1.0f, Vec4(1.0f, 0.95f, 0.85f, 1)}});
}

// Quality options (docs/spec/09-render-preview.md §3); every default is neutral. `withLight2` adds the second light
// (img.rendervolume only: scene layers take their lights from the scene).
inline void appendVolumeQualityParams(std::vector<ParamDef>& ps, bool withLight2) {
    ps.push_back(P::Float("multi_scatter", 0).hardRange(0, 1)
                     .tip("Multiple-scattering approximation: adds softer, less shadowed octaves of light so thick smoke is not flat black on "
                          "its shadowed side. 0 = off (single scattering), 0.5-1 for dense smoke. Also lifts six-way lightmaps."));
    ps.push_back(P::Float("anisotropy", 0).hardRange(-0.95, 0.95)
                     .tip("Henyey-Greenstein phase g: > 0 scatters forward (bright rim when the light is behind the smoke), < 0 backward. "
                          "0 = isotropic. Smoke is typically 0.2-0.5. Beauty only."));
    ps.push_back(P::Menu("emission_mode", {"ramp", "blackbody"}, 0)
                     .tip("ramp: emission colour from emission_ramp. blackbody: physically based colour and intensity from temperature "
                          "(Kelvin = temperature x blackbody_kelvin, intensity grows with temperature^4)."));
    ps.push_back(P::Float("blackbody_kelvin", 1500).range(500, 6000).hardRange(100, 40000)
                     .tip("Black-body: Kelvin at temperature 1 (temperature scale). ~1200 dull red flames, 1500-2000 orange fire, 3000+ white-hot.")
                     .showIf("emission_mode==blackbody"));
    ps.push_back(P::Float("blackbody_intensity", 1).range(0, 10).minHard(0).tip("Black-body: emission intensity at temperature 1.").showIf("emission_mode==blackbody"));
    ps.push_back(P::Float("fire_light", 0).range(0, 4).minHard(0)
                     .tip("Fire lights the smoke: emission illuminates nearby density (needs the temperature input). 0 = off, 0.5-2 typical."));
    ps.push_back(P::Float("fire_light_radius", 0.3).range(0.01, 2).minHard(0.001).tip("Reach of the fire light in metres (blur radius)."));
    if (withLight2) {
        ps.push_back(P::Vec3("light2_dir", 0.7, 0.2, 0.6).range(-1, 1).tip("Second (rim / fill) light: direction the light travels in world space."));
        ps.push_back(P::Color("light2_color", 0, 0, 0, 1).tip("Second light colour and intensity; black = off (beauty)."));
    }
    ps.push_back(P::Menu("ambient_mode", {"flat", "sky_ground"}, 0)
                     .tip("flat: ambient is added uniformly. sky_ground: ambient comes from the sky (ambient colour, from above) and the "
                          "ground (ground_color, from below), occluded by the smoke itself."));
    ps.push_back(P::Color("ground_color", 0.06, 0.05, 0.045, 1).tip("Ambient light from below (ambient_mode = sky_ground).").showIf("ambient_mode==sky_ground"));
    ps.push_back(P::Float("ambient_occlusion", 1).range(0, 4).minHard(0)
                     .tip("How strongly the smoke blocks the sky / ground light (multiplies the extinction; 0 = no occlusion).").showIf("ambient_mode==sky_ground"));
    ps.push_back(P::Bool("jitter", false)
                     .tip("Offset each pixel's ray start by a fixed pseudo-random amount: removes banding (slicing) at low step counts. "
                          "Deterministic and identical every frame."));
    ps.push_back(P::Int("jitter_seed", 0).hardRange(0, 1000000).tip("Seed of the jitter pattern."));
    ps.push_back(P::Bool("adaptive", false)
                     .tip("Subdivide ray-march steps where the smoke is dense (step opacity above adaptive_threshold): crisper detail "
                          "for the same base step count."));
    ps.push_back(P::Float("adaptive_threshold", 0.02).hardRange(0.001, 1).tip("Step opacity above which a step is subdivided."));
    ps.push_back(P::Int("adaptive_refine", 4).hardRange(2, 16).tip("Sub-steps of a subdivided step."));
    ps.push_back(P::Float("detail_amount", 0).hardRange(0, 0.95)
                     .tip("Render-time detail: erodes the density with fractal noise so the edges break up into wisps below the voxel "
                          "size. 0 = off, 0.2-0.5 typical. The cores (density ~1) are kept."));
    ps.push_back(P::Float("detail_scale", 0.1).range(0.005, 2).minHard(0.001).tip("Size of the largest detail noise features in metres."));
    ps.push_back(P::Int("detail_octaves", 3).hardRange(1, 6).tip("Noise octaves of the detail (more = finer)."));
    ps.push_back(P::Vec3("detail_offset", 0, 0, 0).range(-10, 10)
                     .tip("Offset of the detail noise. Set it to the volume's motion (e.g. an expression of $F) to keep the pattern on a "
                          "moving volume; animate it to make the detail drift."));
    ps.push_back(P::Color("shadow_tint", 1, 1, 1, 1)
                     .tip("Colour of light deep in the shadow (per-channel transmittance Ts^(1/tint)); white = neutral, warm tints give "
                          "rich smoke shadows (beauty)."));
    ps.push_back(P::Color("albedo_dense", 1, 1, 1, 1).tip("Albedo multiplier reached at density 1: tints the dense cores differently from thin wisps (beauty)."));
}

// Toon / anime-style shading (docs/spec/25-toon.md §3.4). `withOutputMenu` adds toon_output (img.rendervolume only).
// `shadingTip` is the tip of the `shading` menu (it names the options that toon ignores, which differ per node).
inline void appendVolumeToonParams(std::vector<ParamDef>& ps, bool withOutputMenu, const char* shadingTip) {
    ps.push_back(P::Menu("shading", {"realistic", "toon"}, 0).tip(shadingTip));
    if (withOutputMenu)
        ps.push_back(P::Menu("toon_output", {"shaded", "data"}, 0)
                         .tip("shaded: the cel-shaded image. data: the toon G-buffer instead (R = key-light value, G = opacity, B = heat "
                              "coverage, A = depth of the alpha_threshold surface, 1 = none) for custom shading with img.wrangle / img.toon.")
                         .showIf("shading==toon"));
    ps.push_back(P::Int("toon_bands", 3).hardRange(0, 16).tip("Number of light bands (2 = two-tone light / shadow). 0 = map the light through toon_ramp "
                                                              "directly (use a constant ramp for custom band thresholds).").showIf("shading==toon"));
    ps.push_back(P::Float("toon_band_softness", 0).hardRange(0, 1).tip("Softens each band step (0 = hard cel steps, 0.1-0.3 = slightly smoothed).").showIf("shading==toon"));
    ps.push_back(P::ColorRamp("toon_ramp", toon::defaultRamp())
                     .tip("Colour by quantised light: left = shadow side, right = lit side. Default: blue-grey shadow -> grey -> white.").showIf("shading==toon"));
    ps.push_back(P::Float("toon_smoothing", 0).range(0, 8).hardRange(0, 32)
                     .tip("Blur (pixels) of the light and heat before banding: removes speckled bands on noisy sims. 0 = off, 1-3 typical.").showIf("shading==toon"));
    ps.push_back(P::Int("toon_emission_bands", 4).hardRange(2, 16)
                     .tip("Fire bands from the temperature (needs the temperature input): N bands give N-1 fire colours from emission_ramp. "
                          "emission_scale scales the heat (more = more of the hot bands).").showIf("shading==toon"));
    ps.push_back(P::Menu("opacity_mode", {"soft", "hard"}, 1).tip("hard: alpha is 0 or 1 at alpha_threshold (cel look). soft: the volume's opacity.").showIf("shading==toon"));
    ps.push_back(P::Float("alpha_threshold", 0.5).hardRange(0.001, 0.999)
                     .tip("Opacity at which the toon silhouette (and its depth for inner lines) is placed. Lower = fuller shapes.").showIf("shading==toon"));
    ps.push_back(P::Float("alpha_softness", 0).hardRange(0, 1).tip("Softens the hard alpha edge (0 = binary; 0.05-0.2 for anti-aliased edges).").showIf("shading==toon"));
    ps.push_back(P::Float("outline_width", 1.5).range(0, 8).hardRange(0, 64)
                     .tip("Silhouette line width in output pixels (0 = off). Scale it by N when rendering at N x for out.flipbook supersample.").showIf("shading==toon"));
    ps.push_back(P::Menu("outline_position", {"inside", "outside"}, 0).tip("inside: the line covers the edge of the shape; outside: it is drawn around it (grows the alpha).").showIf("shading==toon"));
    ps.push_back(P::Color("line_color", 0.08, 0.05, 0.12, 1).tip("Colour of the outline and inner lines; alpha = line strength.").showIf("shading==toon"));
    ps.push_back(P::Float("inner_line_width", 1).range(0, 4).hardRange(0, 16)
                     .tip("Lines (output pixels) where a nearer puff overlaps a farther one (depth step above line_depth_threshold). 0 = off.").showIf("shading==toon"));
    ps.push_back(P::Float("line_depth_threshold", 0.08).hardRange(0.001, 1)
                     .tip("Depth step that makes an inner line, as a fraction of the volume's bounds diagonal (smaller = more lines).").showIf("shading==toon"));
    ps.push_back(P::Float("rim_width", 0).range(0, 8).hardRange(0, 64).tip("Width (output pixels) of a highlight along the light-facing silhouette edge (0 = off).").showIf("shading==toon"));
    ps.push_back(P::Color("rim_color", 1, 1, 1, 1).tip("Rim highlight colour; alpha = strength.").showIf("shading==toon"));
    ps.push_back(P::Float("rim_facing", 0.3).hardRange(-1, 1).tip("How directly an edge must face the light to get the rim (1 = only edges pointing at the light, -1 = all edges).").showIf("shading==toon"));
}

namespace volparams {
inline float finite(float v, float fallback) { return std::isfinite(v) ? v : fallback; }
inline Vec3 nonNeg3(Vec3 v) { return Vec3(std::max(0.0f, v.x), std::max(0.0f, v.y), std::max(0.0f, v.z)); }
inline void setRamp(const Ramp*& dst, const Ramp& r) { dst = &r; }
inline void setRamp(Ramp& dst, const Ramp& r) { dst = r; }
} // namespace volparams

// Reads the quality options (without light2) into any struct with the VolumeRenderOptions field names
// (VolumeRenderOptions, SceneVolumeShading).
template <class O>
void readVolumeQuality(const CookContext& ctx, O& o) {
    using volparams::finite;
    using volparams::nonNeg3;
    o.multiScatter = clampT(finite(ctx.f("multi_scatter"), 0.0f), 0.0f, 1.0f);
    o.anisotropy = clampT(finite(ctx.f("anisotropy"), 0.0f), -0.95f, 0.95f);
    o.blackbody = ctx.menuIs("emission_mode", "blackbody");
    o.blackbodyKelvin = clampT(finite(ctx.f("blackbody_kelvin"), 1500.0f), 100.0f, 40000.0f);
    o.blackbodyIntensity = std::max(0.0f, finite(ctx.f("blackbody_intensity"), 1.0f));
    o.fireLight = std::max(0.0f, finite(ctx.f("fire_light"), 0.0f));
    o.fireLightRadius = std::max(0.001f, finite(ctx.f("fire_light_radius"), 0.3f));
    o.skyAmbient = ctx.menuIs("ambient_mode", "sky_ground");
    o.groundColor = nonNeg3(ctx.v4("ground_color").xyz());
    o.ambientOcclusion = std::max(0.0f, finite(ctx.f("ambient_occlusion"), 1.0f));
    o.jitter = ctx.b("jitter");
    o.jitterSeed = (uint32_t)ctx.i("jitter_seed");
    o.adaptive = ctx.b("adaptive");
    o.adaptiveThreshold = clampT(finite(ctx.f("adaptive_threshold"), 0.02f), 0.001f, 1.0f);
    o.adaptiveRefine = clampT(ctx.i("adaptive_refine"), 2, 16);
    o.detailAmount = clampT(finite(ctx.f("detail_amount"), 0.0f), 0.0f, 0.95f);
    o.detailScale = std::max(0.001f, finite(ctx.f("detail_scale"), 0.1f));
    o.detailOctaves = clampT(ctx.i("detail_octaves"), 1, 6);
    o.detailOffset = ctx.v3("detail_offset");
    o.shadowTint = ctx.v4("shadow_tint").xyz();
    o.albedoDense = nonNeg3(ctx.v4("albedo_dense").xyz());
}

// Reads the toon options (except `enabled` and toon_output) into any struct with the VolumeToonOptions field names
// (VolumeToonOptions: ramp is a pointer into the node's parameters; SceneVolumeToon: ramp is a copy).
template <class T>
void readVolumeToon(const CookContext& ctx, T& t) {
    using volparams::finite;
    t.bands = clampT(ctx.i("toon_bands"), 0, 16);
    t.bandSoftness = clampT(finite(ctx.f("toon_band_softness"), 0.0f), 0.0f, 1.0f);
    volparams::setRamp(t.ramp, ctx.ramp("toon_ramp"));
    t.smoothing = clampT(finite(ctx.f("toon_smoothing"), 0.0f), 0.0f, 32.0f);
    t.emissionBands = clampT(ctx.i("toon_emission_bands"), 2, 16);
    t.hardAlpha = ctx.menuIs("opacity_mode", "hard");
    t.alphaThreshold = clampT(finite(ctx.f("alpha_threshold"), 0.5f), 0.001f, 0.999f);
    t.alphaSoftness = clampT(finite(ctx.f("alpha_softness"), 0.0f), 0.0f, 1.0f);
    t.outlineWidth = clampT(finite(ctx.f("outline_width"), 0.0f), 0.0f, 64.0f);
    t.outlineOutside = ctx.menuIs("outline_position", "outside");
    t.lineColor = ctx.v4("line_color");
    t.innerLineWidth = clampT(finite(ctx.f("inner_line_width"), 0.0f), 0.0f, 16.0f);
    t.lineDepthThreshold = clampT(finite(ctx.f("line_depth_threshold"), 0.08f), 0.001f, 1.0f);
    t.rimWidth = clampT(finite(ctx.f("rim_width"), 0.0f), 0.0f, 64.0f);
    t.rimColor = ctx.v4("rim_color");
    t.rimFacing = clampT(finite(ctx.f("rim_facing"), 0.3f), -1.0f, 1.0f);
}

} // namespace vfx

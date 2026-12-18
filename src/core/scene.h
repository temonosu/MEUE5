// A renderable snapshot of a complete effect at one frame: meshes, sprite particles and lights with
// VFX materials, plus environment and post-process settings. fx.* nodes build scenes, renderScene()
// (render/render.h) draws them with the CPU or the GPU renderer, and the viewport / render_preview
// show them, so the combined effect can be judged before it is rebuilt in Unreal Engine.
//
// The exact rendering semantics (pass order, sorting, blend equations, every material term, depth
// fade, refraction, bloom, tone mapping, colour space, straight-alpha output) are specified in
// docs/spec/19-effect-preview.md §4. The CPU renderer (src/render/scene_render.cpp) is the reference;
// a GPU implementation must reproduce it within the tolerances given there.
//
// A Scene is immutable data like every other graph value. Everything in it is already evaluated for
// the frame it was cooked at (sprite positions, flipbook frame, erosion threshold, UV offsets, ...).
// Fields marked "export only" are not used by the renderer; out.effect writes them to FX_<name>.json.
#pragma once
#include "core/data.h"
#include "core/geometry.h"
#include "core/image.h"
#include "core/math.h"
#include "core/scene_volume.h"

#include <memory>
#include <string>
#include <vector>

namespace vfx {

enum class SceneBlend : uint8_t {
    Opaque = 0,    // depth tested and written; alpha-tested at 0.5 (UE "Masked")
    Alpha,         // translucent: C = c*a + C*(1-a)              (UE "Translucent")
    Additive,      // translucent: C = C + c*a                    (UE "Additive")
    Premultiplied, // translucent: C = c + C*(1-a), c not scaled  (UE "AlphaComposite")
};

enum class SceneItemKind : uint8_t {
    Mesh = 0, // closed polygons of `geometry` (fan-triangulated); polylines and loose points are ignored
    Sprites,  // one quad per point of `geometry` (every point, whether or not it is used by a primitive)
    Ribbons,  // one camera/normal/side-facing strip per polyline of geometry (docs/spec/23-ribbons.md §3)
    Decal,    // unit box [-0.5,0.5]^3 (transform) projected onto opaque receivers (docs/spec/24-decals.md §4); geometry unused
    Volume,   // ray-marched density volume (docs/spec/26-fx-volume.md); geometry unused, data in SceneItem::volume
};

enum class SpriteFacing : uint8_t {
    Camera = 0, // in the camera's view plane (screen aligned), rotated by "spriterot"
    Velocity,   // long axis (u) along the view-plane projection of "v", stretched by `stretch` seconds
    Horizontal, // lies flat on the ground plane (normal +Y), rotated about +Y by "spriterot"
};

// How a Ribbons item turns its polylines into strips (docs/spec/23-ribbons.md §3, UE ENiagaraRibbonFacingMode).
enum class RibbonFacing : uint8_t {
    Camera = 0, // faces the camera (UE Screen)
    Normal,     // faces the per-point "N" attribute (UE Custom: RibbonFacing = facing vector)
    Side,       // the per-point "side" attribute is the width direction (UE Custom Side Vector)
};

// Upstream node names of the inputs a layer was built from (export only): out.effect matches them
// against the out.* nodes of the graph to name the exported textures / meshes a material uses.
struct SceneSourceRefs {
    std::string texture, motionVectors, erosion, distortion, sixWayPositive, sixWayNegative, geometry, instanceMesh;
    std::string decalNormal, decalEmissive;
    std::string flow; // flow map (docs/spec/27-flowmap.md)
};

// Decal-only material terms (docs/spec/24-decals.md §3.4 / §4). The base colour / alpha come from
// SceneMaterial::texture * tint, the glow from emissionColor * emissive, erosion as for other items.
struct SceneDecal {
    ImagePtr normal;            // tangent-space normal map (DirectX: +G = +v), null = surface normal unchanged
    ImagePtr emissive;          // RGB multiplier of the glow, null = 1
    float normalStrength = 1.0f;
    bool affectColor = true;    // false: the decal only changes the normal / adds glow
    float roughness = -1.0f;    // export only (< 0: not written)
    float fadeIn = 0, fadeOut = 0; // export only: frames (UE DecalComponent FadeInDuration / FadeDuration)
    bool grow = false;          // export only: erosion_mode grow (threshold = 1 - ramp)
};

// A VFX material in the vocabulary of an Unreal translucent / additive material.
// Texture channels are linear. A null texture means "white" (meshes) or "soft disc" (sprites).
struct SceneMaterial {
    SceneBlend blend = SceneBlend::Alpha;
    bool lit = false;           // true: Lambert from the scene lights + ambient; false: unlit / emissive
    bool doubleSided = true;    // false culls back faces of meshes (sprites are always two-sided)
    bool useVertexColor = true; // multiply by the Cd / Alpha attributes (points or vertices)

    Vec4 tint{1, 1, 1, 1};  // multiplies colour and alpha
    float emissive = 1.0f;  // HDR multiplier on the colour of unlit materials (values > 1 feed bloom)

    // Base colour (RGBA). For Sprites the per-point "frame" attribute (float) selects the flipbook cell
    // when the grid is larger than 1 x 1; for meshes `frame` below is used.
    ImagePtr texture;
    int subUVColumns = 1, subUVRows = 1; // flipbook grid of `texture` (1 x 1 = plain texture)
    float frame = 0.0f;                  // flipbook frame for meshes (fractional = blend to the next)
    bool frameBlend = true;              // cross-fade between consecutive flipbook frames
    ImagePtr motionVectors;              // optional motion-vector atlas (same grid; RG, 0.5 = still), see out.flipbook
    float motionVectorScale = 0.0f;      // displacement in cell UV at RG = 1 (out.flipbook mv_max_displacement)
    Vec2 uvOffset{0, 0}, uvScale{1, 1};  // uv' = uv * uvScale + uvOffset before sampling `texture`
    Vec2 uvScroll{0, 0};                 // export only: UV per second that produced uvOffset (UE Panner speed)

    // Erosion / dissolve: pixels whose erosion value (R of the texture) is below `erosionThreshold`
    // disappear (threshold <= 0 disables it); `erosionSoftness` widens the edge above the threshold and
    // `edgeColor` (HDR RGB, alpha unused) lights a band of `edgeWidth` above the threshold (burning edge).
    ImagePtr erosionTexture;
    float erosionThreshold = 0.0f;
    float erosionSoftness = 0.05f;
    Vec4 edgeColor{0, 0, 0, 0};
    float edgeWidth = 0.0f;
    bool edgeHard = false; // toon: the edge band is solid ((e - th) < edgeWidth) instead of fading out
    Vec2 erosionUvOffset{0, 0}, erosionUvScale{1, 1};
    Vec2 erosionUvScroll{0, 0}; // export only

    // UV distortion: `distortionTexture` RG (0.5 = none) shifts the base and erosion UVs by
    // (RG - 0.5) * 2 * distortionStrength.
    ImagePtr distortionTexture;
    float distortionStrength = 0.0f;
    Vec2 distortionUvOffset{0, 0}, distortionUvScale{1, 1};
    Vec2 distortionUvScroll{0, 0}; // export only

    // Flow map (docs/spec/27-flowmap.md): `flowTexture` RG (0.5 = still) moves the base and / or erosion texture
    // along its vectors with two-phase flow: F = (RG - 0.5) * 2 * flowStrength, phases p0 = frac(c), p1 = frac(c + 0.5)
    // with c = flowPhase + flowPhaseNoise * B, two lookups at uv' - F * p0 and uv' - F * p1 blended by |2 p0 - 1|.
    // Active only as sceneFlowUse() below says (a texture is connected and flowStrength != 0).
    ImagePtr flowTexture;
    float flowStrength = 0.0f;
    float flowPeriod = 1.0f;     // export only: seconds per cycle (flowPhase is already evaluated)
    float flowPhase = 0.0f;      // frac(age / period), in [0, 1)
    float flowPhaseNoise = 0.0f; // cycles of phase offset at B = 1
    Vec2 flowUvOffset{0, 0}, flowUvScale{1, 1}; // flow lookup: uv * flowUvScale + flowUvOffset
    Vec2 flowUvScroll{0, 0};     // export only
    bool flowBase = true, flowErosion = false; // flow_target: base, erosion or both

    float fresnelPower = 0.0f;    // > 0: f = pow(1 - |N.V|, power); alpha *= lerp(1, f, s) for s = fresnelStrength >= 0
    float fresnelStrength = 0.0f; // negative: alpha *= lerp(1, 1 - f, -s) (fades the silhouette instead of the centre)
    float depthFade = 0.0f;       // metres over which the item fades where it meets opaque geometry (soft particles)
    float refraction = 0.0f;      // > 0: shifts the opaque scene seen through the item (heat haze, shockwave)

    // Six-way lighting (lit smoke flipbooks, img.rendervolume layout): both maps set -> the colour comes
    // from the lightmaps lit by the scene lights (the base texture is not used); alpha = positive.A.
    ImagePtr sixWayPositive, sixWayNegative;
    Vec3 emissionColor{0, 0, 0}; // six-way: colour multiplied by negative.A (emission) and added

    SceneSourceRefs sources; // export only
};

// Which lookups of a material the flow map moves (docs/spec/27-flowmap.md §4.5). The CPU and GPU renderers and
// out.effect all use this one predicate; when it says nothing, they run exactly the code they ran without flow maps.
// The base is flowed only for a single image (not a flipbook, not six-way), erosion only with an erosion texture.
struct SceneFlowUse {
    bool base = false, erosion = false;
    bool any() const { return base || erosion; }
};
inline SceneFlowUse sceneFlowUse(const SceneMaterial& m) {
    SceneFlowUse u;
    if (!m.flowTexture || m.flowTexture->empty() || !std::isfinite(m.flowStrength) || m.flowStrength == 0.0f) return u;
    const bool sixWay = m.sixWayPositive && m.sixWayNegative;
    u.base = m.flowBase && m.texture && !m.texture->empty() && !sixWay && std::max(1, m.subUVColumns) * std::max(1, m.subUVRows) <= 1;
    u.erosion = m.flowErosion && m.erosionTexture && !m.erosionTexture->empty();
    return u;
}

// Ribbon / beam layer description for out.effect (export only; docs/spec/23-ribbons.md §5).
struct SceneRibbonInfo {
    std::string source;  // curves | trail | blade | particles | beam
    std::string uvMode;  // stretch | tile | per_segment
    float tileLength = 1, maxAge = 0, spawnRate = 0, maxLength = 0, bladeLength = 0;
    int subdivisions = 0, ribbons = 0;
    bool hasHead = false;
    Vec3 head{0}, side{0}; // item-local head position and side vector of the first ribbon
    Vec3 beamStart{0}, beamEnd{0};
};

struct SceneItem {
    std::string name;      // the layer's node name (shown in summaries, FX_<name>.json layer name)
    std::string layerType; // export only: "sprite" | "particles" | "mesh" | "ribbon" | "beam" | "decal" | "volume" | "" (other producers)
    SceneItemKind kind = SceneItemKind::Mesh;
    // Mesh: polygons with P, N, uv, Cd, Alpha. Sprites: points with P, pscale, Cd, Alpha, v, spriterot, frame.
    GeometryPtr geometry;
    Mat4 transform = Mat4::identity();
    SceneMaterial material;
    SpriteFacing facing = SpriteFacing::Camera;
    float stretch = 0.0f;   // Velocity facing: extra half length = 0.5 * stretch * |v in the view plane|
    float sizeScale = 1.0f; // multiplies the sprite size (pscale = half width in metres, default 0.05)
    float aspect = 1.0f;    // sprite height / width (Camera, Horizontal) or width / length (Velocity)
    int sortPriority = 0;   // translucent items with a higher priority draw later (on top)
    float life = -1.0f;     // export only: normalised layer life at this frame (-1 = not a timed layer)
    float age = 0.0f;       // export only: seconds since the layer's start_frame, in the layer's own (time-shifted) time
    // Ribbons: polylines with P, width (full width, m), ribbonu, Cd, Alpha, N, side, twist (degrees).
    RibbonFacing ribbonFacing = RibbonFacing::Camera;
    SceneRibbonInfo ribbon; // export only
    // Decal: the item has no geometry; transform maps the unit box [-0.5,0.5]^3 to the world (+X = u,
    // +Z = v, -Y = projection direction). material.texture / tint / erosion / emissionColor / emissive apply.
    SceneDecal decal;
    // Volume: transform maps the density's local space (its own bounds) to the world (docs/spec/26-fx-volume.md §3.3).
    std::shared_ptr<const SceneVolume> volume;
};

// Name of an item kind in summaries and FX_<name>.json ("kind").
inline const char* sceneItemKindName(SceneItemKind k) {
    switch (k) {
        case SceneItemKind::Sprites: return "sprites";
        case SceneItemKind::Ribbons: return "ribbons";
        case SceneItemKind::Decal: return "decal";
        case SceneItemKind::Volume: return "volume";
        default: return "mesh";
    }
}

struct SceneLight {
    enum class Type : uint8_t { Directional = 0, Point };
    std::string name;
    Type type = Type::Directional;
    Vec3 position{0, 2, 0};               // Point
    Vec3 direction{-0.4f, -0.8f, -0.45f}; // Directional: the direction the light travels
    Vec3 color{1, 1, 1};
    float intensity = 1.0f;
    float radius = 5.0f;                  // Point: distance at which the light has faded to zero
};

struct SceneEnvironment {
    Vec4 background{0.02f, 0.02f, 0.025f, 1.0f}; // alpha < 1 gives a transparent background
    bool backgroundGradient = false;              // true: vertical gradient backgroundTop (top row) -> background (bottom row)
    Vec4 backgroundTop{0.06f, 0.06f, 0.08f, 1.0f};
    Vec3 ambient{0.25f, 0.25f, 0.28f};
    bool ground = false;                          // opaque lit ground plane on y = groundHeight
    float groundHeight = 0.0f;
    Vec3 groundColor{0.18f, 0.18f, 0.19f};
    float groundSize = 20.0f;                     // metres (square, centred under the content)
    bool volumeBehindTranslucency = true;         // fx.scene volume_translucency (docs/spec/26-fx-volume.md §4.5): true = UE default
};

struct ScenePost {
    float exposure = 0.0f;       // stops
    float bloomIntensity = 0.0f; // 0 = off
    float bloomThreshold = 1.0f; // linear luminance above which pixels bloom
    float bloomRadius = 0.02f;   // Gaussian sigma as a fraction of the image height
    enum class Tonemap : uint8_t { None = 0, Aces, Reinhard };
    Tonemap tonemap = Tonemap::None;
};

// Camera suggested by fx.scene. renderScene uses it instead of auto framing (SceneRenderOptions::
// useSceneCamera), so a playing effect is not re-framed every frame. Same conventions as render's Camera.
struct SceneCamera {
    bool valid = false;
    Vec3 target{0, 0.5f, 0};
    float yaw = 30.0f, pitch = 12.0f, distance = 6.0f, fovY = 40.0f;
};

// A named time of the effect ("fire", "impact") set by fx.marker, in frames of the scene's own timeline (fx.timeshift and
// fx.impact remap it). Every frame's scene carries all markers. Spec: docs/spec/28-timeline.md
struct SceneMarker {
    std::string name;
    double frame = 0;
    Vec4 color{1.0f, 0.6f, 0.1f, 1.0f};
    std::string comment;
};

// One hit set by fx.impact: its settings (fx.impact `strength` already applied) and the time since it. The state of every
// frame is a pure function of this (core/impact.h), so a later fx.impact can keep an earlier hit running through its own
// hit stop, and out.effect can export the settings. Durations are in frames. Spec: docs/spec/29-impact.md §3.4
struct SceneImpactEvent {
    std::string name;             // the fx.impact node
    double age = 0;               // output frames since the impact at the cooked frame (negative = still to come)
    bool still = false;           // the age stands still with the picture (fx.timeshift speed 0)
    Vec3 center{0, 0, 0};         // world position of the hit
    // hit stop (already applied to the scene's time; kept for the export)
    float stopDelay = 0, stopFrames = 0, stopSpeed = 0; // start after the impact (negative: before it, played backwards), frames added to the timeline (0 = none), speed
    // camera
    float shakeOffset = 0, shakeRotation = 0; // metres, degrees at the impact
    float shakeFrequency = 12, shakeDuration = 0, shakeDecay = 2; // Hz, frames, exponent of the fade
    int shakeSeed = 0;
    float fovPunch = 0, fovDuration = 0, fovDecay = 2;
    // impact frames
    int frameCount = 0, frameHold = 1; // images, output frames each one stays
    float frameAmount = 0, frameThreshold = 0.5f;
    bool frameAlternate = true, frameInvertFirst = false;
    Vec3 frameDark{0, 0, 0}, frameLight{1, 1, 1};
    // screen effects: value at the start, duration and exponent of the fade. Flash, blur and chroma start after the impact frames
    Vec3 flashColor{1, 1, 1};
    float flashAmount = 0, flashDuration = 0, flashDecay = 2, flashFalloff = 0;
    float blurAmount = 0, blurDuration = 0, blurDecay = 2;
    float chromaAmount = 0, chromaDuration = 0, chromaDecay = 2;
    float linesAmount = 0, linesDuration = 0, linesDecay = 1;
    float lineDensity = 120, lineInner = 0.35f;
    Vec3 lineColor{1, 1, 1};
};

// Camera and full-screen state of the impacts at the cooked frame, set by fx.impact. Inactive (the default) leaves the
// render bit-identical. Spec: docs/spec/29-impact.md §4
struct SceneImpact {
    bool active = false;
    Vec3 center{0, 0, 0};         // world position the screen effects radiate from
    Vec3 shakeOffset{0, 0, 0};    // metres in camera space (right, up, back)
    Vec3 shakeRotation{0, 0, 0};  // degrees: pitch (up), yaw (right), roll (clockwise)
    float fovDelta = 0;           // degrees added to the vertical field of view (negative = punch in)
    float frameAmount = 0;        // impact frame: 0 = off, 1 = fully two-tone
    float frameThreshold = 0.5f;  // display brightness that splits dark from light
    float frameInvert = 0;        // 1 = dark and light swapped
    Vec3 frameDark{0, 0, 0}, frameLight{1, 1, 1};
    Vec4 flash{1, 1, 1, 0};       // rgb, a = amount
    float flashFalloff = 0;       // 0 = even over the picture, 1 = light from the centre that fades outwards
    float radialBlur = 0;         // blur length as a fraction of the distance to the centre
    float chromatic = 0;          // red / blue offset as a fraction of the distance to the centre
    float speedLines = 0;         // opacity of the radial lines
    float lineDensity = 120;      // lines around the centre
    float lineInner = 0.35f;      // zone without lines, 1 = half the picture (elliptical)
    float lineSeed = 0;           // changes the pattern (stepped over time)
    Vec3 lineColor{1, 1, 1};
    std::vector<SceneImpactEvent> events; // every fx.impact upstream, whether or not it is active at this frame
};

class Scene final : public Data {
public:
    DataType type() const override { return DataType::Scene; }
    size_t memoryUsage() const override {
        // Geometry and textures are shared with the nodes that made them; count the scene's own storage.
        size_t n = sizeof(*this) + items.capacity() * sizeof(SceneItem) + lights.capacity() * sizeof(SceneLight) +
                   markers.capacity() * sizeof(SceneMarker) + impact.events.capacity() * sizeof(SceneImpactEvent);
        for (const SceneMarker& m : markers) n += m.name.capacity() + m.comment.capacity();
        return n;
    }

    std::vector<SceneItem> items;
    std::vector<SceneLight> lights;
    SceneEnvironment environment;
    ScenePost post;
    SceneCamera camera;
    std::vector<SceneMarker> markers; // fx.marker, in the order they were added
    SceneImpact impact;               // fx.impact
    bool hasEnvironment = false; // set by fx.scene; merges keep the environment / post / camera of the first input that has one
};

using ScenePtr = std::shared_ptr<const Scene>;

} // namespace vfx

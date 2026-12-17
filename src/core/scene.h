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

class Scene final : public Data {
public:
    DataType type() const override { return DataType::Scene; }
    size_t memoryUsage() const override {
        // Geometry and textures are shared with the nodes that made them; count the scene's own storage.
        return sizeof(*this) + items.capacity() * sizeof(SceneItem) + lights.capacity() * sizeof(SceneLight);
    }

    std::vector<SceneItem> items;
    std::vector<SceneLight> lights;
    SceneEnvironment environment;
    ScenePost post;
    SceneCamera camera;
    bool hasEnvironment = false; // set by fx.scene; merges keep the environment / post / camera of the first input that has one
};

using ScenePtr = std::shared_ptr<const Scene>;

} // namespace vfx

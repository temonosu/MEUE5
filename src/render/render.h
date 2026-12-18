// Renderer used for previews (GUI viewport, MCP render_preview), render nodes (img.render,
// img.rendervolume, img.renderscene) and baking (six-way lighting, sprite flipbooks).
// Two backends draw the same pictures: the CPU software renderer (always available, deterministic,
// the reference) and the GPU renderer in src/gpu (optional, see "Backend selection" below).
// Contract: docs/spec/09-render-preview.md, 18-gpu-renderer.md, 19-effect-preview.md. This header is
// the stable API consumed by src/session and src/app; implementations live in src/render/*.cpp.
#pragma once
#include "core/geometry.h"
#include "core/image.h"
#include "core/ramp.h"
#include "core/scene.h"
#include "core/volume.h"

#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace vfx {

// Orbit camera. With yaw = 0 and pitch = 0 the camera sits on the +Z side of the target and looks
// toward -Z (world +X is to the right, +Y is up). Positive yaw moves the camera toward +X; positive
// pitch raises the camera so that it looks down on the target.
struct Camera {
    Vec3 target{0, 0, 0};
    float yaw = 35.0f;        // degrees around +Y
    float pitch = 20.0f;      // degrees above the horizon, clamped to [-89, 89]
    float distance = 5.0f;    // metres from the target
    float fovY = 35.0f;       // vertical field of view in degrees (perspective)
    bool ortho = false;
    float orthoHeight = 2.0f; // visible world height in metres (orthographic)
    float nearZ = 0.01f, farZ = 1000.0f;
    // Camera shake (fx.impact, docs/spec/29-impact.md §4.1), applied by view() and the renderers' camera basis on top of the
    // orbit: metres along the camera's right / up / back axes, degrees of pitch (up) / yaw (right) / roll (clockwise).
    Vec3 shakeOffset{0, 0, 0}, shakeRotation{0, 0, 0};
    bool shaken() const { return shakeOffset.x != 0 || shakeOffset.y != 0 || shakeOffset.z != 0 || shakeRotation.x != 0 || shakeRotation.y != 0 || shakeRotation.z != 0; }

    Vec3 position() const; // of the orbit, without the shake
    Mat4 view() const;
    Mat4 projection(float aspect) const; // aspect = width / height
    // Returns `base` re-targeted and re-distanced (or re-sized when ortho) so that `bounds` fills the
    // view with the given margin factor. Yaw, pitch, fov and projection type are kept. Empty bounds
    // return a camera framing a unit box at the origin.
    static Camera framing(const BBox& bounds, const Camera& base, float aspect, float margin = 1.15f);
};

enum class ShadeMode : uint8_t {
    Lit = 0, // Cd * texture, Lambert + ambient using N (computed when missing)
    Unlit,   // Cd * texture
    UV,      // procedural UV checker with a colour gradient (checks UV layout and orientation)
    Normals, // world normal as colour (0.5 + 0.5 n)
};
enum class BlendMode : uint8_t {
    Opaque = 0, // depth tested and written
    Alpha,      // back-to-front sorted, alpha = Alpha attribute * texture alpha
    Additive,   // order independent, colour * alpha added (the usual VFX "glow" look)
};
bool parseShadeMode(std::string_view s, ShadeMode& out); // "lit" "unlit" "uv" "normals"
bool parseBlendMode(std::string_view s, BlendMode& out); // "opaque" "alpha" "additive"

struct GeoRenderOptions {
    int width = 512, height = 512;
    Camera camera;
    bool autoFrame = true;          // frame the geometry bounds (keeps yaw / pitch / fov / projection)
    ShadeMode shading = ShadeMode::Lit;
    BlendMode blend = BlendMode::Opaque;
    bool doubleSided = true;        // false culls back faces (CCW = front)
    bool wireframe = false;         // overlay polygon edges
    bool showGrid = false;          // 1 m ground grid on y = 0 plus X (red) / Z (blue) axes; viewport only
    // Points that belong to no primitive (particles, scatter results) are drawn as sprites or dots.
    bool sprites = true;            // true: camera-facing soft discs with world radius pscale (default 0.05)
    float pointSize = 3.0f;         // radius in pixels when sprites == false
    float lineWidth = 1.5f;         // polyline width in pixels (scaled by the "width" attribute when present)
    const Image* texture = nullptr; // sampled with "uv" (repeat, bilinear); multiplies Cd and Alpha
    Vec4 background{0.10f, 0.10f, 0.12f, 1.0f}; // alpha < 1 gives a transparent background
    Vec3 lightDir{-0.4f, -0.8f, -0.45f};        // direction the light travels, world space
    float ambient = 0.35f;
    float exposure = 0.0f;          // stops, applied to the final colour
    int supersample = 1;            // 1 or 2 (2x2 ordered super-sampling)
};

// Renders polygons, polylines and loose points. Output is linear RGBA with straight (non-premultiplied)
// alpha; alpha is the accumulated coverage over a transparent background, 1 where the background is opaque.
std::shared_ptr<Image> renderGeometry(const Geometry& geo, const GeoRenderOptions& opt);

enum class VolumeOutput : uint8_t {
    Beauty = 0,     // lit smoke + emission over the background
    Alpha,          // opacity only (RGB = A = 1 - transmittance)
    SixWayPositive, // R = lit from camera right, G = lit from above, B = lit from behind (back light); A = opacity
    SixWayNegative, // R = lit from camera left, G = lit from below, B = lit from the front (camera); A = emission luminance
    ToonData,       // toon G-buffer (docs/spec/25-toon.md §3): R = straight key-light value, G = opacity,
                    // B = heat coverage 1 - exp(-heat), A = depth01 of the first opacity >= toon.alphaThreshold (1 = none)
};
// "beauty" "alpha" "sixway_positive" "sixway_negative" "toon_data"
bool parseVolumeOutput(std::string_view s, VolumeOutput& out);

// Toon (cel) shading of renderVolume (docs/spec/25-toon.md §3). With enabled = false (the default) nothing
// changes. When enabled and output is Beauty or Alpha, the renderer marches a ToonData G-buffer and resolves
// it in screen space (stepped light bands through `ramp`, hard alpha, stepped fire bands, outline, inner
// lines where surfaces overlap at different depths, rim). Six-way outputs ignore it. Widths are in pixels.
struct VolumeToonOptions {
    bool enabled = false;
    int bands = 3;                // light bands (0 = use the ramp directly, 1..16)
    float bandSoftness = 0.0f;    // 0..1: smooth part of each band step
    const Ramp* ramp = nullptr;   // colour by quantised light (0 = shadow, 1 = lit); null = toon::defaultRamp()
    float smoothing = 0.0f;       // px: opacity-weighted blur of light / heat before quantising (0 = off)
    int emissionBands = 4;        // fire bands from the heat coverage (2..16); colours from emissionRamp
    bool hardAlpha = true;        // alpha = step(alphaThreshold) (softened by alphaSoftness)
    float alphaThreshold = 0.5f;  // also the opacity that defines the depth of a pixel
    float alphaSoftness = 0.0f;
    float outlineWidth = 1.5f;    // silhouette line (0 = off)
    bool outlineOutside = false;  // draw the outline just outside the silhouette (grows the alpha)
    Vec4 lineColor{0.08f, 0.05f, 0.12f, 1.0f};
    float innerLineWidth = 1.0f;  // lines where a nearer puff overlaps a farther one (0 = off)
    float lineDepthThreshold = 0.08f; // depth step for inner lines, as a fraction of the bounds diagonal
    float rimWidth = 0.0f;        // light-facing rim (0 = off)
    Vec4 rimColor{1, 1, 1, 1};
    float rimFacing = 0.3f;       // -1..1: how directly the edge must face the light
};

struct VolumeRenderOptions {
    int width = 512, height = 512;
    Camera camera;
    bool autoFrame = true;
    VolumeOutput output = VolumeOutput::Beauty;
    float densityScale = 8.0f;   // extinction per metre for density 1
    float shadowDensity = 1.0f;  // multiplier on extinction along shadow rays
    int steps = 96;              // primary ray-march steps through the volume bounds
    int shadowSteps = 24;
    Vec3 lightDir{-0.4f, -0.8f, -0.45f}; // direction the light travels, world space (Beauty)
    Vec3 lightColor{1, 1, 1};
    Vec3 ambient{0.15f, 0.17f, 0.20f};
    Vec3 albedo{1, 1, 1};
    const Volume* temperature = nullptr; // optional scalar volume driving emission (fire)
    const Ramp* emissionRamp = nullptr;  // colour by temperature; null = built-in black-body-like ramp
    float emissionScale = 1.0f;
    Vec4 background{0, 0, 0, 0};

    // --- Quality options (docs/spec/09-render-preview.md §3, REQ-RENDER-030..038). Every default is
    // off / neutral: with the defaults the output is bit-identical to the renderer without them.
    float multiScatter = 0.0f;          // 0..1: multiple-scattering approximation (softer octaves of light)
    float anisotropy = 0.0f;            // Henyey-Greenstein g in [-0.95, 0.95] (> 0: forward scattering, bright when back-lit)
    bool blackbody = false;             // emission colour from black-body radiation instead of emissionRamp
    float blackbodyKelvin = 1500.0f;    // Kelvin at temperature 1 (temperature scale)
    float blackbodyIntensity = 1.0f;    // emission = chroma(K) * intensity * temperature^4
    float fireLight = 0.0f;             // emission lighting nearby smoke (strength; 0 = off)
    float fireLightRadius = 0.3f;       // metres: reach of the emitted light
    Vec3 light2Dir{0.7f, 0.2f, 0.6f};   // second (rim / fill) light, travel direction (Beauty)
    Vec3 light2Color{0, 0, 0};          // 0 = off
    bool skyAmbient = false;            // ambient = sky (`ambient`, from above) + ground (`groundColor`, from below), occluded
    Vec3 groundColor{0.06f, 0.05f, 0.045f};
    float ambientOcclusion = 1.0f;      // extinction multiplier of the sky / ground occlusion (0 = no occlusion)
    bool jitter = false;                // deterministic per-pixel ray start offsets (turns banding into fine noise)
    uint32_t jitterSeed = 0;
    bool adaptive = false;              // subdivide steps whose opacity exceeds adaptiveThreshold
    float adaptiveThreshold = 0.02f;
    int adaptiveRefine = 4;             // sub-steps of a refined step (2..16)
    float detailAmount = 0.0f;          // 0..0.95: render-time noise erosion of the density (0 = off)
    float detailScale = 0.1f;           // metres: size of the first noise octave
    int detailOctaves = 3;              // 1..6
    Vec3 detailOffset{0, 0, 0};         // noise-space offset (set to the volume's motion to keep the pattern on it)
    Vec3 shadowTint{1, 1, 1};           // per-channel light transmittance Ts^(1 / tint) (1 = neutral)
    Vec3 albedoDense{1, 1, 1};          // albedo multiplier reached at density >= 1 (1 = neutral)

    // --- Toon shading (docs/spec/25-toon.md, REQ-TOON-010..013); off by default.
    VolumeToonOptions toon;
};

// Ray-marches a scalar density volume (single scattering with shadow rays). Output is linear RGBA with
// straight alpha. Six-way outputs use white unit lights and no ambient, emission or background.
std::shared_ptr<Image> renderVolume(const Volume& density, const VolumeRenderOptions& opt);

enum class ChannelView : uint8_t { RGBA = 0, RGB, R, G, B, A };
bool parseChannelView(std::string_view s, ChannelView& out); // "rgba" "rgb" "r" "g" "b" "a"

struct ImageViewOptions {
    int maxSize = 512;         // longest edge of the result; larger images are box-filtered down, small ones kept
    ChannelView channels = ChannelView::RGBA;
    int tile = 1;              // repeat the image tile x tile times (seam check)
    bool checker = true;       // RGBA view: composite over a checkerboard so transparency is visible
    Vec3 under{0, 0, 0};       // RGBA view with checker = false: the colour behind the image
    float exposure = 0.0f;     // stops
};
// Display-ready view of an image: linear RGB with alpha 1 (encode with sRGB to get a correct PNG).
std::shared_ptr<Image> renderImagePreview(const Image& img, const ImageViewOptions& opt);

// Arranges frames in a row-major grid. Each frame is scaled to fit a cellSize x cellSize cell (aspect
// kept). Labels (optional, one per frame) are drawn in the cell's top-left corner.
std::shared_ptr<Image> makeContactSheet(const std::vector<ImagePtr>& frames, int columns, int cellSize, const std::vector<std::string>& labels = {});

// Built-in 5x7 bitmap font (printable ASCII). (x, y) is the top-left of the first glyph.
void drawText(Image& img, int x, int y, std::string_view text, Vec4 color, int scale = 1);
int textWidth(std::string_view text, int scale = 1);

// --- Additions (not part of the original contract) ---
// Bounds used by renderGeometry's auto framing: finite point positions, loose points expanded by their
// sprite radius (pscale, default 0.05) when `sprites` is true. Invalid (empty) when nothing is drawable.
BBox geometryRenderBounds(const Geometry& geo, bool sprites);

// ---------------------------------------------------------------- scenes (complete effects)
// Filled by the CPU scene renderer when SceneRenderOptions::stats is set (fx additions).
struct SceneRenderStats {
    double setupMs = 0, opaqueMs = 0, translucentMs = 0, postMs = 0, totalMs = 0;
    size_t primitives = 0, sprites = 0, fragments = 0; // screen triangles, sprite quads, shaded translucent fragments
    // fx.volume layers (docs/spec/26-fx-volume.md §4): pass time (0 without volumes), volumes marched, lights left out
    // because a volume had more than 4 (summed over the volumes).
    double volumeMs = 0;
    size_t volumes = 0, droppedVolumeLights = 0;
};
struct SceneRenderOptions {
    int width = 512, height = 512;
    Camera camera;
    bool autoFrame = true;   // frame the scene bounds (keeps yaw / pitch / fov / projection)
    int supersample = 1;     // 1 or 2
    bool applyPost = true;   // exposure, bloom and tone mapping from Scene::post; shake and screen effects from Scene::impact
    bool showGrid = false;   // viewport helper: 1 m ground grid and axes
    bool overrideBackground = false; // true: `background` replaces the scene's environment background
    Vec4 background{0, 0, 0, 0};
    // --- fx additions (docs/spec/19-effect-preview.md)
    bool useSceneCamera = true;        // autoFrame && Scene::camera.valid: use the scene's camera instead of framing
    SceneRenderStats* stats = nullptr; // optional: receives timings (CPU renderer)
    float exposure = 0.0f;             // viewer exposure in stops, applied before bloom / tone mapping (always, also without applyPost), added to Scene::post.exposure
};
// Draws every item of the scene with its material. Output is linear RGBA with straight alpha; with
// applyPost the RGB is display-referred (tone mapped) but still linear-encoded.
std::shared_ptr<Image> renderScene(const Scene& scene, const SceneRenderOptions& opt);
// Bounds used by renderScene's auto framing. Invalid (empty) when nothing is drawable.
BBox sceneRenderBounds(const Scene& scene);

// ---------------------------------------------------------------- backend selection
// renderGeometry / renderVolume / renderScene draw with the selected backend. The preference is
// process-wide; the default is Cpu so that library users and tests are deterministic. Applications
// set it from --renderer / VFXTOOL_RENDERER / the set_renderer command.
enum class RenderBackend : uint8_t {
    Cpu = 0, // software renderer
    Gpu,     // GPU renderer; falls back to Cpu (see renderFallbackReason) when it is unavailable
    Auto,    // Gpu when available, otherwise Cpu
};
bool parseRenderBackend(std::string_view s, RenderBackend& out); // "cpu" "gpu" "auto"
const char* renderBackendName(RenderBackend b);
void setRenderBackend(RenderBackend b);
RenderBackend renderBackend();       // the preference
RenderBackend activeRenderBackend(); // Cpu or Gpu: what a render call made now would use

struct GpuInfo {
    bool available = false;
    std::string device;  // e.g. "Apple M2 Max"
    std::string api;     // e.g. "OpenGL 4.1 Metal"
    std::string reason;  // why it is unavailable (empty when available)
};
GpuInfo gpuInfo(); // probes the GPU on first use (creates the off-screen context)
// Why the most recent render call that asked for the GPU used the CPU instead ("" when it did not).
std::string renderFallbackReason();

// Interface the GPU module implements and registers at start-up (a static initialiser in src/gpu).
// Each render method returns nullptr when it cannot draw the request; the caller then uses the CPU
// renderer. Implementations must be callable from any thread (one call at a time) and must leave the
// caller's own graphics context current when they return.
class GpuRenderer {
public:
    virtual ~GpuRenderer() = default;
    virtual GpuInfo info() = 0;
    virtual std::shared_ptr<Image> renderGeometry(const Geometry& geo, const GeoRenderOptions& opt) = 0;
    virtual std::shared_ptr<Image> renderVolume(const Volume& density, const VolumeRenderOptions& opt) = 0;
    virtual std::shared_ptr<Image> renderScene(const Scene& scene, const SceneRenderOptions& opt) = 0;
};
void registerGpuRenderer(GpuRenderer* renderer); // the pointer must outlive the process' render calls

// The CPU reference implementations (what the dispatching functions call for RenderBackend::Cpu).
std::shared_ptr<Image> renderGeometryCpu(const Geometry& geo, const GeoRenderOptions& opt);
std::shared_ptr<Image> renderVolumeCpu(const Volume& density, const VolumeRenderOptions& opt);
std::shared_ptr<Image> renderSceneCpu(const Scene& scene, const SceneRenderOptions& opt);

} // namespace vfx

// Software renderer used for previews (GUI viewport, MCP render_preview), render nodes (img.render,
// img.rendervolume) and baking (six-way lighting, sprite flipbooks). Pure CPU, deterministic, no GPU.
// Contract: docs/spec/09-render-preview.md. This header is the stable API consumed by src/session
// and src/app; implementations live in src/render/*.cpp.
#pragma once
#include "core/geometry.h"
#include "core/image.h"
#include "core/ramp.h"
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

    Vec3 position() const;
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
};
bool parseVolumeOutput(std::string_view s, VolumeOutput& out); // "beauty" "alpha" "sixway_positive" "sixway_negative"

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

} // namespace vfx

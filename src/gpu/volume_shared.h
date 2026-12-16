// Pieces of the volume renderer that the CPU reference (src/render/volume_render.cpp, where they are
// defined) and the GPU renderer (src/gpu/gpu_volume.cpp) share so that both draw the same picture:
// grid resolutions, the black-body colour table, the fire-light grid, and the integer hashes / noise
// used by jitter and detail erosion (the GLSL versions in gpu_volume.cpp mirror these bit for bit).
// Spec: docs/spec/09-render-preview.md §3, docs/spec/18-gpu-renderer.md.
#pragma once
#include "render/render.h"

#include <cstdint>
#include <vector>

namespace vfx::volq {

// Shadow (light transmittance) grids cover the density bounds with min(n, max) cells per axis.
constexpr int kShadowGridMax = 96;  // lights
constexpr int kAmbientGridMax = 48; // sky / ground occlusion
constexpr int kFireGridMax = 48;    // fire light

// Black-body chroma (linear sRGB, luminance 1) on a log2-spaced Kelvin table.
constexpr int kBlackbodyN = 1024;
constexpr float kBlackbodyKMin = 400.0f, kBlackbodyKMax = 40000.0f;
const std::vector<Vec3>& blackbodyTable(); // kBlackbodyN entries
float blackbodyCoord(float kelvin);        // table coordinate in [0, 1] (texel centres at (i + 0.5) / N)
Vec3 blackbodyChroma(float kelvin);        // linear interpolation of the table

// True when any quality option (REQ-RENDER-030..037) is away from its neutral default.
bool qualityActive(const VolumeRenderOptions& o);

// Fire light: blurred emission radiance on a coarse grid over the density bounds (RGB per cell),
// already multiplied by fireLightRadius (but not by fireLight). Empty when fireLight is off or there
// is no temperature input.
struct LightGrid {
    int nx = 0, ny = 0, nz = 0;
    Vec3 bmin, bmax;
    std::vector<Vec3> rgb; // index ((z * ny) + y) * nx + x
    bool empty() const { return rgb.empty(); }
};
LightGrid buildFireLightGrid(const Volume& density, const VolumeRenderOptions& o);

Ramp defaultEmissionRamp();

// Integer hash (lowbias32) and the derived per-pixel jitter in [0, 1).
uint32_t hash32(uint32_t x);
float jitterOffset(int x, int y, uint32_t seed);
// Value-noise fBm in [0, 1] (integer lattice hash, quintic fade, octaves 1..6).
float detailNoise(Vec3 p, int octaves);

// ---- toon shading (docs/spec/25-toon.md §3; defined in src/render/volume_toon.cpp)
// The camera the ray march uses for these options (autoFrame applied).
Camera volumeCamera(const Volume& density, const VolumeRenderOptions& o);
// Ray distance of depth01 = 0 in the toon G-buffer: dot(bounds centre - camPos, camFwd) - diag / 2.
float toonDepthRef(const Volume& density, Vec3 camPos, Vec3 camFwd);
// Screen-space toon resolve of a ToonData G-buffer (`data`, rendered with the same options) into the
// Beauty or Alpha output requested by `o`. Shared by the CPU and the GPU renderer.
std::shared_ptr<Image> resolveToon(const Image& data, const Volume& density, const VolumeRenderOptions& o);

} // namespace vfx::volq

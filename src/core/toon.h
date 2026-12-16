// Toon (cel-shading) building blocks shared by the volume toon resolve (src/render/volume_toon.cpp,
// img.rendervolume shading=toon) and the image stylizer img.toon: band quantisation, hard alpha,
// screen-space lines (outline, inner depth lines, band lines, rim) and opacity-weighted band smoothing.
// Spec: docs/spec/25-toon.md §2 (REQ-TOON-001..006).
#pragma once
#include "core/math.h"
#include "core/ramp.h"

#include <cstdint>
#include <vector>

namespace vfx::toon {

// Maps v (clamped to [0, 1], NaN -> 0) onto `bands` levels {0, 1/(N-1), ..., 1}. softness in [0, 1] blends
// the last `softness` fraction of each band smoothly into the next one (0 = hard steps). bands <= 0 returns
// v unchanged ("use the ramp directly"), bands == 1 returns 1.
float quantize(float v, int bands, float softness);
// Index of the band v falls into (0 .. bands-1); 0 when bands <= 0.
int bandIndex(float v, int bands);
// Hard alpha: a step at `threshold` (softness 0) or smoothstep(threshold -/+ softness/2).
float hardAlpha(float a, float threshold, float softness);
// Line coverage of a pixel whose squared distance (between pixel centres) to the edge pixel is d2:
// width 1 covers exactly the pixels touching the edge, wider lines grow by one pixel per unit.
inline float coverage(float width, float d2) { return saturate(width + 1.0f - std::sqrt(d2)); }

// The default 3-tone ramp of the toon shading (shadow blue-grey -> mid grey -> white).
Ramp defaultRamp();

struct LineOptions {
    float outlineWidth = 0;       // px, 0 = no outline
    bool outlineOutside = false;  // false: the line covers mask pixels; true: pixels just outside the mask
    float innerWidth = 0;         // px, 0 = no inner (depth) lines
    float depthThreshold = 0.08f; // depth step (depth plane units) that makes an inner line
    float bandLineWidth = 0;      // px, 0 = no band lines
    float rimWidth = 0;           // px, 0 = no rim
    Vec2 rimDir{0, 0};            // screen direction toward the light (pixels, +y down), unit length; (0,0) = no rim
    float rimFacing = 0.3f;       // rim where dot(edge normal, rimDir) >= rimFacing
    bool periodic = false;        // the image is a torus (tileable textures); otherwise the border is no edge
};

// Per-pixel line coverages in [0, 1] (each plane is empty when its feature is off).
struct LinePlanes {
    std::vector<float> outline; // inside outline (on mask pixels) or outside outline (on non-mask pixels)
    std::vector<float> inner;   // depth lines (binary), on the farther surface
    std::vector<float> band;    // band lines (binary), on the darker band
    std::vector<float> rim;     // light-facing rim (inside the mask)
};

// mask: w*h, non-zero = inside. depth (optional, w*h): smaller = nearer, values >= 1 are "no depth".
// band (optional, w*h): band index per pixel. Deterministic.
void computeLines(int w, int h, const std::vector<uint8_t>& mask, const float* depth, const int* band, const LineOptions& o,
                  LinePlanes& out);

// Opacity-weighted Gaussian smoothing in place: v = G(v * a) / max(G(a), 1e-6) with sigma in pixels and a
// kernel radius of ceil(3 sigma). Pixels with a <= 0 keep their value. sigma <= 0 leaves v unchanged.
void smoothWeighted(std::vector<float>& v, const std::vector<float>& a, int w, int h, float sigma, bool periodic);

} // namespace vfx::toon

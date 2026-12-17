// Ray-march building blocks shared by the volume renderers on the CPU: img.rendervolume (renderVolumeCpu in
// src/render/volume_render.cpp) and the fx.volume scene layers (src/render/scene_volume_pass.cpp, which the GPU
// renderer also uses for its setup). The samplers, shadow grids, light model and erosion below were moved here
// unchanged from volume_render.cpp, so renderVolume stays bit-identical (docs/spec/26-fx-volume.md §4.9).
// Spec: docs/spec/09-render-preview.md §3, docs/spec/26-fx-volume.md §4.
#pragma once
#include "core/parallel.h"
#include "core/scene_volume.h"
#include "gpu/volume_shared.h"
#include "render/render.h"

#include <cmath>
#include <limits>
#include <vector>

namespace vfx::volq {

// Fast trilinear scalar sampler in world space (component 0; same convention as Volume::sampleGrid).
struct ScalarField {
    const Volume* v = nullptr;
    Vec3 bmin, invCell;
    int nx = 0, ny = 0, nz = 0, comps = 1;
    bool outsideZero = false; // false: clamp to the edge value (density inside its own bounds)

    ScalarField() = default;
    explicit ScalarField(const Volume* vol, bool zeroOutside = false) : v(vol), outsideZero(zeroOutside) {
        if (!v || v->empty() || v->data.size() < v->voxelCount() * (size_t)std::max(1, v->components)) { v = nullptr; return; }
        bmin = v->bmin;
        const Vec3 cs = v->cellSize();
        invCell = Vec3(cs.x != 0 ? 1.0f / cs.x : 0.0f, cs.y != 0 ? 1.0f / cs.y : 0.0f, cs.z != 0 ? 1.0f / cs.z : 0.0f);
        nx = v->nx; ny = v->ny; nz = v->nz;
        comps = std::max(1, v->components);
    }
    bool valid() const { return v != nullptr; }
    // A non-finite voxel counts as 0 on its own (its neighbours still interpolate), the same rule as the GPU
    // upload (src/gpu/gl_util.cpp volumeTexture), so both backends agree near NaN / Inf data (REQ-GPU-008).
    float at(int x, int y, int z) const {
        const float f = v->data[(((size_t)z * ny + y) * nx + x) * comps];
        return std::isfinite(f) ? f : 0.0f;
    }
    float sample(Vec3 p) const {
        float gx = (p.x - bmin.x) * invCell.x, gy = (p.y - bmin.y) * invCell.y, gz = (p.z - bmin.z) * invCell.z;
        if (outsideZero && (gx < 0 || gy < 0 || gz < 0 || gx > nx || gy > ny || gz > nz)) return 0.0f;
        if (!(gx == gx) || !(gy == gy) || !(gz == gz)) return 0.0f;
        gx = clampT(gx - 0.5f, 0.0f, (float)(nx - 1));
        gy = clampT(gy - 0.5f, 0.0f, (float)(ny - 1));
        gz = clampT(gz - 0.5f, 0.0f, (float)(nz - 1));
        const int x0 = (int)gx, y0 = (int)gy, z0 = (int)gz;
        const int x1 = std::min(x0 + 1, nx - 1), y1 = std::min(y0 + 1, ny - 1), z1 = std::min(z0 + 1, nz - 1);
        const float tx = gx - x0, ty = gy - y0, tz = gz - z0;
        const float c00 = lerp(at(x0, y0, z0), at(x1, y0, z0), tx), c10 = lerp(at(x0, y1, z0), at(x1, y1, z0), tx);
        const float c01 = lerp(at(x0, y0, z1), at(x1, y0, z1), tx), c11 = lerp(at(x0, y1, z1), at(x1, y1, z1), tx);
        const float r = lerp(lerp(c00, c10, ty), lerp(c01, c11, ty), tz);
        return std::isfinite(r) ? r : 0.0f;
    }
};

// Ray / box intersection. Returns false when the ray misses.
inline bool intersectBox(Vec3 o, Vec3 d, Vec3 bmin, Vec3 bmax, float& t0, float& t1) {
    t0 = 0;
    t1 = std::numeric_limits<float>::infinity();
    for (int a = 0; a < 3; ++a) {
        if (std::abs(d[a]) < 1e-12f) {
            if (o[a] < bmin[a] || o[a] > bmax[a]) return false;
            continue;
        }
        const float inv = 1.0f / d[a];
        float ta = (bmin[a] - o[a]) * inv, tb = (bmax[a] - o[a]) * inv;
        if (ta > tb) std::swap(ta, tb);
        t0 = std::max(t0, ta);
        t1 = std::min(t1, tb);
    }
    return t0 < t1;
}

// Transmittance toward a directional light, stored on a grid over the density bounds.
struct ShadowGrid {
    int nx = 1, ny = 1, nz = 1;
    Vec3 bmin, bmax, invCell;
    std::vector<float> T;

    void build(const ScalarField& den, Vec3 lightTravel, float sigmaScale, int steps, int maxRes = volq::kShadowGridMax) {
        const Volume& v = *den.v;
        nx = std::min(v.nx, maxRes);
        ny = std::min(v.ny, maxRes);
        nz = std::min(v.nz, maxRes);
        bmin = v.bmin;
        bmax = v.bmax;
        const Vec3 size = bmax - bmin;
        const Vec3 cell(size.x / nx, size.y / ny, size.z / nz);
        invCell = Vec3(cell.x != 0 ? 1.0f / cell.x : 0.0f, cell.y != 0 ? 1.0f / cell.y : 0.0f, cell.z != 0 ? 1.0f / cell.z : 0.0f);
        T.assign((size_t)nx * ny * nz, 1.0f);
        const Vec3 toLight = normalize(-lightTravel);
        if (length(toLight) < 0.5f || sigmaScale <= 0) return;
        steps = std::max(1, steps);
        parallelFor(0, (int64_t)nz * ny, 4, [&](int64_t b, int64_t e) {
            for (int64_t zy = b; zy < e; ++zy) {
                const int z = (int)(zy / ny), y = (int)(zy % ny);
                for (int x = 0; x < nx; ++x) {
                    const Vec3 p(bmin.x + (x + 0.5f) * cell.x, bmin.y + (y + 0.5f) * cell.y, bmin.z + (z + 0.5f) * cell.z);
                    float t0, t1;
                    if (!intersectBox(p, toLight, bmin, bmax, t0, t1)) continue;
                    const float ds = t1 / (float)steps;
                    float sum = 0;
                    for (int k = 0; k < steps; ++k) sum += den.sample(p + toLight * ((k + 0.5f) * ds));
                    T[((size_t)z * ny + y) * nx + x] = std::exp(-sigmaScale * sum * ds);
                }
            }
        });
    }
    float at(int x, int y, int z) const { return T[((size_t)z * ny + y) * nx + x]; }
    float sample(Vec3 p) const {
        float gx = clampT((p.x - bmin.x) * invCell.x - 0.5f, 0.0f, (float)(nx - 1));
        float gy = clampT((p.y - bmin.y) * invCell.y - 0.5f, 0.0f, (float)(ny - 1));
        float gz = clampT((p.z - bmin.z) * invCell.z - 0.5f, 0.0f, (float)(nz - 1));
        const int x0 = (int)gx, y0 = (int)gy, z0 = (int)gz;
        const int x1 = std::min(x0 + 1, nx - 1), y1 = std::min(y0 + 1, ny - 1), z1 = std::min(z0 + 1, nz - 1);
        const float tx = gx - x0, ty = gy - y0, tz = gz - z0;
        const float c00 = lerp(at(x0, y0, z0), at(x1, y0, z0), tx), c10 = lerp(at(x0, y1, z0), at(x1, y1, z0), tx);
        const float c01 = lerp(at(x0, y0, z1), at(x1, y0, z1), tx), c11 = lerp(at(x0, y1, z1), at(x1, y1, z1), tx);
        return lerp(lerp(c00, c10, ty), lerp(c01, c11, ty), tz);
    }
};

// Trilinear sampling of an RGB light grid (clamped at the border).
inline Vec3 sampleLightGrid(const volq::LightGrid& g, Vec3 p) {
    const Vec3 size = g.bmax - g.bmin;
    const float sx = size.x > 0 ? g.nx / size.x : 0.0f, sy = size.y > 0 ? g.ny / size.y : 0.0f, sz = size.z > 0 ? g.nz / size.z : 0.0f;
    const float gx = clampT((p.x - g.bmin.x) * sx - 0.5f, 0.0f, (float)(g.nx - 1));
    const float gy = clampT((p.y - g.bmin.y) * sy - 0.5f, 0.0f, (float)(g.ny - 1));
    const float gz = clampT((p.z - g.bmin.z) * sz - 0.5f, 0.0f, (float)(g.nz - 1));
    const int x0 = (int)gx, y0 = (int)gy, z0 = (int)gz;
    const int x1 = std::min(x0 + 1, g.nx - 1), y1 = std::min(y0 + 1, g.ny - 1), z1 = std::min(z0 + 1, g.nz - 1);
    const float tx = gx - x0, ty = gy - y0, tz = gz - z0;
    auto at = [&](int x, int y, int z) { return g.rgb[((size_t)z * g.ny + y) * g.nx + x]; };
    const Vec3 c00 = lerp(at(x0, y0, z0), at(x1, y0, z0), tx), c10 = lerp(at(x0, y1, z0), at(x1, y1, z0), tx);
    const Vec3 c01 = lerp(at(x0, y0, z1), at(x1, y0, z1), tx), c11 = lerp(at(x0, y1, z1), at(x1, y1, z1), tx);
    return lerp(lerp(c00, c10, ty), lerp(c01, c11, ty), tz);
}

// Henyey-Greenstein phase normalised so that the isotropic phase is 1.
inline float phaseHG(float g, float cosT) {
    if (g == 0.0f) return 1.0f;
    const float d = 1.0f + g * g - 2.0f * g * cosT;
    return (1.0f - g * g) / (d * std::sqrt(d));
}

// Light reaching a sample through transmittance Ts: multiple-scattering octaves, phase and shadow tint.
struct LightModel {
    float ms = 0, g = 0;
    Vec3 invTint{1, 1, 1};
    bool tinted = false;
    Vec3 eval(float Ts, float cosT, bool usePhase) const {
        const int octaves = ms > 0 ? 4 : 1;
        Vec3 sum(0);
        float w = 1.0f, e = 1.0f, gi = usePhase ? g : 0.0f;
        for (int i = 0; i < octaves; ++i) {
            const float p = phaseHG(gi, cosT);
            if (tinted) sum += Vec3(std::pow(Ts, e * invTint.x), std::pow(Ts, e * invTint.y), std::pow(Ts, e * invTint.z)) * (w * p);
            else sum += Vec3(i == 0 ? Ts : std::pow(Ts, e)) * (w * p);
            w = (i == 0 ? ms : w) * 0.5f;
            e *= 0.5f;
            gi *= 0.5f;
        }
        return sum;
    }
};

inline float erode(float d, Vec3 p, float amount, float invScale, Vec3 offset, int octaves) {
    if (d <= 0) return d;
    const float an = amount * volq::detailNoise((p - offset) * invScale, octaves);
    return std::max(0.0f, (d - an) / (1.0f - an));
}

// ================================================================================================ scene volumes
// docs/spec/26-fx-volume.md §4.3. Everything below is in the volume's local space (the space of its density
// bounds, before SceneItem::transform), so extinction is per local metre.

// Transmittance toward a point light at `posLocal` (march from each cell centre to the light, stopping at the box
// exit or at the light, whichever comes first). Same grid layout as ShadowGrid::build.
void buildPointShadow(ShadowGrid& g, const ScalarField& den, Vec3 posLocal, float sigmaScale, int steps, int maxRes = kShadowGridMax);

constexpr int kMaxVolumeLights = 4; // lights per volume (docs/spec/26 §4.3)

struct MarchLight {
    bool point = false;
    Vec3 rad{0};      // colour x intensity
    Vec3 travelW{0};  // directional: direction the light travels (world, unit)
    Vec3 travelL{0};  // directional: the same in local space (unit)
    Vec3 posW{0}, posL{0};
    float radius = 1; // point: world distance at which the light has faded to zero
    ShadowGrid shadow;
};

// Per-volume march state, built once per frame (CPU pass and GPU setup).
struct VolumeMarcher {
    const SceneVolume* vol = nullptr;
    ScalarField den, temp, flame;
    Mat4 M, Mi;       // local -> world, world -> local
    Vec3 bmin, bmax;  // local box (density bounds)
    float diag = 0, dt = 0;
    int steps = 1;
    float sigmaScale = 0, shadowScale = 0, emissionK = 0;
    const Ramp* ramp = nullptr;
    Ramp fallbackRamp;
    bool emission = false, flameOn = false;
    Vec3 flameK{0};   // flame_color x flame_intensity x emissiveMul (radiance per metre per unit flame)
    Vec3 albedo{1};
    std::vector<MarchLight> lights;
    Vec3 ambient{0}, groundColor{0};
    bool sky = false;
    ShadowGrid skyT, groundT;
    LightGrid fire;
    float fireK = 0;
    LightModel lm;
    bool dense = false;
    Vec3 albedoDense{1};
    bool detail = false;
    float detailA = 0, detailInv = 1;
    Vec3 detailOffset{0};
    int detailOctaves = 3;
    bool adaptive = false;
    int refine = 4;
    float adaptThr = 0.02f;
    bool blackbody = false;
    float bbK = 0, bbI = 0;
    bool jitter = false;
    uint32_t jitterSeed = 0;
    // Toon (docs/spec/26 §4.6): the ToonData march uses the key light (lights[0] is not used; keyShadow is).
    bool toon = false;
    float toonTheta = 0.5f;
    Vec3 keyTravelW{-0.4f, -0.8f, -0.45f};
    ShadowGrid keyShadow;
    VolumeRenderOptions opts; // the equivalent img.rendervolume options (density / emission scaled by the multipliers)

    bool valid() const { return den.valid(); }
};

// Result of one ray through one volume. L = in-scattered radiance (+ emission), E = emission alone, T = transmittance,
// vdA / vdB = view depth of the first step that emits or attenuates (above 1e-6 per step) and of the end of the march
// (Beer map, §4.5). hit = such a step exists (an emission-only volume of density 0 hits too).
struct MarchResult {
    Vec3 L{0}, E{0};
    float T = 1;
    float vdA = std::numeric_limits<float>::infinity(), vdB = -std::numeric_limits<float>::infinity();
    bool hit = false;
};

// Marches the world ray ro + t rd (rd unit) up to the world ray distance tEnd (opaque hold-out; +inf = none).
// px, py: pixel coordinates for the jitter pattern. camPos / camFwd: the view depth of the Beer data.
MarchResult marchVolume(const VolumeMarcher& m, Vec3 ro, Vec3 rd, float tEnd, int px, int py, Vec3 camPos, Vec3 camFwd);

// Toon G-buffer of one ray (R = key light, G = opacity, B = heat, A = depth01 as renderVolumeCpu's ToonData) and
// the view depth of the alpha_threshold surface (-1 = none).
Vec4 marchVolumeToon(const VolumeMarcher& m, Vec3 ro, Vec3 rd, float tEnd, int px, int py, Vec3 camPos, Vec3 camFwd, float& vdHit);

} // namespace vfx::volq

// fx.volume layers in the composed effect (docs/spec/26-fx-volume.md §4): the setup shared by the CPU and the GPU
// scene renderers (ordering, screen rectangles, the four most important lights, shading constants) and the CPU pass
// (ray march with opaque hold-out, far-to-near composite into the accumulator, per-pixel fog of translucent
// fragments). Without Volume items nothing here runs and both renderers are unchanged (§4.9).
#pragma once
#include "core/scene.h"
#include "render/render.h"
#include "render/volume_march.h"

#include <cmath>
#include <limits>
#include <memory>
#include <vector>

namespace vfx {

// The scene camera at the renderer's internal resolution (W x H = output x supersample).
struct VolumeView {
    Camera cam;
    Vec3 pos, fwd, right, up;
    bool ortho = false;
    float tanX = 1, tanY = 1, hw = 1, hh = 1;
    int W = 1, H = 1, ss = 1;
    float farD = std::numeric_limits<float>::infinity(); // far clipping plane (view depth), as for meshes
    Mat4 vp; // projection x view (screen rectangles)

    // World ray through the centre of internal pixel (x, y) (y down), as the rasteriser samples it.
    void ray(int x, int y, Vec3& ro, Vec3& rd) const {
        const float nx = ((float)x + 0.5f) / (float)W * 2.0f - 1.0f;
        const float ny = 1.0f - ((float)y + 0.5f) / (float)H * 2.0f;
        if (ortho) {
            ro = pos + right * (nx * hw) + up * (ny * hh);
            rd = fwd;
        } else {
            ro = pos;
            rd = normalize(fwd + right * (nx * tanX) + up * (ny * tanY));
        }
    }
    // World ray distance at which the ray reaches view depth min(vd, far plane) (+inf when that is not finite).
    float rayEnd(Vec3 ro, Vec3 rd, float vd) const {
        vd = std::min(vd, farD);
        if (!std::isfinite(vd)) return std::numeric_limits<float>::infinity();
        const float c = dot(rd, fwd);
        return c > 1e-6f ? (vd - dot(ro - pos, fwd)) / c : std::numeric_limits<float>::infinity();
    }
};
VolumeView makeVolumeView(const Camera& cam, int w, int h, int ss);

struct SceneVolumeEntry {
    const SceneItem* item = nullptr;
    int index = 0;          // item index in the scene (tie break)
    float key = 0;          // squared camera distance to the world box centre (far first)
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0; // internal pixel rectangle [x0, x1) x [y0, y1) that rays can hit
    std::unique_ptr<volq::VolumeMarcher> m;
    // Toon volumes (docs/spec/26 §4.6): resolved colour (straight, alpha) and the view depth of the toon surface.
    bool toon = false;
    std::shared_ptr<Image> toonColor;
    std::vector<float> toonDepth;
};

struct ScenePassVolumes {
    std::vector<SceneVolumeEntry> vols; // far -> near
    size_t droppedLights = 0;
    bool fog = false;                   // per_pixel ordering with translucency (lt / beer are filled)
    std::vector<Vec4> lt;               // per internal pixel: composite radiance Lc (rgb), transmittance Tc (a)
    std::vector<Vec2> beer;             // per internal pixel: (view depth of the first emitting / attenuating step, of the march end)
    bool empty() const { return vols.empty(); }
    size_t count() const { return vols.size(); }
};

// The img.rendervolume options equivalent to a volume layer (multipliers applied; camera / size not set).
VolumeRenderOptions toRenderOptions(const SceneVolume& v);

// Builds the volume entries of `s` (Volume items with a density), sorted far -> near. `buildGrids` = false skips the
// shadow / occlusion / fire grids (the GPU builds its own).
void setupSceneVolumes(ScenePassVolumes& out, const Scene& s, const VolumeView& view, bool buildGrids);

// Toon pre-pass of every toon entry (CPU march + volq::resolveToon) with the opaque view depth `depth` (W x H).
void toonPrePass(ScenePassVolumes& vp, const VolumeView& view, const float* depth);

// CPU pass: marches every entry against the opaque depth and composites into `acc` (premultiplied, W x H).
// Fills lt / beer when vp.fog.
void runVolumePassCpu(ScenePassVolumes& vp, const VolumeView& view, std::vector<Vec4>& acc, const std::vector<float>& depth);

// 1 - exp(-y) for y >= 0, accurate for small y (the GPU fog evaluates the same expression).
inline float volumeOneMinusExp(float y) { return y < 1e-3f ? y * (1.0f - y * (0.5f - y * (1.0f / 6.0f))) : 1.0f - std::exp(-y); }

// Fog of a translucent fragment at view depth d by the volumes in front of it (per_pixel ordering, §4.5).
// c is the straight colour (Alpha, Additive) or the premultiplied colour (Premultiplied); alpha is unchanged.
// The volumes on the pixel are modelled as one homogeneous medium over the Beer span [A, B] (first emitting or
// attenuating step .. march end) with transmittance Tc and a uniform source: the part in front of d has
// transmittance Td = Tc^(x / S) and radiance w Lc with w = (1 - Td) / (1 - Tc), which tends to x / S for a medium
// that only emits (Tc = 1); x = d - A, S = B - A. Behind the span: Td = Tc, w = 1.
inline void applyVolumeFog(const ScenePassVolumes& vp, size_t idx, float d, SceneBlend blend, Vec3& c, float a) {
    const Vec2 b = vp.beer[idx];
    if (!(d > b.x)) return; // in front of the volumes (or no volume on this pixel): unchanged
    const Vec4 lt = vp.lt[idx];
    const float Tc = lt.w;
    float Td = Tc, w = 1.0f;
    if (d < b.y) {
        const float f = (d - b.x) / (b.y - b.x); // in (0, 1)
        const float tau = -std::log(std::max(Tc, 1e-7f));
        Td = std::exp(-tau * f);
        w = tau > 1e-9f ? saturate(volumeOneMinusExp(tau * f) / volumeOneMinusExp(tau)) : f;
    }
    const Vec3 Lc(lt.x, lt.y, lt.z);
    switch (blend) {
        case SceneBlend::Additive: c = c * Td; break;
        case SceneBlend::Premultiplied: c = c * Td + Lc * (saturate(a) * w); break;
        default: c = c * Td + Lc * w; break;
    }
}

// Expands `box` by the 8 transformed corners of a Volume item's density bounds.
void expandVolumeBounds(BBox& box, const SceneItem& item);

} // namespace vfx

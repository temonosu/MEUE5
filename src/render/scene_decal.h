// Decal setup shared by the CPU scene renderer and the GPU path (docs/spec/24-decals.md §4.2), so both
// compute the same box transforms, axes, texture LODs and drawing order.
#pragma once
#include "core/scene.h"

#include <vector>

namespace vfx {

struct DecalSetup {
    const SceneItem* item = nullptr;
    int index = 0;      // index in Scene::items
    Mat4 worldToBox;    // inverse of item->transform: world -> unit box [-0.5,0.5]^3
    Vec3 U{1, 0, 0};    // texture u direction (normalised box +X)
    Vec3 V{0, 0, 1};    // texture v direction (normalised box +Z, image down)
    Vec3 D{0, -1, 0};   // projection direction (normalised box -Y)
    int lod[4] = {0, 0, 0, 0}; // mip level of base, normal, emissive, erosion
    Vec3 footprint[4];  // centre-slice corners (-,-), (+,-), (+,+), (-,+) in (u, v)
};

inline bool isDecal(const SceneItem& it) { return it.kind == SceneItemKind::Decal; }

// UE DeferredDecal.usf depth fade: saturate(4 - 4|2z - 1|) for z in 0..1 along the projection.
inline float decalDepthFade(float z01) { return saturate(4.0f - 4.0f * std::abs(2.0f * z01 - 1.0f)); }

// World positions of the centre-slice corners (box (+-0.5, 0, +-0.5)).
void decalFootprint(const SceneItem& it, Vec3 out[4]);

// Decals of `scene` with a finite, non-singular transform, sorted by (sortPriority, item index).
// `vp` is the view-projection matrix and W x H the internal resolution (texture LOD only).
std::vector<DecalSetup> setupDecals(const Scene& scene, const Mat4& vp, int W, int H);

} // namespace vfx

// Internal interface between the GPU renderer's translation units.
#pragma once
#include "gpu/gl_util.h"
#include "render/render.h"

#if defined(VFX_GPU_HAS_GL)
namespace vfx::gpu {

// Both require the renderer's context to be current. They throw std::invalid_argument for requests the
// GPU path does not handle (the dispatcher then renders on the CPU) and std::runtime_error on failures.
std::shared_ptr<Image> renderGeometryGl(Resources& res, const Geometry& geo, const GeoRenderOptions& opt);
std::shared_ptr<Image> renderVolumeGl(Resources& res, const Volume& density, const VolumeRenderOptions& opt);
std::shared_ptr<Image> renderSceneGl(Resources& res, const Scene& scene, const SceneRenderOptions& opt);

// Render-target slots of Resources::target / texture3D (one place so that passes do not collide).
enum Slot : int {
    kSlotGeoAccum = 0,
    kSlotGeoResolve = 1,
    kSlotVolume = 2,
    kSlotShadow0 = 10, // .. kSlotShadow0 + 5
    kSlotFire = 20,
    kSlotTemperature = 21,
    kSlotSceneAcc = 30,   // internal-resolution premultiplied accumulator + depth buffer
    kSlotSceneDepth = 31, // linear view depth of the opaque pass (R32F)
    kSlotSceneCopy = 32,  // opaque result (refraction source)
    kSlotScenePost0 = 33, // output-resolution post targets 33..36
    kSlotScenePost1 = 34,
    kSlotScenePost2 = 35,
    kSlotScenePost3 = 36,
    kSlotSceneFinal = 37,
    kSlotSceneBg = 38,     // Resources::image2D: background rows
    kSlotSceneKernel = 39, // Resources::table1D: bloom kernel
    kSlotSceneDummy = 40,  // Resources::image2D: 1x1 texture bound to sampler units a pass does not use
    // Decals (docs/spec/24-decals.md §4.5): opaque G-buffer and DBuffer, internal resolution, RGBA32F.
    kSlotSceneGbAlb = 60, // albedo before lighting, receiver flag
    kSlotSceneGbNrm = 61, // shading normal
    kSlotSceneGbPos = 62, // world position
    kSlotSceneDbA = 63,   // decal albedo (rgb premultiplied, a = remaining base weight)
    kSlotSceneDbN = 64,   // decal normal (same)
    kSlotSceneDbE = 65,   // decal emissive (rgb), hit count (a)
    // fx.volume layers (docs/spec/26-fx-volume.md §4.8). The numbers are per Resources keyspace:
    // texture3D 66..68, table1D 69..70, target 69..71, image2D 66..67.
    kSlotSceneVolLight = 66,   // texture3D: light transmittance of up to 4 lights (RGBA32F)
    kSlotSceneVolAmbient = 67, // texture3D: sky (R) / ground (G) occlusion
    kSlotSceneVolFire = 68,    // texture3D: fire light grid (RGB32F)
    kSlotSceneVolRamp = 69,    // table1D: emission ramp
    kSlotSceneVolBB = 70,      // table1D: black-body chroma
    kSlotSceneVolEmit = 69,    // target: composite emission (rgb), transmittance (a)
    kSlotSceneVolLT = 70,      // target: composite radiance (rgb), transmittance (a)
    kSlotSceneVolBeer = 71,    // target: Beer map (first scattering depth, -end depth), blended with GL_MIN
    kSlotSceneVolToonC = 66,   // image2D: resolved toon colour
    kSlotSceneVolToonD = 67,   // image2D: toon surface depth
};

} // namespace vfx::gpu
#endif

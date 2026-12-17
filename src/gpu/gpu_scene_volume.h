// fx.volume layers in the GPU scene renderer (docs/spec/26-fx-volume.md §4.8). The setup is the CPU's
// (render/scene_volume_pass.h); the light transmittance grids and the march run on the GPU; toon volumes are marched
// and resolved by the shared CPU code against the GPU's opaque depth and composited here.
#pragma once
#include "gpu/gl_util.h"

#include <cstddef>

namespace vfx::gpu {
// Test hook: number of translucent passes that used the volume fog program ("scene-trans-vol").
int testSceneVolumeFogPasses();
} // namespace vfx::gpu

#if defined(VFX_GPU_HAS_GL)
#include "core/scene.h"
#include "render/render.h"
#include "render/scene_volume_pass.h"

namespace vfx::gpu {

class SceneVolumesGl {
public:
    // Throws std::invalid_argument for volumes above the GPU limits (the scene then renders on the CPU).
    SceneVolumesGl(Resources& res, const Scene& s, const Camera& cam, int w, int h, int ss);
    bool empty() const { return pass_.empty(); }
    bool fog() const { return pass_.fog; }
    size_t count() const { return pass_.count(); }
    size_t droppedLights() const { return pass_.droppedLights; }
    // Marches every volume (far -> near) and composites the result into the accumulator framebuffer `accFbo`
    // (internal resolution). `opDepth`: the opaque view depth (R32F, 1e30 = none). `dummy2D` is rebound to the
    // texture units the pass used. Leaves blending off and `accFbo` bound.
    void draw(GLuint accFbo, GLuint opDepth, GLuint dummy2D);
    // Binds the fog inputs of "scene-trans-vol": unit 9 = uVolBeer, unit 10 = uVolLT.
    void bindFog() const;

private:
    Resources& res_;
    VolumeView view_;
    ScenePassVolumes pass_;
    GLuint lt_ = 0, beer_ = 0;
};

} // namespace vfx::gpu
#endif

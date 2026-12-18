// fx.impact in the scene renderers: camera shake / fov punch and the screen effects, shared by the CPU and the GPU
// renderer. Both are no-ops without an active Scene::impact or without applyPost. Spec: docs/spec/29-impact.md §4
#pragma once
#include "render/render.h"

namespace vfx {

void applyImpactCamera(Camera& cam, const Scene& scene, const SceneRenderOptions& opt);
// `img` is the final display-referred image (linear-encoded, straight alpha); `viewProj` the matrix it was drawn with.
void applyImpactPost(Image& img, const Scene& scene, const SceneRenderOptions& opt, const Mat4& viewProj);

} // namespace vfx

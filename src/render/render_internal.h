// Helpers shared by the renderer translation units (not part of the public API).
#pragma once
#include "render/render.h"

namespace vfx {

// World-space camera frame (matches Mat4::lookAt with up = +Y).
struct CameraBasis {
    Vec3 pos, fwd, right, up;
};
CameraBasis cameraBasis(const Camera& cam);

inline int clampRes(int v) { return clampT(v, 1, 8192); }

} // namespace vfx

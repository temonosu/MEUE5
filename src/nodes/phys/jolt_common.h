// Jolt Physics glue shared by the rigid-body nodes: one-time library setup, the shared job system and a
// convex hull helper. Only compiled with VFX_HAVE_JOLT. Spec: docs/spec/17-rigid-bodies.md §1
#pragma once
#if VFX_HAVE_JOLT
#include "core/math.h"

#include <mutex>
#include <string>
#include <vector>

namespace JPH {
class JobSystem;
}

namespace vfx::rbd {

// Registers Jolt's allocator, factory and types once per process (thread-safe).
void ensureJolt();
// Process-wide worker pool for PhysicsSystem::Update. Updates are serialised with jobMutex() so that
// simultaneous cooks of several simulation nodes never share the pool concurrently.
JPH::JobSystem& jobSystem();
std::mutex& jobMutex();

struct Hull {
    std::vector<std::vector<int>> faces; // polygons as indices into the input points, CCW seen from outside
    std::vector<Vec3> normals;           // outward unit normal per face
    std::vector<float> offsets;          // plane offset per face: dot(n, p) = offset on the face
    Vec3 centerOfMass{0};
    float volume = 0;
    std::vector<int> vertices;           // input indices used by the hull (sorted, unique)
};
// Convex hull of `pts` (Jolt's ConvexHullBuilder). Returns false with `error` set for degenerate input
// (fewer than 4 points, all coplanar, non-finite values).
bool buildHull(const std::vector<Vec3>& pts, float tolerance, Hull& out, std::string& error);

} // namespace vfx::rbd
#endif

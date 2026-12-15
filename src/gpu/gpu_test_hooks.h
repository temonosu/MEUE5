// Test-only controls of the GPU renderer (tests/gpu). Not part of the public render API.
#pragma once

namespace vfx::gpu {

// The next `count` GPU render calls throw a simulated failure (as a lost context or an out-of-memory
// error would) after the context has been made current; the renderer then drops its resources.
void testInjectFailures(int count);
// Number of times the renderer released its resources after a failure.
int testResourceResets();

} // namespace vfx::gpu

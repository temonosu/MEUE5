// Shared Eulerian smoke solver used by sim.smoke2d (a one-cell-thick grid) and sim.smoke3d.
// Staggered (MAC) grid: density / temperature / pressure at cell centres, velocity component a on the
// faces normal to axis a. Stable Fluids: semi-Lagrangian advection (RK2 back-trace) + pressure
// projection (red-black SOR, Jacobi when red-black colouring is not valid). Every pass writes each
// element from read-only data (or from the other colour), so results do not depend on thread count.
#pragma once
#include "core/math.h"

#include <cstdint>
#include <vector>

namespace vfx::fluid {

enum class Bound : uint8_t { Open = 0, Closed, Wrap };

struct Grid {
    int n[3] = {1, 1, 1};     // cells per axis
    float h[3] = {1, 1, 1};   // cell size per axis (world units)
    Bound bnd[3] = {Bound::Open, Bound::Open, Bound::Open};
    std::vector<float> u[3];  // face velocities; u[a] has n[a] + 1 entries along axis a
    std::vector<float> density, temperature, pressure;
    std::vector<uint8_t> solid; // 1 = solid cell (zero velocity, no smoke); empty = no solids

    void init(int nx, int ny, int nz, Vec3 cellSize, Bound bx, Bound by, Bound bz);
    size_t cellCount() const { return (size_t)n[0] * n[1] * n[2]; }
    size_t cell(int x, int y, int z) const { return ((size_t)z * n[1] + y) * n[0] + x; }
    void faceDims(int a, int d[3]) const { d[0] = n[0]; d[1] = n[1]; d[2] = n[2]; d[a] += 1; }
    size_t face(int a, int x, int y, int z) const {
        int d[3];
        faceDims(a, d);
        return ((size_t)z * d[1] + y) * d[0] + x;
    }
    bool isSolid(size_t c) const { return !solid.empty() && solid[c]; }

    // Cell-centred velocity (average of the two faces per axis).
    Vec3 cellVelocity(int x, int y, int z) const;
    // Velocity at a continuous grid position (cell (i) spans [i, i+1) per axis).
    Vec3 velocityAt(Vec3 g) const;
    float sampleScalar(const std::vector<float>& f, Vec3 g) const;

    // Adds dt * accel (one Vec3 per cell, world units / s^2) to the face velocities.
    void addCellAcceleration(const std::vector<Vec3>& accel, float dt);
    // Vorticity confinement force (epsilon * h * N x omega) added to `accel`.
    void addVorticityConfinement(std::vector<Vec3>& accel, float epsilon) const;
    void scaleVelocity(float s);
    void advectVelocity(float dt);
    void advectScalar(std::vector<float>& f, float dt) const;
    // Makes the velocity divergence-free (pressure is kept as the warm start of the next solve).
    void project(int iterations);
    // Zero closed-wall / solid faces, duplicate wrap faces, remove NaN/Inf and absurd values.
    void enforceBoundaries();
    // Mean |div u| over non-solid cells (MAC divergence, 1/s).
    double meanAbsDivergence() const;
    // Face velocities move towards `target` (per cell) by `weight` (per cell, 0..1).
    void blendVelocity(const std::vector<float>& weight, const std::vector<Vec3>& target);

private:
    float sampleFace(int a, Vec3 g) const;
    float sampleArray(const float* f, const int d[3], const float off[3], Vec3 g) const;
};

// One solver step after the sources were injected.
struct StepParams {
    float dt = 1.0f / 30.0f;
    Vec3 up{0, 1, 0};          // direction hot smoke rises in grid space
    float buoyancy = 1, gravity = 0;
    Vec3 wind;                 // constant acceleration
    float vorticity = 0, damping = 0, dissipation = 0, cooling = 0;
    int iterations = 40;
};
// forces (buoyancy, wind, extra, vorticity confinement) -> damping -> advect velocity -> project ->
// advect density/temperature -> dissipation/cooling. `extraAccel` (per cell) may be null.
void step(Grid& g, const StepParams& p, const std::vector<Vec3>* extraAccel);

} // namespace vfx::fluid

// Shared Eulerian smoke solver used by sim.smoke2d (a one-cell-thick grid) and sim.smoke3d.
// Staggered (MAC) grid: density / temperature / pressure at cell centres, velocity component a on the
// faces normal to axis a. Stable Fluids: semi-Lagrangian (or MacCormack) advection with an RK2 back-trace
// + pressure projection (red-black SOR, or multigrid-preconditioned conjugate gradients), optional
// combustion (fuel -> heat, soot and expansion), divergence sources and shaping forces (disturbance,
// shredding). Every pass writes each element from read-only data (or from the other colour) and every
// reduction is summed in a fixed order, so results do not depend on the thread count.
// Spec: docs/spec/08-nodes-sim-volume.md REQ-SIM-002/003, REQ-SIM-010..020; design: docs/spec/21-quality.md
#pragma once
#include "core/math.h"

#include <cstdint>
#include <functional>
#include <vector>

namespace vfx::fluid {

enum class Bound : uint8_t { Open = 0, Closed, Wrap };
enum class Advection : uint8_t { SemiLagrangian = 0, MacCormack };
enum class PressureSolver : uint8_t { SOR = 0, MGPCG };
enum class Cooling : uint8_t { Exponential = 0, Radiative };

// Result of the last pressure solve.
struct SolveStats {
    int iterations = 0;     // SOR sweeps or CG iterations actually run
    double residual = 0;    // relative residual |b - A p|_2 / |b|_2 after the solve (0 when b = 0)
    double initialResidual = 0;
    bool cancelled = false; // the solve was stopped by Grid::cancelled: the pressure is partial and was not applied
};

struct Grid {
    int n[3] = {1, 1, 1};     // cells per axis
    float h[3] = {1, 1, 1};   // cell size per axis (world units)
    Bound bnd[3] = {Bound::Open, Bound::Open, Bound::Open};   // low side (x = 0 ...) of each axis
    Bound bndHi[3] = {Bound::Open, Bound::Open, Bound::Open}; // high side; Wrap is always set on both sides
    std::vector<float> u[3];  // face velocities; u[a] has n[a] + 1 entries along axis a
    std::vector<float> density, temperature, pressure;
    std::vector<float> fuel, flame; // combustion fields (empty unless used)
    std::vector<float> divergence;  // target divergence per cell (1/s) for the next projection; empty = 0
    std::vector<uint8_t> solid;     // 1 = solid cell (zero velocity, no smoke); empty = no solids
    SolveStats lastSolve;
    std::function<bool()> cancelled; // polled by the iterative solvers; when it returns true they stop at once (lastSolve.cancelled)

    void init(int nx, int ny, int nz, Vec3 cellSize, Bound bx, Bound by, Bound bz);
    // Sets the boundary of one side (hi = the +axis side). Wrap must be set with init (both sides).
    void setSide(int axis, bool hi, Bound b);
    size_t cellCount() const { return (size_t)n[0] * n[1] * n[2]; }
    size_t cell(int x, int y, int z) const { return ((size_t)z * n[1] + y) * n[0] + x; }
    void faceDims(int a, int d[3]) const { d[0] = n[0]; d[1] = n[1]; d[2] = n[2]; d[a] += 1; }
    size_t face(int a, int x, int y, int z) const {
        int d[3];
        faceDims(a, d);
        return ((size_t)z * d[1] + y) * d[0] + x;
    }
    bool isSolid(size_t c) const { return !solid.empty() && solid[c]; }
    bool wraps(int a) const { return bnd[a] == Bound::Wrap; }
    Bound side(int a, bool hi) const { return hi ? bndHi[a] : bnd[a]; }
    bool anyOpen() const;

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
    void advectVelocity(float dt, Advection mode = Advection::SemiLagrangian);
    void advectScalar(std::vector<float>& f, float dt, Advection mode = Advection::SemiLagrangian) const;
    // Makes the velocity divergence-free (or equal to `divergence` where that is set). The pressure is kept
    // as the warm start of the next solve. SOR runs `iterations` sweeps; MGPCG stops at `tolerance`
    // (relative residual) or after `iterations` CG iterations.
    void project(int iterations, PressureSolver solver = PressureSolver::SOR, float tolerance = 1e-4f);
    // Zero closed-wall / solid faces, duplicate wrap faces, remove NaN/Inf and absurd values.
    void enforceBoundaries();
    // Mean |div u| over non-solid cells (MAC divergence, 1/s).
    double meanAbsDivergence() const;
    // MAC divergence of one cell (1/s).
    float cellDivergence(int x, int y, int z) const;
    // Face velocities move towards `target` (per cell) by `weight` (per cell, 0..1).
    void blendVelocity(const std::vector<float>& weight, const std::vector<Vec3>& target);

private:
    float sampleFace(int a, Vec3 g) const;
    float sampleArray(const float* f, const int d[3], const float off[3], Vec3 g) const;
    float sampleArrayMinMax(const float* f, const int d[3], const float off[3], Vec3 g, float& mn, float& mx) const;
    void advectArray(const float* src, const int d[3], const float off[3], float dt, Advection mode, bool cells, float* out) const;
    void projectSOR(int iterations);
    void projectMGPCG(int maxIterations, float tolerance);
    void subtractPressureGradient();
};

// Combustion settings (REQ-SIM-013). Fuel burns where temperature >= ignition.
struct Combustion {
    bool enabled = false;
    float ignition = 0.3f;   // temperature at which fuel burns
    float burnRate = 5;      // fraction of the fuel burnt per second (exponential rate)
    float heat = 2;          // temperature added per unit of fuel burnt
    float soot = 0.6f;       // density (smoke) added per unit of fuel burnt
    float expansion = 2;     // divergence (1/s) per unit of fuel burnt per second
    float flameLifetime = 0.2f; // seconds the flame field takes to fade by 1/e after burning stops
};
// Burns fuel for dt seconds: returns the fuel burnt per cell (sum = fuel lost); adds heat, soot, flame and
// expansion (into g.divergence). Cells below ignition do not burn. Pure per-cell update (no transport).
void burn(Grid& g, const Combustion& c, float dt, std::vector<float>* burnt = nullptr);

// Disturbance (REQ-SIM-015): a blocky random acceleration (one random vector per block x block x block of
// cells, re-drawn every step) weighted by smoothstep(0, threshold, density), with its mean over the affected
// cells removed so it adds no net momentum. strength in world units / s^2.
void disturbanceField(const Grid& g, float strength, int block, float threshold, uint32_t seed, uint32_t stepIndex,
                      std::vector<Vec3>& accel);
// Shredding (REQ-SIM-016): accel += strength * (v . n) n with n = normalised temperature gradient, where hot.
void addShredding(const Grid& g, float strength, std::vector<Vec3>& accel);

// One solver step after the sources were injected.
struct StepParams {
    float dt = 1.0f / 30.0f;
    Vec3 up{0, 1, 0};          // direction hot smoke rises in grid space
    float buoyancy = 1, gravity = 0;
    Vec3 wind;                 // constant acceleration
    float vorticity = 0, damping = 0, dissipation = 0, cooling = 0;
    int iterations = 40;
    Advection advection = Advection::SemiLagrangian;
    PressureSolver solver = PressureSolver::SOR;
    float tolerance = 1e-4f;
    Cooling coolingModel = Cooling::Exponential;
    Combustion combustion;
    float fuelDissipation = 0;
    // Shaping forces.
    float disturbance = 0;     // world units / s^2
    int disturbanceBlock = 2;
    float disturbanceThreshold = 0.1f;
    float shredding = 0;       // 1/s
    uint32_t seed = 0, stepIndex = 0;
};
// [combustion] -> forces (buoyancy, wind, extra, vorticity confinement, disturbance, shredding) -> damping ->
// advect velocity -> project -> advect density/temperature/fuel/flame -> dissipation/cooling.
// `extraAccel` (per cell) may be null. g.divergence is consumed (cleared) by the step. When the pressure solve
// is cancelled the step returns right after it (g.lastSolve.cancelled): the grid is then half-stepped and the
// caller must fail and discard it.
void step(Grid& g, const StepParams& p, const std::vector<Vec3>* extraAccel);

// Applies the temperature cooling law for dt seconds to one value.
float cool(float t, float rate, float dt, Cooling model);

} // namespace vfx::fluid

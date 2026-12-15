// Parameters and helpers shared by sim.smoke2d and sim.smoke3d (the quality controls of
// docs/spec/08-nodes-sim-volume.md REQ-SIM-010..020, design in docs/spec/21-quality.md).
// Every new parameter defaults to the behaviour of the first version of the solver.
#pragma once
#include "core/node.h"
#include "nodes/sim/fluid.h"

#include <string>

namespace vfx::smoke {

inline constexpr int kMaxResolution3D = 256;
// Rough peak memory of the solver per cell (fields, advection and solver temporaries, multigrid levels).
inline constexpr double kBytesPerCell = 160.0;
inline constexpr double kMemoryBudget = 4.0 * 1024.0 * 1024.0 * 1024.0;

inline bool insideBounds(const Volume& v, Vec3 p) {
    return p.x >= v.bmin.x && p.y >= v.bmin.y && p.z >= v.bmin.z && p.x <= v.bmax.x && p.y <= v.bmax.y && p.z <= v.bmax.z;
}

// Fails with a clear message when the grid would need more than the memory budget.
inline void checkMemory(CookContext& ctx, size_t cells, const char* what) {
    const double bytes = (double)cells * kBytesPerCell;
    if (bytes > kMemoryBudget)
        ctx.fail("the simulation grid has " + std::to_string(cells) + " cells and would need about " +
                 std::to_string((long long)(bytes / (1024.0 * 1024.0))) + " MB (limit " +
                 std::to_string((long long)(kMemoryBudget / (1024.0 * 1024.0))) + " MB): lower " + what +
                 " or use vol.upres for detail");
}

inline void appendQualityParams(std::vector<ParamDef>& ps, bool is3D) {
    ps.push_back(P::Menu("advection", {"semi_lagrangian", "maccormack"}, 0)
                     .tip("semi_lagrangian: stable but smears detail; maccormack: second-order (error-corrected, clamped) advection that keeps sharp, billowing structure."));
    ps.push_back(P::Menu("pressure_solver", {"sor", "mgpcg"}, 0)
                     .tip("sor: fixed number of SOR sweeps (cheap, compressible at high resolution); mgpcg: multigrid-preconditioned conjugate gradients that stops at pressure_tolerance (use it from 64 cells up)."));
    ps.push_back(P::Float("pressure_tolerance", 1e-4).range(1e-6, 1e-2).hardRange(1e-7, 0.5)
                     .tip("mgpcg: stop when the relative residual |b - Ap| / |b| is below this."));
    ps.push_back(P::Float("source_expansion", 0).range(-5, 20).hardRange(-100, 100)
                     .tip("Divergence (1/s) imposed in the source region: positive values push gas outwards (explosion blast)."));
    ps.push_back(P::Float("source_noise_scale", 1).range(0.25, 8).hardRange(0.01, 100).tip("Frequency multiplier of the source_noise pattern (higher = smaller flicker blobs)."));
    // combustion
    ps.push_back(P::Bool("combustion", false).tip("Enable the fuel model: the source also emits fuel, which burns where the temperature is above ignition_temperature into heat, soot (density), flame and expansion."));
    ps.push_back(P::Float("source_fuel", 1).range(0, 5).minHard(0).tip("Fuel written into the source region (combustion on)."));
    ps.push_back(P::Float("ignition_temperature", 0.3).range(0, 2).tip("Fuel burns only where the temperature is at least this."));
    ps.push_back(P::Float("burn_rate", 5).range(0, 30).hardRange(0, 1000).tip("Fraction of the fuel burnt per second (exponential rate); high = short, violent burn."));
    ps.push_back(P::Float("heat_output", 2).range(0, 10).hardRange(-100, 100).tip("Temperature added per unit of fuel burnt (the hot core)."));
    ps.push_back(P::Float("soot_output", 0.6).range(0, 5).hardRange(0, 100).tip("Smoke density added per unit of fuel burnt (dark soot)."));
    ps.push_back(P::Float("burn_expansion", 2).range(0, 20).hardRange(-100, 100).tip("Divergence per unit of fuel burnt per second: burning gas expands (fireball growth)."));
    ps.push_back(P::Float("flame_lifetime", 0.2).range(0.01, 2).hardRange(0.001, 100).tip("Seconds for the flame field to fade by 1/e after burning stops (flame output)."));
    ps.push_back(P::Float("fuel_dissipation", 0).range(0, 5).minHard(0).tip("Unburnt fuel fade rate per second."));
    ps.push_back(P::Menu("cooling_model", {"exponential", "radiative"}, 0)
                     .tip("exponential: T decays at `cooling` per second; radiative: very hot gas cools much faster (thin hot tongues tear off, cool smoke lingers)."));
    // shaping
    ps.push_back(P::Float("disturbance", 0).range(0, 5).hardRange(-1000, 1000)
                     .tip("Blocky random small-scale acceleration where there is smoke (breaks up smooth surfaces without adding net motion); same units as buoyancy."));
    ps.push_back(P::Int("disturbance_block", 2).hardRange(1, 64).tip("Size in cells of the disturbance blocks (1 = per cell, finest)."));
    ps.push_back(P::Float("disturbance_threshold", 0.1).range(0, 1).minHard(0).tip("Density at which the disturbance reaches full strength (smoothstep from 0)."));
    ps.push_back(P::Float("shredding", 0).range(0, 10).hardRange(-100, 100).tip("Stretches hot gas along the temperature gradient (1/s): flames tear into tongues."));
    ps.push_back(P::Int("turbulence_octaves", 2).hardRange(1, 8).tip("Noise octaves of the turbulence (more = finer detail)."));
    ps.push_back(P::Float("turbulence_roughness", 0.5).hardRange(0, 1).tip("Amplitude ratio between turbulence octaves (higher = rougher)."));
    ps.push_back(P::Menu("turbulence_mask", {"none", "density", "temperature", "flame"}, 0)
                     .tip("Where turbulence acts: everywhere, or scaled by saturate(density / temperature / flame)."));
    ps.push_back(P::Menu("boundary_bottom", {"same", "open", "closed"}, 0)
                     .tip(is3D ? "Bottom (-Y) side: same as `boundary`, open, or closed (a ground for dust and shockwaves)."
                               : "Bottom (image bottom) side: same as `boundary`, open, or closed (a floor). Ignored for wrap."));
    if (is3D) ps.push_back(P::Menu("collision_mode", {"density", "sdf"}, 0).tip("How the collision volume marks solid cells: density > 0.5 or sdf < 0."));
}

inline void readSolverParams(const EvalParams& p, fluid::StepParams& sp, float liftScale) {
    sp.advection = p.menu("advection") == 1 ? fluid::Advection::MacCormack : fluid::Advection::SemiLagrangian;
    sp.solver = p.menu("pressure_solver") == 1 ? fluid::PressureSolver::MGPCG : fluid::PressureSolver::SOR;
    sp.tolerance = clampT(p.f("pressure_tolerance"), 1e-7f, 0.5f);
    sp.coolingModel = p.menu("cooling_model") == 1 ? fluid::Cooling::Radiative : fluid::Cooling::Exponential;
    fluid::Combustion& c = sp.combustion;
    c.enabled = p.b("combustion");
    c.ignition = p.f("ignition_temperature");
    c.burnRate = clampT(p.f("burn_rate"), 0.0f, 1000.0f);
    c.heat = clampT(p.f("heat_output"), -100.0f, 100.0f);
    c.soot = clampT(p.f("soot_output"), 0.0f, 100.0f);
    c.expansion = clampT(p.f("burn_expansion"), -100.0f, 100.0f);
    c.flameLifetime = clampT(p.f("flame_lifetime"), 0.001f, 100.0f);
    sp.fuelDissipation = std::max(0.0f, p.f("fuel_dissipation"));
    sp.disturbance = clampT(p.f("disturbance"), -1000.0f, 1000.0f) * liftScale;
    sp.disturbanceBlock = clampT(p.i("disturbance_block"), 1, 64);
    sp.disturbanceThreshold = std::max(0.0f, p.f("disturbance_threshold"));
    sp.shredding = clampT(p.f("shredding"), -100.0f, 100.0f);
}

} // namespace vfx::smoke

// sim.smoke3d — 3D smoke / fire / explosion solver. Spec: docs/spec/08-nodes-sim-volume.md §C1 REQ-SIM-003,
// REQ-SIM-010..020; design notes: docs/spec/21-quality.md.
// World units (metres, Y-up). The longest axis of `size` gets `resolution` cells, the others follow the
// size ratio (at least one cell).
#include "core/hash.h"
#include "core/noise.h"
#include "core/parallel.h"
#include "core/sim.h"
#include "nodes/sim/fluid.h"
#include "nodes/sim/smoke_common.h"

namespace vfx {
namespace {

// buoyancy = 1 and temperature = 1 give kLift domain lengths (longest side) per s^2 of lift, so the
// look does not change with the domain size (same convention as sim.smoke2d).
constexpr float kLift = 3.0f;

struct Smoke3DState {
    fluid::Grid grid;
    Vec3 bmin, bmax;
    uint32_t steps = 0;
};

void stepSmoke3D(CookContext& ctx, Smoke3DState& s, int frame) {
    fluid::Grid& g = s.grid;
    const EvalParams p = ctx.paramsAt(frame);
    const double fps = ctx.fps() > 0 ? ctx.fps() : 30.0;
    const int substeps = clampT(p.i("substeps"), 1, 16);
    const float dt = (float)(clampT(p.f("time_scale"), 0.0f, 10.0f) / fps / substeps);
    const uint32_t seed = (uint32_t)p.i("seed");
    const size_t nc = g.cellCount();
    const Vec3 h(g.h[0], g.h[1], g.h[2]);
    const float hmin = std::min(h.x, std::min(h.y, h.z));
    const Vec3 ext = s.bmax - s.bmin;
    const float longest = std::max(ext.x, std::max(ext.y, ext.z));
    auto posOf = [&](size_t i) {
        const int x = (int)(i % g.n[0]), y = (int)((i / g.n[0]) % g.n[1]), z = (int)(i / ((size_t)g.n[0] * g.n[1]));
        return s.bmin + Vec3(((float)x + 0.5f) * h.x, ((float)y + 0.5f) * h.y, ((float)z + 0.5f) * h.z);
    };
    g.cancelled = [&ctx] { return ctx.cancelled(); };

    VolumePtr srcVol = ctx.volumeAt(0, frame);
    if (srcVol && srcVol->empty()) srcVol = nullptr;
    VolumePtr colVol = ctx.volumeAt(1, frame);
    if (colVol && colVol->empty()) colVol = nullptr;
    VolumePtr velVol = ctx.volumeAt(2, frame);
    if (velVol && (velVol->empty() || velVol->components < 3)) velVol = nullptr;

    // Solid cells from the collision volume (REQ-SIM-018), re-evaluated every frame (moving colliders).
    if (colVol) {
        const bool sdf = p.menu("collision_mode") == 1;
        g.solid.assign(nc, 0);
        parallelFor(0, (int64_t)nc, 4096, [&](int64_t b, int64_t e) {
            for (int64_t i = b; i < e; ++i) {
                const Vec3 pos = posOf((size_t)i);
                if (!smoke::insideBounds(*colVol, pos)) continue;
                const float v = colVol->sampleScalar(pos);
                g.solid[i] = (sdf ? v < 0.0f : v > 0.5f) ? 1 : 0;
            }
        });
    } else {
        g.solid.clear();
    }

    const float srcDensity = std::max(0.0f, p.f("source_density")), srcTemp = p.f("source_temperature");
    const Vec3 srcVel = p.v3("source_velocity"), center = p.v3("source_center");
    const float radius = std::max(0.0f, p.f("source_radius")), noiseAmt = saturate(p.f("source_noise"));
    const float noiseScale = clampT(p.f("source_noise_scale"), 0.01f, 100.0f);
    const bool injectVel = srcVel.x != 0 || srcVel.y != 0 || srcVel.z != 0;
    const float expansion = clampT(p.f("source_expansion"), -100.0f, 100.0f);
    const float turbulence = p.f("turbulence"), turbFreq = std::max(0.01f, p.f("turbulence_scale")) / std::max(longest, 1e-6f);
    const int turbMask = p.menu("turbulence_mask");

    fluid::StepParams sp;
    sp.dt = dt;
    sp.up = Vec3(0, 1, 0);
    sp.buoyancy = p.f("buoyancy") * kLift * longest;
    sp.gravity = p.f("gravity") * kLift * longest;
    sp.wind = p.v3("wind");
    sp.vorticity = std::max(0.0f, p.f("vorticity"));
    sp.damping = std::max(0.0f, p.f("velocity_damping"));
    sp.dissipation = p.f("dissipation");
    sp.cooling = p.f("cooling");
    sp.iterations = clampT(p.i("pressure_iterations"), 0, 1000);
    smoke::readSolverParams(p, sp, kLift * longest);
    sp.seed = seed;
    const bool combustion = sp.combustion.enabled;
    const float srcFuel = std::max(0.0f, p.f("source_fuel"));
    if (combustion && g.fuel.size() != nc) g.fuel.assign(nc, 0.0f);
    if (combustion && g.flame.size() != nc) g.flame.assign(nc, 0.0f);
    NoiseParams np;
    np.octaves = clampT(p.i("turbulence_octaves"), 1, 8);
    np.gain = clampT(p.f("turbulence_roughness"), 0.0f, 1.0f);
    np.seed = seed;

    std::vector<float> weight(nc, 0.0f);
    std::vector<Vec3> target(nc, srcVel), turb;
    for (int sub = 0; sub < substeps; ++sub) {
        const float t = (float)(((double)frame - 1.0 + (sub + 1.0) / substeps) / fps);
        bool anyWeight = injectVel;
        if (expansion != 0) g.divergence.assign(nc, 0.0f);
        parallelFor(0, (int64_t)nc, 4096, [&](int64_t b, int64_t e) {
            for (int64_t i = b; i < e; ++i) {
                const Vec3 pos = posOf((size_t)i);
                float m = 0;
                if (srcVol) {
                    if (smoke::insideBounds(*srcVol, pos)) m = std::max(0.0f, srcVol->sampleScalar(pos));
                } else if (radius > 0) {
                    m = 1.0f - smoothstep(radius - 1.5f * hmin, radius, length(pos - center));
                }
                weight[i] = 0;
                if (injectVel) target[i] = srcVel;
                if (m > 0 && noiseAmt > 0) {
                    const float k = 1.5f / std::max(radius, 4.0f * hmin) * noiseScale;
                    const Vec3 q = pos * k;
                    const float nz = perlin4(q.x, q.y, q.z, t * 3.0f, 0, 0, 0, 0, seed);
                    m *= saturate(1.0f - noiseAmt * (0.5f + 0.5f * nz) * 1.5f);
                }
                if (m <= 0 || g.isSolid((size_t)i)) continue;
                g.density[i] = std::max(g.density[i], m * srcDensity);
                g.temperature[i] = srcTemp >= 0 ? std::max(g.temperature[i], m * srcTemp) : std::min(g.temperature[i], m * srcTemp);
                if (combustion) g.fuel[i] = std::max(g.fuel[i], m * srcFuel);
                if (expansion != 0) g.divergence[i] = expansion * saturate(m);
                if (injectVel) weight[i] = saturate(m);
            }
        });
        if (velVol) { // velocity source: non-zero vectors drive the flow (e.g. vol.frompoints velocity of a moving emitter)
            const float k = saturate(10.0f * dt);
            for (size_t i = 0; i < nc; ++i) {
                const Vec3 pos = posOf(i);
                if (!smoke::insideBounds(*velVol, pos)) continue;
                const Vec3 v = velVol->sampleVector(pos);
                if (length2(v) < 1e-4f) continue;
                const float w = weight[i] > 0 ? weight[i] : k;
                weight[i] = std::max(weight[i], w);
                target[i] = v;
                anyWeight = true;
            }
        }
        if (anyWeight) g.blendVelocity(weight, target);
        const std::vector<Vec3>* extra = nullptr;
        if (turbulence != 0) {
            turb.resize(nc);
            parallelFor(0, (int64_t)nc, 1024, [&](int64_t b, int64_t e) {
                for (int64_t i = b; i < e; ++i) {
                    const float mask = turbMask == 1 ? saturate(g.density[i]) : turbMask == 2 ? saturate(g.temperature[i])
                                     : turbMask == 3 ? (g.flame.size() == nc ? saturate(g.flame[i]) : 0.0f) : 1.0f;
                    turb[i] = mask > 0 ? fractalNoise3v(np, posOf((size_t)i) * turbFreq + Vec3(0.31f, -0.53f, 0.17f) * t) * (turbulence * mask) : Vec3(0);
                }
            });
            extra = &turb;
        }
        sp.stepIndex = s.steps++;
        fluid::step(g, sp, extra);
        if (g.lastSolve.cancelled || ctx.cancelled()) ctx.fail("cancelled"); // simulate<> discards the half-stepped grid
    }
}

void cookSmoke3D(CookContext& ctx) {
    const int res = clampT(ctx.i("resolution"), 1, smoke::kMaxResolution3D);
    Vec3 size = ctx.v3("size");
    for (int a = 0; a < 3; ++a) size[a] = std::isfinite(size[a]) ? clampT(std::abs(size[a]), 1e-3f, 1e5f) : 1.0f;
    const Vec3 center = ctx.v3("center");
    const float longest = std::max(size.x, std::max(size.y, size.z));
    int n[3];
    for (int a = 0; a < 3; ++a) n[a] = clampT((int)std::lround(res * size[a] / longest), 1, res);
    smoke::checkMemory(ctx, (size_t)n[0] * n[1] * n[2], "resolution");
    const fluid::Bound bnd = ctx.menu("boundary") == 1 ? fluid::Bound::Closed : fluid::Bound::Open;
    const int bottom = ctx.menu("boundary_bottom");
    const int startFrame = (int)std::lround(clampT(ctx.f("start_frame"), -1e6f, 1e6f));
    const Smoke3DState& s = simulate<Smoke3DState>(
        ctx, startFrame,
        [&](Smoke3DState& st) {
            st.bmin = center - size * 0.5f;
            st.bmax = center + size * 0.5f;
            st.grid.init(n[0], n[1], n[2], Vec3(size.x / n[0], size.y / n[1], size.z / n[2]), bnd, bnd, bnd);
            if (bottom == 1) st.grid.setSide(1, false, fluid::Bound::Open);
            if (bottom == 2) st.grid.setSide(1, false, fluid::Bound::Closed);
        },
        [&](Smoke3DState& st, int frame) { stepSmoke3D(ctx, st, frame); });

    const fluid::Grid& g = s.grid;
    auto dens = std::make_shared<Volume>(g.n[0], g.n[1], g.n[2], 1, s.bmin, s.bmax);
    auto temp = std::make_shared<Volume>(g.n[0], g.n[1], g.n[2], 1, s.bmin, s.bmax);
    auto vel = std::make_shared<Volume>(g.n[0], g.n[1], g.n[2], 3, s.bmin, s.bmax);
    auto flame = std::make_shared<Volume>(g.n[0], g.n[1], g.n[2], 1, s.bmin, s.bmax);
    dens->name = "density";
    temp->name = "temperature";
    vel->name = "vel";
    flame->name = "flame";
    dens->data = g.density;
    temp->data = g.temperature;
    if (g.flame.size() == g.cellCount()) flame->data = g.flame;
    parallelFor(0, (int64_t)g.n[1] * g.n[2], 8, [&](int64_t r0, int64_t r1) {
        for (int64_t r = r0; r < r1; ++r) {
            const int y = (int)(r % g.n[1]), z = (int)(r / g.n[1]);
            for (int x = 0; x < g.n[0]; ++x) vel->setVector(x, y, z, g.cellVelocity(x, y, z));
        }
    });
    ctx.setOutput(0, dens);
    ctx.setOutput(1, temp);
    ctx.setOutput(2, vel);
    ctx.setOutput(3, flame);
}

NodeTypeDef makeSmoke3D() {
    NodeTypeDef d;
    d.name = "sim.smoke3d";
    d.label = "Smoke 3D";
    d.category = "Simulation";
    d.description =
        "3D smoke / fire / explosion simulation on a MAC grid: semi-Lagrangian or MacCormack advection, pressure projection "
        "(SOR or multigrid-preconditioned CG), buoyancy, vorticity confinement, optional combustion (fuel burns into heat, "
        "soot and expansion), disturbance, shredding, colliders and velocity sources. Hot smoke rises along +Y. Outputs "
        "density, temperature, flame (scalar volumes) and velocity (vector volume) for rendering, vol.upres, volume "
        "textures or Niagara vector fields.";
    d.inputs = {volumeIn("source", true), volumeIn("collision", true), volumeIn("velocity", true)};
    d.inputs[0].help = "Scalar density source volume (replaces the built-in spherical source).";
    d.inputs[1].help = "Collider: cells where the volume is > 0.5 (collision_mode density) or < 0 (sdf) are solid.";
    d.inputs[2].help = "Velocity source (vector volume, m/s): non-zero vectors drive the flow, e.g. vol.frompoints velocity of a moving emitter.";
    d.outputs = {volumeOut("density"), volumeOut("temperature"), volumeOut("velocity"), volumeOut("flame")};
    d.params = {
        P::Int("resolution", 48).hardRange(1, smoke::kMaxResolution3D).tip("Cells along the longest axis of the domain (cost grows with the cube; use pressure_solver mgpcg above ~64)."),
        P::Vec3("size", 2, 3, 2).range(0.1, 20).tip("Domain size in metres."),
        P::Vec3("center", 0, 1.5, 0).range(-10, 10).tip("Domain centre in metres."),
        P::Float("start_frame", 0).range(0, 100).tip("Frame at which the simulation starts (empty at and before this frame)."),
        P::Int("substeps", 1).hardRange(1, 16).tip("Solver steps per frame; more = more accurate fast motion."),
        P::Float("time_scale", 1).hardRange(0, 10).tip("Simulated seconds per real second (slow motion < 1)."),
        P::Vec3("source_center", 0, 0.3, 0).range(-10, 10).tip("Centre of the built-in spherical source (metres)."),
        P::Float("source_radius", 0.25).range(0, 2).minHard(0).tip("Radius of the built-in spherical source (metres)."),
        P::Float("source_density", 1).range(0, 5).minHard(0).tip("Density written into the source region (animate to 0 to stop the source)."),
        P::Float("source_temperature", 1).range(-2, 5).tip("Temperature written into the source region; drives buoyancy."),
        P::Vec3("source_velocity", 0, 0, 0).range(-5, 5).tip("Velocity imposed in the source region (m/s). 0 = none."),
        P::Float("source_noise", 0.3).hardRange(0, 1).tip("Flicker / break-up of the source with animated noise."),
        P::Float("buoyancy", 1).range(-5, 5).tip("Lift along +Y per unit temperature; 1 = 3 x (longest domain side) m/s^2."),
        P::Float("gravity", 0).range(-5, 5).tip("Downward pull per unit density (heavy smoke sinks); same units as buoyancy."),
        P::Vec3("wind", 0, 0, 0).range(-5, 5).tip("Constant acceleration (m/s^2)."),
        P::Float("vorticity", 2).range(0, 10).minHard(0).tip("Vorticity confinement: restores small swirls lost to numerical diffusion."),
        P::Float("turbulence", 0).range(0, 10).tip("Strength of an animated noise acceleration that breaks up the plume (m/s^2)."),
        P::Float("turbulence_scale", 4).range(0.5, 32).minHard(0.01).tip("Noise cells across the longest domain axis for the turbulence."),
        P::Float("dissipation", 0.5).range(0, 5).minHard(0).tip("Density fade rate per second (0 = smoke never fades)."),
        P::Float("cooling", 1).range(0, 5).minHard(0).tip("Temperature decay rate per second (shorter flames / less lift)."),
        P::Float("velocity_damping", 0.1).range(0, 5).minHard(0).tip("Velocity decay rate per second (air drag)."),
        P::Int("pressure_iterations", 30).hardRange(0, 1000).tip("Pressure solver iterations (SOR sweeps, or the maximum number of CG iterations for mgpcg); more = less compressible, slower."),
        P::Menu("boundary", {"open", "closed"}, 0).tip("open: smoke leaves the domain; closed: solid walls on all sides."),
        P::Int("seed", 0).range(0, 1000).tip("Random seed for the source and turbulence noise."),
    };
    smoke::appendQualityParams(d.params, true);
    d.time = TimeBehavior::Dependent;
    d.cook = cookSmoke3D;
    return d;
}
VFX_REGISTER_NODE(makeSmoke3D);

} // namespace
} // namespace vfx

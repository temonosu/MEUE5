// sim.smoke2d — 2D smoke / fire solver. Spec: docs/spec/08-nodes-sim-volume.md §C1 REQ-SIM-002, REQ-SIM-010..020;
// design notes: docs/spec/21-quality.md.
// The grid is width x height cells (one per output pixel) with square cells; the longest image side is
// one domain unit, so for square images domain units are UV units. Grid y = image row (down).
#include "core/hash.h"
#include "core/noise.h"
#include "core/parallel.h"
#include "core/sim.h"
#include "nodes/sim/fluid.h"
#include "nodes/sim/smoke_common.h"

namespace vfx {
namespace {

struct Smoke2DState {
    fluid::Grid grid;
    uint32_t steps = 0;
};

// buoyancy = 1 and temperature = 1 give kLift UV/s^2 of lift: a default plume crosses the image in ~2 s.
constexpr float kLift = 3.0f;

fluid::Bound boundFromMenu(int m) { return m == 1 ? fluid::Bound::Closed : m == 2 ? fluid::Bound::Wrap : fluid::Bound::Open; }

void stepSmoke2D(CookContext& ctx, Smoke2DState& s, int frame) {
    fluid::Grid& g = s.grid;
    const EvalParams p = ctx.paramsAt(frame);
    const int W = g.n[0], H = g.n[1];
    const float hc = g.h[0];
    const Vec2 L((float)W * hc, (float)H * hc); // domain size; UV -> domain multiplies by L
    const double fps = ctx.fps() > 0 ? ctx.fps() : 30.0;
    const int substeps = clampT(p.i("substeps"), 1, 16);
    const float timeScale = clampT(p.f("time_scale"), 0.0f, 10.0f);
    const float dt = (float)(timeScale / fps / substeps);
    const uint32_t seed = (uint32_t)p.i("seed");
    g.cancelled = [&ctx] { return ctx.cancelled(); };

    ImagePtr srcImg = ctx.imageAt(0, frame), velImg = ctx.imageAt(1, frame), colImg = ctx.imageAt(2, frame);
    const size_t nc = g.cellCount();
    auto uvOf = [&](size_t i) { return Vec2(((float)(i % W) + 0.5f) / (float)W, ((float)(i / W) + 0.5f) / (float)H); };

    // Solids from the collision image (luminance > 0.5).
    if (colImg && !colImg->empty()) {
        g.solid.assign(nc, 0);
        parallelFor(0, (int64_t)nc, 4096, [&](int64_t b, int64_t e) {
            for (int64_t i = b; i < e; ++i) {
                const Vec2 uv = uvOf((size_t)i);
                g.solid[i] = luminance(colImg->sample(uv.x, uv.y, WrapMode::Clamp)) > 0.5f ? 1 : 0;
            }
        });
    } else {
        g.solid.clear();
    }

    const float srcDensity = std::max(0.0f, p.f("source_density")), srcTemp = p.f("source_temperature");
    const Vec2 srcVelUV = p.v2("source_velocity"), center = p.v2("source_center");
    const float radius = std::max(0.0f, p.f("source_radius")), noiseAmt = saturate(p.f("source_noise"));
    const Vec3 srcVel(srcVelUV.x * L.x, srcVelUV.y * L.y, 0);
    const bool injectVel = srcVelUV.x != 0 || srcVelUV.y != 0;
    const Vec2 wind = p.v2("wind");
    const float turbulence = p.f("turbulence"), turbScale = std::max(0.01f, p.f("turbulence_scale"));
    const float noiseScale = clampT(p.f("source_noise_scale"), 0.01f, 100.0f);
    const float expansion = clampT(p.f("source_expansion"), -100.0f, 100.0f);
    const int turbMask = p.menu("turbulence_mask");

    fluid::StepParams sp;
    sp.dt = dt;
    sp.up = Vec3(0, -1, 0); // image up is -y
    sp.buoyancy = p.f("buoyancy") * kLift;
    sp.gravity = p.f("gravity") * kLift;
    sp.wind = Vec3(wind.x * L.x, wind.y * L.y, 0);
    sp.vorticity = std::max(0.0f, p.f("vorticity"));
    sp.damping = std::max(0.0f, p.f("velocity_damping"));
    sp.dissipation = p.f("dissipation");
    sp.cooling = p.f("cooling");
    sp.iterations = clampT(p.i("pressure_iterations"), 0, 1000);
    smoke::readSolverParams(p, sp, kLift);
    sp.seed = seed;
    const bool combustion = sp.combustion.enabled;
    const float srcFuel = std::max(0.0f, p.f("source_fuel"));
    if (combustion && g.fuel.size() != nc) g.fuel.assign(nc, 0.0f);
    if (combustion && g.flame.size() != nc) g.flame.assign(nc, 0.0f);

    // Turbulence noise: an integer number of cells across each axis when wrapping keeps it tileable.
    NoiseParams np;
    np.octaves = clampT(p.i("turbulence_octaves"), 1, 8);
    np.gain = clampT(p.f("turbulence_roughness"), 0.0f, 1.0f);
    np.seed = seed;
    Vec2 freq(turbScale * L.x, turbScale * L.y);
    if (g.bnd[0] == fluid::Bound::Wrap) { // integer lattice periods keep the noise tileable
        freq = Vec2(std::max(1.0f, std::round(freq.x)), std::max(1.0f, std::round(freq.y)));
        np.period[0] = (int)freq.x;
        np.period[1] = (int)freq.y;
    }

    const bool wrap = g.bnd[0] == fluid::Bound::Wrap;
    std::vector<float> weight(nc, 0.0f);
    std::vector<Vec3> target(nc), turb;
    for (int sub = 0; sub < substeps; ++sub) {
        const float t = (float)(((double)frame - 1.0 + (sub + 1.0) / substeps) / fps);
        // --- sources
        bool anyWeight = false;
        if (expansion != 0) g.divergence.assign(nc, 0.0f);
        parallelFor(0, (int64_t)nc, 4096, [&](int64_t b, int64_t e) {
            for (int64_t i = b; i < e; ++i) {
                const Vec2 uv = uvOf((size_t)i);
                float m;
                if (srcImg && !srcImg->empty()) {
                    m = std::max(0.0f, luminance(srcImg->sample(uv.x, uv.y, WrapMode::Clamp)));
                } else {
                    Vec2 d(uv.x - center.x, uv.y - center.y);
                    if (wrap) d = Vec2(d.x - std::round(d.x), d.y - std::round(d.y)); // periodic source
                    d = Vec2(d.x * L.x, d.y * L.y);
                    m = 1.0f - smoothstep(radius - 1.5f * hc, radius, length(d));
                    if (radius <= 0) m = 0;
                }
                if (m > 0 && noiseAmt > 0) {
                    const float k = 1.5f / std::max(radius, 4.0f * hc) * noiseScale;
                    const float nz = perlin3(uv.x * L.x * k, uv.y * L.y * k, t * 3.0f, 0, 0, 0, seed);
                    m *= saturate(1.0f - noiseAmt * (0.5f + 0.5f * nz) * 1.5f);
                }
                weight[i] = 0;
                if (m <= 0) continue;
                g.density[i] = std::max(g.density[i], m * srcDensity);
                g.temperature[i] = srcTemp >= 0 ? std::max(g.temperature[i], m * srcTemp) : std::min(g.temperature[i], m * srcTemp);
                if (combustion) g.fuel[i] = std::max(g.fuel[i], m * srcFuel);
                if (expansion != 0) g.divergence[i] = expansion * saturate(m);
                if (injectVel) { weight[i] = saturate(m); target[i] = srcVel; }
            }
        });
        if (injectVel) anyWeight = true;
        if (velImg && !velImg->empty()) {
            const float k = saturate(10.0f * dt);
            for (size_t i = 0; i < nc; ++i) {
                const Vec2 uv = uvOf(i);
                const Vec4 c = velImg->sample(uv.x, uv.y, WrapMode::Clamp);
                const Vec2 v((c.x - 0.5f) * 2.0f, (c.y - 0.5f) * 2.0f);
                if (std::abs(v.x) < 0.01f && std::abs(v.y) < 0.01f) continue;
                weight[i] = std::max(weight[i], k);
                target[i] = Vec3(v.x * L.x, v.y * L.y, 0);
                anyWeight = true;
            }
        }
        if (anyWeight) g.blendVelocity(weight, target);
        // --- turbulence
        const std::vector<Vec3>* extra = nullptr;
        if (turbulence != 0) {
            turb.resize(nc);
            parallelFor(0, (int64_t)nc, 1024, [&](int64_t b, int64_t e) {
                for (int64_t i = b; i < e; ++i) {
                    const Vec2 uv = uvOf((size_t)i);
                    const float mask = turbMask == 1 ? saturate(g.density[i]) : turbMask == 2 ? saturate(g.temperature[i])
                                     : turbMask == 3 ? (g.flame.size() == nc ? saturate(g.flame[i]) : 0.0f) : 1.0f;
                    if (mask <= 0) { turb[i] = Vec3(0); continue; }
                    const Vec3 n = fractalNoise3v(np, Vec3(uv.x * freq.x, uv.y * freq.y, t));
                    turb[i] = Vec3(n.x * L.x, n.y * L.y, 0) * (turbulence * mask);
                }
            });
            extra = &turb;
        }
        sp.stepIndex = s.steps++;
        fluid::step(g, sp, extra);
        if (g.lastSolve.cancelled || ctx.cancelled()) ctx.fail("cancelled"); // simulate<> discards the half-stepped grid
    }
}

void cookSmoke2D(CookContext& ctx) {
    const int W = clampT(ctx.i("width"), 1, 4096), H = clampT(ctx.i("height"), 1, 4096);
    smoke::checkMemory(ctx, (size_t)W * H, "width / height");
    const fluid::Bound bnd = boundFromMenu(ctx.menu("boundary"));
    const int bottom = ctx.menu("boundary_bottom");
    const int startFrame = (int)std::lround(clampT(ctx.f("start_frame"), -1e6f, 1e6f));
    const Smoke2DState& s = simulate<Smoke2DState>(
        ctx, startFrame,
        [&](Smoke2DState& st) {
            const float hc = 1.0f / (float)std::max(W, H);
            st.grid.init(W, H, 1, Vec3(hc), bnd, bnd, fluid::Bound::Closed);
            if (bottom == 1) st.grid.setSide(1, true, fluid::Bound::Open); // image bottom = +y (high side)
            if (bottom == 2) st.grid.setSide(1, true, fluid::Bound::Closed);
        },
        [&](Smoke2DState& st, int frame) { stepSmoke2D(ctx, st, frame); });

    const fluid::Grid& g = s.grid;
    const int gw = g.n[0], gh = g.n[1];
    const Vec2 L((float)gw * g.h[0], (float)gh * g.h[1]);
    auto dens = std::make_shared<Image>(gw, gh), vel = std::make_shared<Image>(gw, gh), temp = std::make_shared<Image>(gw, gh),
         flame = std::make_shared<Image>(gw, gh);
    const bool hasFlame = g.flame.size() == g.cellCount();
    parallelFor(0, gh, 16, [&](int64_t y0, int64_t y1) {
        for (int y = (int)y0; y < (int)y1; ++y)
            for (int x = 0; x < gw; ++x) {
                const size_t i = g.cell(x, y, 0);
                const float d = g.density[i], t = g.temperature[i];
                const Vec3 v = g.cellVelocity(x, y, 0);
                dens->set(x, y, Vec4(d, d, d, saturate(d)));
                temp->set(x, y, Vec4(t, t, t, 1));
                const float f = hasFlame ? g.flame[i] : 0.0f;
                flame->set(x, y, Vec4(f, f, f, 1));
                vel->set(x, y, Vec4(0.5f + 0.5f * v.x / L.x, 0.5f + 0.5f * v.y / L.y, 0, 1));
            }
    });
    ctx.setOutput(0, dens);
    ctx.setOutput(1, vel);
    ctx.setOutput(2, temp);
    ctx.setOutput(3, flame);
}

NodeTypeDef makeSmoke2D() {
    NodeTypeDef d;
    d.name = "sim.smoke2d";
    d.label = "Smoke 2D";
    d.category = "Simulation";
    d.description =
        "2D smoke / fire simulation (semi-Lagrangian or MacCormack advection, SOR or multigrid-CG pressure projection, "
        "buoyancy, vorticity confinement, optional combustion, disturbance and shredding). Hot smoke rises towards the top "
        "of the image. Use the density output for flipbooks / SubUV textures, velocity (RG = 0.5 + 0.5 v, UV/s) as a "
        "motion/flow map, temperature and flame to drive fire colour.";
    d.inputs = {imageIn("source", true), imageIn("velocity", true), imageIn("collision", true)};
    d.inputs[0].help = "Density source (luminance); may be animated. Replaces the built-in circular source.";
    d.inputs[1].help = "Velocity source as an RG flow map (0.5 = zero, UV/s). Non-zero pixels drive the flow.";
    d.inputs[2].help = "Obstacles: pixels with luminance > 0.5 are solid.";
    d.outputs = {imageOut("density"), imageOut("velocity"), imageOut("temperature"), imageOut("flame")};
    d.params = {
        P::Int("width", 256).hardRange(1, 4096).tip("Simulation grid width = output width in pixels."),
        P::Int("height", 256).hardRange(1, 4096).tip("Simulation grid height = output height in pixels."),
        P::Float("start_frame", 0).range(0, 100).tip("Frame at which the simulation starts (empty at and before this frame)."),
        P::Int("substeps", 1).hardRange(1, 16).tip("Solver steps per frame; more = more accurate fast motion. Fast flames show horizontal banding at 1: use 2 or more."),
        P::Float("time_scale", 1).hardRange(0, 10).tip("Simulated seconds per real second (slow motion < 1)."),
        P::Vec2("source_center", 0.5, 0.85).range(0, 1).tip("Centre of the built-in circular source in UV (0,0 = top-left)."),
        P::Float("source_radius", 0.06).range(0, 0.5).tip("Radius of the built-in source in UV units of the longest side."),
        P::Float("source_density", 1).range(0, 5).minHard(0).tip("Density written into the source region (animate to 0 to stop the source)."),
        P::Float("source_temperature", 1).range(-2, 5).tip("Temperature written into the source region; drives buoyancy."),
        P::Vec2("source_velocity", 0, 0).range(-2, 2).tip("Velocity imposed in the source region (UV/s, +y = down). 0 = none."),
        P::Float("source_noise", 0.3).hardRange(0, 1).tip("Flicker / break-up of the source with animated noise."),
        P::Float("buoyancy", 1).range(-5, 5).tip("Lift per unit temperature towards the image top (-V); 1 = 3 UV/s^2."),
        P::Float("gravity", 0).range(-5, 5).tip("Downward pull per unit density (heavy smoke sinks); 1 = 3 UV/s^2."),
        P::Vec2("wind", 0, 0).range(-2, 2).tip("Constant acceleration in UV/s^2 (+x = right, +y = down)."),
        P::Float("vorticity", 2).range(0, 10).minHard(0).tip("Vorticity confinement: restores small swirls lost to numerical diffusion."),
        P::Float("turbulence", 0).range(0, 10).tip("Strength of an animated noise acceleration that breaks up the plume."),
        P::Float("turbulence_scale", 4).range(0.5, 32).minHard(0.01).tip("Noise cells across the image for the turbulence."),
        P::Float("dissipation", 0.5).range(0, 5).minHard(0).tip("Density fade rate per second (0 = smoke never fades)."),
        P::Float("cooling", 1).range(0, 5).minHard(0).tip("Temperature decay rate per second (shorter flames / less lift)."),
        P::Float("velocity_damping", 0.1).range(0, 5).minHard(0).tip("Velocity decay rate per second (air drag). Raise it (about 1.5) when a tall plume starts to lean and fall over sideways."),
        P::Int("pressure_iterations", 40).hardRange(0, 1000).tip("Pressure solver iterations; more = less compressible, slower."),
        P::Menu("boundary", {"open", "closed", "wrap"}, 0)
            .tip("open: smoke leaves the image; closed: solid walls; wrap: periodic (tileable result)."),
        P::Int("seed", 0).range(0, 1000).tip("Random seed for the source and turbulence noise."),
    };
    smoke::appendQualityParams(d.params, false);
    d.time = TimeBehavior::Dependent;
    d.cook = cookSmoke2D;
    return d;
}
VFX_REGISTER_NODE(makeSmoke2D);

} // namespace
} // namespace vfx

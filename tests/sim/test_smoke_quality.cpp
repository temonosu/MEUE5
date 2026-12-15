// Tests for the smoke / fire quality features (docs/spec/08-nodes-sim-volume.md REQ-SIM-010..020,
// design in docs/spec/21-quality.md).
#include "test_util.h"

#include "core/hash.h"
#include "core/parallel.h"
#include "nodes/sim/fluid.h"

#include <chrono>
#include <cstdlib>
#include <cstring>

using namespace vfxtest;

namespace {

bool sameData(const std::vector<float>& a, const std::vector<float>& b) {
    return a.size() == b.size() && (a.empty() || std::memcmp(a.data(), b.data(), a.size() * sizeof(float)) == 0);
}

// Uniform velocity (vx, vy) on every face of a 2D grid.
void setUniformVelocity(fluid::Grid& g, float vx, float vy) {
    std::fill(g.u[0].begin(), g.u[0].end(), vx);
    std::fill(g.u[1].begin(), g.u[1].end(), vy);
    std::fill(g.u[2].begin(), g.u[2].end(), 0.0f);
}

void randomVelocity(fluid::Grid& g, uint32_t seed) {
    uint32_t k = 0;
    for (int a = 0; a < 3; ++a)
        for (float& v : g.u[a]) v = rand01(k++, seed) * 2 - 1;
    g.enforceBoundaries();
}

// test.slab: a scalar volume that is 1 inside the box |x| < 0.25, y < 0.6, |z| < 0.25 (a collider block).
// test.wind: a vector volume with value (1.5, 0, 0) where y < 1 and 0 elsewhere.
struct RegisterQualityTestNodes {
    RegisterQualityTestNodes() {
        NodeRegistry& r = NodeRegistry::instance();
        {
            NodeTypeDef d;
            d.name = "test.slab";
            d.outputs = {volumeOut()};
            d.cook = [](CookContext& ctx) {
                auto v = std::make_shared<Volume>(32, 32, 32, 1, Vec3(-1, 0, -1), Vec3(1, 2, 1));
                for (int z = 0; z < 32; ++z)
                    for (int y = 0; y < 32; ++y)
                        for (int x = 0; x < 32; ++x) {
                            const Vec3 p = v->cellCenter(x, y, z);
                            v->data[v->index(x, y, z)] = std::abs(p.x) < 0.3f && p.y > 0.8f && p.y < 1.2f && std::abs(p.z) < 0.3f ? 1.0f : 0.0f;
                        }
                ctx.setOutput(v);
            };
            r.add(d);
        }
        {
            NodeTypeDef d;
            d.name = "test.wind";
            d.outputs = {volumeOut()};
            d.cook = [](CookContext& ctx) {
                auto v = std::make_shared<Volume>(8, 8, 8, 3, Vec3(-1, 0, -1), Vec3(1, 2, 1));
                for (int z = 0; z < 8; ++z)
                    for (int y = 0; y < 8; ++y)
                        for (int x = 0; x < 8; ++x) v->setVector(x, y, z, v->cellCenter(x, y, z).y < 1 ? Vec3(1.5f, 0, 0) : Vec3(0));
                ctx.setOutput(v);
            };
            r.add(d);
        }
    }
} gRegisterQualityTestNodes;

double total(const std::vector<float>& f) {
    double s = 0;
    for (float v : f) s += v;
    return s;
}

} // namespace

// ------------------------------------------------------------------------------------------ advection

TEST_CASE("REQ-SIM-010: MacCormack advection keeps a moving peak far better than semi-Lagrangian, without new extrema") {
    const int N = 64;
    auto run = [&](fluid::Advection mode, float& peak, float& lo, float& hi) {
        fluid::Grid g;
        g.init(N, N, 1, Vec3(1.0f / N), fluid::Bound::Wrap, fluid::Bound::Wrap, fluid::Bound::Closed);
        for (int y = 0; y < N; ++y)
            for (int x = 0; x < N; ++x) {
                const float dx = (x + 0.5f) / N - 0.5f, dy = (y + 0.5f) / N - 0.5f;
                g.density[g.cell(x, y, 0)] = std::exp(-(dx * dx + dy * dy) / (2 * 0.04f * 0.04f));
            }
        setUniformVelocity(g, 0.37f, 0.21f); // irrational-ish CFL so samples fall between cells
        for (int s = 0; s < 120; ++s) g.advectScalar(g.density, 1.0f / 30.0f, mode);
        peak = 0;
        lo = 1e9f;
        hi = -1e9f;
        for (float v : g.density) { peak = std::max(peak, v); lo = std::min(lo, v); hi = std::max(hi, v); }
    };
    float pSL, loSL, hiSL, pMC, loMC, hiMC;
    run(fluid::Advection::SemiLagrangian, pSL, loSL, hiSL);
    run(fluid::Advection::MacCormack, pMC, loMC, hiMC);
    MESSAGE("peak after 120 steps: semi-Lagrangian " << pSL << ", MacCormack " << pMC);
    CHECK(pSL < 0.3f);
    CHECK(pMC > 0.6f);
    CHECK(pMC > 2.5f * pSL);
    // Clamping: no value outside the initial range.
    CHECK(loMC >= 0.0f);
    CHECK(hiMC <= 1.0f + 1e-6f);
}

TEST_CASE("REQ-SIM-010: maccormack is a node option, deterministic and frame-jump consistent") {
    auto build = [](TestGraph& t, const char* adv) -> Node& {
        return t.add("sim.smoke2d", {{"width", 48}, {"height", 48}, {"advection", adv}, {"turbulence", 2}});
    };
    TestGraph a, b, c;
    Node& na = build(a, "maccormack");
    for (int f = 0; f <= 12; ++f) a.image(na, f);
    Node& nb = build(b, "maccormack");
    Node& nc = build(c, "semi_lagrangian");
    CHECK(sameData(a.image(na, 12)->data, b.image(nb, 12)->data));
    CHECK_FALSE(sameData(a.image(na, 12)->data, c.image(nc, 12)->data));
    const Image::Stats st = a.image(na, 12)->stats();
    CHECK(st.nonFinite == 0);
    CHECK(st.max.x > 0.1f);
}

// ------------------------------------------------------------------------------------------ pressure

TEST_CASE("REQ-SIM-011: mgpcg reaches the tolerance on every boundary type and leaves the velocity divergence-free") {
    struct Case { int n[3]; fluid::Bound b; bool solids; };
    for (const Case& c : {Case{{32, 32, 1}, fluid::Bound::Open, false}, Case{{32, 32, 1}, fluid::Bound::Closed, false},
                          Case{{32, 32, 1}, fluid::Bound::Wrap, false}, Case{{31, 33, 1}, fluid::Bound::Wrap, false},
                          Case{{33, 20, 1}, fluid::Bound::Closed, true}, Case{{24, 30, 20}, fluid::Bound::Open, false},
                          Case{{24, 30, 20}, fluid::Bound::Closed, false}, Case{{20, 24, 18}, fluid::Bound::Open, true},
                          Case{{17, 15, 13}, fluid::Bound::Wrap, false}}) {
        CAPTURE(c.n[0]);
        CAPTURE(c.n[2]);
        CAPTURE((int)c.b);
        CAPTURE(c.solids);
        fluid::Grid g;
        g.init(c.n[0], c.n[1], c.n[2], Vec3(0.1f, 0.08f, 0.1f), c.b, c.b, c.n[2] == 1 ? fluid::Bound::Closed : c.b);
        if (c.solids) {
            g.solid.assign(g.cellCount(), 0);
            for (int z = 0; z < g.n[2]; ++z)
                for (int y = 0; y < g.n[1]; ++y)
                    for (int x = 0; x < g.n[0]; ++x)
                        if (x > g.n[0] / 3 && x < g.n[0] / 2 && y > 3 && y < g.n[1] - 4) g.solid[g.cell(x, y, z)] = 1;
        }
        randomVelocity(g, 11);
        const double before = g.meanAbsDivergence();
        g.project(200, fluid::PressureSolver::MGPCG, 1e-5f);
        const double after = g.meanAbsDivergence();
        MESSAGE("mgpcg " << g.n[0] << "x" << g.n[1] << "x" << g.n[2] << ": " << g.lastSolve.iterations << " iterations, residual "
                         << g.lastSolve.residual << ", mean |div| " << before << " -> " << after);
        CHECK(g.lastSolve.residual <= 1e-5);
        CHECK(g.lastSolve.iterations < 60);
        CHECK(after < 1e-3 * before);
        // Collider / closed faces carry no velocity.
        if (c.solids)
            for (int z = 0; z < g.n[2]; ++z)
                for (int y = 0; y < g.n[1]; ++y)
                    for (int x = 1; x < g.n[0]; ++x)
                        if (g.solid[g.cell(x, y, z)] != g.solid[g.cell(x - 1, y, z)]) CHECK(g.u[0][g.face(0, x, y, z)] == 0.0f);
    }
}

TEST_CASE("REQ-SIM-011: mgpcg converges far better than SOR with the same budget, and solver timing table") {
    fluid::Grid a, b;
    for (fluid::Grid* g : {&a, &b}) {
        g->init(48, 48, 48, Vec3(0.05f), fluid::Bound::Open, fluid::Bound::Open, fluid::Bound::Open);
        randomVelocity(*g, 3);
    }
    a.project(30, fluid::PressureSolver::SOR);
    b.project(30, fluid::PressureSolver::MGPCG, 1e-6f);
    MESSAGE("48^3: SOR 30 sweeps mean|div| " << a.meanAbsDivergence() << ", MGPCG " << b.lastSolve.iterations << " iterations mean|div| "
                                             << b.meanAbsDivergence());
    CHECK(b.meanAbsDivergence() < 0.05 * a.meanAbsDivergence());

    // Benchmark (VFX_BENCH=1): ms per step of a buoyant plume at 64^3 / 96^3 / 128^3 for SOR (30 sweeps) and MGPCG.
    if (!std::getenv("VFX_BENCH")) return;
    for (int res : {64, 96, 128}) {
        for (int solver = 0; solver < 2; ++solver) {
            fluid::Grid g;
            g.init(res, res, res, Vec3(2.0f / res), fluid::Bound::Open, fluid::Bound::Open, fluid::Bound::Open);
            fluid::StepParams sp;
            sp.buoyancy = 6;
            sp.vorticity = 2;
            sp.iterations = solver ? 100 : 30;
            sp.solver = solver ? fluid::PressureSolver::MGPCG : fluid::PressureSolver::SOR;
            sp.tolerance = 1e-4f;
            sp.advection = solver ? fluid::Advection::MacCormack : fluid::Advection::SemiLagrangian;
            double ms = 0, res2 = 0;
            int iters = 0, steps = 0;
            for (int s = 0; s < 12; ++s) {
                for (int z = 0; z < res; ++z)
                    for (int y = 0; y < res / 8; ++y)
                        for (int x = 0; x < res; ++x) {
                            const float dx = (x + 0.5f) / res - 0.5f, dz = (z + 0.5f) / res - 0.5f;
                            if (dx * dx + dz * dz < 0.02f) { g.density[g.cell(x, y, z)] = 1; g.temperature[g.cell(x, y, z)] = 1; }
                        }
                const auto t0 = std::chrono::steady_clock::now();
                fluid::step(g, sp, nullptr);
                const double t = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
                // A Poisson solve from a cold start (no warm start) measures the solver alone.
                if (s >= 4) { ms += t; ++steps; iters += g.lastSolve.iterations; res2 += g.lastSolve.residual; }
            }
            MESSAGE("BENCH " << res << "^3 " << std::string(solver ? "mgpcg+maccormack" : "sor+semi_lagrangian") << ": " << ms / steps << " ms/step, "
                             << (double)iters / steps << " iterations, residual " << res2 / steps << ", mean|div| " << g.meanAbsDivergence());
        }
    }
}

TEST_CASE("REQ-SIM-011: the iterative solvers stop when cancelled") {
    fluid::Grid g;
    g.init(32, 32, 32, Vec3(0.05f), fluid::Bound::Open, fluid::Bound::Open, fluid::Bound::Open);
    randomVelocity(g, 5);
    g.cancelled = [] { return true; };
    g.project(500, fluid::PressureSolver::MGPCG, 1e-7f);
    CHECK(g.lastSolve.iterations == 0);
    g.project(500, fluid::PressureSolver::SOR);
    CHECK(g.lastSolve.iterations == 0);
    // Node level: a cancelled cook fails with "cancelled".
    TestGraph t;
    Node& s = t.add("sim.smoke3d", {{"resolution", 24}, {"pressure_solver", "mgpcg"}});
    int calls = 0;
    t.eval.cancelCheck = [&] { return ++calls > 3; };
    CHECK(t.cookError(s, 30).find("cancelled") != std::string::npos);
}

// ------------------------------------------------------------------------------------------ expansion

TEST_CASE("REQ-SIM-012: source_expansion imposes the divergence in the source and pushes smoke outwards") {
    fluid::Grid g;
    g.init(40, 40, 40, Vec3(0.05f), fluid::Bound::Open, fluid::Bound::Open, fluid::Bound::Open);
    g.divergence.assign(g.cellCount(), 0.0f);
    const size_t c = g.cell(20, 20, 20);
    g.divergence[c] = 5.0f;
    g.divergence[g.cell(21, 20, 20)] = 5.0f;
    g.project(100, fluid::PressureSolver::MGPCG, 1e-6f);
    CHECK(g.cellDivergence(20, 20, 20) == doctest::Approx(5.0).epsilon(0.01));
    CHECK(std::abs(g.cellDivergence(5, 5, 5)) < 1e-3);
    CHECK(g.divergence.empty()); // consumed by the projection
    // Outward flow at the faces around the source.
    CHECK(g.u[0][g.face(0, 22, 20, 20)] > 0);
    CHECK(g.u[0][g.face(0, 20, 20, 20)] < 0);
    // Node level: the density spreads wider with expansion.
    auto spread = [](double expansion) {
        TestGraph t;
        Node& s = t.add("sim.smoke3d", {{"resolution", 32}, {"source_noise", 0}, {"buoyancy", 0}, {"vorticity", 0}, {"source_expansion", expansion},
                                        {"source_density", "=$F < 3"}, {"pressure_solver", "mgpcg"}, {"size", json::array({2, 2, 2})},
                                        {"center", json::array({0, 0, 0})}, {"source_center", json::array({0, 0, 0})}, {"dissipation", 0}});
        auto d = t.volume(s, 8);
        double w = 0, r2 = 0;
        for (int z = 0; z < d->nz; ++z)
            for (int y = 0; y < d->ny; ++y)
                for (int x = 0; x < d->nx; ++x) {
                    const float v = d->scalar(x, y, z);
                    w += v;
                    r2 += v * length2(d->cellCenter(x, y, z));
                }
        return std::sqrt(r2 / std::max(w, 1e-9));
    };
    const double r0 = spread(0), r1 = spread(4);
    MESSAGE("rms radius: no expansion " << r0 << ", expansion 4 " << r1);
    CHECK(r1 > 1.2 * r0);
}

// ------------------------------------------------------------------------------------------ combustion

TEST_CASE("REQ-SIM-013: combustion conserves fuel and converts it into heat, soot, flame and expansion") {
    fluid::Grid g;
    g.init(16, 16, 16, Vec3(0.1f), fluid::Bound::Closed, fluid::Bound::Closed, fluid::Bound::Closed);
    g.fuel.assign(g.cellCount(), 0.0f);
    for (size_t i = 0; i < g.cellCount(); ++i) {
        g.fuel[i] = rand01((uint32_t)i, 1);
        g.temperature[i] = rand01((uint32_t)i, 2) * 0.6f; // about half the cells are above ignition 0.3
        g.density[i] = 0.1f;
    }
    fluid::Combustion c;
    c.enabled = true;
    c.ignition = 0.3f;
    c.burnRate = 5;
    c.heat = 2;
    c.soot = 0.6f;
    c.expansion = 3;
    const float dt = 1.0f / 30.0f;
    const std::vector<float> fuel0 = g.fuel, temp0 = g.temperature, dens0 = g.density;
    std::vector<float> burnt;
    fluid::burn(g, c, dt, &burnt);
    double sumBurnt = 0;
    int below = 0, burning = 0;
    for (size_t i = 0; i < g.cellCount(); ++i) {
        sumBurnt += burnt[i];
        CHECK(g.fuel[i] + burnt[i] == doctest::Approx(fuel0[i]).epsilon(1e-5));
        CHECK(g.temperature[i] - temp0[i] == doctest::Approx(c.heat * burnt[i]).epsilon(1e-4));
        CHECK(g.density[i] - dens0[i] == doctest::Approx(c.soot * burnt[i]).epsilon(1e-4));
        CHECK(g.divergence[i] == doctest::Approx(c.expansion * burnt[i] / dt).epsilon(1e-4));
        if (temp0[i] < c.ignition) { CHECK(burnt[i] == 0.0f); ++below; }
        else { CHECK(burnt[i] == doctest::Approx(fuel0[i] * (1 - std::exp(-c.burnRate * dt))).epsilon(1e-4)); ++burning; }
        CHECK(g.flame[i] == (burnt[i] > 0 ? fuel0[i] : 0.0f));
    }
    CHECK(below > 100);
    CHECK(burning > 100);
    CHECK(total(fuel0) - total(g.fuel) == doctest::Approx(sumBurnt).epsilon(1e-4));
}

TEST_CASE("REQ-SIM-013: combustion at node level: a hot core, a flame output and soot") {
    auto build = [](TestGraph& t, bool comb) -> Node& {
        return t.add("sim.smoke3d", {{"resolution", 24}, {"combustion", comb}, {"source_density", 0.2}, {"source_temperature", 0.5},
                                     {"source_noise", 0}, {"pressure_solver", "mgpcg"}});
    };
    TestGraph a, b;
    Node& on = build(a, true);
    Node& off = build(b, false);
    auto flameOn = a.volume(on, 10, 3), flameOff = b.volume(off, 10, 3);
    auto tOn = a.volume(on, 10, 1), tOff = b.volume(off, 10, 1);
    auto dOn = a.volume(on, 10, 0), dOff = b.volume(off, 10, 0);
    float fmax = 0, tmaxOn = 0, tmaxOff = 0;
    for (float v : flameOn->data) fmax = std::max(fmax, v);
    for (float v : tOn->data) tmaxOn = std::max(tmaxOn, v);
    for (float v : tOff->data) tmaxOff = std::max(tmaxOff, v);
    CHECK(fmax > 0.3f);
    CHECK(total(flameOff->data) == 0);
    CHECK(tmaxOn > tmaxOff + 0.5f);
    CHECK(total(dOn->data) > 1.5 * total(dOff->data));
    CHECK(flameOn->nx == dOn->nx);
    CHECK(flameOn->components == 1);
}

TEST_CASE("REQ-SIM-014: the radiative cooling law cools hot gas faster and keeps the sign") {
    const float dt = 1.0f / 30.0f;
    for (float t : {0.1f, 0.5f, 1.0f, 2.0f, 4.0f, -1.0f}) {
        CAPTURE(t);
        const float e = fluid::cool(t, 2, dt, fluid::Cooling::Exponential), r = fluid::cool(t, 2, dt, fluid::Cooling::Radiative);
        CHECK(std::abs(r) <= std::abs(t));
        CHECK(r * t >= 0);
        CHECK(std::isfinite(r));
        if (std::abs(t) >= 2) CHECK(std::abs(r) < 0.95f * std::abs(e)); // faster than exponential when hot
        if (std::abs(t) <= 0.5f) CHECK(std::abs(r) > std::abs(e));                          // slower for cool smoke
    }
    CHECK(fluid::cool(1.0f, 2, dt, fluid::Cooling::Radiative) == doctest::Approx(fluid::cool(1.0f, 2, dt, fluid::Cooling::Exponential)).epsilon(0.01));
    CHECK(std::isfinite(fluid::cool(1e6f, 1e3f, dt, fluid::Cooling::Radiative)));
}

// ------------------------------------------------------------------------------------------ shaping

TEST_CASE("REQ-SIM-015: disturbance adds no net force, only where there is smoke, and changes every step") {
    fluid::Grid g;
    g.init(24, 24, 24, Vec3(0.1f), fluid::Bound::Open, fluid::Bound::Open, fluid::Bound::Open);
    for (int z = 0; z < 24; ++z)
        for (int y = 0; y < 24; ++y)
            for (int x = 0; x < 24; ++x) g.density[g.cell(x, y, z)] = x < 12 ? 1.0f : 0.0f;
    std::vector<Vec3> a, b, c;
    fluid::disturbanceField(g, 5, 2, 0.1f, 7, 0, a);
    fluid::disturbanceField(g, 5, 2, 0.1f, 7, 1, b);
    fluid::disturbanceField(g, 5, 2, 0.1f, 7, 0, c);
    double sum[3] = {0, 0, 0}, mag = 0;
    bool outsideZero = true;
    for (int z = 0; z < 24; ++z)
        for (int y = 0; y < 24; ++y)
            for (int x = 0; x < 24; ++x) {
                const Vec3 v = a[g.cell(x, y, z)];
                for (int k = 0; k < 3; ++k) sum[k] += v[k];
                mag += length(v);
                if (x >= 12 && length(v) != 0) outsideZero = false;
            }
    CHECK(mag > 1000);
    for (double s : sum) CHECK(std::abs(s) < 1e-4 * mag);
    CHECK(outsideZero);
    bool differs = false, same = true;
    for (size_t i = 0; i < a.size(); ++i) {
        differs = differs || length(a[i] - b[i]) > 0;
        same = same && length(a[i] - c[i]) == 0;
    }
    CHECK(differs);
    CHECK(same);
    // Blocks: neighbouring cells inside one 2x2x2 block share the random vector (up to the mean removal).
    CHECK(length(a[g.cell(0, 0, 0)] - a[g.cell(1, 1, 1)]) == 0);
    // Applied to a periodic box and projected, the disturbance leaves the total momentum at zero.
    fluid::Grid h;
    h.init(16, 16, 16, Vec3(0.1f), fluid::Bound::Wrap, fluid::Bound::Wrap, fluid::Bound::Wrap);
    std::fill(h.density.begin(), h.density.end(), 1.0f);
    std::vector<Vec3> dist;
    fluid::disturbanceField(h, 20, 2, 0.1f, 3, 0, dist);
    h.addCellAcceleration(dist, 1.0f / 30.0f);
    h.project(50, fluid::PressureSolver::MGPCG, 1e-6f);
    for (int k = 0; k < 3; ++k) {
        double mom = 0, speed = 0;
        for (float v : h.u[k]) { mom += v; speed += std::abs(v); }
        CAPTURE(k);
        CHECK(speed > 1);
        CHECK(std::abs(mom) < 1e-4 * speed);
    }
}

TEST_CASE("REQ-SIM-016: shredding accelerates along the temperature gradient in proportion to v.n") {
    fluid::Grid g;
    g.init(16, 16, 16, Vec3(0.1f), fluid::Bound::Open, fluid::Bound::Open, fluid::Bound::Open);
    for (int z = 0; z < 16; ++z)
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x) g.temperature[g.cell(x, y, z)] = 0.05f * (float)x; // gradient along +x
    setUniformVelocity(g, 1.0f, 2.0f);
    std::fill(g.u[2].begin(), g.u[2].end(), 0.5f);
    std::vector<Vec3> acc(g.cellCount());
    fluid::addShredding(g, 3, acc);
    const Vec3 a = acc[g.cell(8, 8, 8)];
    CHECK(a.x == doctest::Approx(3 * 1.0f * 0.4f).epsilon(1e-3)); // strength * (v.n) * saturate(T), T = 0.4
    CHECK(a.y == doctest::Approx(0).epsilon(1e-6));
    CHECK(a.z == doctest::Approx(0).epsilon(1e-6));
    CHECK(length(acc[g.cell(0, 8, 8)]) == 0); // T = 0: no shredding
}

TEST_CASE("REQ-SIM-017: turbulence octaves / roughness change the force, and a mask restricts it") {
    auto build = [](TestGraph& t, std::initializer_list<std::pair<std::string, json>> extra) -> Node& {
        Node& n = t.add("sim.smoke2d", {{"width", 48}, {"height", 48}, {"turbulence", 3}});
        for (const auto& [k, v] : extra) t.set(n, k, v);
        return n;
    };
    TestGraph a, b, c, d;
    Node& base = build(a, {});
    Node& oct = build(b, {{"turbulence_octaves", 5}, {"turbulence_roughness", 0.8}});
    Node& masked = build(c, {{"turbulence_mask", "temperature"}, {"source_temperature", 0}});
    Node& none = build(d, {{"turbulence", 0}, {"source_temperature", 0}});
    CHECK_FALSE(sameData(a.image(base, 8)->data, b.image(oct, 8)->data));
    // With no temperature anywhere, a temperature mask removes the turbulence entirely.
    CHECK(sameData(c.image(masked, 8)->data, d.image(none, 8)->data));
}

TEST_CASE("REQ-SIM-018: collider volumes are solid (zero normal velocity, no smoke) and boundary_bottom closes the floor") {
    TestGraph t;
    Node& slab = t.add("test.slab");
    Node& s = t.add("sim.smoke3d", {{"resolution", 32}, {"size", json::array({2, 2, 2})}, {"center", json::array({0, 1, 0})},
                                    {"source_center", json::array({0, 0.3, 0})}, {"pressure_solver", "mgpcg"}, {"source_noise", 0}});
    t.link(slab, "volume", s, "collision");
    auto d = t.volume(s, 20, 0), v = t.volume(s, 20, 2);
    auto sv = t.volume(slab, 0);
    double inside = 0, below = 0;
    int solidCells = 0;
    for (int z = 0; z < d->nz; ++z)
        for (int y = 0; y < d->ny; ++y)
            for (int x = 0; x < d->nx; ++x) {
                const Vec3 p = d->cellCenter(x, y, z);
                if (sv->sampleScalar(p) > 0.5f) {
                    ++solidCells;
                    inside += d->scalar(x, y, z);
                    // Cell velocity is the average of its faces, all of which touch the solid: zero.
                    CHECK(length(v->vector(x, y, z)) == 0.0f);
                }
                if (p.y < 0.8f) below += d->scalar(x, y, z);
            }
    CHECK(solidCells > 50);
    CHECK(inside == 0);
    CHECK(below > 1);
    // The plume is deflected: less smoke straight above the slab than without it.
    TestGraph u;
    Node& free = u.add("sim.smoke3d", {{"resolution", 32}, {"size", json::array({2, 2, 2})}, {"center", json::array({0, 1, 0})},
                                       {"source_center", json::array({0, 0.3, 0})}, {"pressure_solver", "mgpcg"}, {"source_noise", 0}});
    auto df = u.volume(free, 20, 0);
    CHECK(d->sampleScalar(Vec3(0, 1.4f, 0)) < 0.5f * df->sampleScalar(Vec3(0, 1.4f, 0)) + 1e-3f);
    // Closed floor (boundary_bottom) vs open: gas pushed down cannot leave through the bottom face.
    auto bottomVy = [](const char* bottom) {
        TestGraph w;
        Node& n = w.add("sim.smoke3d", {{"resolution", 16}, {"boundary_bottom", bottom}, {"source_velocity", json::array({0, -2, 0})},
                                        {"buoyancy", 0}, {"pressure_solver", "mgpcg"}, {"source_center", json::array({0, 0.2, 0})}});
        auto fv = w.volume(n, 6, 2);
        return std::abs(fv->vector(fv->nx / 2, 0, fv->nz / 2).y);
    };
    const float open = bottomVy("open"), closed = bottomVy("closed");
    MESSAGE("bottom cell |vy|: open " << open << ", closed " << closed);
    CHECK(open > 0.5f);
    CHECK(closed < 0.5f * open);
}

TEST_CASE("REQ-SIM-019: a velocity volume drives the flow and source_noise_scale changes the source") {
    TestGraph t;
    Node& wind = t.add("test.wind");
    Node& s = t.add("sim.smoke3d", {{"resolution", 24}, {"size", json::array({2, 2, 2})}, {"center", json::array({0, 1, 0})}, {"buoyancy", 0}, {"source_noise", 0}});
    t.link(wind, "volume", s, "velocity");
    auto v = t.volume(s, 6, 2);
    CHECK(v->sampleVector(Vec3(0, 0.5f, 0)).x > 0.5f);
    CHECK(std::abs(v->sampleVector(Vec3(0, 1.8f, 0)).x) < v->sampleVector(Vec3(0, 0.5f, 0)).x);
    TestGraph a, b;
    Node& na = a.add("sim.smoke2d", {{"width", 48}, {"height", 48}, {"source_noise", 0.8}});
    Node& nb = b.add("sim.smoke2d", {{"width", 48}, {"height", 48}, {"source_noise", 0.8}, {"source_noise_scale", 4}});
    CHECK_FALSE(sameData(a.image(na, 3)->data, b.image(nb, 3)->data));
}

TEST_CASE("REQ-SIM-020: all quality features together are deterministic, thread-count independent and frame-jump consistent") {
    auto build = [](TestGraph& t) -> Node& {
        return t.add("sim.smoke3d", {{"resolution", 20}, {"advection", "maccormack"}, {"pressure_solver", "mgpcg"}, {"combustion", true},
                                     {"cooling_model", "radiative"}, {"disturbance", 1}, {"shredding", 2}, {"source_expansion", 2},
                                     {"turbulence", 2}, {"turbulence_mask", "density"}, {"boundary_bottom", "closed"}});
    };
    TestGraph a, b, c;
    Node& na = build(a);
    for (int f = 0; f <= 8; ++f) a.volume(na, f);
    Node& nb = build(b);
    Node& nc = build(c);
    setParallelThreadLimit(1);
    auto single = c.volume(nc, 8, 0);
    setParallelThreadLimit(0);
    for (int o = 0; o < 4; ++o) CHECK(sameData(a.volume(na, 8, o)->data, b.volume(nb, 8, o)->data));
    CHECK(sameData(a.volume(na, 8, 0)->data, single->data));
    // 2D as well.
    auto build2 = [](TestGraph& t) -> Node& {
        return t.add("sim.smoke2d", {{"width", 40}, {"height", 40}, {"advection", "maccormack"}, {"pressure_solver", "mgpcg"},
                                     {"combustion", true}, {"disturbance", 1}, {"shredding", 2}, {"boundary", "wrap"}});
    };
    TestGraph d, e;
    Node& nd = build2(d);
    for (int f = 0; f <= 6; ++f) d.image(nd, f);
    Node& ne = build2(e);
    setParallelThreadLimit(1);
    for (int o = 0; o < 4; ++o) CHECK(sameData(d.image(nd, 6, o)->data, e.image(ne, 6, o)->data));
    setParallelThreadLimit(0);
}

TEST_CASE("REQ-SIM-020: hard ranges and extreme values stay finite; the resolution limit is 256") {
    TestGraph t;
    Node& s = t.add("sim.smoke3d", {{"resolution", 100000}, {"size", json::array({2, 0.01, 0.01})}});
    auto d = t.volume(s, 1);
    CHECK(d->nx == 256);
    TestGraph u;
    Node& x = u.add("sim.smoke3d", {{"resolution", 16}, {"combustion", true}, {"burn_rate", 1e9}, {"heat_output", 1e9}, {"burn_expansion", 1e9},
                                    {"disturbance", 1e9}, {"shredding", 1e9}, {"source_expansion", 1e9}, {"pressure_solver", "mgpcg"},
                                    {"advection", "maccormack"}, {"pressure_tolerance", 0}, {"cooling_model", "radiative"}});
    for (int o = 0; o < 4; ++o) {
        auto v = u.volume(x, 6, o);
        for (float f : v->data) REQUIRE(std::isfinite(f));
    }
    TestGraph w;
    Node& y = w.add("sim.smoke2d", {{"width", 32}, {"height", 32}, {"combustion", true}, {"burn_rate", -5}, {"flame_lifetime", 0},
                                    {"disturbance_block", 0}, {"turbulence_octaves", 99}, {"source_noise_scale", 0}});
    for (int o = 0; o < 4; ++o) CHECK(w.image(y, 5, o)->stats().nonFinite == 0);
}

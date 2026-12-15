// vol.upres — adds coherent, advected sub-cell detail to a low-resolution smoke / fire simulation.
// Spec: docs/spec/08-nodes-sim-volume.md REQ-VOL-020; design: docs/spec/21-quality.md §4.
//
// Method (after Kim et al. 2008 "Wavelet Turbulence for Fluid Simulation" and Neyret 2003 "Advected
// Textures"): two sets of texture coordinates live on the low-resolution grid and are advected by the
// simulation's velocity every frame; each set is reset to the rest position once per `regen_period` frames,
// half a period apart, and the two are cross-faded (sin^2 weights summing to 1) so no reset is visible.
// A periodic noise tile looked up through these coordinates moves with the smoke instead of swimming
// through it. On the high-resolution grid the density is (1) looked up at a position displaced by the noise
// (sub-cell billows), (2) modulated by the noise, both scaled by the local turbulence energy (|curl v|),
// and (3) corrected by a smooth multiplicative field so local averages (3x3x3 low-res cells) and the total
// match the simulation (the up-res adds detail but does not move mass).
#include "core/hash.h"
#include "core/noise.h"
#include "core/sim.h"
#include "nodes/vol/vol_common.h"

#include <algorithm>

namespace vfx {
namespace {
using namespace volnode;

constexpr int kTile = 48;      // noise tile samples per axis (periodic)
constexpr int kTilePeriod = 12; // perlin lattice cells across the tile (4 samples per lattice cell)

// Periodic noise tile: x = scalar noise, yzw = a decorrelated vector noise (all ~[-1, 1]).
struct NoiseTile {
    std::vector<Vec4> v;
    uint32_t seed = 0xffffffffu;
    void build(uint32_t s) {
        if (seed == s && !v.empty()) return;
        seed = s;
        v.assign((size_t)kTile * kTile * kTile, Vec4(0));
        const float k = (float)kTilePeriod / (float)kTile;
        parallelFor(0, kTile, 1, [&](int64_t z0, int64_t z1) {
            for (int z = (int)z0; z < (int)z1; ++z)
                for (int y = 0; y < kTile; ++y)
                    for (int x = 0; x < kTile; ++x) {
                        const float px = x * k, py = y * k, pz = z * k;
                        const int P = kTilePeriod;
                        v[((size_t)z * kTile + y) * kTile + x] =
                            Vec4(perlin3(px, py, pz, P, P, P, s), perlin3(px + 31.4f, py, pz, P, P, P, s + 1),
                                 perlin3(px, py + 17.7f, pz, P, P, P, s + 2), perlin3(px, py, pz + 53.1f, P, P, P, s + 3)) * 1.4f;
                    }
        });
    }
    // Trilinear periodic lookup; p in lattice units (one lattice cell = kTile / kTilePeriod samples).
    Vec4 at(Vec3 p) const {
        const float s = (float)kTile / (float)kTilePeriod;
        float c[3] = {p.x * s, p.y * s, p.z * s};
        int i0[3], i1[3];
        float t[3];
        for (int a = 0; a < 3; ++a) {
            const float f = std::floor(c[a]);
            t[a] = c[a] - f;
            const long long fi = (long long)clampT(f, -1e9f, 1e9f);
            i0[a] = (int)(((fi % kTile) + kTile) % kTile);
            i1[a] = i0[a] + 1 == kTile ? 0 : i0[a] + 1;
        }
        auto g = [&](int x, int y, int z) { return v[((size_t)z * kTile + y) * kTile + x]; };
        const Vec4 c00 = lerp(g(i0[0], i0[1], i0[2]), g(i1[0], i0[1], i0[2]), t[0]);
        const Vec4 c10 = lerp(g(i0[0], i1[1], i0[2]), g(i1[0], i1[1], i0[2]), t[0]);
        const Vec4 c01 = lerp(g(i0[0], i0[1], i1[2]), g(i1[0], i0[1], i1[2]), t[0]);
        const Vec4 c11 = lerp(g(i0[0], i1[1], i1[2]), g(i1[0], i1[1], i1[2]), t[0]);
        return lerp(lerp(c00, c10, t[1]), lerp(c01, c11, t[1]), t[2]);
    }
};

struct UpresState {
    int n[3] = {0, 0, 0};
    std::vector<Vec3> tc[2]; // texture coordinates (low-res cell units) of the two phases
    int frame0 = 0;
};

void resetPhase(UpresState& s, int k) {
    const size_t nc = (size_t)s.n[0] * s.n[1] * s.n[2];
    s.tc[k].resize(nc);
    for (int z = 0; z < s.n[2]; ++z)
        for (int y = 0; y < s.n[1]; ++y)
            for (int x = 0; x < s.n[0]; ++x)
                s.tc[k][((size_t)z * s.n[1] + y) * s.n[0] + x] = Vec3(x + 0.5f, y + 0.5f, z + 0.5f) + Vec3(97.0f * k, 41.0f * k, 13.0f * k);
}

void initState(UpresState& s, const Volume& d, int frame) {
    s.n[0] = d.nx; s.n[1] = d.ny; s.n[2] = d.nz;
    s.frame0 = frame;
    resetPhase(s, 0);
    resetPhase(s, 1);
}

// Trilinear sample of a cell-centred array at continuous grid coordinates g (cell i centred at i + 0.5).
template <class T> T sampleArr(const std::vector<T>& f, const int n[3], Vec3 g) {
    int i0[3], i1[3];
    float t[3];
    for (int a = 0; a < 3; ++a) {
        const float c = clampT(g[a] - 0.5f, 0.0f, (float)(n[a] - 1));
        i0[a] = (int)c;
        i1[a] = std::min(i0[a] + 1, n[a] - 1);
        t[a] = c - (float)i0[a];
    }
    auto at = [&](int x, int y, int z) { return f[((size_t)z * n[1] + y) * n[0] + x]; };
    const T c00 = lerp(at(i0[0], i0[1], i0[2]), at(i1[0], i0[1], i0[2]), t[0]);
    const T c10 = lerp(at(i0[0], i1[1], i0[2]), at(i1[0], i1[1], i0[2]), t[0]);
    const T c01 = lerp(at(i0[0], i0[1], i1[2]), at(i1[0], i0[1], i1[2]), t[0]);
    const T c11 = lerp(at(i0[0], i1[1], i1[2]), at(i1[0], i1[1], i1[2]), t[0]);
    return lerp(lerp(c00, c10, t[1]), lerp(c01, c11, t[1]), t[2]);
}

// Advances the texture coordinates by one frame (back-trace through the velocity) and resets the phase
// whose period starts at this frame.
void stepState(CookContext& ctx, UpresState& s, int frame) {
    const EvalParams p = ctx.paramsAt(frame);
    VolumePtr d = ctx.volumeAt(0, frame);
    if (!d || d->empty()) return;
    if (d->nx != s.n[0] || d->ny != s.n[1] || d->nz != s.n[2]) { initState(s, *d, frame); return; }
    VolumePtr vel = ctx.volumeAt(1, frame);
    const int period = std::max(2, (int)std::lround(clampT(p.f("regen_period"), 2.0f, 10000.0f)));
    const int age = frame - s.frame0;
    if (vel && !vel->empty() && vel->components == 3) {
        const double fps = ctx.fps() > 0 ? ctx.fps() : 30.0;
        const float dt = (float)(clampT(p.f("velocity_scale"), -100.0f, 100.0f) / fps);
        const Vec3 h = d->cellSize();
        for (int k = 0; k < 2; ++k) {
            std::vector<Vec3> out(s.tc[k].size());
            forEachVoxel(*d, [&](int x, int y, int z) {
                const Vec3 pos = d->cellCenter(x, y, z);
                const Vec3 v = sampleOrZero(*vel, pos);
                const Vec3 g = Vec3(x + 0.5f, y + 0.5f, z + 0.5f) - Vec3(v.x / h.x, v.y / h.y, v.z / h.z) * dt;
                const Vec3 r = sampleArr(s.tc[k], s.n, g);
                out[((size_t)z * s.n[1] + y) * s.n[0] + x] = Vec3(std::isfinite(r.x) ? r.x : 0, std::isfinite(r.y) ? r.y : 0, std::isfinite(r.z) ? r.z : 0);
            });
            s.tc[k].swap(out);
        }
    }
    if (age % period == 0) resetPhase(s, 0);
    if ((age + period / 2) % period == 0) resetPhase(s, 1);
}

void cookUpres(CookContext& ctx) {
    VolumePtr dens = ctx.volume(0);
    requireScalar(ctx, dens, "density input");
    VolumePtr vel = ctx.hasInput(1) ? ctx.volume(1) : nullptr;
    requireVector(ctx, vel, "velocity input");
    VolumePtr extra[2] = {ctx.hasInput(2) ? ctx.volume(2) : nullptr, ctx.hasInput(3) ? ctx.volume(3) : nullptr};
    for (int k = 0; k < 2; ++k) requireScalar(ctx, extra[k], k == 0 ? "temperature input" : "flame input");
    if (dens->empty()) {
        for (int o = 0; o < 3; ++o) ctx.setOutput(o, dens);
        return;
    }
    const int scale = clampT(ctx.i("scale"), 1, 8);
    int nh[3];
    const int nl[3] = {dens->nx, dens->ny, dens->nz};
    bool clamped = false;
    for (int a = 0; a < 3; ++a) {
        nh[a] = nl[a] * scale;
        if (nh[a] > kMaxRes) { nh[a] = kMaxRes; clamped = true; }
    }
    if (clamped) ctx.warn("the up-res grid was limited to 256 cells per axis; lower scale for an exact multiple of the input grid");
    const float detail = clampT(ctx.f("detail"), 0.0f, 10.0f);
    const float tempDetail = clampT(ctx.f("temperature_detail"), 0.0f, 1.0f);
    const float freq = clampT(ctx.f("detail_frequency"), 0.01f, 16.0f);
    const int octaves = clampT(ctx.i("octaves"), 1, 6);
    const float rough = clampT(ctx.f("roughness"), 0.0f, 1.0f);
    const float warp = clampT(ctx.f("warp"), 0.0f, 8.0f);
    const float energyMask = clampT(ctx.f("energy_mask"), 0.0f, 1.0f);
    const bool preserve = ctx.b("preserve_average");
    const uint32_t seed = (uint32_t)ctx.i("seed");
    const int startFrame = (int)std::lround(clampT(ctx.f("start_frame"), -1e6f, 1e6f));
    const int period = std::max(2, (int)std::lround(clampT(ctx.f("regen_period"), 2.0f, 10000.0f)));

    // Advected texture coordinates (state), or the rest position without a velocity input.
    UpresState rest;
    const UpresState* st = &rest;
    int age = 0;
    if (vel && !vel->empty()) {
        const UpresState& s = simulate<UpresState>(
            ctx, startFrame,
            [&](UpresState& u) {
                VolumePtr d0 = ctx.volumeAt(0, startFrame);
                initState(u, d0 && !d0->empty() ? *d0 : *dens, startFrame);
            },
            [&](UpresState& u, int frame) { stepState(ctx, u, frame); });
        if (s.n[0] == nl[0] && s.n[1] == nl[1] && s.n[2] == nl[2]) {
            st = &s;
            age = std::max(0, (int)std::floor(ctx.frame() + 1e-6) - s.frame0);
        }
    }
    if (st == &rest) initState(rest, *dens, 0);
    // Cross-fade weights: sin^2 / cos^2 of the phase (phase 0 resets at age % period == 0, phase 1 half a period later).
    const float ph = (float)(age % period) / (float)period;
    float w[2] = {std::sin(kPi * ph) * std::sin(kPi * ph), std::cos(kPi * ph) * std::cos(kPi * ph)};
    if (st == &rest) { w[0] = 1; w[1] = 0; }
    const float wn = 1.0f / std::sqrt(std::max(1e-6f, w[0] * w[0] + w[1] * w[1]));

    NoiseTile tile; // deterministic periodic noise tile (~110k samples)
    tile.build(hashU32(seed) ^ 0x5bd1e995u);

    // Low-res turbulence energy: |curl v| normalised by its mean where there is smoke.
    std::vector<float> energy;
    if (vel && !vel->empty() && energyMask > 0) {
        energy.assign(dens->voxelCount(), 0.0f);
        double sum = 0, cnt = 0;
        for (int z = 0; z < dens->nz; ++z)
            for (int y = 0; y < dens->ny; ++y)
                for (int x = 0; x < dens->nx; ++x) {
                    const Vec3 p = dens->cellCenter(x, y, z), h = dens->cellSize();
                    auto vs = [&](Vec3 o) { return sampleOrZero(*vel, p + o); };
                    const Vec3 dx = (vs(Vec3(h.x, 0, 0)) - vs(Vec3(-h.x, 0, 0))) / (2 * h.x);
                    const Vec3 dy = (vs(Vec3(0, h.y, 0)) - vs(Vec3(0, -h.y, 0))) / (2 * h.y);
                    const Vec3 dz = (vs(Vec3(0, 0, h.z)) - vs(Vec3(0, 0, -h.z))) / (2 * h.z);
                    const float e = length(Vec3(dy.z - dz.y, dz.x - dx.z, dx.y - dy.x));
                    energy[dens->index(x, y, z)] = std::isfinite(e) ? e : 0.0f;
                    if (dens->scalar(x, y, z) > 0.01f) { sum += energy[dens->index(x, y, z)]; cnt += 1; }
                }
        const float mean = cnt > 0 ? (float)(sum / cnt) : 0.0f;
        for (float& e : energy) e = mean > 0 ? saturate(e / (1.5f * mean)) : 1.0f;
    }

    // ---- high-resolution fields
    const Vec3 hl = dens->cellSize();
    auto makeHi = [&](const VolumePtr& src) {
        auto v = std::make_shared<Volume>(nh[0], nh[1], nh[2], 1, dens->bmin, dens->bmax);
        v->name = src ? src->name : std::string("density");
        return v;
    };
    auto outD = makeHi(dens);
    std::shared_ptr<Volume> outX[2];
    for (int k = 0; k < 2; ++k) {
        outX[k] = makeHi(extra[k]);
        if (!extra[k]) outX[k]->name = k == 0 ? "temperature" : "flame";
    }
    // Low-res copies of the scalars on the density grid (the extra inputs may use other grids).
    std::vector<float> lowD = dens->data, lowX[2];
    for (int k = 0; k < 2; ++k) {
        if (!extra[k] || extra[k]->empty()) continue;
        lowX[k].resize(dens->voxelCount());
        for (int z = 0; z < dens->nz; ++z)
            for (int y = 0; y < dens->ny; ++y)
                for (int x = 0; x < dens->nx; ++x) lowX[k][dens->index(x, y, z)] = sampleOrZero(*extra[k], dens->cellCenter(x, y, z)).x;
    }
    std::vector<float> modulation((size_t)nh[0] * nh[1] * nh[2]);
    forEachVoxel(*outD, [&](int X, int Y, int Z) {
        if ((Y & 15) == 0 && X == 0 && ctx.cancelled()) return;
        const Vec3 p = outD->cellCenter(X, Y, Z);
        const Vec3 g((p.x - dens->bmin.x) / hl.x, (p.y - dens->bmin.y) / hl.y, (p.z - dens->bmin.z) / hl.z);
        float m = 1.0f;
        if (!energy.empty()) m = lerp(1.0f, sampleArr(energy, nl, g), energyMask);
        float n = 0;
        Vec3 disp(0);
        for (int k = 0; k < 2; ++k) {
            if (w[k] <= 0) continue;
            const Vec3 tc = sampleArr(st->tc[k], nl, g) * freq;
            float amp = 1, ns = 0, norm = 0;
            Vec3 ds(0);
            for (int o = 0; o < octaves; ++o) {
                const float f = (float)(1 << o);
                const Vec4 t = tile.at(tc * f + Vec3(13.7f * o, 7.1f * o, 3.3f * o));
                ns += t.x * amp;
                if (o < 2) ds += Vec3(t.y, t.z, t.w) * (amp / f);
                norm += amp;
                amp *= rough;
            }
            n += w[k] * ns / std::max(norm, 1e-6f);
            disp += ds * w[k];
        }
        n *= wn;
        disp = disp * wn;
        const Vec3 gw = g + disp * (warp * m);
        const size_t i = outD->index(X, Y, Z);
        const float mod = std::max(0.0f, 1.0f + detail * m * clampT(2.0f * n, -1.0f, 1.0f));
        modulation[i] = mod;
        outD->data[i] = sampleArr(lowD, nl, gw) * mod;
        for (int k = 0; k < 2; ++k)
            if (!lowX[k].empty()) outX[k]->data[i] = sampleArr(lowX[k], nl, gw) * (1.0f + tempDetail * (mod - 1.0f));
    });
    if (ctx.cancelled()) ctx.fail("cancelled");

    // ---- keep the low-res averages locally: the average over each 3x3x3 neighbourhood of low-res cells is
    // matched by a smooth (trilinearly interpolated) factor limited to 1/3 .. 3 (4 passes), then the total is matched
    // exactly. Matching single cells exactly amplifies thin edge cells the warp has emptied (blocky streaks).
    auto correct = [&](Volume& hi, const std::vector<float>& low) {
        if (!preserve || low.empty()) return;
        const size_t nlc = (size_t)nl[0] * nl[1] * nl[2];
        auto box = [&](const std::vector<double>& f) {
            std::vector<double> o(nlc, 0.0);
            for (int z = 0; z < nl[2]; ++z)
                for (int y = 0; y < nl[1]; ++y)
                    for (int x = 0; x < nl[0]; ++x) {
                        double s = 0;
                        for (int dz = -1; dz <= 1; ++dz)
                            for (int dy = -1; dy <= 1; ++dy)
                                for (int dx = -1; dx <= 1; ++dx) {
                                    const int xx = clampT(x + dx, 0, nl[0] - 1), yy = clampT(y + dy, 0, nl[1] - 1), zz = clampT(z + dz, 0, nl[2] - 1);
                                    s += f[((size_t)zz * nl[1] + yy) * nl[0] + xx];
                                }
                        o[((size_t)z * nl[1] + y) * nl[0] + x] = s / 27.0;
                    }
            return o;
        };
        std::vector<double> lowD64(low.begin(), low.end());
        const std::vector<double> lowB = box(lowD64);
        double lowTotal = 0;
        for (float v : low) lowTotal += v;
        for (int pass = 0; pass < 4; ++pass) {
            std::vector<double> sum(nlc, 0.0);
            const double perCell = (double)nh[0] * nh[1] * nh[2] / (double)nlc;
            for (int Z = 0; Z < nh[2]; ++Z)
                for (int Y = 0; Y < nh[1]; ++Y)
                    for (int X = 0; X < nh[0]; ++X) {
                        const int x = X * nl[0] / nh[0], y = Y * nl[1] / nh[1], z = Z * nl[2] / nh[2];
                        sum[((size_t)z * nl[1] + y) * nl[0] + x] += hi.data[hi.index(X, Y, Z)] / perCell;
                    }
            const std::vector<double> hiB = box(sum);
            std::vector<float> factor(nlc, 1.0f);
            for (size_t c = 0; c < nlc; ++c)
                if (hiB[c] > 1e-9) factor[c] = (float)clampT(lowB[c] / hiB[c], 1.0 / 3.0, 3.0);
            forEachVoxel(hi, [&](int X, int Y, int Z) {
                const Vec3 p = hi.cellCenter(X, Y, Z);
                const Vec3 g((p.x - dens->bmin.x) / hl.x, (p.y - dens->bmin.y) / hl.y, (p.z - dens->bmin.z) / hl.z);
                float& v = hi.data[hi.index(X, Y, Z)];
                v *= sampleArr(factor, nl, g);
                if (!std::isfinite(v) || v < 0) v = 0;
            });
        }
        double hiTotal = 0;
        for (float v : hi.data) hiTotal += v;
        hiTotal *= (double)nlc / ((double)nh[0] * nh[1] * nh[2]);
        if (hiTotal > 1e-12 && lowTotal > 0) {
            const float k = (float)(lowTotal / hiTotal);
            for (float& v : hi.data) v *= k;
        }
    };
    correct(*outD, lowD);
    for (int k = 0; k < 2; ++k) correct(*outX[k], lowX[k]);
    ctx.setOutput(0, outD);
    ctx.setOutput(1, outX[0]);
    ctx.setOutput(2, outX[1]);
}

NodeTypeDef makeUpres() {
    NodeTypeDef d;
    d.name = "vol.upres";
    d.label = "Up-Res Volume";
    d.category = "Volume/Operate";
    d.description =
        "Adds sub-cell turbulent detail to a low-resolution smoke / fire simulation so a 64^3 sim renders like a much "
        "larger one: noise advected with the sim's velocity (coherent over time, no swimming) displaces and modulates "
        "density / temperature / flame on a grid `scale` times finer, strongest where the flow is turbulent, while each "
        "low-res cell keeps its average. Connect sim.smoke3d density, velocity (and temperature, flame).";
    d.inputs = {volumeIn("density"), volumeIn("velocity", true), volumeIn("temperature", true), volumeIn("flame", true)};
    d.inputs[0].help = "Low-resolution density (scalar).";
    d.inputs[1].help = "Simulation velocity (vector, m/s): advects the detail with the smoke. Without it the detail is static in space.";
    d.inputs[2].help = "Optional temperature (scalar): up-res'd with the same displacement and modulation.";
    d.inputs[3].help = "Optional flame (scalar): up-res'd with the same displacement and modulation.";
    d.outputs = {volumeOut("density"), volumeOut("temperature"), volumeOut("flame")};
    d.params = {
        P::Int("scale", 3).hardRange(1, 8).tip("Resolution multiplier per axis (the result is limited to 256 cells per axis)."),
        P::Float("detail", 0.8).range(0, 2).hardRange(0, 10).tip("Strength of the noise modulation of the density (0 = displacement only)."),
        P::Float("temperature_detail", 0.3).hardRange(0, 1).tip("Share of the density modulation applied to temperature and flame (low values keep fire smooth instead of speckled; they are always displaced)."),
        P::Float("detail_frequency", 0.5).range(0.1, 4).hardRange(0.01, 16).tip("Noise frequency of the first octave in cycles per low-res cell."),
        P::Int("octaves", 3).hardRange(1, 6).tip("Noise octaves (each twice the frequency of the previous one)."),
        P::Float("roughness", 0.55).hardRange(0, 1).tip("Amplitude ratio between octaves."),
        P::Float("warp", 0.6).range(0, 2).hardRange(0, 8).tip("Displacement of the density lookup in low-res cells (sub-cell billows)."),
        P::Float("energy_mask", 1).hardRange(0, 1).tip("How much the detail follows the turbulence (|curl v|) of the sim: 0 = everywhere, 1 = only where the flow swirls."),
        P::Float("regen_period", 16).range(4, 64).hardRange(2, 10000).tip("Frames after which each set of advected noise coordinates is reset (two sets cross-fade half a period apart). Shorter = less stretching, more evolving detail."),
        P::Float("velocity_scale", 1).range(0, 4).hardRange(-100, 100).tip("Multiplier of the velocity used to advect the detail (match the sim's time_scale)."),
        P::Bool("preserve_average", true).tip("Rescale smoothly so the local average (3x3x3 low-res cells) and the total match the input (detail without moving mass)."),
        P::Float("start_frame", 0).range(0, 100).tip("Frame from which the noise coordinates are advected (use the sim's start_frame)."),
        P::Int("seed", 0).range(0, 1000).tip("Random seed of the detail noise."),
    };
    d.time = TimeBehavior::Dependent;
    d.cook = cookUpres;
    return d;
}
VFX_REGISTER_NODE(makeUpres);

} // namespace
} // namespace vfx

// vol.puffs — clusters of billowy SDF "puffs" for toon / anime smoke, explosions and fire: blobs that grow,
// billow, rise, erode with hard edges and (optionally) carry heat. burst = one-shot, stream = an exactly
// looping stream of rising puffs. Spec: docs/spec/25-toon.md §5 (REQ-TOON-030..033)
#include "core/hash.h"
#include "core/noise.h"
#include "nodes/vol/vol_common.h"

#include <atomic>
#include <cmath>

namespace vfx {
namespace {
using namespace volnode;

struct Blob {
    Vec3 c;            // centre at this frame
    float r = 0;       // radius at this frame
    float t = 0;       // life phase 0..1
    float e = 0;       // erosion 0..1
    float heat = 0;    // heat factor heat * (1 - t)^decay
    Vec3 nOff, eOff;   // noise offsets
    bool alive = true;
};

inline float easeOut(float x) {
    const float u = 1.0f - x;
    return 1.0f - u * u * u;
}

inline float smin(float a, float b, float k) {
    if (!(k > 0)) return std::min(a, b);
    const float h = std::max(k - std::abs(a - b), 0.0f) / k;
    return std::min(a, b) - h * h * k * 0.25f;
}

void cookPuffs(CookContext& ctx) {
    auto vol = newGrid(ctx.i("resolution"), ctx.v3("size"), ctx.v3("center"), 1);
    vol->name = "density";
    auto heatVol = std::make_shared<Volume>(vol->nx, vol->ny, vol->nz, 1, vol->bmin, vol->bmax);
    heatVol->name = "temperature";

    auto fin = [](float v, float fb) { return std::isfinite(v) ? v : fb; };
    const bool stream = ctx.menuIs("mode", "stream");
    const uint32_t seed = (uint32_t)ctx.i("seed");
    const double frame = std::isfinite(ctx.params().d("frame")) ? ctx.params().d("frame") : 0.0;
    const double start = std::isfinite(ctx.params().d("start_frame")) ? ctx.params().d("start_frame") : 0.0;
    const double duration = std::max(1.0, std::isfinite(ctx.params().d("duration")) ? ctx.params().d("duration") : 24.0);
    const Vec3 origin = ctx.v3("origin"), spread = ctx.v3("spread");
    const float radius = std::max(0.0f, fin(ctx.f("radius"), 0.3f));
    const float radiusRandom = clampT(fin(ctx.f("radius_random"), 0.0f), 0.0f, 1.0f);
    const float stagger = clampT(fin(ctx.f("stagger"), 0.0f), 0.0f, 0.9f);
    const float startScale = std::max(0.0f, fin(ctx.f("start_scale"), 0.2f));
    const float growTime = clampT(fin(ctx.f("grow_time"), 0.3f), 0.01f, 1.0f);
    const float endScale = std::max(0.0f, fin(ctx.f("end_scale"), 1.0f));
    const float expand = fin(ctx.f("expand"), 0.0f), rise = fin(ctx.f("rise"), 0.0f);
    const float blend = std::max(0.0f, fin(ctx.f("blend"), 0.0f));
    const float billow = clampT(fin(ctx.f("billow"), 0.0f), 0.0f, 2.0f);
    const float billowFreq = clampT(fin(ctx.f("billow_frequency"), 2.5f), 0.0f, 1000.0f);
    const int billowOct = clampT(ctx.i("billow_octaves"), 1, 6);
    const float erodeStart = clampT(fin(ctx.f("erode_start"), 1.0f), 0.0f, 1.0f);
    const float erodeFreq = clampT(fin(ctx.f("erode_frequency"), 2.0f), 0.0f, 1000.0f);
    const float edge = std::max(0.0f, fin(ctx.f("edge_softness"), 0.0f));
    const float density = fin(ctx.f("density"), 1.0f);
    const float heat = std::max(0.0f, fin(ctx.f("heat"), 0.0f));
    const float heatDepth = std::max(1e-4f, fin(ctx.f("heat_depth"), 0.25f));
    const float heatDecay = std::max(0.0f, fin(ctx.f("heat_decay"), 1.5f));

    // Blob sources: the points input (P, pscale) or `count` random positions around `origin`.
    GeometryPtr pts = ctx.hasInput(0) ? ctx.geo(0) : nullptr;
    const Attribute* pscale = pts ? pts->points.find("pscale") : nullptr;
    if (pscale && pscale->type != AttribType::Float) pscale = nullptr;
    const int n = pts ? (int)std::min<size_t>(pts->pointCount(), 256) : clampT(ctx.i("count"), 1, 256);
    if (pts && pts->pointCount() == 0) ctx.warn("the points input has no points: the volume is empty");
    if (pts && pts->pointCount() > 256) ctx.warn("more than 256 points: only the first 256 make puffs");

    const double tau = stream ? (frame - start - duration * std::floor((frame - start) / duration)) / duration
                              : std::min(1.0, std::max(0.0, (frame - start) / duration));
    std::vector<Blob> blobs((size_t)n);
    for (int i = 0; i < n; ++i) {
        auto hk = [&](int k) { return hashToFloat(hash3(i, k, 0, seed)); };
        const float h0 = hk(0), h1 = hk(1), h2 = hk(2), h3 = hk(3), h4 = hk(4), h5 = hk(5), h6 = hk(6), h7 = hk(7);
        const float th = 6.2831853f * h0, cphi = 2.0f * h1 - 1.0f, sphi = std::sqrt(std::max(0.0f, 1.0f - cphi * cphi));
        const Vec3 u = Vec3(sphi * std::cos(th), cphi, sphi * std::sin(th)) * std::cbrt(h2);
        const Vec3 dir = length(u) > 1e-6f ? normalize(u) : Vec3(0, 1, 0);
        const Vec3 base = pts ? pts->P((size_t)i) : origin + Vec3(spread.x * u.x, spread.y * u.y, spread.z * u.z);
        const float R = (pscale ? std::max(0.0f, pscale->getFloat((size_t)i)) : radius) * (1.0f + radiusRandom * (2.0f * h3 - 1.0f));
        float t;
        if (stream) {
            const double ph = tau + (double)i / (double)n;
            t = (float)(ph - std::floor(ph));
        } else {
            const float st = stagger * h4;
            t = saturate(((float)tau - st) / (1.0f - st));
        }
        Blob& b = blobs[(size_t)i];
        b.t = t;
        const float g = growTime;
        float s = lerp(startScale, 1.0f, easeOut(saturate(t / g)));
        if (g < 1.0f) s *= lerp(1.0f, endScale, saturate((t - g) / (1.0f - g)));
        b.r = R * s;
        b.c = base + dir * (expand * easeOut(t)) + Vec3(0, rise * t, 0);
        b.e = erodeStart < 1.0f ? saturate((t - erodeStart) / (1.0f - erodeStart)) : 0.0f;
        b.heat = heat * std::pow(1.0f - t, heatDecay);
        b.nOff = Vec3(h5, h6, h7) * 100.0f;
        b.eOff = Vec3(h7, h5, h6) * 100.0f;
        b.alive = b.e < 1.0f && b.r > 0 && std::isfinite(b.c.x + b.c.y + b.c.z);
    }

    NoiseParams nb;
    nb.basis = NoiseBasis::Perlin;
    nb.fractal = FractalMode::Billow;
    nb.octaves = billowOct;
    nb.seed = seed;
    NoiseParams ne;
    ne.basis = NoiseBasis::Perlin;
    ne.fractal = FractalMode::FBM;
    ne.octaves = 3;
    ne.seed = seed + 1;
    const float cullPad = edge + 2.0f * blend; // a blob farther than this from p cannot change the density there

    const bool erosion = erodeStart < 1.0f;
    const bool anyHeat = heat > 0;
    forEachVoxel(*vol, [&](int x, int y, int z) {
        if (ctx.cancelled()) return;
        const Vec3 p = vol->cellCenter(x, y, z);
        float D = 1e9f, dMin = 1e9f;
        bool eroding = false;
        // In-range puffs: distance, erosion term and heat factor.
        float di[256], et[256], hf[256];
        int m = 0;
        for (const Blob& b : blobs) {
            if (!b.alive) continue;
            const float dc = length(p - b.c);
            if (dc - b.r * (1.0f + billow) > cullPad) continue;
            const Vec3 q = (p - b.c) / std::max(b.r, 1e-4f);
            float d = dc - b.r;
            if (billow > 0) {
                const float B = saturate(2.5f * fractalNoise3(nb, q * billowFreq + b.nOff));
                d = dc - b.r * (1.0f + billow * (2.0f * B - 1.0f));
            }
            D = smin(D, d, blend);
            float e = 0.0f;
            if (erosion) {
                // E: erosion noise spread over [0, 1]; a puff that has not started eroding protects (term <= -r).
                const float E = saturate((fractalNoise3(ne, q * erodeFreq + b.eOff) - 0.5f) * 4.0f + 0.5f);
                e = (b.e - E) * b.r - b.r * (1.0f - saturate(b.e * 10.0f));
                eroding = eroding || b.e > 0;
            }
            di[m] = d;
            et[m] = e;
            hf[m] = b.heat;
            dMin = std::min(dMin, d);
            ++m;
        }
        // Erosion acts on the union (holes in one puff are not filled by its neighbours) and the heat follows the
        // union's depth: both blend the per-puff values, weighted toward the puff whose surface is nearest.
        float H = 0.0f;
        if (m > 0 && (eroding || anyHeat)) {
            const float kw = std::max(blend, 0.03f);
            float wSum = 0, eSum = 0, hSum = 0;
            for (int k = 0; k < m; ++k) {
                const float w = std::exp(-(di[k] - dMin) / kw);
                wSum += w;
                eSum += w * et[k];
                hSum += w * hf[k];
            }
            if (eroding) D = std::max(D, eSum / wSum);
            if (anyHeat) H = (hSum / wSum) * saturate(-D / heatDepth);
        }
        const float dv = edge > 0 ? density * (1.0f - smoothstep(-0.5f * edge, 0.5f * edge, D)) : (D < 0 ? density : 0.0f);
        vol->data[vol->index(x, y, z)] = dv;
        heatVol->data[heatVol->index(x, y, z)] = dv > 0 ? H : 0.0f;
    });
    if (ctx.cancelled()) ctx.fail("cancelled");

    // Clipping check: density on the faces of the box means the puffs do not fit.
    const float clipLevel = 0.01f * std::abs(density);
    bool clipped = false;
    for (int z = 0; z < vol->nz && !clipped; ++z)
        for (int y = 0; y < vol->ny && !clipped; ++y)
            for (int x = 0; x < vol->nx; ++x) {
                const bool face = x == 0 || y == 0 || z == 0 || x == vol->nx - 1 || y == vol->ny - 1 || z == vol->nz - 1;
                if (!face) {
                    x = vol->nx - 2; // jump to the last column of this row
                    continue;
                }
                if (std::abs(vol->scalar(x, y, z)) > clipLevel) {
                    clipped = true;
                    break;
                }
            }
    if (clipped) ctx.warn("puffs reach the faces of the volume box and are clipped: enlarge size (or move center)");
    ctx.setOutput(0, vol);
    ctx.setOutput(1, heatVol);
}

NodeTypeDef makePuffs() {
    NodeTypeDef d;
    d.name = "vol.puffs";
    d.label = "Toon Puffs";
    d.category = "Volume/Generate";
    d.description =
        "Clusters of round, billowy puffs as a density volume (plus a heat volume) for toon / anime-style smoke, explosions and "
        "fire: each puff grows, drifts outward and up, and erodes away with hard edges. burst = one-shot puff or explosion over "
        "duration; stream = an exactly looping stream of rising puffs (fire, chimney smoke). Render with img.rendervolume "
        "shading=toon (heat -> temperature input).";
    d.inputs = {geoIn("points", true)};
    d.inputs[0].help = "Optional: one puff per point at P with radius pscale (else count random puffs around origin).";
    d.outputs = {volumeOut("density"), volumeOut("heat")};
    d.params = {
        P::Int("resolution", 64).hardRange(1, kMaxRes).tip("Number of cells along the longest axis of size (max 256)."),
        P::Vec3("size", 2.4, 2.4, 2.4).range(0.01, 20).tip("Size of the volume box in metres (x, y, z). Make it large enough for the grown puffs."),
        P::Vec3("center", 0, 1.1, 0).range(-10, 10).tip("Centre of the volume box in world space (metres, Y-up)."),
        P::Menu("mode", {"burst", "stream"}, 0)
            .tip("burst: every puff lives once over duration frames from start_frame (puff, explosion). stream: puffs are born, rise "
                 "and vanish continuously with evenly spread phases; the output repeats exactly every duration frames (loops)."),
        P::Int("count", 10).hardRange(1, 256).tip("Number of puffs (ignored when points are connected)."),
        P::Int("seed", 0).hardRange(0, 1000000).tip("Random seed: positions, sizes, timing and noise of the puffs."),
        P::Float("frame", 0).range(0, 240).expr("$F").tip("Frame to build (default $F)."),
        P::Float("start_frame", 0).range(0, 240).expr("$FSTART").tip("Frame at which the burst starts (stream: the loop's phase origin)."),
        P::Float("duration", 24).range(1, 240).minHard(1).tip("Frames of one puff life (burst: the whole effect; stream: the loop length)."),
        P::Vec3("origin", 0, 0.7, 0).range(-10, 10).tip("Centre of the puff cluster at birth (metres)."),
        P::Vec3("spread", 0.35, 0.2, 0.35).range(0, 5).tip("Half-size of the ellipsoid the puffs start in (metres)."),
        P::Float("radius", 0.28).range(0.01, 2).minHard(0).tip("Full-grown puff radius in metres."),
        P::Float("radius_random", 0.35).hardRange(0, 1).tip("Random radius variation (0 = all equal, 1 = 0-2x)."),
        P::Float("stagger", 0.2).hardRange(0, 0.9).tip("burst: random start delay as a fraction of the duration (puffs pop in one after another)."),
        P::Float("start_scale", 0.2).range(0, 2).minHard(0).tip("Radius at birth as a fraction of radius."),
        P::Float("grow_time", 0.3).hardRange(0.01, 1).tip("Fraction of the life spent growing (ease-out) to full size."),
        P::Float("end_scale", 1.1).range(0, 3).minHard(0).tip("Radius at the end of the life as a fraction of radius (< 1 shrinks, e.g. fire tongues)."),
        P::Float("expand", 0.3).range(-2, 4).tip("Distance (metres) each puff drifts away from the cluster centre over its life (ease-out)."),
        P::Float("rise", 0.35).range(-2, 4).tip("Distance (metres) each puff rises over its life."),
        P::Float("blend", 0.12).range(0, 1).minHard(0).tip("Smooth-union distance (metres) that merges touching puffs (0 = separate spheres)."),
        P::Float("billow", 0.2).hardRange(0, 2).tip("Cauliflower bumps on the surface as a fraction of the radius (0 = smooth spheres)."),
        P::Float("billow_frequency", 2.5).range(0.1, 10).hardRange(0, 1000).tip("Bump frequency per puff radius (higher = more, smaller bumps)."),
        P::Int("billow_octaves", 2).hardRange(1, 6).tip("Noise octaves of the bumps."),
        P::Float("erode_start", 0.55).hardRange(0, 1).tip("Fraction of the life after which a puff breaks up and dissolves with hard, noisy edges (1 = never)."),
        P::Float("erode_frequency", 2).range(0.1, 10).hardRange(0, 1000).tip("Size of the erosion holes per puff radius (higher = smaller holes)."),
        P::Float("edge_softness", 0.05).range(0, 0.5).minHard(0)
            .tip("Width (metres) of the density fall-off at the surface. About 1.5 voxels gives a smooth silhouette after "
                 "trilinear sampling; 0 gives a binary density."),
        P::Float("density", 1).range(0, 10).tip("Density inside the puffs."),
        P::Float("heat", 0).range(0, 4).minHard(0).tip("Heat at the birth of a puff, written to the heat output (0 = none). Connect heat to img.rendervolume temperature."),
        P::Float("heat_depth", 0.25).range(0.01, 2).minHard(0.0001).tip("Depth (metres) below a puff's surface at which the heat reaches its full value (hot cores, cooler rims)."),
        P::Float("heat_decay", 1.5).range(0, 8).minHard(0).tip("How fast a puff cools over its life: heat x (1 - life)^heat_decay."),
    };
    d.cook = cookPuffs;
    return d;
}
VFX_REGISTER_NODE(makePuffs);

} // namespace
} // namespace vfx

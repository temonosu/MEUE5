// img.cracks — crack network generator for decals (impact cracks, ground fissures).
// Spec: docs/spec/24-decals.md §3.1 (REQ-DECAL-001, REQ-DECAL-004)
#include "nodes/imgfx/decal_gen_common.h"
#include "nodes/imgfx/imgfx_common.h"

#include <queue>

namespace vfx {
namespace {

using namespace decalgen;

constexpr int kMaxLevels = 5; // level 0 + up to 4 branch levels

struct CrackSettings {
    bool radial = true, tileable = true;
    int W = 1, H = 1;
    float S = 1;   // shorter side in pixels
    Vec2 centerPx; // centre in pixels
    float radius = 0.45f;
    int cellsX = 10, cellsY = 10; // network: lattice cells across / down; radial: cells around (cellsX)
    float rings = 3;
    float widthPx = 6, taper = 0.6f, widthVar = 0.5f;
    int branches = 2;
    float branchDensity = 0.5f, jitter = 0.85f, rough = 0.25f, roughScale = 4;
    float depth = 1, soft = 0.5f, glowWidth = 0.45f, growthNoise = 0.05f;
    uint32_t seed = 0;
};

// Lattice (crack domain) coordinate of a pixel-space point at level 0. Radial: x = angle in "cells
// around", y = log radius in "rings"; network: uv times the cell counts.
Vec2 domainOf(const CrackSettings& s, Vec2 p) {
    if (!s.radial) return Vec2(p.x / (float)s.W * (float)s.cellsX, p.y / (float)s.H * (float)s.cellsY);
    const Vec2 rel = (p - s.centerPx) / s.S;
    const float r = length(rel) / std::max(s.radius, 1e-6f);
    return Vec2(std::atan2(rel.y, rel.x) / kTwoPi * (float)s.cellsX, std::log(1.0f + 8.0f * r) / std::log(9.0f) * s.rings);
}

// Difference of two lattice coordinates, unwrapped on periodic axes.
float periodicDelta(float d, int period) {
    if (period <= 0) return d;
    const float p = (float)period;
    return d - p * std::round(d / p);
}

void cookCracks(CookContext& ctx) {
    CrackSettings s;
    s.W = clampT(ctx.i("width"), 1, 8192);
    s.H = clampT(ctx.i("height"), 1, 8192);
    s.S = (float)std::min(s.W, s.H);
    s.radial = ctx.s("pattern") != "network";
    const Vec2 c = ctx.v2("center");
    s.centerPx = Vec2(c.x * (float)s.W, c.y * (float)s.H);
    if (!std::isfinite(s.centerPx.x) || !std::isfinite(s.centerPx.y)) s.centerPx = Vec2(0.5f * s.W, 0.5f * s.H);
    s.radius = clampT(ctx.f("radius"), 0.0f, 10.0f);
    const int cells = clampT(ctx.i("cells"), 1, 256);
    s.rings = clampT(ctx.f("rings"), 0.5f, 64.0f);
    s.widthPx = clampT(ctx.f("crack_width"), 0.0f, 0.25f) * s.S;
    s.taper = saturate(ctx.f("taper"));
    s.widthVar = saturate(ctx.f("width_variation"));
    s.branches = clampT(ctx.i("branches"), 0, kMaxLevels - 1);
    s.branchDensity = saturate(ctx.f("branch_density"));
    s.jitter = saturate(ctx.f("jitter"));
    s.rough = clampT(ctx.f("roughness"), 0.0f, 2.0f);
    s.roughScale = clampT(ctx.f("roughness_scale"), 0.5f, 64.0f);
    s.depth = clampT(ctx.f("depth"), 0.0f, 10.0f);
    s.soft = clampT(ctx.f("edge_softness"), 0.0f, 16.0f) * 0.5f;
    s.glowWidth = saturate(ctx.f("glow_width"));
    s.growthNoise = saturate(ctx.f("growth_noise"));
    s.seed = (uint32_t)ctx.i("seed");
    s.tileable = !s.radial && ctx.b("tileable");
    s.cellsX = cells;
    s.cellsY = s.radial ? 1 : std::max(1, (int)std::round((float)cells * (float)s.H / (float)s.W));
    const int W = s.W, H = s.H;
    const size_t N = (size_t)W * H;
    // Size of a level-0 cell in pixels (radial: angular width half way out).
    const float cellPx0 = s.radial ? std::max(1.0f, kTwoPi * 0.5f * s.radius * s.S / (float)cells) : (float)W / (float)s.cellsX;

    // Polar radius / angle of every pixel (radial taper and crack tips).
    std::vector<float> rN(s.radial ? N : 0), tipN(s.radial ? N : 0);
    if (s.radial)
        parallelFor(0, H, 16, [&](int64_t y0, int64_t y1) {
            for (int y = (int)y0; y < (int)y1; ++y)
                for (int x = 0; x < W; ++x) {
                    const size_t i = (size_t)y * W + x;
                    const Vec2 rel = (Vec2(x + 0.5f, y + 0.5f) - s.centerPx) / s.S;
                    const float r = length(rel) / std::max(s.radius, 1e-6f);
                    rN[i] = r;
                    // Crack tips end irregularly around the radius (longer and shorter radial cracks).
                    const float th01 = std::atan2(rel.y, rel.x) / kTwoPi + 0.5f;
                    const float wob = fbm1(th01 * (float)cells, cells, 3, s.seed * 31u + 5u);
                    tipN[i] = 1.0f - smoothstep(0.55f, 1.0f, r / (1.0f + 0.22f * wob));
                }
        });

    // Per level (0 = primary cracks, 1.. = side cracks with half the cell size each): warp the pixel
    // position (jaggedness proportional to the level's cell size), map it into the lattice, take the
    // distance to the nearest kept Voronoi border and convert it to pixels with the local Jacobian.
    std::vector<float> mask(N, 0.0f), glow(N, 0.0f), hDepth(N, 0.0f), prevGap(N, 1e30f);
    std::vector<Vec2> q(N);
    for (int l = 0; l <= s.branches; ++l) {
        const int scale = 1 << l;
        const float cellPx = cellPx0 / (float)scale;
        const float amp = s.rough * cellPx;
        const float lambda = std::max(cellPx / s.roughScale, 0.5f); // warp feature size in px
        int nfx = 0, nfy = 0;
        float fx = 1.0f / lambda, fy = 1.0f / lambda;
        if (s.tileable) {
            nfx = std::max(1, (int)std::round((float)W / lambda));
            nfy = std::max(1, (int)std::round((float)H / lambda));
            fx = (float)nfx / (float)W;
            fy = (float)nfy / (float)H;
        }
        const int lpx = s.radial ? s.cellsX * scale : (s.tileable ? s.cellsX * scale : 0);
        const int lpy = s.tileable ? s.cellsY * scale : 0;
        const uint32_t wseed = s.seed * 7919u + (uint32_t)l * 101u;
        parallelFor(0, H, 8, [&](int64_t y0, int64_t y1) {
            for (int y = (int)y0; y < (int)y1; ++y)
                for (int x = 0; x < W; ++x) {
                    Vec2 p(x + 0.5f, y + 0.5f);
                    if (amp > 0) {
                        float a = amp;
                        if (s.radial) a *= smoothstep(0.0f, 0.25f, rN[(size_t)y * W + x]); // keep the impact point
                        const float wx = fbm2(p.x * fx, p.y * fy, nfx, nfy, 5, wseed + 11u);
                        const float wy = fbm2(p.x * fx, p.y * fy, nfx, nfy, 5, wseed + 23u);
                        p += Vec2(wx, wy) * a;
                    }
                    q[(size_t)y * W + x] = domainOf(s, p) * (float)scale;
                }
        });
        const uint32_t lseed = s.seed * 2654435761u + (uint32_t)l * 0x9e3779b9u;
        const float dens = s.branchDensity;
        const bool radial = s.radial;
        auto keep = [&](uint32_t eid, Vec2 diff) {
            const float h = hashToFloat(hashU32(eid ^ 0x5bd1e995u));
            if (l > 0) return h < dens;
            // Radial: keep every radial crack but only some of the concentric breaks.
            if (radial && std::abs(diff.y) > std::abs(diff.x)) return h < 0.55f;
            return true;
        };
        const float widthL = s.widthPx * std::pow(0.55f, (float)l);
        const float depthL = std::pow(0.6f, (float)l);
        parallelFor(0, H, 4, [&](int64_t y0, int64_t y1) {
            for (int y = (int)y0; y < (int)y1; ++y)
                for (int x = 0; x < W; ++x) {
                    const size_t i = (size_t)y * W + x;
                    // Jacobian dq/dpx by central differences (one-sided at borders that do not wrap).
                    int xl = x - 1, xr = x + 1, yu = y - 1, yd = y + 1;
                    float sx = 0.5f, sy = 0.5f;
                    if (xl < 0) { if (s.tileable) xl = W - 1; else { xl = x; sx = 1.0f; } }
                    if (xr >= W) { if (s.tileable) xr = 0; else { xr = x; sx = 1.0f; } }
                    if (yu < 0) { if (s.tileable) yu = H - 1; else { yu = y; sy = 1.0f; } }
                    if (yd >= H) { if (s.tileable) yd = 0; else { yd = y; sy = 1.0f; } }
                    Vec2 jx(0, 0), jy(0, 0);
                    if (xl != xr) {
                        const Vec2 a = q[(size_t)y * W + xr], b = q[(size_t)y * W + xl];
                        jx = Vec2(periodicDelta(a.x - b.x, lpx), periodicDelta(a.y - b.y, lpy)) * sx;
                    }
                    if (yu != yd) {
                        const Vec2 a = q[(size_t)yd * W + x], b = q[(size_t)yu * W + x];
                        jy = Vec2(periodicDelta(a.x - b.x, lpx), periodicDelta(a.y - b.y, lpy)) * sy;
                    }
                    const VoronoiEdge e = voronoiEdge(q[i], lpx, lpy, lseed, s.jitter, radial ? 0 : INT_MIN, keep);
                    if (!e.found) continue;
                    // |J^T n| = rate of change (lattice units per pixel) across the border.
                    const Vec2 jtn(jx.x * e.normal.x + jx.y * e.normal.y, jy.x * e.normal.x + jy.y * e.normal.y);
                    const float dpx = e.dist / std::max(length(jtn), 1e-6f);
                    float w = widthL * (1.0f - s.widthVar * hashToFloat(e.edgeId));
                    if (radial) w *= (1.0f - s.taper * saturate(rN[i])) * tipN[i];
                    if (l > 0) {
                        // Side cracks grow out of the cracks of the previous levels and taper to a point
                        // within about one cell of their level.
                        const float detJ = std::abs(jx.x * jy.y - jx.y * jy.x);
                        const float cpx = detJ > 1e-12f ? 1.0f / std::sqrt(detJ) : 1e6f;
                        w *= std::pow(saturate(1.0f - prevGap[i] / std::max(1.3f * cpx, 1e-3f)), 0.75f);
                        if (radial) w *= smoothstep(0.08f, 0.3f, rN[i]); // the finer polar cells all meet at the centre
                    }
                    if (!(w > 0)) continue;
                    mask[i] = std::max(mask[i], strokeCoverage(dpx, w, s.soft));
                    glow[i] = std::max(glow[i], strokeCoverage(dpx, w * s.glowWidth, s.soft));
                    hDepth[i] = std::max(hDepth[i], depthL * std::sqrt(saturate(1.0f - dpx / (0.5f * w))));
                }
        });
        // Gap to this level's cracks, for the next level's side cracks (updated after the level so the
        // result does not depend on the pixel order).
        if (l < s.branches) {
            // Pixel distance to the nearest solid crack pixel so far (exact Euclidean distance transform).
            std::vector<uint8_t> f(N);
            for (size_t i = 0; i < N; ++i) f[i] = mask[i] > 0.5f;
            std::vector<float> d2;
            imgfx::distanceTransform(f, W, H, s.tileable, d2);
            for (size_t i = 0; i < N; ++i) prevGap[i] = std::isfinite(d2[i]) ? std::sqrt(d2[i]) : 1e30f;
        }
    }
    std::vector<float> height(N);
    for (size_t i = 0; i < N; ++i) {
        mask[i] = saturate(mask[i]);
        glow[i] = std::min(saturate(glow[i]), mask[i]);
        height[i] = mask[i] > 0 ? 1.0f - s.depth * hDepth[i] : 1.0f;
    }

    // 3) Growth: geodesic arrival time through the cracks from the impact point. Dijkstra over the
    //    8-connected pixels with coverage > 0 (step cost 1 or sqrt 2, times a smooth positive noise speed
    //    factor); small gaps to detached pieces may be jumped through the background at 4x the cost.
    std::vector<float> arrival(N, -1.0f);
    std::vector<uint8_t> solid(N, 0), any(N, 0);
    size_t nSolid = 0, nAny = 0;
    for (size_t i = 0; i < N; ++i) {
        solid[i] = mask[i] > 0.5f;
        any[i] = mask[i] > 0;
        nSolid += solid[i];
        nAny += any[i];
    }
    if (nAny > 0) {
        auto distC = [&](size_t i) {
            const float dx = (float)(i % W) + 0.5f - s.centerPx.x, dy = (float)(i / W) + 0.5f - s.centerPx.y;
            return std::sqrt(dx * dx + dy * dy);
        };
        const std::vector<uint8_t>& seedSet = nSolid > 0 ? solid : any;
        std::vector<size_t> seeds;
        if (s.radial) {
            const float seedR = std::max(2.0f * s.widthPx, 2.0f);
            for (size_t i = 0; i < N; ++i)
                if (seedSet[i] && distC(i) <= seedR) seeds.push_back(i);
        }
        if (seeds.empty()) {
            size_t bestI = 0;
            float best = 1e30f;
            for (size_t i = 0; i < N; ++i)
                if (seedSet[i]) {
                    const float d = distC(i);
                    if (d < best) { best = d; bestI = i; }
                }
            seeds.push_back(bestI);
        }
        // Background pixels close to a crack can be crossed (jumps over small gaps).
        std::vector<float> d2;
        imgfx::distanceTransform(any, W, H, s.tileable, d2);
        const float jump = std::max(2.0f, 0.3f * cellPx0);
        std::vector<float> cost(N, -1.0f); // < 0: not traversable
        const int per = s.tileable ? 6 : 0;
        parallelFor(0, H, 16, [&](int64_t y0, int64_t y1) {
            for (int y = (int)y0; y < (int)y1; ++y)
                for (int x = 0; x < W; ++x) {
                    const size_t i = (size_t)y * W + x;
                    if (!any[i] && !(d2[i] <= jump * jump)) continue;
                    float c = 1.0f;
                    if (s.growthNoise > 0) {
                        const float n = fbm2((x + 0.5f) / W * 6.0f, (y + 0.5f) / H * 6.0f, per, per, 3, s.seed * 977u + 3u);
                        c = std::max(0.05f, 1.0f + s.growthNoise * 2.0f * n);
                    }
                    cost[i] = any[i] ? c : 4.0f * c;
                }
        });
        using QE = std::pair<float, size_t>;
        std::priority_queue<QE, std::vector<QE>, std::greater<QE>> pq;
        for (size_t sd : seeds) { arrival[sd] = 0; pq.push({0.0f, sd}); }
        std::vector<uint8_t> done(N, 0);
        float maxReached = 0;
        while (!pq.empty()) {
            const auto [d, i] = pq.top();
            pq.pop();
            if (done[i]) continue;
            done[i] = 1;
            if (any[i]) maxReached = std::max(maxReached, d);
            const int x = (int)(i % W), y = (int)(i / W);
            for (int dy = -1; dy <= 1; ++dy)
                for (int dx = -1; dx <= 1; ++dx) {
                    if (!dx && !dy) continue;
                    int nx = x + dx, ny = y + dy;
                    if (s.tileable) { nx = wrapi(nx, W); ny = wrapi(ny, H); }
                    else if (nx < 0 || ny < 0 || nx >= W || ny >= H) continue;
                    const size_t j = (size_t)ny * W + nx;
                    if (cost[j] < 0 || done[j]) continue;
                    const float step = (dx && dy) ? 1.41421356f : 1.0f;
                    const float nd = d + step * 0.5f * (std::abs(cost[i]) + cost[j]);
                    if (arrival[j] < 0 || nd < arrival[j]) { arrival[j] = nd; pq.push({nd, j}); }
                }
        }
        for (size_t i = 0; i < N; ++i)
            if (any[i] && !done[i]) arrival[i] = maxReached; // far detached pieces appear last
    }
    // Normalise by the farthest solid crack pixel, so the visible cracks span the whole range; faint
    // tips and detached pieces that arrive even later all appear at the end.
    float maxA = 0;
    for (size_t i = 0; i < N; ++i)
        if (mask[i] > 0.5f) maxA = std::max(maxA, arrival[i]);
    if (maxA <= 0)
        for (size_t i = 0; i < N; ++i)
            if (mask[i] > 0) maxA = std::max(maxA, arrival[i]);

    auto mk = [&]() { return std::make_shared<Image>(W, H); };
    auto oMask = mk(), oHeight = mk(), oGrowth = mk(), oGlow = mk();
    parallelFor(0, H, 16, [&](int64_t y0, int64_t y1) {
        for (int y = (int)y0; y < (int)y1; ++y)
            for (int x = 0; x < W; ++x) {
                const size_t i = (size_t)y * W + x;
                float gr = 0;
                if (mask[i] > 0) gr = maxA > 0 ? 1.0f - (1.0f - 1.0f / 256.0f) * saturate(std::max(arrival[i], 0.0f) / maxA) : 1.0f;
                oMask->set(x, y, Vec4(mask[i], mask[i], mask[i], 1));
                oHeight->set(x, y, Vec4(height[i], height[i], height[i], 1));
                oGrowth->set(x, y, Vec4(gr, gr, gr, 1));
                oGlow->set(x, y, Vec4(glow[i], glow[i], glow[i], 1));
            }
    });
    ctx.setOutput(0, oMask);
    ctx.setOutput(1, oHeight);
    ctx.setOutput(2, oGrowth);
    ctx.setOutput(3, oGlow);
}

NodeTypeDef makeCracks() {
    NodeTypeDef d;
    d.name = "img.cracks";
    d.label = "Cracks";
    d.category = "Image/Generate";
    d.description =
        "Generates a crack network for decals: radial impact cracks around a point or a tileable network of ground fissures, "
        "with tapering, branching side cracks and jagged edges. Outputs a coverage mask, a height map (for img.normalmap), a "
        "growth map (erosion convention: fx.decal erosion_mode grow spreads the cracks from the origin) and a narrow glow core.";
    d.inputs = {};
    d.outputs = {imageOut("mask"), imageOut("height"), imageOut("growth"), imageOut("glow")};
    d.params = resolutionParams();
    for (ParamDef p : {
             P::Menu("pattern", {"radial", "network"}, 0)
                 .tip("radial: cracks radiating from the centre with concentric breaks (impact, never tileable); network: a "
                      "tileable cell network of fissures (dried ground)."),
             P::Vec2("center", 0.5, 0.5).range(0, 1).tip("Impact point in UV (radial) / where the growth map starts (both patterns)."),
             P::Float("radius", 0.45).range(0, 1).hardRange(0, 10).tip("Radial: reach of the cracks in UV of the shorter side.").showIf("pattern==radial"),
             P::Int("cells", 10).range(1, 64).hardRange(1, 256).tip("Radial: number of primary cracks around the centre; network: cells across the image."),
             P::Float("rings", 3).range(0.5, 12).hardRange(0.5, 64).tip("Radial: frequency of the concentric breaks between the radial cracks.").showIf("pattern==radial"),
             P::Float("crack_width", 0.012).range(0, 0.05).hardRange(0, 0.25).tip("Width of the primary cracks in UV of the shorter side."),
             P::Float("taper", 0.6).range(0, 1).hardRange(0, 1).tip("Radial: how much the cracks narrow from the centre to the radius."),
             P::Float("width_variation", 0.5).range(0, 1).hardRange(0, 1).tip("Random width reduction per crack segment."),
             P::Int("branches", 2).range(0, 4).hardRange(0, 4).tip("Levels of finer side cracks branching off the primary ones (each half the cell size)."),
             P::Float("branch_density", 0.5).range(0, 1).hardRange(0, 1).tip("Fraction of the finer cell borders that become side cracks."),
             P::Float("jitter", 0.85).range(0, 1).hardRange(0, 1).tip("Randomness of the cell layout (0 = regular grid)."),
             P::Float("roughness", 0.12).range(0, 0.5).hardRange(0, 2).tip("Jaggedness: domain-warp amplitude in cell units."),
             P::Float("roughness_scale", 2.5).range(0.5, 16).hardRange(0.5, 64).tip("Frequency of the jaggedness per cell."),
             P::Float("depth", 1).range(0, 2).hardRange(0, 10).tip("Height drop inside the cracks (height = 1 - depth at the crack centre)."),
             P::Float("edge_softness", 1).range(0, 4).hardRange(0, 16).tip("Anti-aliasing ramp of the crack edges in pixels."),
             P::Float("glow_width", 0.45).range(0, 1).hardRange(0, 1).tip("Width of the glow core relative to the crack width."),
             P::Float("growth_noise", 0.05).range(0, 1).hardRange(0, 1).tip("Speed variation of the growth front along the cracks."),
             P::Int("seed", 0).range(0, 1000).tip("Random seed."),
             P::Bool("tileable", true).tip("Network: the image tiles seamlessly (the cell count is rounded per axis).").showIf("pattern==network"),
         })
        d.params.push_back(std::move(p));
    d.cook = cookCracks;
    return d;
}
VFX_REGISTER_NODE(makeCracks);

} // namespace
} // namespace vfx

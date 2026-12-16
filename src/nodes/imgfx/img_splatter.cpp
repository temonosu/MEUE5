// img.splatter — liquid splat stamp generator for decals (paint, blood, slime, oil).
// Spec: docs/spec/24-decals.md §3.2 (REQ-DECAL-002, REQ-DECAL-004)
#include "nodes/imgfx/decal_gen_common.h"
#include "nodes/imgfx/imgfx_common.h"

namespace vfx {
namespace {

using namespace decalgen;

constexpr int kMaxDroplets = 5000, kMaxStreaks = 500;

struct Element {
    int kind = 0; // 0 blob, 1 circle, 2 tapered capsule
    Vec2 a, b;
    float ra = 0, rb = 0;
    float x0 = 0, y0 = 0, x1 = 0, y1 = 0; // bounding box (S units, including the blend padding)
};

void cookSplatter(CookContext& ctx) {
    const int W = clampT(ctx.i("width"), 1, 8192), H = clampT(ctx.i("height"), 1, 8192);
    const float S = (float)std::min(W, H);
    const float wS = (float)W / S, hS = (float)H / S; // image extent in S units
    Vec2 c = ctx.v2("center");
    if (!std::isfinite(c.x) || !std::isfinite(c.y)) c = Vec2(0.5f, 0.5f);
    const Vec2 C(c.x * wS, c.y * hS);
    const float size = clampT(ctx.f("size"), 0.0f, 1.0f);
    const float blobNoise = saturate(ctx.f("blob_noise"));
    const int lobes = clampT(ctx.i("lobes"), 1, 64);
    const int nDrops = clampT(ctx.i("droplets"), 0, kMaxDroplets);
    Vec2 dropSize = ctx.v2("droplet_size");
    dropSize = Vec2(clampT(dropSize.x, 0.0f, 0.5f), clampT(dropSize.y, 0.0f, 0.5f));
    if (dropSize.x > dropSize.y) std::swap(dropSize.x, dropSize.y);
    const float spread = clampT(ctx.f("spread"), 0.0f, 2.0f);
    const int nStreaks = clampT(ctx.i("streaks"), 0, kMaxStreaks);
    Vec2 streakLen = ctx.v2("streak_length");
    streakLen = Vec2(clampT(streakLen.x, 0.0f, 2.0f), clampT(streakLen.y, 0.0f, 2.0f));
    if (streakLen.x > streakLen.y) std::swap(streakLen.x, streakLen.y);
    const float streakW = clampT(ctx.f("streak_width"), 0.0f, 0.2f);
    float dirDeg = ctx.f("direction");
    if (!std::isfinite(dirDeg)) dirDeg = 0;
    const float dirRad = wrapf(dirDeg, 360.0f) * kDegToRad;
    const float directionality = saturate(ctx.f("directionality"));
    const float k = clampT(ctx.f("merge"), 0.0f, 0.2f);
    const float e = clampT(ctx.f("edge_softness"), 0.0f, 16.0f) / S;
    const float thickness = clampT(ctx.f("thickness"), 1e-4f, 1.0f);
    const uint32_t seed = (uint32_t)ctx.i("seed");
    const float margin = 2.0f / S + e + k; // keep thrown elements this far inside the image (soft edge and merge included)

    // ---- elements
    const Vec2 throwDir(std::cos(dirRad), -std::sin(dirRad));
    const float stretch = 0.5f * directionality;
    uint32_t stream = 0;
    auto rnd = [&](uint32_t idx) { return rand01(idx, seed, stream); };
    // Direction of a thrown element: uniform, or (with probability `directionality`) around `direction`.
    auto throwAngle = [&](uint32_t idx) {
        float a = rnd(idx * 4 + 0) * kTwoPi;
        if (rnd(idx * 4 + 1) < directionality) {
            // ~N(0, 25 deg) by the sum of three uniforms
            const float g = (rnd(idx * 4 + 2) + rnd(idx * 4 + 3) + rand01(idx, seed ^ 0xabcdu, stream) - 1.5f) * 2.0f;
            a = dirRad + g * 25.0f * kDegToRad;
        }
        return Vec2(std::cos(a), -std::sin(a)); // counter-clockwise on screen (v points down)
    };
    std::vector<Element> els;
    els.reserve(1 + nDrops + 2 * nStreaks);
    const float pad = 8.0f * k + e + 1.0f / S;
    auto boxCircle = [&](Element& el, Vec2 p, float r) {
        el.x0 = p.x - r - pad; el.x1 = p.x + r + pad; el.y0 = p.y - r - pad; el.y1 = p.y + r + pad;
    };
    if (size > 0) {
        Element b;
        b.kind = 0;
        b.a = C;
        b.ra = size;
        boxCircle(b, C, size * (1.0f + blobNoise) * (1.0f + stretch));
        els.push_back(b);
    }
    stream = 1;
    for (int i = 0; i < nDrops; ++i) {
        const Vec2 dir = throwAngle((uint32_t)i);
        const float u = rnd((uint32_t)i * 4 + 100000), v = rnd((uint32_t)i * 4 + 100001);
        const float blobR = size * (1.0f + stretch * std::abs(dot(dir, throwDir))); // edge of the (stretched) blob
        const float along = std::max(0.0f, dot(dir, throwDir)) * directionality;         // thrown drops fly further
        const float reachMax = spread * (1.0f + 0.5f * along);
        const float far = reachMax > 1e-6f ? saturate(std::pow(u, 1.4f)) : 0.0f;
        const float r = lerp(dropSize.x, dropSize.y, v * v * (1.0f - 0.6f * far));
        if (!(r > 0)) continue;
        // Stay inside the image: the distance range shrinks in directions where the border is close.
        const float limit = std::min(reachMax, reachToBorder(C, dir, wS, hS) - margin - r);
        if (limit <= 0) continue;
        const float rho = limit > blobR ? blobR + (limit - blobR) * std::pow(u, 1.4f) : limit; // denser close to the blob
        Element d;
        d.kind = 1;
        d.a = C + dir * rho;
        d.ra = r;
        boxCircle(d, d.a, r);
        els.push_back(d);
    }
    stream = 2;
    for (int i = 0; i < nStreaks; ++i) {
        const Vec2 dir = throwAngle((uint32_t)i);
        const float u = rnd((uint32_t)i * 4 + 200000), v = rnd((uint32_t)i * 4 + 200001), w2 = rnd((uint32_t)i * 4 + 200002);
        // Thrown streaks are longer along the throw direction.
        const float along = directionality > 0 ? std::max(0.0f, dot(dir, Vec2(std::cos(dirRad), -std::sin(dirRad)))) : 0.0f;
        float len = lerp(streakLen.x, streakLen.y, u) * (1.0f + directionality * along);
        const float ra = streakW * (0.6f + 0.6f * v), rb = 0.3f * ra;
        if (!(ra > 0)) continue;
        const float start = size * (1.0f + stretch * std::abs(dot(dir, throwDir))) * 0.8f;
        const float endR = 1.2f * ra * (0.5f + w2);
        const float reach = reachToBorder(C, dir, wS, hS) - margin - start - 2.0f * endR;
        if (len > reach) len = reach * (0.6f + 0.4f * u); // shortened near the border, without piling up there
        if (len <= ra) continue;
        Element st;
        st.kind = 2;
        st.a = C + dir * start;
        st.b = st.a + dir * len;
        st.ra = ra;
        st.rb = rb;
        st.x0 = std::min(st.a.x, st.b.x) - ra - pad; st.x1 = std::max(st.a.x, st.b.x) + ra + pad;
        st.y0 = std::min(st.a.y, st.b.y) - ra - pad; st.y1 = std::max(st.a.y, st.b.y) + ra + pad;
        els.push_back(st);
        Element end; // the drop at the tip of the streak
        end.kind = 1;
        end.a = st.b + dir * (endR * 0.8f);
        end.ra = endR;
        boxCircle(end, end.a, endR);
        els.push_back(end);
    }

    auto sdf = [&](const Element& el, Vec2 p) {
        switch (el.kind) {
            case 0: {
                Vec2 rel = p - el.a;
                if (stretch > 0) { // thrown: the blob smears along the throw direction
                    const float along = dot(rel, throwDir);
                    rel = rel - throwDir * (along * stretch / (1.0f + stretch));
                }
                const float th01 = std::atan2(rel.y, rel.x) / kTwoPi + 0.5f;
                const float n = clampT(fbm1(th01 * (float)lobes, lobes, 3, seed * 131u + 7u), -1.0f, 1.0f);
                return length(rel) - el.ra * (1.0f + blobNoise * n);
            }
            case 1: return sdCircle(p, el.a, el.ra);
            default: return sdUnevenCapsule(p, el.a, el.b, el.ra, el.rb);
        }
    };

    // ---- rasterise: per row, elements in index order (bit-identical for any thread count)
    std::vector<float> dist((size_t)W * H, 1e30f);
    const bool hard = k < 1e-5f;
    parallelFor(0, H, 4, [&](int64_t y0, int64_t y1) {
        std::vector<ExpSmin> acc((size_t)W);
        std::vector<float> mn((size_t)W);
        for (int y = (int)y0; y < (int)y1; ++y) {
            const float py = ((float)y + 0.5f) / S;
            std::fill(acc.begin(), acc.end(), ExpSmin{});
            std::fill(mn.begin(), mn.end(), 1e30f);
            for (const Element& el : els) {
                if (py < el.y0 || py > el.y1) continue;
                const int xa = std::max(0, (int)std::floor(el.x0 * S - 0.5f)), xb = std::min(W - 1, (int)std::ceil(el.x1 * S - 0.5f));
                for (int x = xa; x <= xb; ++x) {
                    const float d = sdf(el, Vec2(((float)x + 0.5f) / S, py));
                    if (hard) mn[(size_t)x] = std::min(mn[(size_t)x], d);
                    else if (d < 8.0f * k + e) acc[(size_t)x].add(d, k);
                }
            }
            float* row = &dist[(size_t)y * W];
            for (int x = 0; x < W; ++x) row[x] = hard ? mn[(size_t)x] : acc[(size_t)x].resolve(k);
        }
    });

    auto oMask = std::make_shared<Image>(W, H), oHeight = std::make_shared<Image>(W, H);
    parallelFor(0, H, 16, [&](int64_t y0, int64_t y1) {
        for (int y = (int)y0; y < (int)y1; ++y)
            for (int x = 0; x < W; ++x) {
                const float d = dist[(size_t)y * W + x];
                const float m = e > 0 ? 1.0f - smoothstep(-e, e, d) : (d <= 0 ? 1.0f : 0.0f);
                const float h = m > 0 ? std::sqrt(saturate(-d / thickness)) : 0.0f;
                oMask->set(x, y, Vec4(m, m, m, 1));
                oHeight->set(x, y, Vec4(h, h, h, 1));
            }
    });
    ctx.setOutput(0, oMask);
    ctx.setOutput(1, oHeight);
}

NodeTypeDef makeSplatter() {
    NodeTypeDef d;
    d.name = "img.splatter";
    d.label = "Splatter";
    d.category = "Image/Generate";
    d.description =
        "Generates a liquid splat stamp for decals (paint, blood, slime): an irregular main blob, thrown droplets and tapered "
        "streaks ending in drops, merged with a smooth union. Outputs a coverage mask and a rounded height (for a wet normal "
        "map). Not tileable; the image border stays 0.";
    d.inputs = {};
    d.outputs = {imageOut("mask"), imageOut("height")};
    d.params = resolutionParams();
    for (ParamDef p : {
             P::Vec2("center", 0.5, 0.5).range(0, 1).tip("Centre of the main blob in UV."),
             P::Float("size", 0.18).range(0, 0.5).hardRange(0, 1).tip("Radius of the main blob in UV of the shorter side."),
             P::Float("blob_noise", 0.3).range(0, 1).hardRange(0, 1).tip("Irregularity of the blob outline."),
             P::Int("lobes", 7).range(1, 32).hardRange(1, 64).tip("Number of bumps around the blob outline."),
             P::Int("droplets", 60).range(0, 500).hardRange(0, 5000).tip("Number of thrown droplets."),
             P::Vec2("droplet_size", 0.004, 0.025).range(0, 0.1).tip("Smallest / largest droplet radius in UV (small ones are more common, far ones smaller)."),
             P::Float("spread", 0.4).range(0, 1).hardRange(0, 2).tip("How far droplets fly from the centre (UV of the shorter side)."),
             P::Int("streaks", 12).range(0, 64).hardRange(0, 500).tip("Number of tapered streaks shooting out of the blob, each ending in a drop."),
             P::Vec2("streak_length", 0.05, 0.18).range(0, 0.5).tip("Shortest / longest streak length in UV."),
             P::Float("streak_width", 0.012).range(0, 0.05).hardRange(0, 0.2).tip("Radius of a streak at the blob (it narrows to 30%)."),
             P::Float("direction", 0).range(-180, 180).tip("Throw direction in degrees, counter-clockwise on screen, 0 = +u (right)."),
             P::Float("directionality", 0).range(0, 1).hardRange(0, 1).tip("0 = droplets all around; 1 = thrown along the direction (streaks get longer there)."),
             P::Float("merge", 0.012).range(0, 0.05).hardRange(0, 0.2).tip("Smooth-union radius in UV: how much nearby drops and the blob flow together."),
             P::Float("edge_softness", 1).range(0, 4).hardRange(0, 16).tip("Anti-aliasing ramp of the outline in pixels."),
             P::Float("thickness", 0.03).range(0.001, 0.2).hardRange(0.0001, 1).tip("Distance from the edge (UV) at which the height reaches 1."),
             P::Int("seed", 0).range(0, 1000).tip("Random seed."),
         })
        d.params.push_back(std::move(p));
    d.cook = cookSplatter;
    return d;
}
VFX_REGISTER_NODE(makeSplatter);

} // namespace
} // namespace vfx

// sim.ripple — 2D height-field water waves (rain drops, moving emitters from an image or points,
// damping, reflecting / absorbing / periodic boundaries). Spec: docs/spec/20-liquids.md §5 REQ-LIQUID-040/041
#include "core/hash.h"
#include "core/parallel.h"
#include "core/sim.h"

#include <cmath>

namespace vfx {
namespace {

struct RippleState {
    int w = 0, h = 0;
    std::vector<float> cur, prev, vel; // height now, one step ago, dh/dt (output)
    long long drops = 0;               // drops emitted so far
    long long skipped = 0;             // drops / point stamps left out by the per-frame work budget
};

// Work budget per frame and stamp kind (drops, points): the summed bounding-box area of the stamps, in
// pixels, may not exceed kStampBudget x W x H. A stamp of radius r costs (2r + 2)^2 pixel visits.
constexpr double kStampBudget = 16.0;
constexpr float kMaxRadiusUV = 0.5f; // drop_radius / point_radius (fraction of the width)
inline double stampCost(float r) { return (2.0 * r + 2.0) * (2.0 * r + 2.0); }

enum Bound { Reflect = 0, Absorb = 1, Wrap = 2 };

// Adds (mode 0) a cosine dimple of depth `depth` and radius `r` pixels at (cx, cy) to both height
// buffers (a drop at rest), or (mode 1) pulls the height towards -depth inside the radius (emitter).
void stamp(RippleState& s, float cx, float cy, float r, float depth, bool wrap, int mode) {
    if (!(r > 0) || !std::isfinite(cx) || !std::isfinite(cy) || !std::isfinite(depth)) return;
    const int x0 = (int)std::floor(cx - r), x1 = (int)std::ceil(cx + r), y0 = (int)std::floor(cy - r), y1 = (int)std::ceil(cy + r);
    if (x1 - x0 > 4 * s.w + 8 || y1 - y0 > 4 * s.h + 8) return;
    for (int y = y0; y <= y1; ++y)
        for (int x = x0; x <= x1; ++x) {
            int xx = x, yy = y;
            if (wrap) { xx = wrapi(x, s.w); yy = wrapi(y, s.h); }
            else if (x < 0 || y < 0 || x >= s.w || y >= s.h) continue;
            const float d = std::sqrt(((float)x + 0.5f - cx) * ((float)x + 0.5f - cx) + ((float)y + 0.5f - cy) * ((float)y + 0.5f - cy));
            if (d >= r) continue;
            const float k = 0.5f * (1.0f + std::cos(kPi * d / r));
            const size_t i = (size_t)yy * s.w + xx;
            if (mode == 0) {
                s.cur[i] -= depth * k;
                s.prev[i] -= depth * k;
            } else {
                const float target = -depth * k;
                if (s.cur[i] > target) s.cur[i] = lerp(s.cur[i], target, k);
            }
        }
}

void stepRipple(CookContext& ctx, RippleState& s, int frame) {
    const EvalParams p = ctx.paramsAt(frame);
    const double fps = ctx.fps() > 0 ? ctx.fps() : 30.0;
    const float dtFrame = (float)(clampT(p.f("time_scale"), 0.0f, 10.0f) / fps);
    const int W = s.w, H = s.h;
    const int bound = p.menu("boundary");
    const bool wrap = bound == Wrap;
    const float c = clampT(p.f("wave_speed"), 0.0f, 10.0f) * (float)W; // pixels per second
    const float damping = clampT(p.f("damping"), 0.0f, 100.0f);
    const uint32_t seed = (uint32_t)p.i("seed");

    // ---- drops (rate kept exactly by counting from drop_start)
    const float rate = std::max(0.0f, p.f("drop_rate"));
    const double ds = p.d("drop_start"), de = p.d("drop_end");
    if (rate > 0 && frame >= ds) {
        const double tEnd = (std::min((double)frame, de) - ds) / fps * clampT(p.f("time_scale"), 0.0f, 10.0f);
        const long long target = tEnd > 0 ? (long long)std::floor(rate * tEnd + 1e-9) : 0;
        const float r = std::max(0.5f, clampT(p.f("drop_radius"), 0.0f, kMaxRadiusUV) * (float)W);
        const float strength = p.f("drop_strength");
        const double budget = kStampBudget * W * H;
        double cost = 0;
        for (long long k = s.drops; k < target; ++k) {
            const uint32_t idx = (uint32_t)k;
            const float rk = r * (0.75f + 0.5f * rand01(idx, seed, 4));
            if (k >= s.drops + 100000 || (cost += stampCost(rk)) > budget) { s.skipped += target - k; break; }
            if ((k & 255) == 255 && ctx.cancelled()) ctx.fail("cancelled"); // simulate<> discards the half-stepped state
            const float x = rand01(idx, seed, 1) * W, y = rand01(idx, seed, 2) * H;
            const float depth = strength * (0.5f + 0.5f * rand01(idx, seed, 3));
            stamp(s, x, y, rk, depth, wrap, 0);
        }
        s.drops = std::max(s.drops, target);
    }

    // ---- moving emitters: image luminance and points
    if (ImagePtr img = ctx.imageAt(0, frame); img && img->width > 0 && img->height > 0) {
        const float strength = p.f("source_strength");
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x) {
                const Vec4 px = img->sample(((float)x + 0.5f) / W, ((float)y + 0.5f) / H, WrapMode::Clamp, FilterMode::Bilinear);
                const float lum = saturate(0.2126f * px.x + 0.7152f * px.y + 0.0722f * px.z);
                if (lum <= 0) continue;
                const size_t i = (size_t)y * W + x;
                const float target = -strength * lum;
                if (s.cur[i] > target) s.cur[i] = lerp(s.cur[i], target, lum);
            }
    }
    if (GeometryPtr g = ctx.geoAt(1, frame); g && g->pointCount() > 0) {
        const bool xz = p.menuIs("point_plane", "xz");
        const Vec2 area = p.v2("point_area");
        const float r = std::max(0.5f, clampT(p.f("point_radius"), 0.0f, kMaxRadiusUV) * (float)W);
        const float strength = p.f("point_strength");
        const size_t maxPts = std::min<size_t>(100000, (size_t)std::max(1.0, kStampBudget * W * H / stampCost(r)));
        if (g->pointCount() > maxPts) s.skipped += (long long)(g->pointCount() - maxPts);
        for (size_t i = 0; i < g->pointCount() && i < maxPts; ++i) {
            if ((i & 255) == 255 && ctx.cancelled()) ctx.fail("cancelled");
            const Vec3 q = g->P(i);
            const float u = 0.5f + q.x / std::max(area.x, 1e-6f);
            const float v = xz ? 0.5f + q.z / std::max(area.y, 1e-6f) : 0.5f - q.y / std::max(area.y, 1e-6f);
            stamp(s, u * W, v * H, r, strength, wrap, 1);
        }
    }

    // ---- wave equation h_tt + 2 damping h_t = c^2 lap(h), explicit, c dt <= 0.5 px
    const int steps = std::max(1, (int)std::ceil(c * dtFrame / 0.5f));
    const float dt = dtFrame / (float)steps;
    const float k2 = (c * dt) * (c * dt), gd = damping * dt;
    std::vector<float> next((size_t)W * H);
    auto at = [&](const std::vector<float>& f, int x, int y) {
        if (wrap) return f[(size_t)wrapi(y, H) * W + wrapi(x, W)];
        x = clampT(x, 0, W - 1);
        y = clampT(y, 0, H - 1);
        return f[(size_t)y * W + x];
    };
    for (int st = 0; st < steps && dt > 0; ++st) {
        if (ctx.cancelled()) ctx.fail("cancelled");
        parallelFor(0, H, 16, [&](int64_t y0, int64_t y1) {
            for (int y = (int)y0; y < (int)y1; ++y)
                for (int x = 0; x < W; ++x) {
                    const size_t i = (size_t)y * W + x;
                    const float lap = at(s.cur, x - 1, y) + at(s.cur, x + 1, y) + at(s.cur, x, y - 1) + at(s.cur, x, y + 1) - 4 * s.cur[i];
                    next[i] = (2 * s.cur[i] - (1 - gd) * s.prev[i] + k2 * lap) / (1 + gd);
                }
        });
        if (bound == Absorb) { // Mur first-order absorbing boundary
            const float m = (c * dt - 1) / (c * dt + 1);
            for (int y = 0; y < H; ++y) {
                if (W > 1) {
                    next[(size_t)y * W] = s.cur[(size_t)y * W + 1] + m * (next[(size_t)y * W + 1] - s.cur[(size_t)y * W]);
                    next[(size_t)y * W + W - 1] = s.cur[(size_t)y * W + W - 2] + m * (next[(size_t)y * W + W - 2] - s.cur[(size_t)y * W + W - 1]);
                }
            }
            for (int x = 0; x < W; ++x) {
                if (H > 1) {
                    next[(size_t)x] = s.cur[(size_t)W + x] + m * (next[(size_t)W + x] - s.cur[(size_t)x]);
                    next[(size_t)(H - 1) * W + x] = s.cur[(size_t)(H - 2) * W + x] + m * (next[(size_t)(H - 2) * W + x] - s.cur[(size_t)(H - 1) * W + x]);
                }
            }
        }
        for (size_t i = 0; i < next.size(); ++i) {
            float v = next[i];
            if (!std::isfinite(v)) v = 0;
            next[i] = clampT(v, -1e4f, 1e4f);
        }
        s.prev.swap(s.cur);
        s.cur.swap(next);
    }
    if (dt > 0)
        for (size_t i = 0; i < s.cur.size(); ++i) s.vel[i] = (s.cur[i] - s.prev[i]) / dt;
}

void cookRipple(CookContext& ctx) {
    const int W = clampT(ctx.i("width"), 8, 2048), H = clampT(ctx.i("height"), 8, 2048);
    const int startFrame = (int)std::lround(clampT(ctx.f("start_frame"), -1e6f, 1e6f));
    const RippleState& s = simulate<RippleState>(
        ctx, startFrame,
        [&](RippleState& st) {
            st.w = W;
            st.h = H;
            st.cur.assign((size_t)W * H, 0.0f);
            st.prev.assign((size_t)W * H, 0.0f);
            st.vel.assign((size_t)W * H, 0.0f);
        },
        [&](RippleState& st, int frame) { stepRipple(ctx, st, frame); });
    if (s.skipped > 0)
        ctx.warn(std::to_string(s.skipped) + " rain drop / point stamp(s) were left out: one frame may stamp at most " + std::to_string((int)kStampBudget) +
                 " x the image area (and 100000 drops); lower drop_rate, drop_radius or point_radius");
    const float scale = ctx.f("output_scale");
    auto img = std::make_shared<Image>(W, H);
    auto vel = std::make_shared<Image>(W, H);
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) {
            const size_t i = (size_t)y * W + x;
            const float v = 0.5f + s.cur[i] * scale;
            img->set(x, y, Vec4(v, v, v, 1.0f));
            vel->set(x, y, Vec4(s.vel[i], s.vel[i], s.vel[i], 1.0f));
        }
    ctx.setOutput(0, img);
    ctx.setOutput(1, vel);
}

NodeTypeDef makeRipple() {
    NodeTypeDef d;
    d.name = "sim.ripple";
    d.label = "Ripple (2D Waves)";
    d.category = "Simulation";
    d.description =
        "2D water-surface wave simulation on a height field: random rain drops, moving emitters from an image (bright = pushed "
        "down) or from points, damping and reflecting / absorbing / periodic (tileable) borders. Outputs the height (0.5 + h * "
        "output_scale) for img.normalmap and flipbooks (rain ripples, water impacts) and the vertical velocity.";
    d.inputs = {imageIn("source", true), geoIn("points", true)};
    d.inputs[0].help = "Moving emitter image: luminance pushes the water down (animated input = moving object).";
    d.inputs[1].help = "Points that push the water down at their position every frame (mapped with point_plane / point_area).";
    d.outputs = {imageOut("height"), imageOut("velocity")};
    d.params = {
        P::Int("width", 256).hardRange(8, 2048).tip("Simulation and output width in pixels."),
        P::Int("height", 256).hardRange(8, 2048).tip("Simulation and output height in pixels."),
        P::Float("start_frame", 0).range(0, 100).tip("Frame at which the water is flat."),
        P::Float("time_scale", 1).hardRange(0, 10).tip("Simulated seconds per real second."),
        P::Float("wave_speed", 0.3).range(0, 2).minHard(0).tip("Wave speed in image widths per second."),
        P::Float("damping", 0.5).range(0, 10).minHard(0).tip("Amplitude decay rate per second (0 = waves never fade)."),
        P::Menu("boundary", {"reflect", "absorb", "wrap"}, 2).tip("reflect = waves bounce off the borders; absorb = they leave; wrap = periodic (tileable)."),
        P::Float("drop_rate", 6).range(0, 100).minHard(0).tip("Rain drops per second at random positions."),
        P::Float("drop_radius", 0.02).hardRange(0, 0.5).tip("Drop radius in UV units (fraction of the width). The drops of one frame may cover at most 16x the image area (more are left out with a warning)."),
        P::Float("drop_strength", 1).range(0, 5).tip("Depth of the dimple a drop makes (height units)."),
        P::Float("drop_start", 0).range(0, 240).tip("First frame with drops."),
        P::Float("drop_end", 100000).range(0, 240).tip("Last frame with drops."),
        P::Int("seed", 0).range(0, 1000).tip("Random seed for drop positions."),
        P::Float("source_strength", 1).range(0, 5).tip("How deep a white pixel of the source image pushes the water."),
        P::Menu("point_plane", {"xz", "xy"}, 0).tip("World plane the points are projected on (xz = top view, image down = +Z)."),
        P::Vec2("point_area", 2, 2).range(0.01, 100).tip("World size (metres) mapped onto the image, centred on the origin."),
        P::Float("point_radius", 0.02).hardRange(0, 0.5).tip("Radius of the dimple at each point (UV units). The points of one frame may cover at most 16x the image area (more are left out with a warning)."),
        P::Float("point_strength", 1).range(0, 5).tip("Depth of the dimple at each point."),
        P::Float("output_scale", 0.5).range(0, 5).tip("Output height = 0.5 + h * output_scale (use img.normalmap afterwards)."),
    };
    d.time = TimeBehavior::Dependent;
    d.cook = cookRipple;
    return d;
}
VFX_REGISTER_NODE(makeRipple);

} // namespace
} // namespace vfx

// img.pattern — tileable repeating patterns. Spec: docs/spec/07-nodes-image.md (REQ-IMG-012)
#include "nodes/img/img_util.h"

namespace vfx {
namespace {

// Soft inside mask of a signed distance (negative inside), edge width `soft`.
inline float softMask(float d, float soft) { return 1.0f - smoothstep(-soft * 0.5f, soft * 0.5f, d); }

void cookPattern(CookContext& ctx) {
    const std::string& pattern = ctx.s("pattern");
    Vec2 freq = ctx.v2("frequency");
    freq.x = std::clamp(std::round(freq.x), 1.0f, 4096.0f);
    freq.y = std::clamp(std::round(freq.y), 1.0f, 4096.0f);
    if (pattern == "checker") { // an even cell count keeps the alternation continuous across the wrap
        freq.x += std::fmod(freq.x, 2.0f);
        freq.y += std::fmod(freq.y, 2.0f);
    }
    const float th = std::clamp(ctx.f("thickness"), 0.0f, 1.0f);
    const float soft = std::max(0.0f, ctx.f("softness"));
    const float rotation = ctx.f("rotation");
    constexpr float kSqrt3 = 1.7320508f;

    auto img = newImage(ctx);
    fillPixels(*img, [&](int, int, float u, float v) {
        Vec2 q(u, v);
        if (rotation != 0) q = imgutil::rotateScreen(q - Vec2(0.5f), -rotation) + Vec2(0.5f);
        const Vec2 c = q * freq; // cell coordinates
        const Vec2 f(fract(c.x), fract(c.y));
        float m = 0;
        if (pattern == "stripes") {
            m = softMask(std::abs(f.x - 0.5f) - th * 0.5f, soft);
        } else if (pattern == "checker") {
            // per-axis soft square wave (+1 / -1 alternating cells), multiplied
            auto wave = [&](float t) {
                const float x = fract(t * 0.5f) * 2.0f; // 0..2, cell 0 in [0,1)
                const float edge = std::min({x, std::abs(x - 1.0f), 2.0f - x});
                return (x < 1.0f ? 1.0f : -1.0f) * smoothstep(0.0f, soft * 0.5f, edge);
            };
            m = 0.5f + 0.5f * wave(c.x) * wave(c.y);
        } else if (pattern == "grid") {
            const float e = std::min({f.x, 1.0f - f.x, f.y, 1.0f - f.y}); // distance to the nearest cell border
            m = softMask(e - th * 0.5f, soft);
        } else if (pattern == "dots") {
            m = softMask(length(f - Vec2(0.5f)) - th * 0.5f, soft);
        } else if (pattern == "hex") {
            // Pointy hex lattice whose (1, sqrt3) rectangular period is stretched onto one cell.
            const Vec2 p(c.x, c.y * kSqrt3), s(1.0f, kSqrt3);
            const Vec2 c1(std::floor(p.x / s.x) + 0.5f, std::floor(p.y / s.y) + 0.5f);
            const Vec2 c2(std::floor((p.x - 0.5f) / s.x) + 0.5f, std::floor((p.y - 1.0f) / s.y) + 0.5f);
            const Vec2 h1 = p - c1 * s, h2 = p - (c2 + Vec2(0.5f)) * s;
            Vec2 h = dot(h1, h1) < dot(h2, h2) ? h1 : h2;
            h = Vec2(std::abs(h.x), std::abs(h.y));
            const float hexDist = std::max(dot(h, s * 0.5f), h.x); // 0 at the centre, 0.5 on the border
            m = softMask(hexDist - th * 0.5f, soft);
        } else if (pattern == "bricks") {
            const float row = std::floor(c.y);
            const float bx = fract(c.x + (std::fmod(row, 2.0f) != 0 ? 0.5f : 0.0f));
            // Equal mortar width in UV on both axes.
            const float gapY = (1.0f - th) * 0.5f;
            const float gapX = gapY * freq.x / freq.y;
            const float d = std::max(std::abs(bx - 0.5f) - std::max(0.0f, 0.5f - gapX), std::abs(f.y - 0.5f) - (0.5f - gapY));
            m = softMask(d, soft);
        } else { // waves: stripes displaced by a sine along y
            const float x = fract(c.x + 0.25f * std::sin(kTwoPi * c.y));
            m = softMask(std::abs(x - 0.5f) - th * 0.5f, soft);
        }
        return Vec4(m, m, m, 1.0f);
    });
    ctx.setOutput(img);
}

NodeTypeDef makePattern() {
    NodeTypeDef d;
    d.name = "img.pattern";
    d.label = "Pattern";
    d.category = "Image/Generate";
    d.description =
        "Tileable repeating pattern (stripes, checker, grid, dots, hex, bricks, waves). Use it for scrolling energy "
        "stripes, hex shields, grids, debug checkers and as a mask source; tiles seamlessly when rotation is 0.";
    d.outputs = {imageOut()};
    d.params = resolutionParams();
    for (ParamDef p : {
             P::Menu("pattern", {"stripes", "checker", "grid", "dots", "hex", "bricks", "waves"}, 0).tip("Pattern type."),
             P::Vec2("frequency", 8, 8).range(1, 64).tip("Repetitions across the image per axis (rounded to integers; checker to even cell counts)."),
             P::Float("thickness", 0.5).hardRange(0, 1).tip("Relative size of the filled element in its cell (stripe/line width, dot diameter, hex/brick size)."),
             P::Float("softness", 0.02).range(0, 1).minHard(0).tip("Edge softness as a fraction of one cell."),
             P::Float("rotation", 0).range(-180, 180).tip("Rotation in degrees around the image centre (not tileable unless 0)."),
         })
        d.params.push_back(std::move(p));
    d.cook = cookPattern;
    return d;
}
VFX_REGISTER_NODE(makePattern);

} // namespace
} // namespace vfx

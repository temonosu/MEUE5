// img.shape — SDF-based shape masks. Spec: docs/spec/07-nodes-image.md (REQ-IMG-011)
#include "nodes/img/img_util.h"

#include <vector>

namespace vfx {
namespace {

float sdBox(Vec2 p, Vec2 b) {
    const Vec2 d(std::abs(p.x) - b.x, std::abs(p.y) - b.y);
    return length(Vec2(std::max(d.x, 0.0f), std::max(d.y, 0.0f))) + std::min(std::max(d.x, d.y), 0.0f);
}

// Exact signed distance to a closed polygon (negative inside).
float sdPolygon(Vec2 p, const std::vector<Vec2>& v) {
    float d = dot(p - v[0], p - v[0]), s = 1.0f;
    for (size_t i = 0, j = v.size() - 1; i < v.size(); j = i, ++i) {
        const Vec2 e = v[j] - v[i], w = p - v[i];
        const Vec2 b = w - e * saturate(dot(w, e) / dot(e, e));
        d = std::min(d, dot(b, b));
        const bool c1 = p.y >= v[i].y, c2 = p.y < v[j].y, c3 = e.x * w.y > e.y * w.x;
        if ((c1 && c2 && c3) || (!c1 && !c2 && !c3)) s = -s;
    }
    return s * std::sqrt(d);
}

void cookShape(CookContext& ctx) {
    const std::string& shape = ctx.s("shape");
    const Vec2 center = ctx.v2("center");
    const Vec2 size(std::max(std::abs(ctx.v2("size").x), 1e-5f), std::max(std::abs(ctx.v2("size").y), 1e-5f));
    const float softness = std::max(0.0f, ctx.f("softness"));
    const float thickness = std::max(0.0f, ctx.f("thickness"));
    const int sides = std::clamp(ctx.i("sides"), 3, 64);
    const float inner = std::clamp(ctx.f("inner_ratio"), 0.0f, 1.0f);
    const float minSize = std::min(size.x, size.y);
    const float corner = std::clamp(ctx.f("corner_radius"), 0.0f, minSize);
    const float rotation = ctx.f("rotation");
    const Ramp& ramp = ctx.ramp("falloff_ramp");

    // Polygon / star vertices in a unit space (first vertex points up), scaled by `size` later.
    std::vector<Vec2> verts;
    if (shape == "polygon" || shape == "star") {
        const int n = shape == "star" ? sides * 2 : sides;
        for (int k = 0; k < n; ++k) {
            const float a = kTwoPi * (float)k / (float)n;
            const float r = (shape == "star" && (k & 1)) ? inner : 1.0f;
            verts.emplace_back(r * std::sin(a), -r * std::cos(a));
        }
    }

    auto sdf = [&](Vec2 p) -> float {
        if (shape == "circle") return size.x == size.y ? length(p) - size.x : (length(p / size) - 1.0f) * minSize;
        if (shape == "ring") {
            const float c = size.x == size.y ? length(p) - size.x : (length(p / size) - 1.0f) * minSize;
            return std::abs(c) - thickness * 0.5f;
        }
        if (shape == "rect") return sdBox(p, size);
        if (shape == "rounded_rect") return sdBox(p, size - Vec2(corner)) - corner;
        if (shape == "polygon" || shape == "star") return sdPolygon(p / size, verts) * minSize;
        if (shape == "cross") {
            const float hw = thickness * 0.5f;
            return std::min(sdBox(p, Vec2(size.x, hw)), sdBox(p, Vec2(hw, size.y)));
        }
        // capsule: a stadium filling the size box, rounded along its short axis
        const float r = minSize;
        Vec2 q(std::abs(p.x), std::abs(p.y));
        if (size.x >= size.y) q.x = std::max(q.x - (size.x - r), 0.0f);
        else q.y = std::max(q.y - (size.y - r), 0.0f);
        return length(q) - r;
    };

    auto img = newImage(ctx);
    fillPixels(*img, [&](int, int, float u, float v) {
        const Vec2 p = imgutil::rotateScreen(Vec2(u, v) - center, -rotation);
        const float d = sdf(p);
        const float m = 1.0f - smoothstep(-softness * 0.5f, softness * 0.5f, d);
        const float val = ramp.evalFloat(m);
        return Vec4(val, val, val, val);
    });
    ctx.setOutput(img);
}

NodeTypeDef makeShape() {
    NodeTypeDef d;
    d.name = "img.shape";
    d.label = "Shape";
    d.category = "Image/Generate";
    d.description =
        "Anti-aliased shape mask from a signed distance function (circle, ring, rect, polygon, star, cross, capsule): 1 inside, "
        "0 outside, written to RGB and A. Use it for flares, sparks, shockwave rings, particle sprites and masks.";
    d.outputs = {imageOut()};
    d.params = resolutionParams();
    for (ParamDef p : {
             P::Menu("shape", {"circle", "ring", "rect", "rounded_rect", "polygon", "star", "cross", "capsule"}, 0).tip("Shape type."),
             P::Vec2("center", 0.5, 0.5).range(0, 1).tip("Shape centre in UV (0,0 = top-left)."),
             P::Vec2("size", 0.4, 0.4).range(0, 1).tip("Radius / half size in UV per axis (polygon/star: circumradius)."),
             P::Float("softness", 0.02).range(0, 0.5).minHard(0).tip("Width of the smooth edge in UV, centred on the boundary."),
             P::Float("thickness", 0.05).range(0, 0.5).minHard(0).tip("Line width in UV for ring and cross."),
             P::Int("sides", 5).hardRange(3, 64).tip("Number of polygon sides / star points."),
             P::Float("inner_ratio", 0.5).hardRange(0, 1).tip("Star inner radius relative to the outer radius."),
             P::Float("corner_radius", 0.1).range(0, 0.5).minHard(0).tip("Corner radius in UV for rounded_rect."),
             P::Float("rotation", 0).range(-180, 180).tip("Rotation in degrees (counter-clockwise on screen)."),
             P::Ramp("falloff_ramp").tip("Remaps the edge profile (0 outside -> 1 inside), e.g. for a glow falloff."),
         })
        d.params.push_back(std::move(p));
    d.cook = cookShape;
    return d;
}
VFX_REGISTER_NODE(makeShape);

} // namespace
} // namespace vfx

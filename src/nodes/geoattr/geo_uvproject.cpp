// geo.uvproject — planar / cylindrical / spherical UV projection. Spec: docs/spec/06-nodes-geometry.md (REQ-GEO-070)
#include "core/node.h"

namespace vfx {
namespace {

// Projection frame for an axis: u-direction `a`, v-direction `b` (planar) and the axis `h`.
// Planar matches geo.grid: axis y -> u=+x, v=+z; axis z -> u=+x, v=-y; axis x -> u=-z, v=-y.
struct Frame { Vec3 a, b, h; };
Frame frameFor(int axis) {
    switch (axis) {
        case 0: return {Vec3(0, 0, -1), Vec3(0, -1, 0), Vec3(1, 0, 0)};
        case 2: return {Vec3(1, 0, 0), Vec3(0, -1, 0), Vec3(0, 0, 1)};
        default: return {Vec3(1, 0, 0), Vec3(0, 0, 1), Vec3(0, 1, 0)};
    }
}

void cookUVProject(CookContext& ctx) {
    auto g = cloneGeo(ctx.geo(0));
    const int mode = ctx.menu("mode"); // 0 planar, 1 cylindrical, 2 spherical
    const int axis = ctx.menu("axis");
    const bool fit = ctx.b("fit_bounds");
    const bool vertexClass = ctx.menu("class") == 1;
    const Frame fr = frameFor(axis);
    const BBox bb = g->bounds();
    const Vec3 center = fit && bb.valid() ? bb.center() : Vec3(0);

    // Range of the planar coordinates and of the axis coordinate over the bounding box.
    float amin = 0, amax = 0, bmin = 0, bmax = 0, hmin = 0, hmax = 0;
    if (bb.valid()) {
        bool first = true;
        for (size_t i = 0; i < g->pointCount(); ++i) {
            const Vec3 p = g->P(i);
            const float a = dot(p, fr.a), b = dot(p, fr.b), h = dot(p, fr.h);
            if (first) { amin = amax = a; bmin = bmax = b; hmin = hmax = h; first = false; }
            amin = std::min(amin, a); amax = std::max(amax, a);
            bmin = std::min(bmin, b); bmax = std::max(bmax, b);
            hmin = std::min(hmin, h); hmax = std::max(hmax, h);
        }
    }
    auto norm = [](float x, float lo, float hi) { return hi - lo > 1e-12f ? (x - lo) / (hi - lo) : 0.0f; };

    auto project = [&](Vec3 p) -> Vec2 {
        const Vec3 q = p - center;
        if (mode == 0) {
            const float a = dot(p, fr.a), b = dot(p, fr.b);
            return fit ? Vec2(norm(a, amin, amax), norm(b, bmin, bmax)) : Vec2(dot(q, fr.a) + 0.5f, dot(q, fr.b) + 0.5f);
        }
        // Longitude: u = 0 on the +b side of the axis, increasing toward +a (left-to-right seen from outside).
        const float ang = std::atan2(dot(q, fr.a), dot(q, fr.b));
        const float u = wrapf(ang, kTwoPi) / kTwoPi;
        if (mode == 1) {
            const float h = dot(p, fr.h);
            return Vec2(u, fit ? 1.0f - norm(h, hmin, hmax) : 0.5f - dot(q, fr.h)); // v = 0 at the top
        }
        const float r = length(q);
        const float v = r > 1e-12f ? std::acos(clampT(dot(q, fr.h) / r, -1.0f, 1.0f)) / kPi : 0.5f; // 0 at the +axis pole
        return Vec2(u, v);
    };

    if (!vertexClass) {
        Attribute& uv = g->points.addFloat("uv", 2);
        for (size_t i = 0; i < g->pointCount(); ++i) uv.setVec2(i, project(g->P(i)));
    } else {
        Attribute& uv = g->vertices.addFloat("uv", 2);
        for (size_t r = 0; r < g->primCount(); ++r) {
            const int s = g->primStart[r], e = g->primStart[r + 1];
            float umin = 1, umax = 0;
            for (int v = s; v < e; ++v) {
                const Vec2 t = project(g->P((size_t)g->vertexPoint[(size_t)v]));
                uv.setVec2((size_t)v, t);
                umin = std::min(umin, t.x); umax = std::max(umax, t.x);
            }
            // Per-face seam fix for the wrapping projections: keep u continuous across the seam.
            if (mode != 0 && umax - umin > 0.5f)
                for (int v = s; v < e; ++v) {
                    Vec2 t = uv.getVec2((size_t)v);
                    if (t.x < 0.5f) { t.x += 1.0f; uv.setVec2((size_t)v, t); }
                }
        }
    }
    ctx.setOutput(g);
}

NodeTypeDef makeUVProject() {
    NodeTypeDef d;
    d.name = "geo.uvproject";
    d.label = "UV Project";
    d.category = "Geometry/UV";
    d.description =
        "Write a 'uv' attribute by planar, cylindrical or spherical projection along an axis. Planar fits the bounding box to "
        "0-1 (same layout as geo.grid); cylindrical/spherical use longitude for u and height/latitude for v (0 at the top).";
    d.inputs = {geoIn()};
    d.outputs = {geoOut()};
    d.params = {
        P::Menu("mode", {"planar", "cylindrical", "spherical"}, 0).tip("Projection shape."),
        P::Menu("axis", {"x", "y", "z"}, 1).tip("Projection axis (planar: view direction; cylindrical/spherical: the pole axis)."),
        P::Bool("fit_bounds", true).tip("Normalise to the bounding box (0-1) and centre on it. Off: 1 m = 1 UV unit around the origin (uv 0.5 at the origin)."),
        P::Menu("class", {"point", "vertex"}, 0).tip("Write point uv, or vertex uv (wrapping projections then avoid seam stretching per face)."),
    };
    d.cook = cookUVProject;
    return d;
}
VFX_REGISTER_NODE(makeUVProject);

} // namespace
} // namespace vfx

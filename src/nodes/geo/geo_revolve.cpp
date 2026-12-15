// geo.revolve — revolve profile curves around an axis through the origin (lathe).
// Spec: docs/spec/06-nodes-geometry.md §A1 REQ-GEO-022
#include "geo_common.h"

namespace vfx {
namespace {

void cookRevolve(CookContext& ctx) {
    GeometryPtr in = ctx.geo(0);
    const Vec3 axis = geoutil::axisVec(ctx.menu("axis"));
    const int segs = clampT(ctx.i("segments"), 1, 10000);
    const float angle = clampT(ctx.f("angle"), -360.0f, 360.0f) * kDegToRad;
    const float flip = angle < 0 ? -1.0f : 1.0f;
    const Attribute* inCu = in->points.find("curveu");
    if (inCu && inCu->type != AttribType::Float) inCu = nullptr;

    auto g = std::make_shared<Geometry>();
    g->points.matchAttributes(in->points); // profile attributes (Cd, Alpha, ...) are carried to every ring
    Attribute& uv = g->points.addFloat("uv", 2);
    Attribute& N = g->points.addFloat("N", 3);
    for (const geoutil::CurveRef& c : geoutil::curvesOf(*in, true)) {
        std::vector<int> seq = c.pts;
        if (c.closed) seq.push_back(seq[0]);
        const int m = (int)seq.size();
        const std::vector<float> cum = geoutil::arcLengths(*in, seq);
        // Profile normal at angle 0: cross(d(rotation)/dtheta, profile tangent), d/dtheta = axis x p.
        std::vector<Vec3> n0(m);
        for (int k = 0; k < m; ++k) {
            const Vec3 t = normalize(in->P(seq[std::min(k + 1, m - 1)]) - in->P(seq[std::max(k - 1, 0)]));
            Vec3 rd = cross(axis, in->P(seq[k]));
            if (length(rd) < 1e-6f) rd = cross(axis, in->P(seq[k == 0 ? std::min(1, m - 1) : k - 1])); // on the axis
            Vec3 nn = normalize(cross(rd, t)) * flip;
            n0[k] = length(nn) > 0.5f ? nn : (dot(t, axis) > 0 ? -axis : axis);
        }
        const int base = g->addPoints((size_t)(segs + 1) * m);
        for (int i = 0; i <= segs; ++i) {
            const float th = angle * (float)i / segs;
            for (int k = 0; k < m; ++k) {
                const size_t idx = (size_t)base + (size_t)i * m + k;
                g->points.copyElement(in->points, seq[k], idx);
                g->setP(idx, rotateAround(in->P(seq[k]), axis, th));
                N.setVec3(idx, rotateAround(n0[k], axis, th));
                const float v = inCu ? inCu->getFloat(seq[k]) : (cum.back() > 1e-20f ? cum[k] / cum.back() : (float)k / (m - 1));
                uv.setVec2(idx, Vec2((float)i / segs, v));
            }
        }
        for (int i = 0; i < segs; ++i)
            for (int k = 0; k + 1 < m; ++k) {
                const int a = base + i * m + k, b = a + m, bn = b + 1, an = a + 1; // (theta, profile) grid
                if (flip > 0) g->addQuad(a, b, bn, an);
                else g->addQuad(a, an, bn, b);
            }
    }
    ctx.setOutput(g);
}

NodeTypeDef makeRevolve() {
    NodeTypeDef d;
    d.name = "geo.revolve";
    d.label = "Revolve";
    d.category = "Geometry/Curve";
    d.description = "Revolves profile curves around the x, y or z axis through the origin (lathe). uv: u = around (0-1), "
                    "v = profile curveu. A profile running +Y at +X gives outward normals.";
    d.inputs = {geoIn("profile")};
    d.outputs = {geoOut()};
    d.params = {
        P::Menu("axis", {"x", "y", "z"}, 1).tip("Rotation axis through the origin."),
        P::Int("segments", 32).hardRange(1, 10000).tip("Divisions around the axis."),
        P::Float("angle", 360).range(-360, 360).tip("Sweep angle in degrees (right-hand rule around the axis); < 360 leaves an open surface."),
    };
    d.cook = cookRevolve;
    return d;
}
VFX_REGISTER_NODE(makeRevolve);

} // namespace
} // namespace vfx

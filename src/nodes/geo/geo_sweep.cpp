// geo.sweep — ribbon / tube / cross ribbons along curves (sword trails, beams, tornado bands).
// Spec: docs/spec/06-nodes-geometry.md §A1 REQ-GEO-021
#include "geo_common.h"

namespace vfx {
namespace {

void cookSweep(CookContext& ctx) {
    GeometryPtr in = ctx.geo(0);
    const int mode = ctx.menu("mode"); // 0 ribbon, 1 tube, 2 cross
    const float width = ctx.f("width");
    const Ramp& ramp = ctx.ramp("width_ramp");
    const int cols = clampT(ctx.i("columns"), 3, 1024);
    const float twist = ctx.f("twist") * kDegToRad;
    const Vec3 upHint = ctx.v3("up");
    const bool uvLength = ctx.menuIs("uv_mode", "length");
    const float uvScale = ctx.f("uv_scale");

    const Attribute* inCu = in->points.find("curveu");
    const Attribute* inW = in->points.find("width");
    const Attribute* inCd = in->points.find("Cd");
    const Attribute* inA = in->points.find("Alpha");
    if (inCu && inCu->type != AttribType::Float) inCu = nullptr;
    if (inW && inW->type != AttribType::Float) inW = nullptr;
    if (inCd && inCd->type != AttribType::Float) inCd = nullptr;
    if (inA && inA->type != AttribType::Float) inA = nullptr;

    auto g = std::make_shared<Geometry>();
    Attribute& uv = g->points.addFloat("uv", 2);
    Attribute& N = g->points.addFloat("N", 3);
    Attribute& cuOut = g->points.addFloat("curveu", 1);
    Attribute* cd = inCd ? &g->points.addFloat("Cd", inCd->tupleSize) : nullptr;
    Attribute* al = inA ? &g->points.addFloat("Alpha", 1) : nullptr;

    std::vector<Vec3> P, T, Nv, Bv;
    for (const geoutil::CurveRef& c : geoutil::curvesOf(*in, true)) {
        std::vector<int> seq = c.pts;
        if (c.closed) seq.push_back(seq[0]); // closed loops get a duplicated seam row
        const size_t n = seq.size();
        P.clear();
        for (int p : seq) P.push_back(in->P(p));
        geoutil::transportFrames(P, false, upHint, T, Nv, Bv);
        const std::vector<float> cum = geoutil::arcLengths(*in, seq);
        const float L = cum.back();

        // One "strip" is a grid of n rows x (cols+1) points; ribbon = 1 strip of 2 columns, cross = 2 strips, tube = 1 ring strip.
        const int strips = mode == 2 ? 2 : 1;
        const int ncol = mode == 1 ? cols + 1 : 2;
        for (int s = 0; s < strips; ++s) {
            const int base = g->addPoints(n * ncol);
            for (size_t k = 0; k < n; ++k) {
                const float ratio = L > 1e-20f ? cum[k] / L : (float)k / (float)(n - 1);
                const float cu = inCu ? inCu->getFloat(seq[k]) : ratio;
                const float w = width * ramp.evalFloat(cu) * (inW ? inW->getFloat(seq[k]) : 1.0f);
                const float ang = twist * ratio;
                const Vec3 side = rotateAround(Nv[k], T[k], ang), up = rotateAround(Bv[k], T[k], ang); // side = cross(T, up)
                const float u = uvLength ? cum[k] * uvScale : ratio;
                for (int col = 0; col < ncol; ++col) {
                    const size_t idx = (size_t)base + k * ncol + col;
                    Vec3 off, nrm;
                    if (mode == 1) {
                        const float ph = kTwoPi * (float)col / cols;
                        nrm = side * std::cos(ph) + up * std::sin(ph);
                        off = nrm * (0.5f * w);
                    } else {
                        const Vec3 dir = s == 0 ? side : up;
                        off = dir * (w * ((float)col - 0.5f));
                        nrm = s == 0 ? up : -side; // face normal of the strip (see winding below)
                    }
                    g->setP(idx, P[k] + off);
                    N.setVec3(idx, nrm);
                    uv.setVec2(idx, Vec2(u, mode == 1 ? (float)col / cols : (float)col));
                    cuOut.setFloat(idx, cu);
                    if (cd) cd->copyFrom(*inCd, seq[k], idx);
                    if (al) al->copyFrom(*inA, seq[k], idx);
                }
            }
            for (size_t k = 0; k + 1 < n; ++k)
                for (int col = 0; col + 1 < ncol; ++col) {
                    const int a = base + (int)k * ncol + col, b = a + 1, an = a + ncol, bn = an + 1;
                    // Ribbon: cross(offset dir, T) = up (strip 0) / -side (strip 1). Tube: cross(T, d/dphi) = outward.
                    if (mode == 1) g->addQuad(a, an, bn, b);
                    else g->addQuad(a, b, bn, an);
                }
        }
    }
    ctx.setOutput(g);
}

NodeTypeDef makeSweep() {
    NodeTypeDef d;
    d.name = "geo.sweep";
    d.label = "Sweep";
    d.category = "Geometry/Curve";
    d.description = "Builds a ribbon (faces `up`), tube or cross ribbons along every curve using parallel-transport frames. "
                    "Width = width x width_ramp(curveu) x point `width`. uv: u along the curve, v across. Carries Cd, Alpha, curveu.";
    d.inputs = {geoIn("curve")};
    d.outputs = {geoOut()};
    d.params = {
        P::Menu("mode", {"ribbon", "tube", "cross"}, 0).tip("ribbon: flat strip; tube: round tube (width = diameter); cross: two perpendicular ribbons."),
        P::Float("width", 0.2).range(0, 2).tip("Ribbon width / tube diameter in metres."),
        P::Ramp("width_ramp", Ramp::constant(1)).tip("Width multiplier over curveu (0 = start, 1 = end)."),
        P::Int("columns", 8).hardRange(3, 1024).tip("Divisions around the tube (tube mode).").showIf("mode==tube"),
        P::Float("twist", 0).range(-1080, 1080).tip("Total twist around the curve over its whole length, in degrees."),
        P::Vec3("up", 0, 1, 0).range(-1, 1).tip("Up hint for the first frame; the ribbon's face normal starts along it."),
        P::Menu("uv_mode", {"normalized", "length"}, 0).tip("normalized: u = 0-1 along each curve; length: u = arc length x uv_scale (tiling)."),
        P::Float("uv_scale", 1).range(0, 10).tip("Multiplier for u in length mode (repeats per metre)."),
    };
    d.cook = cookSweep;
    return d;
}
VFX_REGISTER_NODE(makeSweep);

} // namespace
} // namespace vfx

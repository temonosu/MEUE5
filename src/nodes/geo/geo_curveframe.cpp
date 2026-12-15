// geo.curveframe — parallel-transport frames (tangent, N, up) on curve points.
// Spec: docs/spec/06-nodes-geometry.md §A1 REQ-GEO-020
#include "geo_common.h"

namespace vfx {
namespace {

void cookCurveFrame(CookContext& ctx) {
    GeometryPtr in = ctx.geo(0);
    const std::string& tname = ctx.s("tangent_attribute");
    if (tname == "P" || tname == "N" || tname == "up") ctx.fail("tangent_attribute cannot be '" + tname + "'; use e.g. \"tangentu\"");
    auto g = cloneGeo(in);
    Attribute* T = tname.empty() ? nullptr : &g->points.addFloat(tname, 3);
    Attribute& N = g->points.addFloat("N", 3);
    Attribute& B = g->points.addFloat("up", 3);
    const Vec3 up = ctx.v3("up");
    std::vector<Vec3> P, t, n, b;
    for (const geoutil::CurveRef& c : geoutil::curvesOf(*in, true)) {
        P.clear();
        for (int p : c.pts) P.push_back(in->P(p));
        geoutil::transportFrames(P, c.closed, up, t, n, b);
        for (size_t k = 0; k < c.pts.size(); ++k) {
            if (T) T->setVec3(c.pts[k], t[k]);
            N.setVec3(c.pts[k], n[k]);
            B.setVec3(c.pts[k], b[k]);
        }
    }
    ctx.setOutput(g);
}

NodeTypeDef makeCurveFrame() {
    NodeTypeDef d;
    d.name = "geo.curveframe";
    d.label = "Curve Frame";
    d.category = "Geometry/Curve";
    d.description = "Adds an orthonormal rotation-minimising (parallel transport) frame to every curve point: tangent, "
                    "N = cross(tangent, up) and up (binormal). Straight curves get no twist.";
    d.inputs = {geoIn()};
    d.outputs = {geoOut()};
    d.params = {
        P::Vec3("up", 0, 1, 0).range(-1, 1).tip("Up hint for the first point of each curve (made perpendicular to the tangent)."),
        P::String("tangent_attribute", "tangentu").tip("Point vec3 attribute that receives the unit tangent (empty = do not write)."),
    };
    d.cook = cookCurveFrame;
    return d;
}
VFX_REGISTER_NODE(makeCurveFrame);

} // namespace
} // namespace vfx

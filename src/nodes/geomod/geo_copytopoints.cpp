// geo.copytopoints — instance geometry onto points (N/up orientation, pscale). Spec: docs/spec/06-nodes-geometry.md
#include "nodes/base/geo_accumulator.h"
#include "nodes/geomod/geomod_util.h"

namespace vfx {
namespace {

// Rotation that maps +Y onto n; `up` (if non-zero and not parallel) fixes the roll so +Z leans toward it.
Mat4 orientY(Vec3 n, Vec3 up) {
    n = normalize(n);
    if (length2(n) == 0) return Mat4::identity();
    Vec3 x, z;
    const Vec3 upPerp = up - n * dot(up, n);
    if (length2(upPerp) > 1e-12f) {
        z = normalize(upPerp);
        x = cross(n, z);
    } else {
        // Minimal rotation from +Y to n.
        const Vec3 y(0, 1, 0);
        const float c = clampT(dot(y, n), -1.0f, 1.0f);
        if (c > 1 - 1e-7f) return Mat4::identity();
        if (c < -1 + 1e-7f) return Mat4::rotateAxis(Vec3(1, 0, 0), kPi);
        return Mat4::rotateAxis(normalize(cross(y, n)), std::acos(c));
    }
    Mat4 m;
    for (int k = 0; k < 3; ++k) { m.at(k, 0) = x[k]; m.at(k, 1) = n[k]; m.at(k, 2) = z[k]; }
    return m;
}

void cookCopyToPoints(CookContext& ctx) {
    GeometryPtr src = ctx.geo(0), tgt = ctx.geo(1);
    const bool usePscale = ctx.b("use_pscale"), useOrient = ctx.b("use_orientation");
    const Attribute* pscale = tgt->points.find("pscale");
    const Attribute* N = tgt->points.find("N");
    const Attribute* up = tgt->points.find("up");
    if (pscale && pscale->type != AttribType::Float) pscale = nullptr;
    if (N && (N->type != AttribType::Float || N->tupleSize != 3)) N = nullptr;
    if (up && (up->type != AttribType::Float || up->tupleSize != 3)) up = nullptr;

    // Template: the source plus copynum and the transferred attributes.
    Geometry tmpl = *src;
    tmpl.points.addInt("copynum", 0);
    std::vector<std::pair<Attribute*, const Attribute*>> transfer;
    for (const std::string& name : geomod::splitNames(ctx.s("transfer"))) {
        const Attribute* a = tgt->points.find(name);
        if (!a || name == "P") continue; // silently skip attributes the points do not have
        Attribute& d = tmpl.points.add(name, a->type, a->tupleSize, a->defF);
        transfer.push_back({&d, a});
    }
    const size_t n = tgt->pointCount();
    if (const std::string err = copyLimitError((double)n, *src); !err.empty()) ctx.fail(err);

    auto out = std::make_shared<Geometry>();
    out->points.matchAttributes(tmpl.points);
    out->vertices.matchAttributes(tmpl.vertices);
    out->prims.matchAttributes(tmpl.prims);
    out->detail = src->detail;
    GeoAccumulator acc;
    for (size_t i = 0; i < n; ++i) {
        if ((i & 255) == 0 && ctx.cancelled()) ctx.fail("cancelled");
        float s = (usePscale && pscale) ? pscale->getFloat(i) : 1.0f;
        if (std::abs(s) < 1e-6f) s = s < 0 ? -1e-6f : 1e-6f; // keep the normal matrix invertible
        Mat4 rot = Mat4::identity();
        if (useOrient && N) rot = orientY(N->getVec3(i), up ? up->getVec3(i) : Vec3(0));
        const Mat4 m = Mat4::translate(tgt->P(i)) * rot * Mat4::scale(Vec3(s));
        auto piece = std::make_shared<Geometry>(tmpl);
        Geometry& copy = *piece;
        if (s != 1.0f || useOrient) copy.transform(m);
        else for (size_t p = 0; p < copy.pointCount(); ++p) copy.setP(p, copy.P(p) + tgt->P(i));
        Attribute& cn = *copy.points.find("copynum");
        std::fill(cn.i.begin(), cn.i.end(), (int32_t)i);
        for (auto& [d, a] : transfer) {
            Attribute& dc = *copy.points.find(d->name);
            for (size_t p = 0; p < copy.pointCount(); ++p) dc.copyFrom(*a, i, p);
        }
        acc.add(std::move(piece));
    }
    acc.finishInto(*out);
    ctx.setOutput(out);
}

NodeTypeDef makeCopyToPoints() {
    NodeTypeDef d;
    d.name = "geo.copytopoints";
    d.label = "Copy to Points";
    d.category = "Geometry/Generate";
    d.description = "Copy the first input onto every point of the second. +Y is aligned to the point's N (roll from up), "
                    "scaled by pscale; listed attributes are transferred from the points and int copynum is written. "
                    "Fails when the output would exceed 5,000,000 points or 20,000,000 vertices.";
    d.inputs = {geoIn("geometry"), geoIn("points")};
    d.outputs = {geoOut()};
    d.params = {
        P::Bool("use_pscale", true).tip("Scale each copy uniformly by the point's pscale attribute."),
        P::Bool("use_orientation", true).tip("Rotate each copy so its +Y axis follows the point's N (and up for roll)."),
        P::String("transfer", "Cd Alpha").tip("Space separated point attributes copied from each target point onto its copy."),
    };
    d.cook = cookCopyToPoints;
    return d;
}
VFX_REGISTER_NODE(makeCopyToPoints);

} // namespace
} // namespace vfx

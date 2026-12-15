// geo.array — linear or radial copies of the input with point int copynum.
// Spec: docs/spec/06-nodes-geometry.md §A1 REQ-GEO-029
#include "geo_common.h"
#include "nodes/base/geo_accumulator.h"

namespace vfx {
namespace {

void cookArray(CookContext& ctx) {
    GeometryPtr in = ctx.geo(0);
    const int count = clampT(ctx.i("count"), 0, 100000);
    const bool radial = ctx.menuIs("mode", "radial");
    const float scale = std::max(1e-4f, ctx.f("scale"));
    const int ax = ctx.menu("axis");
    const Mat4 step = Mat4::trs(ctx.v3("translate"), ctx.v3("rotate"), Vec3(scale));
    const Mat4 offset = Mat4::translate(geoutil::axisPerp(ax) * ctx.f("radius"));

    if (const std::string err = copyLimitError(count, *in); !err.empty()) ctx.fail(err);
    auto g = std::make_shared<Geometry>();
    GeoAccumulator acc;
    Mat4 m; // linear: step^k (cumulative)
    for (int k = 0; k < count; ++k) {
        if (ctx.cancelled()) ctx.fail("cancelled");
        auto c = cloneGeo(in);
        Attribute& cn = c->points.addInt("copynum");
        std::fill(cn.i.begin(), cn.i.end(), k);
        if (radial) {
            const float s = std::pow(scale, (float)k);
            c->transform(Mat4::rotateAxis(geoutil::axisVec(ax), kTwoPi * (float)k / count) * offset * Mat4::scale(Vec3(s)));
        } else {
            c->transform(m);
            m = step * m;
        }
        acc.add(std::move(c));
    }
    acc.finishInto(*g);
    ctx.setOutput(g);
}

NodeTypeDef makeArray() {
    NodeTypeDef d;
    d.name = "geo.array";
    d.label = "Array";
    d.category = "Geometry/Modify";
    d.description = "Copies the input count times. linear: each copy applies translate/rotate/scale once more than the previous; "
                    "radial: copies around the axis at equal angles, radius away from it. Writes point int copynum.";
    d.inputs = {geoIn()};
    d.outputs = {geoOut()};
    d.params = {
        P::Menu("mode", {"linear", "radial"}, 0).tip("linear: cumulative transform per copy; radial: evenly spaced around an axis."),
        P::Int("count", 5).hardRange(0, 100000).tip("Number of copies (including the first, untransformed one in linear mode). Fails when the output would exceed 5,000,000 points or 20,000,000 vertices."),
        P::Vec3("translate", 1, 0, 0).range(-10, 10).tip("Offset between consecutive copies (linear).").showIf("mode==linear"),
        P::Vec3("rotate", 0, 0, 0).range(-180, 180).tip("Rotation between consecutive copies in degrees, XYZ order (linear).").showIf("mode==linear"),
        P::Float("scale", 1).range(0, 2).minHard(0).tip("Uniform scale multiplier per copy (cumulative)."),
        P::Float("radius", 1).range(0, 10).tip("Distance of the copies from the axis (radial).").showIf("mode==radial"),
        P::Menu("axis", {"x", "y", "z"}, 1).tip("Axis to rotate around (radial).").showIf("mode==radial"),
    };
    d.cook = cookArray;
    return d;
}
VFX_REGISTER_NODE(makeArray);

} // namespace
} // namespace vfx

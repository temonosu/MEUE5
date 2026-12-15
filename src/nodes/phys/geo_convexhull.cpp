// geo.convexhull — convex hull of the input points (whole input or per piece). Spec: docs/spec/17-rigid-bodies.md §3.2
#include "core/node.h"
#include "nodes/phys/jolt_common.h"
#include "nodes/phys/rbd_pieces.h"

namespace vfx {
namespace {

void cookConvexHull(CookContext& ctx) {
#if VFX_HAVE_JOLT
    GeometryPtr in = ctx.geo(0);
    const bool perPiece = ctx.b("per_piece");
    const float tol = std::max(ctx.f("tolerance"), 0.0f);
    auto out = std::make_shared<Geometry>();
    Attribute& pPiece = out->points.addInt("piece", 0);
    Attribute& rPiece = out->prims.addInt("piece", 0);
    (void)pPiece;
    (void)rPiece;

    // Groups of input points: everything, or one group per piece.
    std::vector<std::vector<int>> groups;
    std::vector<int> values;
    rbd::PieceSet ps;
    const Geometry* src = in.get();
    if (perPiece) {
        ps = rbd::buildPieces(*in);
        src = ps.geo.get();
        groups = ps.points;
        values = ps.value;
    } else {
        groups.emplace_back(in->pointCount());
        for (size_t i = 0; i < in->pointCount(); ++i) groups[0][i] = (int)i;
        values.push_back(0);
    }
    size_t skipped = 0;
    std::string lastError;
    std::vector<Vec3> pts;
    for (size_t gi = 0; gi < groups.size(); ++gi) {
        if (ctx.cancelled()) ctx.fail("cancelled");
        pts.clear();
        for (int p : groups[gi]) pts.push_back(src->P((size_t)p));
        rbd::Hull h;
        std::string err;
        if (pts.empty()) continue;
        if (!rbd::buildHull(pts, tol, h, err)) {
            ++skipped;
            lastError = err;
            continue;
        }
        std::vector<int> map(pts.size(), -1);
        for (int v : h.vertices) {
            map[(size_t)v] = out->addPoint(pts[(size_t)v]);
            out->points.find("piece")->i.back() = values[gi];
        }
        std::vector<int> idx;
        for (const auto& f : h.faces) {
            idx.clear();
            for (int v : f) idx.push_back(map[(size_t)v]);
            const int r = out->addPrim(idx, true);
            out->prims.find("piece")->i[(size_t)r] = values[gi];
        }
    }
    if (skipped) {
        const bool all = skipped == groups.size();
        ctx.warn(std::to_string(skipped) + (perPiece ? " piece(s)" : " input") + " skipped: " + lastError +
                 (all && !perPiece ? " (a hull needs at least 4 points that are not coplanar)" : ""));
    }
    if (!perPiece) {
        out->points.remove("piece");
        out->prims.remove("piece");
    }
    out->computePointNormals();
    ctx.setOutput(out);
#else
    ctx.fail("geo.convexhull needs Jolt Physics: VFXTool was built with VFX_BUILD_PHYS=OFF; rebuild with -DVFX_BUILD_PHYS=ON");
#endif
}

NodeTypeDef makeConvexHull() {
    NodeTypeDef d;
    d.name = "geo.convexhull";
    d.label = "Convex Hull";
    d.category = "Geometry/Fracture";
    d.description = "Closed convex hull of the input points (coplanar triangles merged into polygons, outward normals), for the whole "
                    "input or per piece (prim/point piece attribute, else connected components). Shows the collision shapes "
                    "sim.rigidbody uses and gives convex proxies of fracture pieces.";
    d.inputs = {geoIn()};
    d.outputs = {geoOut()};
    d.params = {
        P::Bool("per_piece", false).tip("One hull per piece (prim or point int 'piece', else connected components) instead of one for all points."),
        P::Float("tolerance", 0.0001).range(0, 0.01).minHard(0).tip("Points closer than this to the hull (metres) are dropped; larger values give simpler hulls."),
    };
    d.cook = cookConvexHull;
    return d;
}
VFX_REGISTER_NODE(makeConvexHull);

} // namespace
} // namespace vfx

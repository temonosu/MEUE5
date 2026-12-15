// vol.frommesh — triangle mesh -> signed distance / occupancy / unsigned distance volume.
// Spec: docs/spec/20-liquids.md §3 REQ-LIQUID-020
#include "core/node.h"
#include "nodes/liquid/liquid_common.h"

namespace vfx {
namespace {

constexpr int kMaxAxis = 256;

void cookFromMesh(CookContext& ctx) {
    GeometryPtr geo = ctx.geo(0);
    VolumePtr ref = ctx.volume(1);
    const liquid::TriMesh mesh = liquid::trianglesOf(*geo);
    const bool occupancy = ctx.menuIs("mode", "occupancy");
    const bool unsignedMode = ctx.menuIs("mode", "unsigned");
    const float band = std::max(0.0f, ctx.f("band"));

    std::shared_ptr<Volume> vol;
    if (ref && !ref->empty()) {
        if (ref->nx > kMaxAxis || ref->ny > kMaxAxis || ref->nz > kMaxAxis)
            ctx.fail("reference volume is larger than 256 voxels per axis; resample it first (vol.resample)");
        vol = std::make_shared<Volume>(ref->nx, ref->ny, ref->nz, 1, ref->bmin, ref->bmax);
    } else {
        BBox b;
        for (const auto& t : mesh.t)
            for (int k = 0; k < 3; ++k) b.expand(mesh.v[(size_t)t[k]]);
        if (!b.valid()) {
            for (size_t i = 0; i < geo->pointCount(); ++i) b.expand(geo->P(i));
            if (!b.valid()) b.expand(Vec3(0));
        }
        const float pad = std::max(0.0f, ctx.f("padding"));
        Vec3 lo = b.min - Vec3(pad), hi = b.max + Vec3(pad);
        for (int a = 0; a < 3; ++a)
            if (!std::isfinite(lo[a]) || !std::isfinite(hi[a]) || hi[a] - lo[a] > 1e6f) ctx.fail("mesh bounds are not finite or larger than 1e6 m; check the input positions");
        if (length(hi - lo) < 1e-6f) { lo -= Vec3(0.05f); hi += Vec3(0.05f); }
        vol = liquid::cubicGrid(lo, hi, clampT(ctx.i("resolution"), 1, kMaxAxis));
    }
    if (mesh.empty()) ctx.warn("input has no triangles (polygons): the volume is 'outside' everywhere");
    const bool ok = liquid::meshToDistance(mesh, *vol, unsignedMode ? liquid::DistanceMode::Unsigned : liquid::DistanceMode::Signed, band,
                                           [&]() { return ctx.cancelled(); });
    if (!ok) ctx.fail("cancelled");
    if (occupancy) {
        const Vec3 cs = vol->cellSize();
        const float h = std::max(cs.x, std::max(cs.y, cs.z));
        for (float& v : vol->data) v = saturate(0.5f - v / h);
        vol->name = "occupancy";
    } else {
        vol->name = unsignedMode ? "distance" : "sdf";
    }
    ctx.setOutput(vol);
}

NodeTypeDef makeFromMesh() {
    NodeTypeDef d;
    d.name = "vol.frommesh";
    d.label = "Volume From Mesh";
    d.category = "Volume/Generate";
    d.description =
        "Convert a triangle mesh into a signed distance field (negative inside, metres), a 0-1 occupancy volume or an unsigned "
        "distance. The sign uses winding numbers along x/y/z rays (majority vote), exact for closed meshes of any orientation; "
        "open meshes get a best-effort sign (use mode unsigned for them). Colliders and emitters for sim.liquid, volume shapes.";
    d.inputs = {geoIn("geometry"), volumeIn("reference", true)};
    d.inputs[1].help = "Optional volume whose grid (bounds and resolution) the result uses.";
    d.outputs = {volumeOut()};
    d.params = {
        P::Int("resolution", 64).hardRange(1, kMaxAxis).tip("Voxels along the longest axis of the mesh bounds + padding (cubic voxels, max 256)."),
        P::Float("padding", 0.1).range(0, 2).minHard(0).tip("Extra space around the mesh bounds on every side (metres)."),
        P::Menu("mode", {"sdf", "occupancy", "unsigned"}, 0)
            .tip("sdf = signed distance (negative inside); occupancy = saturate(0.5 - sdf / voxel), keeps the volume; unsigned = distance to the surface."),
        P::Float("band", 0).range(0, 1).minHard(0).tip("0 = exact distance everywhere; > 0 = clamp |distance| to this many metres (faster)."),
    };
    d.cook = cookFromMesh;
    return d;
}
VFX_REGISTER_NODE(makeFromMesh);

} // namespace
} // namespace vfx

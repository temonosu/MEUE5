// geo.isosurface — scalar volume -> watertight iso-surface mesh (marching cubes).
// Spec: docs/spec/20-liquids.md §3 REQ-LIQUID-021
#include "core/node.h"
#include "nodes/liquid/liquid_common.h"

namespace vfx {
namespace {

void cookIsosurface(CookContext& ctx) {
    VolumePtr vol = ctx.volume(0);
    if (vol->empty()) {
        ctx.setOutput(std::make_shared<Geometry>());
        return;
    }
    if (vol->components != 1) ctx.fail("geo.isosurface needs a scalar volume; convert vectors first (vol.math operation length)");
    liquid::IsoOptions opt;
    opt.iso = ctx.f("iso");
    opt.insideAbove = ctx.menuIs("inside", "above");
    opt.closeBoundary = ctx.b("close_boundary");
    opt.normals = ctx.menu("normals");
    auto g = std::make_shared<Geometry>();
    if (!liquid::isosurface(*vol, opt, *g, [&]() { return ctx.cancelled(); })) ctx.fail("cancelled");
    ctx.setOutput(g);
}

NodeTypeDef makeIsosurface() {
    NodeTypeDef d;
    d.name = "geo.isosurface";
    d.label = "Iso Surface";
    d.category = "Geometry/Volume";
    d.description =
        "Mesh the iso-surface of a scalar volume with marching cubes (voxel centres as lattice). The mesh is watertight and "
        "oriented outwards (from inside to outside), vertices are shared, N comes from the field gradient. Use inside = below "
        "with iso 0 for signed distance fields (vol.frommesh, sim.liquid surface) and above for density / occupancy.";
    d.inputs = {volumeIn("volume")};
    d.outputs = {geoOut()};
    d.params = {
        P::Float("iso", 0.5).range(-1, 1).tip("Iso level: the surface is where the volume equals this value."),
        P::Menu("inside", {"above", "below"}, 0).tip("above = values greater than iso are inside (density); below = values less than iso (signed distance)."),
        P::Bool("close_boundary", true).tip("Treat everything outside the grid as outside, so shapes touching the grid border are closed."),
        P::Menu("normals", {"gradient", "face", "none"}, 0).tip("gradient = smooth normals from the field; face = area-weighted face normals; none = no N."),
    };
    d.cook = cookIsosurface;
    return d;
}
VFX_REGISTER_NODE(makeIsosurface);

} // namespace
} // namespace vfx

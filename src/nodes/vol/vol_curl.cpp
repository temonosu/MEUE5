// vol.curl — curl of a vector volume. Spec: docs/spec/08-nodes-sim-volume.md REQ-VOL-013
#include "nodes/vol/vol_common.h"

namespace vfx {
namespace {
using namespace volnode;

void cookCurl(CookContext& ctx) {
    VolumePtr in = ctx.volume(0);
    requireVector(ctx, in, "vol.curl input");
    auto out = gridLike(*in, 3);
    fillVoxels(*out, [&](int x, int y, int z, Vec3) {
        const Vec3 dx = derivative(*in, x, y, z, 0), dy = derivative(*in, x, y, z, 1), dz = derivative(*in, x, y, z, 2);
        // curl v = (dvz/dy - dvy/dz, dvx/dz - dvz/dx, dvy/dx - dvx/dy), right-handed
        return Vec3(dy.z - dz.y, dz.x - dx.z, dx.y - dy.x);
    });
    ctx.setOutput(out);
}

NodeTypeDef makeCurl() {
    NodeTypeDef d;
    d.name = "vol.curl";
    d.label = "Volume Curl";
    d.category = "Volume/Operate";
    d.description =
        "Curl (rotation) of a vector field using central differences. Turns any vector field into a divergence-free swirl "
        "field (e.g. the curl of vol.gradient output is zero, the curl of a noise field is curl noise), or measures vorticity.";
    d.inputs = {volumeIn()};
    d.outputs = {volumeOut()};
    d.cook = cookCurl;
    return d;
}
VFX_REGISTER_NODE(makeCurl);

} // namespace
} // namespace vfx

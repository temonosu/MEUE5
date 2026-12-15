// geo.pointcloud — uniformly distributed random points in (or on) a simple shape.
// Spec: docs/spec/06-nodes-geometry.md §A1 REQ-GEO-031
#include "core/hash.h"
#include "geo_common.h"

namespace vfx {
namespace {

void cookPointCloud(CookContext& ctx) {
    const int shape = ctx.menu("shape"); // box, sphere, sphere_surface, disk, ring
    const int count = clampT(ctx.i("count"), 0, 10000000);
    const Vec3 h = vmax(ctx.v3("size"), Vec3(0)) * 0.5f, center = ctx.v3("center");
    const uint32_t seed = (uint32_t)ctx.i("seed");

    auto g = std::make_shared<Geometry>();
    g->addPoints(count);
    Attribute& id = g->points.addInt("id");
    Attribute* N = shape == 2 ? &g->points.addFloat("N", 3) : nullptr;
    for (int k = 0; k < count; ++k) {
        const float a = rand01(k, seed, 0), b = rand01(k, seed, 1), c = rand01(k, seed, 2);
        Vec3 p;
        switch (shape) {
            case 0: p = Vec3(a * 2 - 1, b * 2 - 1, c * 2 - 1) * h; break;
            case 1:
            case 2: {
                const float z = 2 * a - 1, phi = kTwoPi * b, s = std::sqrt(std::max(0.0f, 1 - z * z));
                const Vec3 dir(s * std::cos(phi), z, s * std::sin(phi)); // uniform direction
                const float r = shape == 1 ? std::cbrt(c) : 1.0f;    // uniform in the ball
                p = dir * h * r;
                if (N) N->setVec3(k, normalize(h.x > 0 && h.y > 0 && h.z > 0 ? dir / h : dir));
                break;
            }
            case 3:
            case 4: {
                const float phi = kTwoPi * a, r = shape == 3 ? std::sqrt(b) : 1.0f;
                p = Vec3(std::cos(phi) * h.x * r, 0, std::sin(phi) * h.z * r); // XZ plane
                break;
            }
        }
        g->setP(k, center + p);
        id.i[k] = k;
    }
    ctx.setOutput(g);
}

NodeTypeDef makePointCloud() {
    NodeTypeDef d;
    d.name = "geo.pointcloud";
    d.label = "Point Cloud";
    d.category = "Geometry/Primitive";
    d.description = "Uniform random points inside a box, sphere or disk, or on a sphere surface or ring (disk/ring lie in XZ). "
                    "size is the full extent (diameter). Writes point int id; sphere_surface also writes N.";
    d.outputs = {geoOut("points")};
    d.params = {
        P::Menu("shape", {"box", "sphere", "sphere_surface", "disk", "ring"}, 1).tip("Region to fill: volume (box, sphere), surface (sphere_surface, disk) or outline (ring)."),
        P::Int("count", 1000).hardRange(0, 10000000).tip("Number of points."),
        P::Vec3("size", 1, 1, 1).range(0, 10).tip("Full extent along X, Y, Z (diameters for sphere / disk / ring)."),
        P::Vec3("center", 0, 0, 0).range(-10, 10).tip("Centre of the shape."),
        P::Int("seed", 0).range(0, 100).tip("Random seed; the same seed always gives the same points."),
    };
    d.cook = cookPointCloud;
    return d;
}
VFX_REGISTER_NODE(makePointCloud);

} // namespace
} // namespace vfx

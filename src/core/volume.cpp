#include "core/volume.h"

namespace vfx {

Volume::Volume(int nx_, int ny_, int nz_, int components_, Vec3 bmin_, Vec3 bmax_)
    : nx(std::max(nx_, 0)), ny(std::max(ny_, 0)), nz(std::max(nz_, 0)), components(components_ >= 3 ? 3 : 1), bmin(bmin_), bmax(bmax_) {
    data.assign(voxelCount() * (size_t)components, 0.0f);
}

Vec3 Volume::sampleGrid(float gx, float gy, float gz) const {
    if (empty()) return Vec3(0);
    float fx = clampT(gx - 0.5f, 0.0f, (float)(nx - 1));
    float fy = clampT(gy - 0.5f, 0.0f, (float)(ny - 1));
    float fz = clampT(gz - 0.5f, 0.0f, (float)(nz - 1));
    int x0 = (int)fx, y0 = (int)fy, z0 = (int)fz;
    int x1 = std::min(x0 + 1, nx - 1), y1 = std::min(y0 + 1, ny - 1), z1 = std::min(z0 + 1, nz - 1);
    float tx = fx - x0, ty = fy - y0, tz = fz - z0;
    Vec3 c00 = lerp(vector(x0, y0, z0), vector(x1, y0, z0), tx);
    Vec3 c10 = lerp(vector(x0, y1, z0), vector(x1, y1, z0), tx);
    Vec3 c01 = lerp(vector(x0, y0, z1), vector(x1, y0, z1), tx);
    Vec3 c11 = lerp(vector(x0, y1, z1), vector(x1, y1, z1), tx);
    return lerp(lerp(c00, c10, ty), lerp(c01, c11, ty), tz);
}

Vec3 Volume::sampleVector(Vec3 p) const {
    if (empty()) return Vec3(0);
    Vec3 cs = cellSize();
    return sampleGrid((p.x - bmin.x) / cs.x, (p.y - bmin.y) / cs.y, (p.z - bmin.z) / cs.z);
}

} // namespace vfx

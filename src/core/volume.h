// Dense 3D grid of scalars (components == 1) or vectors (components == 3).
// Cell (x,y,z) is centred at bmin + (i + 0.5) * cellSize. See docs/spec/03-data-model.md.
#pragma once
#include "core/data.h"
#include "core/math.h"

#include <vector>

namespace vfx {

class Volume final : public Data {
public:
    Volume() = default;
    Volume(int nx_, int ny_, int nz_, int components_, Vec3 bmin_, Vec3 bmax_);
    DataType type() const override { return DataType::Volume; }
    size_t memoryUsage() const override { return sizeof(*this) + data.capacity() * sizeof(float); }

    int nx = 0, ny = 0, nz = 0;
    int components = 1;
    Vec3 bmin = Vec3(-1), bmax = Vec3(1);
    std::vector<float> data; // index = ((z * ny + y) * nx + x) * components + c
    std::string name;        // e.g. "density", "vel"

    bool empty() const { return nx <= 0 || ny <= 0 || nz <= 0; }
    size_t voxelCount() const { return (size_t)nx * (size_t)ny * (size_t)nz; }
    size_t index(int x, int y, int z) const { return (((size_t)z * ny + y) * nx + x) * components; }
    Vec3 cellSize() const { return {(bmax.x - bmin.x) / nx, (bmax.y - bmin.y) / ny, (bmax.z - bmin.z) / nz}; }
    Vec3 cellCenter(int x, int y, int z) const {
        Vec3 cs = cellSize();
        return {bmin.x + (x + 0.5f) * cs.x, bmin.y + (y + 0.5f) * cs.y, bmin.z + (z + 0.5f) * cs.z};
    }
    float scalar(int x, int y, int z) const { return data[index(x, y, z)]; }
    Vec3 vector(int x, int y, int z) const {
        const float* p = &data[index(x, y, z)];
        return components >= 3 ? Vec3(p[0], p[1], p[2]) : Vec3(p[0]);
    }
    void setVector(int x, int y, int z, Vec3 v) {
        float* p = &data[index(x, y, z)];
        p[0] = v.x;
        if (components >= 3) { p[1] = v.y; p[2] = v.z; }
    }
    // Trilinear sample in world space; outside the bounds the edge value is used (clamp).
    Vec3 sampleVector(Vec3 worldPos) const;
    float sampleScalar(Vec3 worldPos) const { return sampleVector(worldPos).x; }
    // Trilinear sample in continuous grid coordinates (cell centres at integer + 0.5).
    Vec3 sampleGrid(float gx, float gy, float gz) const;
};

using VolumePtr = std::shared_ptr<const Volume>;
inline std::shared_ptr<Volume> cloneVolume(const VolumePtr& v) { return v ? std::make_shared<Volume>(*v) : std::make_shared<Volume>(); }

} // namespace vfx

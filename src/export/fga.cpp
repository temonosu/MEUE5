// Unreal vector field (.fga) writer. Spec: docs/spec/10-export-ue5.md REQ-EXPORT-004; layout:
// docs/research/ue5-formats.md §1 (UE VectorFieldFactory: comma-tokenised, X fastest, max 128 per axis).
#include "export/export.h"

#include <cstdio>
#include <stdexcept>

namespace vfx {

namespace {
constexpr int kMaxFgaGrid = 128; // VectorFieldFactory MaxGridSize

std::string fgaNum(float v) {
    if (v == 0 || !(v == v)) v = 0; // no "-0", no NaN
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.7g", (double)v);
    return buf;
}
} // namespace

std::string encodeFga(const Volume& vol) {
    if (vol.components < 3) throw std::runtime_error("FGA export needs a vector volume (3 components); this volume is scalar");
    if (vol.empty() || vol.data.size() < vol.voxelCount() * (size_t)vol.components)
        throw std::runtime_error("FGA export: the volume is empty");

    // UE grid axes in internal terms: UE X = x, UE Y = z, UE Z = y.
    const int src[3] = {vol.nx, vol.nz, vol.ny};
    int res[3];
    for (int a = 0; a < 3; ++a) res[a] = std::min(src[a], kMaxFgaGrid);
    const bool resample = res[0] != src[0] || res[1] != src[1] || res[2] != src[2];

    const Vec3 bmin = toUnrealPosition(vol.bmin), bmax = toUnrealPosition(vol.bmax);
    std::string out;
    out.reserve((size_t)res[0] * res[1] * res[2] * 30 + 128);
    out += std::to_string(res[0]) + "," + std::to_string(res[1]) + "," + std::to_string(res[2]) + ",\n";
    out += fgaNum(bmin.x) + "," + fgaNum(bmin.y) + "," + fgaNum(bmin.z) + ",\n";
    out += fgaNum(bmax.x) + "," + fgaNum(bmax.y) + "," + fgaNum(bmax.z) + ",";

    // Voxel order: UE X fastest, then UE Y (internal z), then UE Z (internal y).
    for (int uz = 0; uz < res[2]; ++uz)
        for (int uy = 0; uy < res[1]; ++uy)
            for (int ux = 0; ux < res[0]; ++ux) {
                Vec3 v;
                if (!resample) {
                    v = vol.vector(ux, uz, uy);
                } else {
                    // Sample the source grid at the centre of the coarser cell (grid coordinates).
                    const float gx = (ux + 0.5f) * (float)src[0] / (float)res[0];
                    const float gz = (uy + 0.5f) * (float)src[1] / (float)res[1];
                    const float gy = (uz + 0.5f) * (float)src[2] / (float)res[2];
                    v = vol.sampleGrid(gx, gy, gz);
                }
                const Vec3 u = toUnrealDirection(v); // components reordered, magnitudes unscaled (as SideFX Labs)
                out += "\n" + fgaNum(u.x) + "," + fgaNum(u.y) + "," + fgaNum(u.z) + ",";
            }
    return out; // ends with the last comma: anything after it makes UE warn
}

} // namespace vfx

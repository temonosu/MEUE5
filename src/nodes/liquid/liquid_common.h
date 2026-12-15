// Shared building blocks of the liquid module: mesh -> signed distance field, marching cubes, mesh
// smoothing, deterministic reductions. Spec: docs/spec/20-liquids.md §3.
#pragma once
#include "core/geometry.h"
#include "core/volume.h"

#include <array>
#include <functional>
#include <vector>

namespace vfx::liquid {

// Triangles of a geometry (polygons triangulated, polylines ignored), in world space.
struct TriMesh {
    std::vector<Vec3> v;
    std::vector<std::array<int, 3>> t;
    bool empty() const { return t.empty(); }
};
TriMesh trianglesOf(const Geometry& g);

// Cubic-voxel grid covering `lo`..`hi` (expanded so that every axis is a whole number of voxels,
// centred on the box). `resolution` voxels along the longest axis; every axis gets at least 1.
std::shared_ptr<Volume> cubicGrid(Vec3 lo, Vec3 hi, int resolution, int components = 1);
// Same with a given voxel size.
std::shared_ptr<Volume> cubicGridVoxel(Vec3 lo, Vec3 hi, float voxel, int components = 1);

enum class DistanceMode { Signed, Unsigned };
// Fills `vol` (scalar, grid already set) with the distance to the mesh at every voxel centre.
// Signed: negative inside (nonzero winding number, majority of x/y/z ray votes). `band` > 0 clamps
// |d| to band (and skips the far-field propagation). `cancelled` is polled between passes
// (returns true to stop; the function then returns false).
bool meshToDistance(const TriMesh& mesh, Volume& vol, DistanceMode mode, float band, const std::function<bool()>& cancelled = {});

// Exact squared distance from p to triangle (a, b, c).
float pointTriangleDistance2(Vec3 p, Vec3 a, Vec3 b, Vec3 c);

struct IsoOptions {
    float iso = 0.0f;
    bool insideAbove = false;   // true: value > iso is inside (density); false: value < iso (SDF)
    bool closeBoundary = true;  // treat samples outside the grid as outside (closes the surface)
    int normals = 0;            // 0 = gradient of the field, 1 = face (area weighted), 2 = none
};
// Marching cubes over the lattice of voxel centres. Writes triangles (CCW seen from outside, i.e.
// normals point from inside to outside), shared vertices, and point N (unless normals == 2).
// Returns false when cancelled.
bool isosurface(const Volume& vol, const IsoOptions& opt, Geometry& out, const std::function<bool()>& cancelled = {});

// Taubin lambda/mu smoothing of point positions over the triangle adjacency (volume roughly kept).
void taubinSmooth(Geometry& g, int iterations, float lambda = 0.5f, float mu = -0.53f);

// Deterministic parallel sum: fixed chunks, partial sums added in chunk order.
double deterministicSum(int64_t n, const std::function<double(int64_t)>& term);

} // namespace vfx::liquid

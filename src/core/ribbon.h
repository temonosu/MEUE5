// Ribbon expansion: turns the polylines of a SceneItemKind::Ribbons item into camera / normal / side-facing
// strips of quads for a given view. One pure function shared by the CPU renderer, the GPU renderer's CPU-side
// setup and the fx.ribbon / fx.beam bake output, so every consumer builds exactly the same quads.
// Normative description: docs/spec/23-ribbons.md §3 (REQ-RIB-002).
//
// Also holds the polyline helpers the ribbon nodes use (merge, trim, Catmull-Rom subdivision, arc-length
// resampling) on a small per-point struct.
#pragma once
#include "core/math.h"
#include "core/scene.h"

#include <vector>

namespace vfx {

constexpr float kDefaultRibbonWidth = 0.1f; // full width in metres when the polylines have no "width"

// The view a ribbon is expanded for. fwd is the unit view direction; ortho uses -fwd as the facing of every
// point (perspective: the direction from the point to pos).
struct RibbonView {
    Vec3 pos{0, 0, 0}, fwd{0, 0, -1};
    bool ortho = false;
};

struct RibbonVertex {
    Vec3 p, n;  // world position and shading normal (Nrm = R x T)
    Vec2 uv;    // (ribbonu, 0 on the a side / 1 on the b side)
    Vec4 col;   // (Cd, Alpha)
};

// One ribbon: a[i] / b[i] are the two corners of the i-th kept point (a = v 0 side, b = v 1 side).
struct RibbonStrip {
    std::vector<RibbonVertex> a, b;
};

// Corners of every ribbon of the item (world space, item transform applied), in primitive order.
// mergeDuplicates = false keeps coincident points (the bake output keeps a fixed topology); primitives with
// fewer than 2 points still produce nothing.
void buildRibbonStrips(const SceneItem& item, const RibbonView& view, std::vector<RibbonStrip>& out, bool mergeDuplicates = true);

struct RibbonQuad {
    RibbonVertex v[4]; // (a_k, b_k, b_k+1, a_k+1): counter-clockwise seen from +Nrm
    float depth;       // view depth of the mean of the 4 corners (sort key)
};
// Quads of every ribbon in submission order (item -> primitive -> segment). Segments whose two ends both
// have zero width are skipped (they cover nothing).
void buildRibbonQuads(const SceneItem& item, const RibbonView& view, std::vector<RibbonQuad>& out);

// World-space bounds: every M.P grown by half its width on all axes (view independent). Invalid when empty.
BBox ribbonBounds(const SceneItem& item);

// ------------------------------------------------------------------------------------------ polyline helpers
// A path point while a ribbon node builds its polylines. Index 0 is the head (the newest point).
struct RibbonPathPoint {
    Vec3 p{0, 0, 0};
    float age = 0;     // seconds (trail / blade history samples, particle age)
    float width = 1;   // width multiplier (point attribute or blade length)
    float alpha = 1;
    float nage = -1;   // normalised age when the source gives one (< 0: none)
    Vec3 cd{1, 1, 1};
    Vec3 n{0, 1, 0};   // facing vector (normal facing)
    Vec3 side{0, 0, 0};// side vector (side facing)
};
using RibbonPath = std::vector<RibbonPathPoint>;

RibbonPathPoint lerpPathPoint(const RibbonPathPoint& a, const RibbonPathPoint& b, float t);
// Arc length from the head to every point (s[0] = 0).
std::vector<float> pathArcLengths(const RibbonPath& path);
// Drops every point closer than minSegment to the last kept one (the first, newest, point of a run is kept).
void mergeClosePoints(RibbonPath& path, float minSegment);
// Cuts the path at arc length maxLength (> 0), interpolating the last point.
void trimToLength(RibbonPath& path, float maxLength);
// Uniform Catmull-Rom through the points (end points duplicated as ghosts, the formula of geo.curve) with
// `subdivisions` new points per segment; the other fields are interpolated linearly. Point count becomes
// (n - 1)(s + 1) + 1 and the original points are kept.
void catmullRomSubdivide(RibbonPath& path, int subdivisions);
// Exactly `count` points at equal arc length from the head to the tail (a path of length 0 or with one
// point becomes `count` copies of its head). count <= 0 leaves the path unchanged.
void resampleByArcLength(RibbonPath& path, int count);

} // namespace vfx

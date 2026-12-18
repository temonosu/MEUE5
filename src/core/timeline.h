// Markers and key reduction of the effect timeline: concatenating fx.marker lists, moving them through the time mapping
// of fx.timeshift, and turning per-frame samples into as few linearly interpolated keys as a tolerance allows (out.effect,
// Level Sequence). Spec: docs/spec/28-timeline.md §3, §4.2
#pragma once
#include "core/scene.h"

#include <cstddef>
#include <vector>

namespace vfx {

// Appends `from` to `into`; a marker equal in every field to one already there is skipped (one branch connected twice).
void appendMarkers(std::vector<SceneMarker>& into, const std::vector<SceneMarker>& from);

// Markers in frame order with unique names: the second "hit" becomes "hit_2" (Level Sequence marks and table rows are
// looked up by name). An empty name becomes "marker".
std::vector<SceneMarker> uniqueMarkers(std::vector<SceneMarker> markers);

// The time mapping of fx.timeshift, input = start + (output - start - delay) x speed, then the range mode.
struct TimeShiftMap {
    enum class Range { None, Loop, Clamp }; // Clamp = hold and clip: input outside [lo, hi] is never played
    double start = 0, delay = 0, speed = 1;
    Range range = Range::None;
    double lo = 0, hi = 0;             // input frames, inclusive
    double outFirst = 0, outLast = 0;  // output frames searched for the repeats of Loop

    bool plays(double in) const; // whether the range ever reaches input frame `in` (markers and hits outside are dropped)
};
// Markers on the output timeline. speed = 0 plays no time, so nothing is left.
std::vector<SceneMarker> shiftMarkers(const std::vector<SceneMarker>& markers, const TimeShiftMap& map);

// Sample indices to keep so that linear interpolation between the kept samples differs from every sample by at most
// tol[c] in each of the `dim` components. `values` holds dim numbers per sample, `times` rises strictly. The first and last
// sample are always kept; a constant curve keeps one index.
std::vector<size_t> reduceKeys(const std::vector<double>& times, const std::vector<double>& values, size_t dim, const std::vector<double>& tol);

} // namespace vfx

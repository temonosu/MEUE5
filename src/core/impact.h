// Impact direction ("hit feel"): hit-stop time mapping and the camera / screen state of fx.impact as a pure function of
// its events. Used by the fx.* nodes, the renderers (state only) and out.effect. Spec: docs/spec/29-impact.md §3
#pragma once
#include "core/scene.h"
#include "core/timeline.h"

#include <string>
#include <vector>

namespace vfx {

// Hit stop: the input runs at `speed` from frame `start` until it is exactly `frames` frames behind, then normally.
// Both directions are continuous and monotone; the timeline grows by `frames` whatever the speed.
struct HitStopMap {
    double start = 0;  // input (= output) frame at which the stop begins
    double frames = 0; // frames added (0 = identity)
    double speed = 0;  // 0..0.95 input frames per output frame during the stop

    double length() const;             // output frames the slow part lasts
    double toInput(double out) const;  // input frame shown at output frame `out`
    double toOutput(double in) const;  // first output frame that shows input frame `in`
};

// Fade of an effect: 1 at t = 0, 0 from t = duration on: (1 - t / duration)^decay.
float impactEnvelope(double t, float duration, float decay);
// Smooth, deterministic oscillation in [-1, 1] for shake axis 0..5 at `x` half periods since the impact. Alternates in
// sign with random strength (0.6..1), so it starts with a full kick and never dies out between frames.
float impactShakeNoise(double x, int axis, int seed);

// State of one event at its age, or of several together (shake and fov add up; of each screen effect the stronger wins;
// the newest hit on screen sets the centre). The result's `events` is a copy of the argument.
SceneImpact evaluateImpactEvents(const std::vector<SceneImpactEvent>& events, double fps);

// Frames from the impact until the last thing it does is over: hit stop, shake, punch and screen effects (0 = it does nothing).
double impactLength(const SceneImpactEvent& e);

// Merging scenes: appends the events of `from`. The same hit arriving through two branches of the network counts once (name,
// seed, time and place; times that went through different nodes differ in the last bits). Evaluate the list afterwards.
void addImpactEvents(std::vector<SceneImpactEvent>& into, const std::vector<SceneImpactEvent>& from);

// fx.timeshift: the hits of a scene cooked at input frame `cooked`, seen at output frame `out`, where the input time is `at`
// (it differs from `cooked` when the range holds the picture or the frame is rounded). Hits the range never reaches are
// dropped, as their markers are. Ages and the hit stop become output frames, so the effects of a hit last as long as set
// whatever the speed; speed 0 freezes them with the picture. Loop: one event per repetition, from the one that plays in this
// pass (and those up to `ahead` frames later) back to the oldest that still shows something, none before map.outFirst.
std::vector<SceneImpactEvent> shiftImpactEvents(const std::vector<SceneImpactEvent>& events, const TimeShiftMap& map, double out, double cooked, double at,
                                                double ahead = 0);

// Photosensitivity: the largest number of full-screen flashes (pairs of opposing brightness changes of at least 10 % of
// white, WCAG 2.3.1) that impact frames and flashes produce within any second, for dark or bright content, whichever is worse.
// `around`: only the second before and after the flashes of this event (one of `events`).
double impactFlashesPerSecond(const std::vector<SceneImpactEvent>& events, double fps, const SceneImpactEvent* around = nullptr);
inline constexpr double kMaxFlashesPerSecond = 3.0;
std::string impactFlashWarning(double flashesPerSecond); // "" up to the limit

} // namespace vfx

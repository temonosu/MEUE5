// out.effect: the `impact` block of FX_<name>.json and of the manifest meta. One row per active output frame with the state
// the preview renders, the camera deltas in Unreal units, and the settings of every fx.impact for gameplay.
// Spec: docs/spec/29-impact.md §5.1 (REQ-IMP-030)
#pragma once
#include "core/node.h"
#include "core/scene.h"

#include <memory>
#include <string>

namespace vfx::fxexp {

class ImpactExporter {
public:
    ImpactExporter(double start, double end, double step, double fps);
    ~ImpactExporter();
    void frame(const Scene& s, double f); // every sampled frame, in order
    // The block; null when no fx.impact is in the scene or none of its hits does anything in the exported range (then it warns).
    // With nothing but a hit stop there it has no "assets" and "samples", so the import makes none, but "gameplay_steps".
    json finish(CookContext& ctx, const std::string& fxName);

private:
    struct Impl;
    std::unique_ptr<Impl> d;
};

} // namespace vfx::fxexp

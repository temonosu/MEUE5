// out.effect `timeline`: FX_<name>_Timeline.json / .csv / .svg, the marker table, baked ribbon poses, and the description of
// the Unreal Level Sequence the import script builds (manifest meta "timeline"). Spec: docs/spec/28-timeline.md §4, §5
#pragma once
#include "core/json.h"
#include "core/node.h"
#include "core/scene.h"

#include <map>
#include <memory>
#include <string>
#include <vector>

namespace vfx::fxtl {

class TimelineExporter {
public:
    // `sequence`: also describe the Level Sequence (actors, tracks) and bake the meshes it needs.
    TimelineExporter(CookContext& ctx, ExportSink& sink, std::string fxName, double start, double end, double step, bool sequence);
    ~TimelineExporter();
    TimelineExporter(const TimelineExporter&) = delete;
    TimelineExporter& operator=(const TimelineExporter&) = delete;

    // One call per sampled frame `f` (sample number `si`), before its items and lights: markers and camera.
    void frame(const Scene& s, double f, int si);
    // An item / light of that frame under the layer name out.effect gives it.
    void item(const std::string& layer, const SceneItem& it, double f, int si);
    void light(const std::string& layer, const SceneLight& l, double f, int si);

    // `fx` is the finished FX_<name>.json document (layers with curves). Writes the files and returns the manifest's
    // timeline block (null unless `sequence`).
    json finish(const json& fx);

private:
    struct Impl;
    std::unique_ptr<Impl> d_;
};

} // namespace vfx::fxtl

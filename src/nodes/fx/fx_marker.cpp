// fx.marker — a named time of the effect ("fire", "impact") for gameplay sync and the Level Sequence.
// Spec: docs/spec/28-timeline.md §3.1 (REQ-TL-001)
#include "nodes/fx/fx_common.h"

namespace vfx {
namespace {

void cookMarker(CookContext& ctx) {
    std::shared_ptr<Scene> out = ctx.hasInput(0) ? std::make_shared<Scene>(*ctx.scene(0)) : fx::emptyScene();
    SceneMarker m;
    m.name = ctx.s("name").empty() ? ctx.node().name : ctx.s("name");
    m.frame = ctx.params().d("frame");
    m.color = ctx.v4("color");
    m.comment = ctx.s("comment");
    out->markers.push_back(std::move(m));
    ctx.setOutput(out);
}

NodeTypeDef makeMarker() {
    NodeTypeDef d;
    d.name = "fx.marker";
    d.label = "FX Marker";
    d.category = "Effect/Combine";
    d.description =
        "Names a time of the effect (fire, impact, gone) for gameplay sync: adds one marker at `frame` and passes the scene through "
        "unchanged. fx.merge and loops collect markers, fx.timeshift and fx.impact move them with the time they change. They show on "
        "the playbar, and out.effect writes them to FX_<name>_Timeline and as marked frames of the Unreal Level Sequence.";
    d.inputs = {sceneIn("scene", true)};
    d.inputs[0].help = "Scene to mark; unconnected = a marker on its own, to connect to an fx.merge.";
    d.outputs = {sceneOut()};
    d.params = {
        P::Float("frame", 0).range(0, 240).hardRange(-100000, 100000).tip("Frame of the event, on the timeline of this point of the network."),
        P::String("name", "").tip("Marker name (Blueprint looks it up by this name). Empty = node name."),
        P::Color("color", 1, 0.6, 0.1, 1).tip("Colour of the mark on the playbar, in the timeline chart and in Sequencer."),
        P::String("comment", "").tip("Note for whoever reads the sequence, e.g. what the game does here."),
    };
    d.cook = cookMarker;
    return d;
}
VFX_REGISTER_NODE(makeMarker);

} // namespace
} // namespace vfx

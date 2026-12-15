// Utility nodes that exist once per data type: <type>.null, <type>.switch, <type>.timeshift.
// Spec: docs/spec/08-nodes-sim-volume.md §Utility
#include "core/node.h"

namespace vfx {
namespace {

struct TypeInfo {
    const char* prefix;
    const char* category;
    DataType type;
};
const TypeInfo kTypes[] = {{"geo", "Geometry/Utility", DataType::Geometry}, {"img", "Image/Utility", DataType::Image}, {"vol", "Volume/Utility", DataType::Volume}};

NodeTypeDef makeNull(const TypeInfo& t) {
    NodeTypeDef d;
    d.name = std::string(t.prefix) + ".null";
    d.label = "Null";
    d.category = t.category;
    d.description = "Passes its input through unchanged. Use it to name a point in the graph.";
    d.inputs = {PortDef{"input", t.type, false, false, {}}};
    d.outputs = {PortDef{"output", t.type, false, false, {}}};
    d.cook = [](CookContext& ctx) { ctx.setOutput(ctx.input(0)); };
    return d;
}

NodeTypeDef makeSwitch(const TypeInfo& t) {
    NodeTypeDef d;
    d.name = std::string(t.prefix) + ".switch";
    d.label = "Switch";
    d.category = t.category;
    d.description = "Outputs one of its inputs, chosen by index (only the chosen input is cooked). The index can be an expression.";
    d.inputs = {PortDef{"input", t.type, true, true, "Candidates, in connection order."}};
    d.outputs = {PortDef{"output", t.type, false, false, {}}};
    d.params = {P::Int("index", 0).range(0, 8).tip("Zero-based input index; clamped to the connected range.")};
    d.cook = [](CookContext& ctx) {
        const int n = ctx.inputCount(0);
        if (n == 0) ctx.fail("no inputs connected");
        ctx.setOutput(ctx.input(0, clampT(ctx.i("index"), 0, n - 1)));
    };
    return d;
}

NodeTypeDef makeTimeShift(const TypeInfo& t) {
    NodeTypeDef d;
    d.name = std::string(t.prefix) + ".timeshift";
    d.label = "Time Shift";
    d.category = t.category;
    d.description =
        "Evaluates its input at a different frame. The default expression $F is the current frame: use $F - 5 to delay, "
        "$F * 0.5 for slow motion, or a constant to freeze.";
    d.inputs = {PortDef{"input", t.type, false, false, {}}};
    d.outputs = {PortDef{"output", t.type, false, false, {}}};
    ParamDef frame = P::Float("frame", 0).range(0, 240).expr("$F").tip("Frame to evaluate the input at (usually an expression of $F).");
    d.params = {frame, P::Bool("integer_frames", false).tip("Round to whole frames (required for simulations).")};
    // Independent: time dependence comes only from the `frame` expression (a constant frame freezes the input).
    d.time = TimeBehavior::Independent;
    d.cook = [](CookContext& ctx) {
        double f = ctx.params().d("frame");
        if (ctx.b("integer_frames")) f = std::round(f);
        ctx.setOutput(ctx.inputAt(0, f));
    };
    return d;
}

struct RegisterTypedUtils {
    RegisterTypedUtils() {
        for (const TypeInfo& t : kTypes) {
            NodeRegistry::instance().add(makeNull(t));
            NodeRegistry::instance().add(makeSwitch(t));
            NodeTypeDef ts = makeTimeShift(t);
            NodeRegistry::instance().add(std::move(ts));
        }
    }
} registerTypedUtils;

} // namespace
} // namespace vfx

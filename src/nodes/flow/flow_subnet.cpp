// flow.subnet and the interface nodes flow.input_* / flow.output_* (one per data type).
// Spec: docs/spec/16-subnets-assets-loops.md §2
#include "core/graph.h"
#include "core/node.h"

namespace vfx {
namespace {

struct TypeInfo {
    const char* suffix;   // node name suffix
    const char* port;     // port name
    const char* noun;     // for descriptions
    DataType type;
};
const TypeInfo kTypes[] = {
    {"geo", "geometry", "geometry", DataType::Geometry},
    {"image", "image", "image", DataType::Image},
    {"volume", "volume", "volume", DataType::Volume},
    {"scene", "scene", "scene", DataType::Scene},
};

NodeTypeDef makeInput(const TypeInfo& t) {
    NodeTypeDef d;
    d.name = std::string("flow.input_") + t.suffix;
    d.label = std::string("Subnet Input (") + t.noun + ")";
    d.category = "Flow/Interface";
    d.description = std::string("Inside a subnet, loop or asset: one ") + t.noun +
                    " input of the container. The node's name is the port name; it outputs whatever is connected to that port outside "
                    "(cooked only when something inside asks for it). In a loop it can also be the current piece or the feedback of the previous iteration.";
    d.outputs = {PortDef{t.port, t.type, false, false, "The data arriving at the container's input."}};
    d.params = {
        P::Int("index", 0).range(0, 16).tip("Position of the port on the container: ports are ordered by index, then by creation order."),
        P::Bool("optional", false).tip("Allow the port to stay unconnected. Inner optional inputs wired to this node then behave as not connected."),
        P::Menu("loop", {"auto", "input", "feedback", "piece"}, 0)
            .tip("Role inside flow.repeat / flow.foreach. input = the outer connection every iteration; feedback = the outer connection on the first "
                 "iteration, then the matching output of the previous one; piece = the current piece of flow.foreach; auto picks piece for the first "
                 "geometry input of a for-each and feedback for inputs that have an output of the same type at the same position."),
        P::String("description", "").tip("Shown as the port's help text on the container."),
    };
    d.interfaceRole = InterfaceRole::Input;
    d.cook = [](CookContext& ctx) { ctx.setOutput(ctx.outerInput()); };
    return d;
}

NodeTypeDef makeOutput(const TypeInfo& t) {
    NodeTypeDef d;
    d.name = std::string("flow.output_") + t.suffix;
    d.label = std::string("Subnet Output (") + t.noun + ")";
    d.category = "Flow/Interface";
    d.description = std::string("Inside a subnet, loop or asset: one ") + t.noun +
                    " output of the container. The node's name is the port name; whatever is connected to its input becomes the container's output "
                    "(and is passed on unchanged, so the node can be displayed and inspected).";
    d.inputs = {PortDef{t.port, t.type, false, false, "The result this output of the container carries."}};
    d.outputs = {PortDef{t.port, t.type, false, false, {}}};
    d.params = {
        P::Int("index", 0).range(0, 16).tip("Position of the port on the container: ports are ordered by index, then by creation order."),
        P::String("description", "").tip("Shown as the port's help text on the container."),
    };
    d.interfaceRole = InterfaceRole::Output;
    d.cook = [](CookContext& ctx) { ctx.setOutput(ctx.input(0)); };
    return d;
}

NodeTypeDef makeSubnet() {
    NodeTypeDef d;
    d.name = "flow.subnet";
    d.label = "Subnet";
    d.category = "Flow/Container";
    d.description =
        "A node that contains its own graph. Its inputs and outputs are the flow.input_* / flow.output_* nodes placed inside, its parameters are the "
        "ones promoted from inner nodes (inner expressions read them with ch(\"../name\")). Create nodes inside with the parent argument, or wrap "
        "existing nodes with collapse_nodes; save_asset turns it into a reusable asset.";
    d.container = ContainerKind::Subnet;
    d.cook = [](CookContext& ctx) {
        const int n = (int)ctx.node().outputPorts.size();
        for (int k = 0; k < n; ++k) ctx.setOutput(k, ctx.cookInner(k));
    };
    return d;
}

struct RegisterFlowSubnet {
    RegisterFlowSubnet() {
        for (const TypeInfo& t : kTypes) {
            NodeRegistry::instance().add(makeInput(t));
            NodeRegistry::instance().add(makeOutput(t));
        }
        NodeRegistry::instance().add(makeSubnet());
    }
} registerFlowSubnet;

} // namespace
} // namespace vfx

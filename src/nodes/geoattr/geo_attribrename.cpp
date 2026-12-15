// geo.attribrename — rename an attribute. Spec: docs/spec/06-nodes-geometry.md (REQ-GEO-075)
#include "geoattr_common.h"

namespace vfx {
namespace {

using namespace geoattr;

void cookAttribRename(CookContext& ctx) {
    GeometryPtr in = ctx.geo(0);
    const std::string& from = ctx.s("from");
    const std::string& to = ctx.s("to");
    const AttribOwner owner = ownerFromMenu(ctx.menu("class"));
    if (from == "P" || to == "P") ctx.fail("the position attribute 'P' cannot be renamed or overwritten by a rename");
    if (from.empty() || from == to) { ctx.setOutput(in); return; }
    if (!validAttribName(to)) ctx.fail("invalid new attribute name '" + to + "' (use letters, digits and '_', not starting with a digit)");
    if (!in->attribs(owner).has(from)) {
        ctx.warn(std::string("no ") + attribOwnerName(owner) + " attribute '" + from + "' to rename");
        ctx.setOutput(in);
        return;
    }
    auto g = cloneGeo(in);
    AttributeSet& set = g->attribs(owner);
    if (set.has(to)) {
        ctx.warn(std::string("existing ") + attribOwnerName(owner) + " attribute '" + to + "' was replaced");
        set.remove(to);
    }
    set.find(from)->name = to; // values, type and position in the set are kept
    ctx.setOutput(g);
}

NodeTypeDef makeAttribRename() {
    NodeTypeDef d;
    d.name = "geo.attribrename";
    d.label = "Attribute Rename";
    d.category = "Geometry/Attribute";
    d.description = "Rename an attribute of the given class, keeping its values. Warns when it does not exist; P cannot be renamed.";
    d.inputs = {geoIn()};
    d.outputs = {geoOut()};
    d.params = {
        P::String("from", "").tip("Current attribute name."),
        P::String("to", "").tip("New attribute name (an existing attribute with this name is replaced)."),
        classParam(0),
    };
    d.cook = cookAttribRename;
    return d;
}
VFX_REGISTER_NODE(makeAttribRename);

} // namespace
} // namespace vfx

// geo.attribdelete — delete attributes by name pattern. Spec: docs/spec/06-nodes-geometry.md (REQ-GEO-074)
#include "geoattr_common.h"

namespace vfx {
namespace {

using namespace geoattr;

void cookAttribDelete(CookContext& ctx) {
    auto g = cloneGeo(ctx.geo(0));
    const std::vector<std::string> patterns = splitNames(ctx.s("names"));
    const int cls = ctx.menu("class"); // 0 any, then point, vertex, primitive, detail
    const bool invert = ctx.b("invert");
    for (AttribOwner o : {AttribOwner::Point, AttribOwner::Vertex, AttribOwner::Primitive, AttribOwner::Detail}) {
        if (cls != 0 && ownerFromMenu(cls - 1) != o) continue;
        AttributeSet& set = g->attribs(o);
        std::vector<std::string> doomed;
        for (const Attribute& a : set.all()) {
            if (o == AttribOwner::Point && a.name == "P") continue; // P can never be deleted
            if (matchesAny(patterns, a.name) != invert) doomed.push_back(a.name);
        }
        for (const auto& n : doomed) set.remove(n);
    }
    ctx.setOutput(g);
}

NodeTypeDef makeAttribDelete() {
    NodeTypeDef d;
    d.name = "geo.attribdelete";
    d.label = "Attribute Delete";
    d.category = "Geometry/Attribute";
    d.description =
        "Delete attributes whose names match a space-separated list of patterns ('*' and '?' wildcards), optionally limited to "
        "one class. invert deletes everything except the listed ones. The point position P is never deleted.";
    d.inputs = {geoIn()};
    d.outputs = {geoOut()};
    d.params = {
        P::String("names", "").tip("Space-separated attribute names or patterns, e.g. \"Cd uv* tmp_?\"."),
        P::Menu("class", {"any", "point", "vertex", "primitive", "detail"}, 0).tip("Only delete attributes of this class (any = all classes)."),
        P::Bool("invert", false).tip("Delete every attribute that does NOT match (P is always kept)."),
    };
    d.cook = cookAttribDelete;
    return d;
}
VFX_REGISTER_NODE(makeAttribDelete);

} // namespace
} // namespace vfx

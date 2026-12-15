// geo.attribcreate — create or overwrite an attribute with a constant value. Spec: docs/spec/06-nodes-geometry.md (REQ-GEO-073)
#include "geoattr_common.h"

#include <cmath>

namespace vfx {
namespace {

using namespace geoattr;

void cookAttribCreate(CookContext& ctx) {
    auto g = cloneGeo(ctx.geo(0));
    const std::string& name = ctx.s("name");
    const AttribOwner owner = ownerFromMenu(ctx.menu("class"));
    const int type = ctx.menu("type"); // float, int, vector2, vector, vector4, string
    const Vec4 value = ctx.v4("value");
    if (!validAttribName(name)) ctx.fail("invalid attribute name '" + name + "' (use letters, digits and '_', not starting with a digit)");
    if (name == "P" && !(owner == AttribOwner::Point && type == 3))
        ctx.fail("'P' must stay a point vector attribute; choose class = point and type = vector, or another name");

    AttributeSet& set = g->attribs(owner);
    if (type == 5) {
        Attribute& a = set.addString(name);
        std::fill(a.s.begin(), a.s.end(), ctx.s("string_value"));
    } else if (type == 1) {
        const int32_t iv = (int32_t)std::lround(clampT(value.x, -2.0e9f, 2.0e9f));
        Attribute& a = set.addInt(name, iv);
        a.defI = iv;
        std::fill(a.i.begin(), a.i.end(), iv);
    } else {
        static const int tuple[] = {1, 0, 2, 3, 4};
        const int ts = tuple[type];
        Attribute& a = set.add(name, AttribType::Float, ts);
        for (int c = 0; c < ts; ++c) a.defF[c] = value[c]; // new elements added later get the value too
        for (size_t i = 0; i < a.size(); ++i) a.setVec4(i, value);
    }
    ctx.setOutput(g);
}

NodeTypeDef makeAttribCreate() {
    NodeTypeDef d;
    d.name = "geo.attribcreate";
    d.label = "Attribute Create";
    d.category = "Geometry/Attribute";
    d.description =
        "Create (or overwrite) an attribute of a given class and type and fill every element with a constant value. "
        "value may use expressions ($F, $T) for animated constants.";
    d.inputs = {geoIn()};
    d.outputs = {geoOut()};
    d.params = {
        P::String("name", "attrib").tip("Attribute name ([A-Za-z_][A-Za-z0-9_]*)."),
        classParam(0),
        P::Menu("type", {"float", "int", "vector2", "vector", "vector4", "string"}, 0).tip("Data type: float/int scalar, float vectors with 2/3/4 components, or string."),
        P::Vec4("value", 0, 0, 0, 0).range(-10, 10).tip("Value; the first N components are used (int rounds the first). Expressions allowed."),
        P::String("string_value", "").tip("Value for type = string.").showIf("type==string"),
    };
    d.cook = cookAttribCreate;
    return d;
}
VFX_REGISTER_NODE(makeAttribCreate);

} // namespace
} // namespace vfx

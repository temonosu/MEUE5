// geo.attribfromimage — sample an image at the UVs into attributes. Spec: docs/spec/06-nodes-geometry.md (REQ-GEO-080)
#include "geoattr_common.h"

namespace vfx {
namespace {

using namespace geoattr;

void cookAttribFromImage(CookContext& ctx) {
    GeometryPtr in = ctx.geo(0);
    ImagePtr img = ctx.image(1);
    const std::string& name = ctx.s("name");
    const std::string& alphaName = ctx.s("alpha_attribute");
    const std::string& uvName = ctx.s("uv_attribute");
    const WrapMode wrap = ctx.menu("wrap") == 1 ? WrapMode::Clamp : WrapMode::Repeat;
    for (const std::string* n : {&name, &alphaName})
        if (!n->empty() && (!validAttribName(*n) || *n == "P"))
            ctx.fail("invalid output attribute name '" + *n + "' (P cannot be written; use letters, digits and '_')");
    if (name.empty() && alphaName.empty()) { ctx.warn("both name and alpha_attribute are empty; nothing to write"); ctx.setOutput(in); return; }
    if (in->pointCount() == 0) { ctx.setOutput(in); return; }

    AttribOwner owner = AttribOwner::Point;
    const Attribute* uv = in->findPointOrVertex(uvName, &owner, true);
    if (!uv || uv->type != AttribType::Float || uv->tupleSize < 2)
        ctx.fail("no point or vertex float vector attribute '" + uvName + "' to read UVs from (add one with geo.uvproject)");
    if (!img || img->empty()) ctx.fail("the input image is empty");

    auto g = cloneGeo(in);
    AttributeSet& set = g->attribs(owner);
    std::vector<Vec2> uvs(set.size()); // copied first: an output may replace the UV attribute itself
    const Attribute& uvA = *set.find(uvName);
    for (size_t i = 0; i < uvs.size(); ++i) uvs[i] = uvA.getVec2(i);
    Attribute* rgb = name.empty() ? nullptr : &set.addFloat(name, 3, 1.0f);
    Attribute* alpha = alphaName.empty() ? nullptr : &set.addFloat(alphaName, 1, 1.0f);
    for (size_t i = 0; i < set.size(); ++i) {
        const Vec2 t = uvs[i];
        const Vec4 c = img->sample(t.x, t.y, wrap, FilterMode::Bilinear);
        if (rgb) rgb->setVec3(i, c.xyz());
        if (alpha) alpha->setFloat(i, c.w);
    }
    ctx.setOutput(g);
}

NodeTypeDef makeAttribFromImage() {
    NodeTypeDef d;
    d.name = "geo.attribfromimage";
    d.label = "Attribute From Image";
    d.category = "Geometry/Attribute";
    d.description =
        "Sample an image (bilinear) at each element's UV and write RGB to a vec3 attribute and A to a float attribute, on the class "
        "that holds the UVs (vertex UVs take precedence over point UVs). UV (0,0) is the image's top-left.";
    d.inputs = {geoIn("geometry"), imageIn("image")};
    d.outputs = {geoOut()};
    d.params = {
        P::String("name", "Cd").tip("vec3 attribute receiving the RGB channels (empty = skip)."),
        P::String("alpha_attribute", "Alpha").tip("float attribute receiving the alpha channel (empty = skip)."),
        P::String("uv_attribute", "uv").tip("UV attribute (vertex or point) used as the lookup coordinate."),
        P::Menu("wrap", {"repeat", "clamp"}, 0).tip("Behaviour for UVs outside 0-1: tile the image or clamp to its edges."),
    };
    d.cook = cookAttribFromImage;
    return d;
}
VFX_REGISTER_NODE(makeAttribFromImage);

} // namespace
} // namespace vfx

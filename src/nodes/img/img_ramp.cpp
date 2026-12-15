// img.ramp — gradient map (greyscale -> colour). Spec: docs/spec/07-nodes-image.md (REQ-IMG-016)
#include "nodes/img/img_util.h"

namespace vfx {
namespace {

void cookRamp(CookContext& ctx) {
    ImagePtr in = ctx.image(0);
    const int source = ctx.menu("source");
    const Ramp& ramp = ctx.ramp("color_ramp");
    const bool keepAlpha = ctx.b("preserve_alpha");
    auto out = imgutil::mapPixels(*in, [&](Vec4 c, int, int) {
        Vec4 r = ramp.eval(imgutil::sourceValue(c, source));
        if (keepAlpha) r.w = c.w;
        return r;
    });
    ctx.setOutput(out);
}

NodeTypeDef makeRamp() {
    NodeTypeDef d;
    d.name = "img.ramp";
    d.label = "Gradient Map";
    d.category = "Image/Color";
    d.description =
        "Gradient map: looks up a colour ramp with a greyscale value. The core of the 'greyscale + ramp' VFX workflow: "
        "colourise noise into fire, smoke, energy or magic textures.";
    d.inputs = {imageIn()};
    d.outputs = {imageOut()};
    d.params = {
        P::Menu("source", imgutil::sourceItems(), 0).tip("Which value of the input indexes the ramp."),
        P::ColorRamp("color_ramp").tip("Colour at each input value (0 = left, 1 = right)."),
        P::Bool("preserve_alpha", true).tip("Keep the input alpha; otherwise take alpha from the ramp."),
    };
    d.cook = cookRamp;
    return d;
}
VFX_REGISTER_NODE(makeRamp);

} // namespace
} // namespace vfx

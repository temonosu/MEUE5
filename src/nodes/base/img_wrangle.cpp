// img.wrangle — runs a VEXpr snippet per pixel. Spec: docs/spec/07-nodes-image.md
#include "core/wrangle.h"
#include "nodes/base/img_common.h"

namespace vfx {
namespace {

void cookImageWrangle(CookContext& ctx) {
    ImagePtr in0 = ctx.image(0), in1 = ctx.image(1), in2 = ctx.image(2), in3 = ctx.image(3);
    std::shared_ptr<Image> img;
    if (in0) img = cloneImage(in0);
    else img = std::make_shared<Image>(ctx.i("width"), ctx.i("height"), Vec4(0, 0, 0, 1));
    std::vector<const Image*> inputs = {in0.get(), in1.get(), in2.get(), in3.get()};
    runImageWrangle(ctx, *img, ctx.s("code"), inputs);
    ctx.setOutput(img);
}

NodeTypeDef makeImageWrangle() {
    NodeTypeDef d;
    d.name = "img.wrangle";
    d.label = "Pixel Wrangle";
    d.category = "Image/Filter";
    d.description =
        "Run a VEX-like snippet once per pixel. @C is the pixel colour (vec4, read/write; starts as input 0), @uv the pixel UV, "
        "@x/@y the pixel coordinates. tex(i, u, v) samples input i. Without input 0 a new width x height image is created.";
    d.inputs = {imageIn("image", true), imageIn("image1", true), imageIn("image2", true), imageIn("image3", true)};
    d.outputs = {imageOut()};
    d.params = resolutionParams();
    for (ParamDef p : {
             P::Code("code", "float d = length(@uv - 0.5) * 2;\n@C = set(vec3(1 - smoothstep(0.5, 1.0, d)), 1);"),
             P::Float("a", 0).range(-1, 1).tip("Free parameter, read with ch(\"a\")."),
             P::Float("b", 0).range(-1, 1),
             P::Float("c", 0).range(-1, 1),
             P::Float("d", 0).range(-1, 1),
             P::Vec3("va", 0, 0, 0),
             P::Ramp("ramp"),
             P::ColorRamp("color_ramp"),
         })
        d.params.push_back(std::move(p));
    d.cook = cookImageWrangle;
    return d;
}
VFX_REGISTER_NODE(makeImageWrangle);

} // namespace
} // namespace vfx

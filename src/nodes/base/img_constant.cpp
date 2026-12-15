// img.constant — Spec: docs/spec/07-nodes-image.md
#include "nodes/base/img_common.h"

namespace vfx {
namespace {

NodeTypeDef makeConstant() {
    NodeTypeDef d;
    d.name = "img.constant";
    d.label = "Constant";
    d.category = "Image/Generate";
    d.description = "Image filled with a single colour.";
    d.outputs = {imageOut()};
    d.params = resolutionParams();
    d.params.push_back(P::Color("color", 1, 1, 1, 1));
    d.cook = [](CookContext& ctx) {
        auto img = newImage(ctx);
        img->fill(ctx.v4("color"));
        ctx.setOutput(img);
    };
    return d;
}
VFX_REGISTER_NODE(makeConstant);

} // namespace
} // namespace vfx

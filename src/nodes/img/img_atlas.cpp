// img.atlas — arranges several images in a grid (sprite sheet). Spec: docs/spec/07-nodes-image.md (REQ-IMG-033)
#include "nodes/img/img_util.h"

namespace vfx {
namespace {

void cookAtlas(CookContext& ctx) {
    const int n = ctx.inputCount(0);
    if (n <= 0) ctx.fail("connect at least one image to 'images'");
    int cols = ctx.i("columns");
    if (cols <= 0) cols = (int)std::ceil(std::sqrt((double)n)); // auto: close to square
    const int rows = (n + cols - 1) / cols;
    ImagePtr first = ctx.image(0, 0);
    const int cw = ctx.i("cell_width") > 0 ? ctx.i("cell_width") : first->width;
    const int ch = ctx.i("cell_height") > 0 ? ctx.i("cell_height") : first->height;
    if ((int64_t)cw * cols > imgutil::kMaxImageSize || (int64_t)ch * rows > imgutil::kMaxImageSize)
        ctx.fail("atlas size " + std::to_string((int64_t)cw * cols) + "x" + std::to_string((int64_t)ch * rows) +
                 " exceeds 8192; reduce cell_width/cell_height or change columns");
    std::vector<ImagePtr> cells((size_t)n);
    for (int i = 0; i < n; ++i) cells[(size_t)i] = matchSize(ctx.image(0, i), cw, ch);
    auto out = std::make_shared<Image>(cw * cols, ch * rows); // empty cells stay transparent black
    fillPixels(*out, [&](int x, int y, float, float) {
        const int i = (y / ch) * cols + x / cw; // row-major from the top-left
        return i < n ? cells[(size_t)i]->at(x % cw, y % ch) : Vec4(0);
    });
    ctx.setOutput(out);
}

NodeTypeDef makeAtlas() {
    NodeTypeDef d;
    d.name = "img.atlas";
    d.label = "Atlas";
    d.category = "Image/Transform";
    d.description =
        "Packs any number of images into a grid, row-major from the top-left (UE SubUV order). Use it to build sprite "
        "sheets of variations (e.g. several debris or spark shapes) for random sub-image selection in Niagara.";
    PortDef images = imageIn("images");
    images.multi = true;
    d.inputs = {images};
    d.outputs = {imageOut()};
    d.params = {
        P::Int("columns", 0).hardRange(0, 256).tip("Cells per row; 0 = automatic (ceil(sqrt(count)), close to square)."),
        P::Int("cell_width", 0).hardRange(0, 8192).tip("Cell width in pixels; 0 = width of the first input. Inputs are resized to the cell."),
        P::Int("cell_height", 0).hardRange(0, 8192).tip("Cell height in pixels; 0 = height of the first input."),
    };
    d.cook = cookAtlas;
    return d;
}
VFX_REGISTER_NODE(makeAtlas);

} // namespace
} // namespace vfx

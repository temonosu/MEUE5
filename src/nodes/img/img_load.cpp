// img.load — reads an image file. Spec: docs/spec/07-nodes-image.md (REQ-IMG-013)
#include "core/image_io.h"
#include "nodes/img/img_util.h"

#include <filesystem>

namespace vfx {
namespace {

void cookLoad(CookContext& ctx) {
    const std::string& file = ctx.s("file");
    if (file.empty()) ctx.fail("no file set: choose an image file (png, jpg, tga, bmp, hdr, exr)");
    std::error_code ec;
    std::filesystem::path path(file);
    if (path.is_relative()) path = std::filesystem::absolute(path, ec); // relative to the current directory
    if (ec || !std::filesystem::is_regular_file(path, ec))
        ctx.fail("cannot read image '" + file + "': file does not exist (resolved to '" + path.string() + "')");
    std::string error;
    auto img = loadImageFile(path.string(), ctx.b("srgb_to_linear"), &error);
    if (!img || img->empty()) ctx.fail("cannot read image '" + path.string() + "': " + (error.empty() ? "unsupported or corrupt file" : error));
    if (img->width > imgutil::kMaxImageSize || img->height > imgutil::kMaxImageSize)
        ctx.fail("image '" + path.string() + "' is larger than 8192 pixels; downscale it before loading");
    ctx.setOutput(img);
}

NodeTypeDef makeLoad() {
    NodeTypeDef d;
    d.name = "img.load";
    d.label = "Load Image";
    d.category = "Image/Generate";
    d.description =
        "Loads an image file (PNG, JPG, TGA, BMP, HDR, EXR) as linear float RGBA. Use it to bring painted masks, "
        "photo textures or renders from other tools into the graph.";
    d.outputs = {imageOut()};
    d.params = {
        P::File("file").tip("Image path. Relative paths resolve against the project file directory (current directory when unsaved)."),
        P::Bool("srgb_to_linear", true).tip("Convert 8-bit sRGB colour to linear (disable for data maps such as masks or normals)."),
    };
    d.cook = cookLoad;
    return d;
}
VFX_REGISTER_NODE(makeLoad);

} // namespace
} // namespace vfx

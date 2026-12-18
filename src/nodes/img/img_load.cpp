// img.load — reads an image file. Spec: docs/spec/07-nodes-image.md (REQ-IMG-013)
#include "core/hash.h"
#include "core/image_io.h"
#include "nodes/img/img_util.h"

#include <filesystem>

namespace vfx {
namespace {

std::filesystem::path resolveImagePath(const std::string& file, std::error_code& ec) {
    ec.clear();
    std::filesystem::path path(file);
    if (path.is_relative()) path = std::filesystem::absolute(path, ec); // relative to the current directory
    return path.lexically_normal();
}

uint64_t loadContentStamp(const Node&, const std::function<const ParamValue&(std::string_view)>& param) {
    const std::string& file = param("file").s;
    if (file.empty()) return 0;
    std::error_code ec;
    const std::filesystem::path path = resolveImagePath(file, ec);
    Hasher h;
    h.str(path.string());
    if (ec || !std::filesystem::is_regular_file(path, ec)) {
        h.i32(0);
        return h.value();
    }
    const uint64_t size = std::filesystem::file_size(path, ec);
    const bool sizeOk = !ec;
    ec.clear();
    const auto mt = std::filesystem::last_write_time(path, ec);
    const int64_t mtime = ec ? 0 : (int64_t)mt.time_since_epoch().count();
    h.i32(1).u64(sizeOk ? size : 0ull).u64((uint64_t)mtime);
    return h.value();
}

void cookLoad(CookContext& ctx) {
    const std::string& file = ctx.s("file");
    if (file.empty()) ctx.fail("no file set: choose an image file (png, jpg, tga, bmp, hdr, exr)");
    std::error_code ec;
    const std::filesystem::path path = resolveImagePath(file, ec);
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
        "photo textures, AI-generated motifs or renders from other tools into the graph. Reloads automatically when the file changes on disk.";
    d.outputs = {imageOut()};
    d.params = {
        P::File("file").tip("Image path. Relative paths resolve against the project file directory (current directory when unsaved)."),
        P::Bool("srgb_to_linear", true).tip("Convert 8-bit sRGB colour to linear (disable for data maps such as masks or normals)."),
    };
    d.cook = cookLoad;
    d.contentStamp = loadContentStamp;
    return d;
}
VFX_REGISTER_NODE(makeLoad);

} // namespace
} // namespace vfx

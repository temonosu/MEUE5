// out.texture — writes the input image as a UE texture (PNG/TGA/EXR/HDR) with importer settings.
// Spec: docs/spec/10-export-ue5.md REQ-EXPORT-010.
#include "export/export_internal.h"

#include <cstdio>

namespace vfx {
namespace {

using namespace exportutil;

const std::vector<std::string> kFormats = {"png8", "png16", "tga", "exr16", "exr32", "hdr"};
const std::vector<std::string> kChannels = {"rgba", "rgb", "grey", "grey_alpha"};
const std::vector<std::string> kCompression = {"default", "masks", "grayscale", "normalmap", "hdr", "alpha", "vector_displacement", "bc7", "user_interface"};

bool isIntegerFormat(ImageFileFormat f) { return f == ImageFileFormat::PNG8 || f == ImageFileFormat::PNG16 || f == ImageFileFormat::TGA; }

// Data textures must not contain alpha = 0 (PNG infill and other tools rewrite RGB under it). Returns
// the image with alpha raised to the smallest non-zero code value, or the input when nothing changes.
ImagePtr liftZeroAlpha(const ImagePtr& img, ImageFileFormat fmt, bool& changed) {
    const float minA = fmt == ImageFileFormat::PNG16 ? 1.0f / 65535.0f : 1.0f / 255.0f;
    changed = false;
    for (size_t i = 0; i < img->pixelCount(); ++i)
        if (img->data[i * 4 + 3] < minA * 0.5f) { changed = true; break; }
    if (!changed) return img;
    auto out = cloneImage(img);
    for (size_t i = 0; i < out->pixelCount(); ++i) out->data[i * 4 + 3] = std::max(out->data[i * 4 + 3], minA);
    return out;
}

void exportTexture(CookContext& ctx, ExportSink& sink) {
    const std::string base = "T_" + baseName(ctx);
    const std::string& node = ctx.node().name;
    ImageFileFormat fmt;
    if (!parseImageFileFormat(ctx.s("format"), fmt)) ctx.fail("unknown format '" + ctx.s("format") + "'");
    const std::string role = ctx.s("role");
    const int channels = fmt == ImageFileFormat::HDR ? 3 : channelCount(ctx.s("channels"));
    std::string compression = ctx.s("compression");
    bool srgb = ctx.b("srgb");
    if (role != "color") srgb = false;              // masks, normals, flow, thresholds and data are linear
    if (role == "normal") compression = "normalmap"; // REQ-EXPORT-010: normal maps are always TC_Normalmap
    if (!isIntegerFormat(fmt)) srgb = false;         // EXR / HDR always hold linear values

    ImageWriteOptions wo;
    wo.format = fmt;
    wo.channels = channels;
    wo.srgbEncode = srgb;
    const std::string ext = imageFileExtension(fmt);

    json meta0 = json::object();
    const Vec2 subUv = ctx.v2("sub_uv");
    const int subCols = (int)std::lround(subUv.x), subRows = (int)std::lround(subUv.y);

    auto writeOne = [&](const ImagePtr& input, const std::string& assetName, const std::string& file, double frame, bool seq) {
        if (!input || input->empty()) ctx.fail("input image is empty at frame " + std::to_string(frame));
        ImagePtr img = input;
        if (role != "color" && (channels == 2 || channels == 4) && isIntegerFormat(fmt)) {
            bool changed = false;
            img = liftZeroAlpha(img, fmt, changed);
            if (changed) ctx.warn("alpha 0 raised to the smallest non-zero value: data textures must not contain alpha 0 (use channels=rgb if alpha is unused)");
        }
        const std::string path = joinPath(sink.directory, file);
        writeImageOrFail(ctx, path, *img, wo);
        json meta = textureMeta(assetName, node, *img, ctx.s("format"), channels, srgb, compression, ctx.s("address"), ctx.b("mipmaps"), role);
        if (subCols > 0 && subRows > 0) {
            json s = json::object();
            s["columns"] = subCols;
            s["rows"] = subRows;
            s["frames"] = subCols * subRows;
            meta["sub_uv"] = s;
        }
        if (seq) {
            meta["sequence"] = true;
            meta["frame"] = frame;
        }
        sink.add(path, "texture", meta);
    };

    if (!ctx.b("sequence")) {
        writeOne(ctx.image(0), base, base + ext, ctx.frame(), false);
        return;
    }
    // Image sequence over the project frame range: name.####.ext
    const int f0 = ctx.frameStart(), f1 = ctx.frameEnd();
    if (f1 < f0) ctx.fail("project frame range is empty");
    for (int f = f0; f <= f1; ++f) {
        if (ctx.cancelled()) ctx.fail("cancelled");
        reportProgress(sink, (float)(f - f0) / (float)(f1 - f0 + 1), "writing " + base + " frame " + std::to_string(f));
        char num[16];
        std::snprintf(num, sizeof(num), "%04d", f);
        writeOne(ctx.imageAt(0, f), base + "_" + num, base + "." + num + ext, f, true);
    }
}

NodeTypeDef makeOutTexture() {
    NodeTypeDef d;
    d.name = "out.texture";
    d.label = "Texture Output";
    d.category = "Output";
    d.description =
        "Writes the input image as an Unreal Engine Texture2D source file (T_<name>.png/.tga/.exr/.hdr) with importer hints "
        "(sRGB, compression, addressing, mips). Optionally writes the project frame range as a numbered sequence.";
    d.inputs = {imageIn()};
    d.outputs = {imageOut()};
    d.params = {
        P::String("name", "").tip("Asset name without prefix; the file is T_<name>. Empty = node name."),
        P::Menu("format", kFormats, 0).tip("File format: png8/png16 (integer), tga, exr16/exr32 (half/float, linear), hdr (RGBE, linear)."),
        P::Menu("channels", kChannels, 0).tip("Channels written: rgba, rgb, grey (red as one channel), grey_alpha (red + alpha)."),
        P::Bool("srgb", true).tip("Colour data (sRGB-encoded for 8/16-bit formats). Off for masks, vectors and other linear data."),
        P::Menu("compression", kCompression, 0).tip("UE TextureCompressionSettings to apply on import (default = DXT, masks, grayscale, normalmap, hdr, ...)."),
        P::Menu("address", {"wrap", "clamp"}, 0).tip("UE texture addressing (AddressX/Y) on import."),
        P::Bool("mipmaps", true).tip("Generate mipmaps in UE (off = TMGS_NoMipmaps, for lookup / data textures)."),
        P::Menu("role", {"color", "mask", "normal", "flow", "threshold", "data"}, 0)
            .tip("What the texture holds. Non-colour roles are written linear; normal also forces normalmap compression."),
        P::Vec2("sub_uv", 0, 0).range(0, 16).tip("Columns and rows if the image is already a flipbook atlas (0,0 = not an atlas)."),
        P::Bool("sequence", false).tip("Write every frame of the project range as name.####.ext instead of the current frame."),
    };
    d.cook = [](CookContext& ctx) { ctx.setOutput(ctx.input(0)); };
    d.exportFn = exportTexture;
    return d;
}
VFX_REGISTER_NODE(makeOutTexture);

} // namespace
} // namespace vfx

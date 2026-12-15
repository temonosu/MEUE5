// out.flipbook — bakes an animated image into a SubUV atlas (and optionally a motion-vector atlas).
// Spec: docs/spec/10-export-ue5.md REQ-EXPORT-011; SubUV layout: docs/research/ue5-formats.md §4.
#include "export/export_internal.h"
#include "nodes/base/flipbook_cells.h"

namespace vfx {
namespace {

using namespace exportutil;

const std::vector<std::string> kFormats = {"png8", "png16", "tga", "exr16", "exr32", "hdr"};
const std::vector<std::string> kChannels = {"rgba", "rgb", "grey", "grey_alpha"};
const std::vector<std::string> kCompression = {"default", "masks", "grayscale", "normalmap", "hdr", "alpha", "vector_displacement", "bc7", "user_interface"};

void exportFlipbook(CookContext& ctx, ExportSink& sink) {
    const std::string base = baseName(ctx);
    const std::string& node = ctx.node().name;
    const int cols = ctx.i("columns"), rows = ctx.i("rows");
    if (cols < 1 || rows < 1) ctx.fail("columns and rows must be >= 1");
    const int n = cols * rows;
    const double start = ctx.params().d("start_frame"), step = ctx.params().d("frame_step");
    if (!(step > 0)) ctx.fail("frame_step must be > 0");
    ImageFileFormat fmt;
    if (!parseImageFileFormat(ctx.s("format"), fmt)) ctx.fail("unknown format '" + ctx.s("format") + "'");
    const bool integerFmt = fmt == ImageFileFormat::PNG8 || fmt == ImageFileFormat::PNG16 || fmt == ImageFileFormat::TGA;
    const bool srgb = ctx.b("srgb") && integerFmt;
    const int channels = fmt == ImageFileFormat::HDR ? 3 : channelCount(ctx.s("channels"));
    const int loopBlend = flipbook::loopBlendCells(ctx.i("loop_blend"), n);
    const bool loops = ctx.b("loop") || loopBlend > 0; // the source may already loop on its own

    // ---- gather the frames (row-major, top-left first: cell i = frame start + i * step)
    auto fetch = [&](double frame) {
        ImagePtr img = ctx.imageAt(0, frame);
        if (!img || img->empty()) ctx.fail("input image is empty at frame " + std::to_string(frame));
        return img;
    };
    ImagePtr first = fetch(start);
    const int cw = ctx.i("cell_width") > 0 ? ctx.i("cell_width") : first->width;
    const int ch = ctx.i("cell_height") > 0 ? ctx.i("cell_height") : first->height;
    if ((int64_t)cw * cols > 8192 || (int64_t)ch * rows > 8192)
        ctx.fail("atlas would be " + std::to_string((int64_t)cw * cols) + "x" + std::to_string((int64_t)ch * rows) +
                 " (max 8192): reduce cell_width / cell_height or the number of columns / rows");

    // Same cells as img.flipbook (shared rule): the last loop_blend cells are cross-faded towards the frames
    // just before the start, so the last cell flows into the first one.
    std::vector<Image> cells;
    cells.reserve(n);
    for (int i = 0; i < n; ++i) {
        if (ctx.cancelled()) ctx.fail("cancelled");
        reportProgress(sink, 0.8f * (float)i / (float)n, "flipbook " + base + ": frame " + std::to_string(i + 1) + "/" + std::to_string(n));
        cells.push_back(flipbook::cell(i, n, start, step, loopBlend, cw, ch, fetch));
    }

    Image atlas(cw * cols, ch * rows);
    for (int i = 0; i < n; ++i) flipbook::blit(atlas, cells[(size_t)i], i % cols, i / cols);

    const std::string assetName = "T_" + base + "_SubUV" + std::to_string(cols) + "x" + std::to_string(rows);
    const std::string path = joinPath(sink.directory, assetName + imageFileExtension(fmt));
    ImageWriteOptions wo;
    wo.format = fmt;
    wo.channels = channels;
    wo.srgbEncode = srgb;
    writeImageOrFail(ctx, path, atlas, wo);

    const double fps = ctx.fps() / step;
    json meta = textureMeta(assetName, node, atlas, ctx.s("format"), channels, srgb, ctx.s("compression"), ctx.s("address"), ctx.b("mipmaps"), "color");
    json subUv = json::object();
    subUv["columns"] = cols;
    subUv["rows"] = rows;
    subUv["frames"] = n;
    subUv["fps"] = fps;
    subUv["loop"] = loops;
    meta["sub_uv"] = subUv;

    if (ctx.b("motion_vectors")) {
        // Flow from each cell to the next (the last cell wraps to the first only when looping).
        const float maxDisp = ctx.f("mv_max_displacement");
        if (!(maxDisp > 0)) ctx.fail("mv_max_displacement must be > 0");
        Image mv(cw * cols, ch * rows, Vec4(0.5f, 0.5f, 0.0f, 1.0f));
        for (int i = 0; i < n; ++i) {
            if (ctx.cancelled()) ctx.fail("cancelled");
            reportProgress(sink, 0.8f + 0.2f * (float)i / (float)n, "flipbook " + base + ": motion vectors " + std::to_string(i + 1));
            const int next = i + 1 < n ? i + 1 : (loops ? 0 : -1);
            if (next < 0) continue; // no successor: zero motion
            const std::vector<Vec2> flow = opticalFlow(cells[(size_t)i], cells[(size_t)next]);
            const int ox = (i % cols) * cw, oy = (i / cols) * ch;
            for (int y = 0; y < ch; ++y)
                for (int x = 0; x < cw; ++x) {
                    const Vec2 f = flow[(size_t)y * cw + x];
                    // RG = 0.5 + displacement in cell UV / (2 * max displacement); V grows downward.
                    const float r = saturate(0.5f + (f.x / (float)cw) / (2.0f * maxDisp));
                    const float g = saturate(0.5f + (f.y / (float)ch) / (2.0f * maxDisp));
                    mv.set(ox + x, oy + y, Vec4(r, g, 0.0f, 1.0f));
                }
        }
        const std::string mvName = "T_" + base + "_MV";
        const std::string mvFile = mvName + ".png";
        ImageWriteOptions mo;
        mo.format = ImageFileFormat::PNG8;
        mo.channels = 3; // RG used, no alpha (data PNGs never carry alpha 0)
        mo.srgbEncode = false;
        writeImageOrFail(ctx, joinPath(sink.directory, mvFile), mv, mo);
        json mvMeta = textureMeta(mvName, node, mv, "png8", 3, false, "vector_displacement", ctx.s("address"), ctx.b("mipmaps"), "motion_vector");
        mvMeta["sub_uv"] = subUv;
        mvMeta["motion_vector_strength"] = maxDisp;
        sink.add(joinPath(sink.directory, mvFile), "texture", mvMeta);
        meta["motion_vector_texture"] = mvFile;
        meta["motion_vector_strength"] = maxDisp;
    }
    sink.add(path, "flipbook", meta);
    reportProgress(sink, 1.0f, "flipbook " + base + " written");
}

NodeTypeDef makeOutFlipbook() {
    NodeTypeDef d;
    d.name = "out.flipbook";
    d.label = "Flipbook Output";
    d.category = "Output";
    d.description =
        "Bakes an animated image into a SubUV flipbook atlas texture for UE particles (T_<name>_SubUV<cols>x<rows>, row-major from "
        "the top-left, as Niagara SubUV expects), optionally with a motion-vector atlas T_<name>_MV for frame blending.";
    d.inputs = {imageIn()};
    d.outputs = {imageOut()};
    d.params = {
        P::String("name", "").tip("Asset name without prefix (T_<name>_SubUV...). Empty = node name."),
        P::Int("columns", 8).hardRange(1, 64).tip("Number of cells across the atlas."),
        P::Int("rows", 8).hardRange(1, 64).tip("Number of cells down the atlas."),
        P::Float("start_frame", 0).range(0, 240).expr("$FSTART").tip("Frame shown in the first (top-left) cell."),
        P::Float("frame_step", 1).range(0.25, 8).tip("Frames between consecutive cells (2 = every other frame)."),
        P::Int("loop_blend", 0).hardRange(0, 4096).tip("Cross-fade the last N cells (at most cells - 1) into the frames before start_frame so the flipbook loops; same rule as img.flipbook. Marks the flipbook as looping."),
        P::Bool("loop", false).tip("The source already loops over the baked frames (e.g. noise with loop_period): mark the flipbook as looping in the manifest and let the last cell's motion vector point to the first cell. Always on when loop_blend > 0."),
        P::Menu("format", kFormats, 0).tip("File format of the atlas."),
        P::Menu("channels", kChannels, 0).tip("Channels written: rgba, rgb, grey, grey_alpha."),
        P::Bool("srgb", true).tip("Colour data (sRGB-encoded for 8/16-bit formats). Off for linear data."),
        P::Menu("compression", kCompression, 0).tip("UE TextureCompressionSettings to apply on import."),
        P::Bool("motion_vectors", false).tip("Also write a motion-vector atlas (optical flow between cells, RG centred at 0.5)."),
        P::Float("mv_max_displacement", 0.05).range(0.001, 0.5).tip("Displacement (in cell UV) that maps to 0/1 in the motion-vector atlas; use it as the material's MV strength."),
        P::Int("cell_width", 0).hardRange(0, 8192).tip("Cell width in pixels (0 = input width). The atlas may not exceed 8192 pixels."),
        P::Int("cell_height", 0).hardRange(0, 8192).tip("Cell height in pixels (0 = input height). The atlas may not exceed 8192 pixels."),
        P::Menu("address", {"clamp", "wrap"}, 0).tip("UE texture addressing on import (clamp avoids bleeding between cells)."),
        P::Bool("mipmaps", true).tip("Generate mipmaps in UE."),
    };
    d.cook = [](CookContext& ctx) { ctx.setOutput(ctx.input(0)); };
    d.exportFn = exportFlipbook;
    return d;
}
VFX_REGISTER_NODE(makeOutFlipbook);

} // namespace
} // namespace vfx

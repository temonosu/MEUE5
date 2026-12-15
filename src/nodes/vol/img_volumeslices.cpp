// img.volumeslices — volume to slice image or pseudo volume texture atlas. Spec: docs/spec/08-nodes-sim-volume.md REQ-VOL-016
#include "nodes/vol/vol_common.h"

namespace vfx {
namespace {
using namespace volnode;

void cookVolumeSlices(CookContext& ctx) {
    VolumePtr in = ctx.volume(0);
    if (in->empty()) { ctx.setOutput(std::make_shared<Image>(1, 1)); return; }
    const int axis = clampT(ctx.menu("axis"), 0, 2);
    const bool atlas = ctx.menuIs("mode", "atlas");
    const int n[3] = {in->nx, in->ny, in->nz};
    // In-plane axes and orientation. Image rows grow downwards, so +Y points up in x/z slices;
    // y slices are seen from above with +X right and +Z down.
    const int ua = axis == 0 ? 2 : 0, va = axis == 1 ? 2 : 1;
    const bool flipV = axis != 1;
    const int nu = n[ua], nv = n[va], ns = n[axis];
    const int cell = clampT(ctx.i("cell_size"), 0, 8192);
    const int tw = cell > 0 ? cell : nu, th = cell > 0 ? cell : nv;
    int cols = 1, rows = 1, slices = 1;
    if (atlas) {
        slices = ns;
        cols = ctx.i("columns") > 0 ? std::min(ctx.i("columns"), ns) : (int)std::ceil(std::sqrt((double)ns));
        rows = (ns + cols - 1) / cols;
    }
    if ((int64_t)cols * tw > 8192 || (int64_t)rows * th > 8192)
        ctx.fail("image would exceed 8192 pixels (" + std::to_string(cols * tw) + "x" + std::to_string(rows * th) + "); lower cell_size or change columns");
    const float slicePos = clampT(ctx.f("position"), 0.0f, 1.0f) * (float)ns; // slice mode, continuous grid coordinate
    const bool vec = in->components == 3;
    auto img = std::make_shared<Image>(cols * tw, rows * th, Vec4(0, 0, 0, 0));
    parallelFor(0, img->height, 4, [&](int64_t y0, int64_t y1) {
        for (int py = (int)y0; py < (int)y1; ++py) {
            const int row = py / th, ty = py % th;
            for (int px = 0; px < img->width; ++px) {
                const int col = px / tw, tx = px % tw;
                const int k = row * cols + col;
                if (k >= slices) continue;
                float g[3];
                g[axis] = atlas ? (float)k + 0.5f : slicePos;
                g[ua] = ((float)tx + 0.5f) / (float)tw * (float)nu;
                const float gv = ((float)ty + 0.5f) / (float)th * (float)nv;
                g[va] = flipV ? (float)nv - gv : gv;
                const Vec3 v = in->sampleGrid(g[0], g[1], g[2]);
                img->set(px, py, vec ? Vec4(encodeVector(v), 1.0f) : Vec4(v.x, v.x, v.x, 1.0f));
            }
        }
    });
    ctx.setOutput(img);
}

NodeTypeDef makeVolumeSlices() {
    NodeTypeDef d;
    d.name = "img.volumeslices";
    d.label = "Volume Slices";
    d.category = "Image/Volume";
    d.description =
        "Turn a volume into an image: a single cross-section (slice), or every slice tiled into an atlas = pseudo volume "
        "texture (UE builds Volume Textures from such tiled 2D textures). Tile k holds slice k, left to right then top to "
        "bottom. Scalars go to RGB, vectors are encoded as RGB = 0.5 + 0.5 v.";
    d.inputs = {volumeIn()};
    d.outputs = {imageOut()};
    d.params = {
        P::Menu("mode", {"slice", "atlas"}, 1).tip("slice = one cross-section; atlas = all slices tiled into one image."),
        P::Menu("axis", {"x", "y", "z"}, 1).tip("Slicing axis. y (default) gives horizontal slices = UE Z slices after the Y-up -> Z-up conversion."),
        P::Float("position", 0.5).hardRange(0, 1).tip("slice mode: position of the cross-section along the axis (0 = min, 1 = max), interpolated between slices."),
        P::Int("columns", 0).range(0, 32).hardRange(0, 256).tip("atlas mode: tiles per row (0 = automatic, ceil(sqrt(slice count)))."),
        P::Int("cell_size", 0).range(0, 512).hardRange(0, 8192).tip("Pixel size of each tile (square, resampled bilinearly). 0 = the grid resolution of the slice plane."),
    };
    d.cook = cookVolumeSlices;
    return d;
}
VFX_REGISTER_NODE(makeVolumeSlices);

} // namespace
} // namespace vfx

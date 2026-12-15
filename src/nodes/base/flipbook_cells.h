// The cells of a SubUV flipbook atlas, shared by img.flipbook (src/nodes/imgfx) and out.flipbook
// (src/export) so both build the same atlas. Header only; depends on the core alone.
// Spec: docs/spec/07-nodes-image.md REQ-IMG-056, docs/spec/10-export-ue5.md REQ-EXPORT-011
#pragma once
#include "core/node.h"

#include <algorithm>

namespace vfx::flipbook {

// Number of tail cells that are cross-faded for a seamless loop: loop_blend limited to 0 .. cells - 1
// (the first cell is never blended).
inline int loopBlendCells(int loopBlend, int cells) { return clampT(loopBlend, 0, std::max(0, cells - 1)); }

// Share of the pre-start frame in tail cell j (0 = first blended cell) of `blend` blended cells:
// 1/(blend+1) ... blend/(blend+1). The next step, (blend+1)/(blend+1), is the first cell itself, so the
// last cell is never a plain copy of the frame before the start.
inline float loopBlendWeight(int j, int blend) { return (float)(j + 1) / (float)(blend + 1); }

// Cell i (row-major from the top-left) of a flipbook with `cells` cells: the source at frame
// start + i * step resampled to cw x ch. The last loopBlendCells() cells are cross-faded towards the frames
// one loop earlier (start + (i - cells) * step), so the last cell flows into the first one.
// fetch(frame) returns the (non-empty) source image at a frame.
template <class Fetch>
Image cell(int i, int cells, double start, double step, int loopBlend, int cw, int ch, Fetch&& fetch) {
    auto sized = [&](double frame) -> Image {
        const ImagePtr img = fetch(frame);
        return (img->width == cw && img->height == ch) ? *img : img->resized(cw, ch);
    };
    Image out = sized(start + i * step);
    const int blend = loopBlendCells(loopBlend, cells);
    const int j = i - (cells - blend);
    if (j >= 0) {
        const Image pre = sized(start + (double)(i - cells) * step);
        const float w = loopBlendWeight(j, blend);
        for (size_t k = 0; k < out.data.size(); ++k) out.data[k] = lerp(out.data[k], pre.data[k], w);
    }
    return out;
}

// Copies a cell into its place in the atlas (cell size = the size of `cell`).
inline void blit(Image& atlas, const Image& cell, int col, int row) {
    for (int y = 0; y < cell.height; ++y)
        std::copy(cell.px(0, y), cell.px(0, y) + (size_t)cell.width * 4, atlas.px(col * cell.width, row * cell.height + y));
}

} // namespace vfx::flipbook

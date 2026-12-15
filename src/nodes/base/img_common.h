// Shared helpers for image nodes.
#pragma once
#include "core/node.h"
#include "core/parallel.h"

namespace vfx {

// Standard resolution parameters used by every image generator.
inline std::vector<ParamDef> resolutionParams(int w = 512, int h = 512) {
    return {P::Int("width", w).hardRange(1, 8192).tip("Image width in pixels."), P::Int("height", h).hardRange(1, 8192).tip("Image height in pixels.")};
}
inline std::shared_ptr<Image> newImage(CookContext& ctx) { return std::make_shared<Image>(ctx.i("width"), ctx.i("height")); }

// Calls fn(x, y, u, v) -> Vec4 for every pixel in parallel (u, v are pixel-centre UVs) and stores the result.
template <class F> inline void fillPixels(Image& img, F&& fn) {
    const int w = img.width, h = img.height;
    parallelFor(0, h, 8, [&](int64_t y0, int64_t y1) {
        for (int y = (int)y0; y < (int)y1; ++y) {
            const float v = ((float)y + 0.5f) / (float)h;
            float* d = img.px(0, y);
            for (int x = 0; x < w; ++x, d += 4) {
                const Vec4 c = fn(x, y, ((float)x + 0.5f) / (float)w, v);
                d[0] = c.x; d[1] = c.y; d[2] = c.z; d[3] = c.w;
            }
        }
    });
}

// Returns `img` resampled to (w, h) when its size differs, otherwise `img` itself.
inline ImagePtr matchSize(const ImagePtr& img, int w, int h) {
    if (!img || (img->width == w && img->height == h)) return img;
    return std::make_shared<Image>(img->resized(w, h));
}

} // namespace vfx

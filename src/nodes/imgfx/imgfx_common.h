// Shared helpers for the image filter / time nodes (src/nodes/imgfx). Spec: docs/spec/07-nodes-image.md §B2
#pragma once
#include "nodes/base/img_common.h"

#include <array>
#include <functional>
#include <vector>

namespace vfx {
namespace imgfx {

// ---- parameters
// `wrap: M{repeat|clamp|mirror|black} = repeat` (the common neighbourhood-filter parameter).
ParamDef wrapParam();
// Reads a wrap menu ("repeat", "clamp", "mirror", "black") into a WrapMode.
WrapMode wrapMode(const CookContext& ctx, std::string_view name = "wrap");
// `channels: M{rgb|rgba|r|g|b|a}` with the given default item index.
ParamDef channelsParam(int defIndex);
// Which RGBA channels the `channels` menu selects.
std::array<bool, 4> channelMask(const CookContext& ctx);
// Copies the channels NOT selected by `mask` from `src` into `dst` (same size).
void restoreChannels(Image& dst, const Image& src, const std::array<bool, 4>& mask);

// ---- addressing / sampling
// Maps an integer coordinate into [0, n) for the wrap mode; returns -1 for Black outside the image.
inline int wrapIndex(int c, int n, WrapMode m) {
    if (c >= 0 && c < n) return c;
    switch (m) {
        case WrapMode::Repeat: return wrapi(c, n);
        case WrapMode::Clamp: return clampT(c, 0, n - 1);
        case WrapMode::Mirror: { int p = wrapi(c, 2 * n); return p < n ? p : 2 * n - 1 - p; }
        default: return -1;
    }
}
// Bilinear sample in pixel coordinates (pixel centres at integers) with per-axis wrap modes.
Vec4 samplePx(const Image& img, float fx, float fy, WrapMode wx, WrapMode wy);
inline Vec4 samplePx(const Image& img, float fx, float fy, WrapMode w) { return samplePx(img, fx, fy, w, w); }
// Bilinear sample of a single-channel plane in pixel coordinates.
float samplePlane(const std::vector<float>& p, int w, int h, float fx, float fy, WrapMode wrap);

// ---- filters
// Separable Gaussian blur of an interleaved float buffer with `nc` channels, in place. sigma in pixels.
void gaussianBlur(float* data, int w, int h, int nc, float sigma, WrapMode wrap);
inline void gaussianBlur(Image& img, float sigma, WrapMode wrap) { gaussianBlur(img.data.data(), img.width, img.height, 4, sigma, wrap); }
// Per-pixel luminance plane.
std::vector<float> luminancePlane(const Image& img);
// 3x3 Sobel gradient of a plane, in value units per pixel (+x right, +y down).
void sobel(const std::vector<float>& p, int w, int h, WrapMode wrap, std::vector<Vec2>& grad);

// ---- distance transform
// Exact squared Euclidean distance from every pixel to the nearest pixel with feature[i] != 0
// (Felzenszwalb & Huttenlocher, linear time). `periodic` treats the image as a torus. Pixels with no
// feature anywhere get +inf. If `nearest` is given it receives the index (y*w+x) of the nearest feature
// pixel (-1 if none).
void distanceTransform(const std::vector<uint8_t>& feature, int w, int h, bool periodic, std::vector<float>& dist2,
                       std::vector<int>* nearest = nullptr);

// ---- optical flow
struct FlowSettings {
    int levels = 4;
    int iterations = 30;
    float smoothness = 1.0f;
};
// Dense flow a -> b in pixels (b(p + flow(p)) ~= a(p)), coarse-to-fine Horn-Schunck with warping on the
// luminance. a and b must have the same size. `cancelled` is polled between levels (may be empty).
std::vector<Vec2> opticalFlow(const Image& a, const Image& b, const FlowSettings& s, const std::function<bool()>& cancelled);
inline float encodeVec(float v) { return saturate(0.5f + 0.5f * v); }
inline float decodeVec(float c) { return (c - 0.5f) * 2.0f; }

} // namespace imgfx
} // namespace vfx

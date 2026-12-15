// Helpers shared by the image generator / colour / channel nodes (src/nodes/img).
#pragma once
#include "nodes/base/img_common.h"

#include <array>
#include <string>

namespace vfx::imgutil {

constexpr int kMaxImageSize = 8192;

// ---- `channels: M{rgb|rgba|r|g|b|a}` -------------------------------------------------------
inline ParamDef channelsParam(int defIndex = 0) {
    return P::Menu("channels", {"rgb", "rgba", "r", "g", "b", "a"}, defIndex)
        .tip("Channels the operation affects; the others pass through unchanged.");
}
using ChannelMask = std::array<bool, 4>;
inline ChannelMask channelMask(const std::string& s) {
    if (s == "rgba") return {true, true, true, true};
    if (s == "r") return {true, false, false, false};
    if (s == "g") return {false, true, false, false};
    if (s == "b") return {false, false, true, false};
    if (s == "a") return {false, false, false, true};
    return {true, true, true, false}; // rgb
}

// ---- `source: M{luminance|r|g|b|a}` ---------------------------------------------------------
inline const std::vector<std::string>& sourceItems() {
    static const std::vector<std::string> items = {"luminance", "r", "g", "b", "a"};
    return items;
}
// index 0 = luminance, 1..4 = r, g, b, a
inline float sourceValue(Vec4 c, int source) { return source <= 0 ? luminance(c) : c[std::min(source, 4) - 1]; }

// ---- `wrap: M{repeat|clamp|mirror|black}` ---------------------------------------------------
inline ParamDef wrapParam() {
    return P::Menu("wrap", {"repeat", "clamp", "mirror", "black"}, 0)
        .tip("How pixels outside the image are read. repeat keeps tileable textures tileable.");
}
inline WrapMode wrapMode(const CookContext& ctx) { return (WrapMode)std::clamp(ctx.menu("wrap"), 0, 3); }

// ---- per-pixel filters -----------------------------------------------------------------------
// Applies fn(Vec4 in, int x, int y) -> Vec4 to every pixel of `in` and returns the new image.
template <class F> std::shared_ptr<Image> mapPixels(const Image& in, F&& fn) {
    auto out = std::make_shared<Image>(in.width, in.height);
    const int w = in.width;
    parallelFor(0, in.height, 8, [&](int64_t y0, int64_t y1) {
        for (int y = (int)y0; y < (int)y1; ++y) {
            const float* s = in.px(0, y);
            float* d = out->px(0, y);
            for (int x = 0; x < w; ++x, s += 4, d += 4) {
                const Vec4 c = fn(Vec4(s[0], s[1], s[2], s[3]), x, y);
                d[0] = c.x; d[1] = c.y; d[2] = c.z; d[3] = c.w;
            }
        }
    });
    return out;
}
// Applies a scalar function to the channels selected by `mask`, passing the others through.
template <class F> std::shared_ptr<Image> mapChannels(const Image& in, ChannelMask mask, F&& fn) {
    return mapPixels(in, [&](Vec4 c, int, int) {
        for (int k = 0; k < 4; ++k)
            if (mask[k]) c[k] = fn(c[k]);
        return c;
    });
}

// Replaces NaN / inf by 0 (guards pow/divide results).
inline float finiteOr0(float v) { return std::isfinite(v) ? v : 0.0f; }

// 2D rotation by `deg` degrees, counter-clockwise as seen on screen (V points down).
inline Vec2 rotateScreen(Vec2 p, float deg) {
    const float a = deg * kDegToRad, c = std::cos(a), s = std::sin(a);
    return {c * p.x + s * p.y, -s * p.x + c * p.y};
}

// Separable resample of one axis. Downsampling uses exact area (box) weights, upsampling bilinear
// with the given wrap mode; `nearest` picks the nearest source pixel.
inline Image resampleAxis(const Image& src, int newSize, bool horizontal, bool nearest, WrapMode wrap) {
    const int n = horizontal ? src.width : src.height;
    Image out(horizontal ? newSize : src.width, horizontal ? src.height : newSize);
    if (src.empty() || newSize <= 0) return out;
    const float scale = (float)n / (float)newSize;
    const int lines = horizontal ? src.height : src.width;
    parallelFor(0, lines, 4, [&](int64_t l0, int64_t l1) {
        for (int l = (int)l0; l < (int)l1; ++l) {
            auto get = [&](int i) { return horizontal ? src.fetch(i, l, wrap) : src.fetch(l, i, wrap); };
            for (int i = 0; i < newSize; ++i) {
                Vec4 acc(0);
                if (nearest) {
                    acc = get(std::min((int)std::floor((i + 0.5f) * scale), n - 1));
                } else if (scale > 1.0f) {
                    const float f0 = i * scale, f1 = (i + 1) * scale;
                    float wsum = 0;
                    for (int k = (int)std::floor(f0); k < std::min((int)std::ceil(f1), n); ++k) {
                        const float wk = std::min((float)k + 1, f1) - std::max((float)k, f0);
                        acc += get(k) * wk;
                        wsum += wk;
                    }
                    if (wsum > 0) acc = acc / wsum;
                } else {
                    const float f = (i + 0.5f) * scale - 0.5f;
                    const int k = (int)std::floor(f);
                    acc = lerp(get(k), get(k + 1), f - (float)k);
                }
                if (horizontal) out.set(i, l, acc);
                else out.set(l, i, acc);
            }
        }
    });
    return out;
}
inline Image resample(const Image& src, int w, int h, bool nearest = false, WrapMode wrap = WrapMode::Repeat) {
    if (src.width == w && src.height == h) return src;
    Image tmp = src.width == w ? src : resampleAxis(src, w, true, nearest, wrap);
    return tmp.height == h ? tmp : resampleAxis(tmp, h, false, nearest, wrap);
}

} // namespace vfx::imgutil

// Float RGBA image. Pixel (0,0) is the TOP-LEFT; UV (0,0) is the top-left corner, V grows downward
// (matches UE texture space and PNG row order). Values are linear. See docs/spec/03-data-model.md.
#pragma once
#include "core/data.h"
#include "core/math.h"

#include <vector>

namespace vfx {

enum class WrapMode : uint8_t { Repeat = 0, Clamp, Mirror, Black };
enum class FilterMode : uint8_t { Bilinear = 0, Nearest };

class Image final : public Data {
public:
    Image() = default;
    Image(int w, int h, Vec4 fill = Vec4(0, 0, 0, 0));
    DataType type() const override { return DataType::Image; }
    size_t memoryUsage() const override { return sizeof(*this) + data.capacity() * sizeof(float); }

    int width = 0, height = 0;
    std::vector<float> data; // RGBA, row-major, top row first

    bool empty() const { return width <= 0 || height <= 0; }
    size_t pixelCount() const { return (size_t)width * (size_t)height; }
    float* px(int x, int y) { return &data[((size_t)y * width + x) * 4]; }
    const float* px(int x, int y) const { return &data[((size_t)y * width + x) * 4]; }
    Vec4 at(int x, int y) const { const float* p = px(x, y); return {p[0], p[1], p[2], p[3]}; }
    void set(int x, int y, Vec4 c) { float* p = px(x, y); p[0] = c.x; p[1] = c.y; p[2] = c.z; p[3] = c.w; }
    // Fetch with wrap handling on integer coordinates.
    Vec4 fetch(int x, int y, WrapMode wrap) const;
    // Sample at UV (pixel centres at (x+0.5)/width).
    Vec4 sample(float u, float v, WrapMode wrap = WrapMode::Repeat, FilterMode filter = FilterMode::Bilinear) const;
    void fill(Vec4 c);
    // Box-filter downsample / bilinear upsample to a new size.
    Image resized(int w, int h) const;

    // Per-channel statistics.
    struct Stats {
        Vec4 min, max, mean; // over the finite values of each channel (0 when a channel has none)
        size_t nonFinite = 0; // number of NaN / infinite values
    };
    Stats stats() const;
};

using ImagePtr = std::shared_ptr<const Image>;
// Deep copy for nodes that modify their input (inputs are immutable).
inline std::shared_ptr<Image> cloneImage(const ImagePtr& i) { return i ? std::make_shared<Image>(*i) : std::make_shared<Image>(); }

inline float luminance(Vec4 c) { return 0.2126f * c.x + 0.7152f * c.y + 0.0722f * c.z; }

} // namespace vfx

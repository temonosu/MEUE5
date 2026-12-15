// Image previews, contact sheets and the built-in bitmap font.
// Spec: docs/spec/09-render-preview.md (REQ-RENDER-008, 009)
#include "core/parallel.h"
#include "render/render.h"
#include "render/render_internal.h"

#include <cmath>

namespace vfx {
namespace {

// Classic 5x7 font, printable ASCII 32..126. Five column bytes per glyph; bit 0 is the top row.
const uint8_t kFont5x7[95][5] = {
    {0x00, 0x00, 0x00, 0x00, 0x00}, {0x00, 0x00, 0x5F, 0x00, 0x00}, {0x00, 0x07, 0x00, 0x07, 0x00}, {0x14, 0x7F, 0x14, 0x7F, 0x14}, // ' ' ! " #
    {0x24, 0x2A, 0x7F, 0x2A, 0x12}, {0x23, 0x13, 0x08, 0x64, 0x62}, {0x36, 0x49, 0x55, 0x22, 0x50}, {0x00, 0x05, 0x03, 0x00, 0x00}, // $ % & '
    {0x00, 0x1C, 0x22, 0x41, 0x00}, {0x00, 0x41, 0x22, 0x1C, 0x00}, {0x14, 0x08, 0x3E, 0x08, 0x14}, {0x08, 0x08, 0x3E, 0x08, 0x08}, // ( ) * +
    {0x00, 0x50, 0x30, 0x00, 0x00}, {0x08, 0x08, 0x08, 0x08, 0x08}, {0x00, 0x60, 0x60, 0x00, 0x00}, {0x20, 0x10, 0x08, 0x04, 0x02}, // , - . /
    {0x3E, 0x51, 0x49, 0x45, 0x3E}, {0x00, 0x42, 0x7F, 0x40, 0x00}, {0x42, 0x61, 0x51, 0x49, 0x46}, {0x21, 0x41, 0x45, 0x4B, 0x31}, // 0 1 2 3
    {0x18, 0x14, 0x12, 0x7F, 0x10}, {0x27, 0x45, 0x45, 0x45, 0x39}, {0x3C, 0x4A, 0x49, 0x49, 0x30}, {0x01, 0x71, 0x09, 0x05, 0x03}, // 4 5 6 7
    {0x36, 0x49, 0x49, 0x49, 0x36}, {0x06, 0x49, 0x49, 0x29, 0x1E}, {0x00, 0x36, 0x36, 0x00, 0x00}, {0x00, 0x56, 0x36, 0x00, 0x00}, // 8 9 : ;
    {0x08, 0x14, 0x22, 0x41, 0x00}, {0x14, 0x14, 0x14, 0x14, 0x14}, {0x00, 0x41, 0x22, 0x14, 0x08}, {0x02, 0x01, 0x51, 0x09, 0x06}, // < = > ?
    {0x32, 0x49, 0x79, 0x41, 0x3E}, {0x7E, 0x11, 0x11, 0x11, 0x7E}, {0x7F, 0x49, 0x49, 0x49, 0x36}, {0x3E, 0x41, 0x41, 0x41, 0x22}, // @ A B C
    {0x7F, 0x41, 0x41, 0x22, 0x1C}, {0x7F, 0x49, 0x49, 0x49, 0x41}, {0x7F, 0x09, 0x09, 0x09, 0x01}, {0x3E, 0x41, 0x49, 0x49, 0x7A}, // D E F G
    {0x7F, 0x08, 0x08, 0x08, 0x7F}, {0x00, 0x41, 0x7F, 0x41, 0x00}, {0x20, 0x40, 0x41, 0x3F, 0x01}, {0x7F, 0x08, 0x14, 0x22, 0x41}, // H I J K
    {0x7F, 0x40, 0x40, 0x40, 0x40}, {0x7F, 0x02, 0x0C, 0x02, 0x7F}, {0x7F, 0x04, 0x08, 0x10, 0x7F}, {0x3E, 0x41, 0x41, 0x41, 0x3E}, // L M N O
    {0x7F, 0x09, 0x09, 0x09, 0x06}, {0x3E, 0x41, 0x51, 0x21, 0x5E}, {0x7F, 0x09, 0x19, 0x29, 0x46}, {0x46, 0x49, 0x49, 0x49, 0x31}, // P Q R S
    {0x01, 0x01, 0x7F, 0x01, 0x01}, {0x3F, 0x40, 0x40, 0x40, 0x3F}, {0x1F, 0x20, 0x40, 0x20, 0x1F}, {0x3F, 0x40, 0x38, 0x40, 0x3F}, // T U V W
    {0x63, 0x14, 0x08, 0x14, 0x63}, {0x07, 0x08, 0x70, 0x08, 0x07}, {0x61, 0x51, 0x49, 0x45, 0x43}, {0x00, 0x7F, 0x41, 0x41, 0x00}, // X Y Z [
    {0x02, 0x04, 0x08, 0x10, 0x20}, {0x00, 0x41, 0x41, 0x7F, 0x00}, {0x04, 0x02, 0x01, 0x02, 0x04}, {0x40, 0x40, 0x40, 0x40, 0x40}, // \ ] ^ _
    {0x00, 0x01, 0x02, 0x04, 0x00}, {0x20, 0x54, 0x54, 0x54, 0x78}, {0x7F, 0x48, 0x44, 0x44, 0x38}, {0x38, 0x44, 0x44, 0x44, 0x20}, // ` a b c
    {0x38, 0x44, 0x44, 0x48, 0x7F}, {0x38, 0x54, 0x54, 0x54, 0x18}, {0x08, 0x7E, 0x09, 0x01, 0x02}, {0x0C, 0x52, 0x52, 0x52, 0x3E}, // d e f g
    {0x7F, 0x08, 0x04, 0x04, 0x78}, {0x00, 0x44, 0x7D, 0x40, 0x00}, {0x20, 0x40, 0x44, 0x3D, 0x00}, {0x7F, 0x10, 0x28, 0x44, 0x00}, // h i j k
    {0x00, 0x41, 0x7F, 0x40, 0x00}, {0x7C, 0x04, 0x18, 0x04, 0x78}, {0x7C, 0x08, 0x04, 0x04, 0x78}, {0x38, 0x44, 0x44, 0x44, 0x38}, // l m n o
    {0x7C, 0x14, 0x14, 0x14, 0x08}, {0x08, 0x14, 0x14, 0x18, 0x7C}, {0x7C, 0x08, 0x04, 0x04, 0x08}, {0x48, 0x54, 0x54, 0x54, 0x20}, // p q r s
    {0x04, 0x3F, 0x44, 0x40, 0x20}, {0x3C, 0x40, 0x40, 0x20, 0x7C}, {0x1C, 0x20, 0x40, 0x20, 0x1C}, {0x3C, 0x40, 0x30, 0x40, 0x3C}, // t u v w
    {0x44, 0x28, 0x10, 0x28, 0x44}, {0x0C, 0x50, 0x50, 0x50, 0x3C}, {0x44, 0x64, 0x54, 0x4C, 0x44}, {0x00, 0x08, 0x36, 0x41, 0x00}, // x y z {
    {0x00, 0x00, 0x7F, 0x00, 0x00}, {0x00, 0x41, 0x36, 0x08, 0x00}, {0x08, 0x04, 0x08, 0x10, 0x08},                                  // | } ~
};

constexpr int kAdvance = 6;    // 5 pixels + 1 spacing
constexpr int kLineHeight = 9; // 7 pixels + 2 spacing

inline Vec4 cleanPixel(Vec4 c) {
    for (int i = 0; i < 4; ++i)
        if (!std::isfinite(c[i])) c[i] = 0.0f;
    return c;
}

} // namespace

int textWidth(std::string_view text, int scale) {
    scale = std::max(1, scale);
    int best = 0, cur = 0;
    for (char ch : text) {
        if (ch == '\n') { best = std::max(best, cur); cur = 0; continue; }
        ++cur;
    }
    best = std::max(best, cur);
    return best > 0 ? (best * kAdvance - 1) * scale : 0;
}

void drawText(Image& img, int x, int y, std::string_view text, Vec4 color, int scale) {
    if (img.empty() || img.data.size() < img.pixelCount() * 4) return;
    scale = clampT(scale, 1, 64);
    const float a = saturate(color.w);
    int penX = x, penY = y;
    for (char ch : text) {
        if (ch == '\n') { penX = x; penY += kLineHeight * scale; continue; }
        int code = (unsigned char)ch;
        if (code < 32 || code > 126) code = '?';
        const uint8_t* glyph = kFont5x7[code - 32];
        for (int col = 0; col < 5; ++col)
            for (int row = 0; row < 7; ++row) {
                if (!(glyph[col] & (1u << row))) continue;
                for (int sy = 0; sy < scale; ++sy)
                    for (int sx = 0; sx < scale; ++sx) {
                        const long px = (long)penX + col * scale + sx, py = (long)penY + row * scale + sy;
                        if (px < 0 || py < 0 || px >= img.width || py >= img.height) continue;
                        float* d = img.px((int)px, (int)py);
                        if (a >= 1.0f) {
                            d[0] = color.x; d[1] = color.y; d[2] = color.z; d[3] = color.w;
                        } else {
                            d[0] = lerp(d[0], color.x, a); d[1] = lerp(d[1], color.y, a); d[2] = lerp(d[2], color.z, a);
                            d[3] = a + d[3] * (1 - a);
                        }
                    }
            }
        penX += kAdvance * scale;
    }
}

std::shared_ptr<Image> renderImagePreview(const Image& img, const ImageViewOptions& opt) {
    const int maxSize = clampT(opt.maxSize, 1, 8192);
    if (img.empty() || img.data.size() < img.pixelCount() * 4) return std::make_shared<Image>(1, 1, Vec4(0, 0, 0, 1));
    const int tile = clampT(opt.tile, 1, std::min(16, maxSize));
    // Size of one repetition in the output: box-filter down so that the whole view fits maxSize.
    const double scale = std::min(1.0, (double)maxSize / ((double)std::max(img.width, img.height) * tile));
    const int tw = std::max(1, (int)std::floor(img.width * scale + 1e-6)), th = std::max(1, (int)std::floor(img.height * scale + 1e-6));
    const Image small = (tw == img.width && th == img.height) ? img : img.resized(tw, th);
    auto out = std::make_shared<Image>(tw * tile, th * tile);
    const float gain = std::exp2(std::isfinite(opt.exposure) ? std::clamp(opt.exposure, -32.0f, 32.0f) : 0.0f); // finite gain: inf x 0 would be NaN
    const int checkSize = 8;
    parallelFor(0, out->height, 16, [&](int64_t yb, int64_t ye) {
        for (int y = (int)yb; y < (int)ye; ++y)
            for (int x = 0; x < out->width; ++x) {
                const Vec4 c = cleanPixel(small.at(x % tw, y % th));
                Vec3 rgb;
                switch (opt.channels) {
                    case ChannelView::RGBA: {
                        const float a = saturate(c.w);
                        Vec3 under = opt.under;
                        if (opt.checker) under = Vec3((((x / checkSize) + (y / checkSize)) & 1) ? 0.40f : 0.20f);
                        rgb = c.xyz() * gain * a + under * (1 - a);
                        break;
                    }
                    case ChannelView::RGB: rgb = c.xyz() * gain; break;
                    case ChannelView::R: rgb = Vec3(c.x * gain); break;
                    case ChannelView::G: rgb = Vec3(c.y * gain); break;
                    case ChannelView::B: rgb = Vec3(c.z * gain); break;
                    case ChannelView::A: rgb = Vec3(c.w); break;
                }
                out->set(x, y, Vec4(rgb, 1.0f));
            }
    });
    return out;
}

std::shared_ptr<Image> makeContactSheet(const std::vector<ImagePtr>& frames, int columns, int cellSize, const std::vector<std::string>& labels) {
    columns = clampT(columns, 1, 8192);
    cellSize = clampT(cellSize, 1, 8192);
    while (cellSize > 1 && (int64_t)columns * cellSize > 8192) --cellSize;
    const int n = (int)frames.size();
    int rows = std::max(1, (n + columns - 1) / columns);
    while (cellSize > 1 && (int64_t)rows * cellSize > 8192) --cellSize;
    auto sheet = std::make_shared<Image>(columns * cellSize, std::min(rows * cellSize, 8192), Vec4(0, 0, 0, 0));
    const int labelScale = cellSize >= 192 ? 2 : 1;
    for (int i = 0; i < n; ++i) {
        const int cx = (i % columns) * cellSize, cy = (i / columns) * cellSize;
        if (cy >= sheet->height) break;
        const ImagePtr& f = frames[i];
        if (f && !f->empty() && f->data.size() >= f->pixelCount() * 4) {
            const double s = std::min((double)cellSize / f->width, (double)cellSize / f->height);
            const int fw = clampT((int)std::lround(f->width * s), 1, cellSize), fh = clampT((int)std::lround(f->height * s), 1, cellSize);
            const Image scaled = (fw == f->width && fh == f->height) ? *f : f->resized(fw, fh);
            const int ox = cx + (cellSize - fw) / 2, oy = cy + (cellSize - fh) / 2;
            for (int y = 0; y < fh; ++y) {
                if (oy + y >= sheet->height) break;
                for (int x = 0; x < fw; ++x) sheet->set(ox + x, oy + y, scaled.at(x, y));
            }
        }
        if (i < (int)labels.size() && !labels[i].empty()) {
            drawText(*sheet, cx + 3, cy + 3, labels[i], Vec4(0, 0, 0, 1), labelScale); // shadow
            drawText(*sheet, cx + 2, cy + 2, labels[i], Vec4(1, 1, 1, 1), labelScale);
        }
    }
    return sheet;
}

} // namespace vfx

// Image file I/O: PNG (8/16-bit, own encoder), TGA, Radiance HDR, OpenEXR (half/float, own codec).
// See docs/spec/03-data-model.md §6 (image file formats).
#pragma once
#include "core/image.h"

#include <string>
#include <vector>

namespace vfx {

enum class ImageFileFormat : uint8_t { PNG8 = 0, PNG16, TGA, EXR16, EXR32, HDR };
bool parseImageFileFormat(std::string_view s, ImageFileFormat& out); // "png8" "png16" "tga" "exr16" "exr32" "hdr"
const char* imageFileExtension(ImageFileFormat f);                   // ".png" ...

struct ImageWriteOptions {
    ImageFileFormat format = ImageFileFormat::PNG8;
    int channels = 4;          // 1 = R as grey, 2 = R + A (grey/alpha), 3 = RGB, 4 = RGBA
    bool srgbEncode = false;   // apply the sRGB transfer curve to RGB for 8/16-bit integer formats
};

// Encode to an in-memory PNG. bits = 8 or 16.
std::vector<uint8_t> encodePng(const Image& img, int channels = 4, int bits = 8, bool srgbEncode = false);
// Encode to an in-memory OpenEXR (scanline, ZIP). halfFloat selects 16-bit half vs 32-bit float.
std::vector<uint8_t> encodeExr(const Image& img, int channels = 4, bool halfFloat = true);

// Write an image file. Returns false and sets `error` on failure. Parent directories must exist.
bool writeImageFile(const std::string& path, const Image& img, const ImageWriteOptions& opt, std::string* error = nullptr);
// Load PNG/JPG/TGA/BMP/HDR/EXR. 8-bit sources are optionally converted from sRGB to linear.
std::shared_ptr<Image> loadImageFile(const std::string& path, bool srgbToLinear, std::string* error = nullptr);
// Decode an OpenEXR produced by encodeExr (scanline, NONE/ZIPS/ZIP, half/float). Null on failure.
std::shared_ptr<Image> decodeExr(const uint8_t* data, size_t size, std::string* error = nullptr);

uint16_t floatToHalf(float f);
float halfToFloat(uint16_t h);
uint32_t crc32(const uint8_t* data, size_t n, uint32_t crc = 0);
bool writeFileBytes(const std::string& path, const void* data, size_t size, std::string* error = nullptr);
bool readFileBytes(const std::string& path, std::vector<uint8_t>& out, std::string* error = nullptr);

} // namespace vfx

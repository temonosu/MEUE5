#include "core/image_io.h"

#include "core/parallel.h"

#include <cstdio>
#include <cstring>

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-function"
#pragma clang diagnostic ignored "-Wsign-compare"
#pragma clang diagnostic ignored "-Wcast-qual"
#elif defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wsign-compare"
#endif
#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_GIF
#define STBI_NO_PIC
#define STBI_NO_PNM
#include "stb_image.h"
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"
#if defined(__clang__)
#pragma clang diagnostic pop
#elif defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

namespace vfx {

bool parseImageFileFormat(std::string_view s, ImageFileFormat& out) {
    if (s == "png8" || s == "png") out = ImageFileFormat::PNG8;
    else if (s == "png16") out = ImageFileFormat::PNG16;
    else if (s == "tga") out = ImageFileFormat::TGA;
    else if (s == "exr16" || s == "exr") out = ImageFileFormat::EXR16;
    else if (s == "exr32") out = ImageFileFormat::EXR32;
    else if (s == "hdr") out = ImageFileFormat::HDR;
    else return false;
    return true;
}

const char* imageFileExtension(ImageFileFormat f) {
    switch (f) {
        case ImageFileFormat::PNG8:
        case ImageFileFormat::PNG16: return ".png";
        case ImageFileFormat::TGA: return ".tga";
        case ImageFileFormat::EXR16:
        case ImageFileFormat::EXR32: return ".exr";
        default: return ".hdr";
    }
}

uint32_t crc32(const uint8_t* data, size_t n, uint32_t crc) {
    static uint32_t table[256];
    static bool init = false;
    if (!init) {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
        init = true;
    }
    crc = ~crc;
    for (size_t i = 0; i < n; ++i) crc = table[(crc ^ data[i]) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

uint16_t floatToHalf(float f) {
    uint32_t x;
    std::memcpy(&x, &f, 4);
    uint32_t sign = (x >> 16) & 0x8000u;
    int exp = (int)((x >> 23) & 0xFF) - 127 + 15;
    uint32_t mant = x & 0x7FFFFFu;
    if (((x >> 23) & 0xFF) == 0xFF) return (uint16_t)(sign | 0x7C00u | (mant ? 0x200u : 0)); // inf / nan
    if (exp >= 31) return (uint16_t)(sign | 0x7BFFu);                                          // clamp to max finite
    if (exp <= 0) {
        if (exp < -10) return (uint16_t)sign;
        mant = (mant | 0x800000u) >> (1 - exp);
        if (mant & 0x1000u) mant += 0x2000u;
        return (uint16_t)(sign | (mant >> 13));
    }
    if (mant & 0x1000u) {
        mant += 0x2000u;
        if (mant & 0x800000u) { mant = 0; ++exp; if (exp >= 31) return (uint16_t)(sign | 0x7BFFu); }
    }
    return (uint16_t)(sign | ((uint32_t)exp << 10) | (mant >> 13));
}

float halfToFloat(uint16_t h) {
    uint32_t sign = (uint32_t)(h & 0x8000u) << 16;
    uint32_t exp = (h >> 10) & 0x1Fu;
    uint32_t mant = h & 0x3FFu;
    uint32_t x;
    if (exp == 0) {
        if (mant == 0) x = sign;
        else {
            int e = -1;
            do { ++e; mant <<= 1; } while (!(mant & 0x400u));
            x = sign | ((uint32_t)(127 - 15 - e) << 23) | ((mant & 0x3FFu) << 13);
        }
    } else if (exp == 31) {
        x = sign | 0x7F800000u | (mant << 13);
    } else {
        x = sign | ((exp - 15 + 127) << 23) | (mant << 13);
    }
    float f;
    std::memcpy(&f, &x, 4);
    return f;
}

bool writeFileBytes(const std::string& path, const void* data, size_t size, std::string* error) {
    FILE* fp = std::fopen(path.c_str(), "wb");
    if (!fp) {
        if (error) *error = "cannot open '" + path + "' for writing";
        return false;
    }
    size_t w = size ? std::fwrite(data, 1, size, fp) : 0;
    std::fclose(fp);
    if (w != size) {
        if (error) *error = "short write to '" + path + "'";
        return false;
    }
    return true;
}

bool readFileBytes(const std::string& path, std::vector<uint8_t>& out, std::string* error) {
    FILE* fp = std::fopen(path.c_str(), "rb");
    if (!fp) {
        if (error) *error = "cannot open '" + path + "'";
        return false;
    }
    std::fseek(fp, 0, SEEK_END);
    long n = std::ftell(fp);
    std::fseek(fp, 0, SEEK_SET);
    out.resize(n > 0 ? (size_t)n : 0);
    size_t r = out.empty() ? 0 : std::fread(out.data(), 1, out.size(), fp);
    std::fclose(fp);
    if (r != out.size()) {
        if (error) *error = "short read from '" + path + "'";
        return false;
    }
    return true;
}

namespace {

// Source channel for each output channel given the requested channel count.
inline void channelMap(int channels, int map[4]) {
    switch (channels) {
        case 1: map[0] = 0; break;
        case 2: map[0] = 0; map[1] = 3; break;
        case 3: map[0] = 0; map[1] = 1; map[2] = 2; break;
        default: map[0] = 0; map[1] = 1; map[2] = 2; map[3] = 3; break;
    }
}
inline bool isColorChannel(int channels, int c) { return channels >= 3 ? c < 3 : c == 0; }

void putU32(std::vector<uint8_t>& v, uint32_t x) { for (int s = 24; s >= 0; s -= 8) v.push_back((uint8_t)(x >> s)); }

void pngChunk(std::vector<uint8_t>& out, const char type[4], const uint8_t* data, size_t n) {
    putU32(out, (uint32_t)n);
    size_t start = out.size();
    out.insert(out.end(), type, type + 4);
    if (n) out.insert(out.end(), data, data + n);
    putU32(out, crc32(out.data() + start, n + 4));
}

inline int paeth(int a, int b, int c) {
    int p = a + b - c, pa = std::abs(p - a), pb = std::abs(p - b), pc = std::abs(p - c);
    return (pa <= pb && pa <= pc) ? a : (pb <= pc ? b : c);
}

} // namespace

std::vector<uint8_t> encodePng(const Image& img, int channels, int bits, bool srgbEncode) {
    channels = clampT(channels, 1, 4);
    const int bps = bits == 16 ? 2 : 1;
    const int bpp = channels * bps;
    const int w = img.width, h = img.height;
    const size_t stride = (size_t)w * bpp;
    int map[4];
    channelMap(channels, map);
    // Quantise.
    std::vector<uint8_t> raw((size_t)h * stride);
    parallelFor(0, h, 16, [&](int64_t y0, int64_t y1) {
        for (int y = (int)y0; y < (int)y1; ++y) {
            uint8_t* d = &raw[(size_t)y * stride];
            for (int x = 0; x < w; ++x) {
                const float* s = img.px(x, y);
                for (int c = 0; c < channels; ++c) {
                    float v = s[map[c]];
                    if (!(v == v)) v = 0; // NaN
                    v = saturate(v);
                    if (srgbEncode && isColorChannel(channels, c)) v = linearToSrgb(v);
                    if (bps == 1) {
                        *d++ = (uint8_t)(v * 255.0f + 0.5f);
                    } else {
                        uint32_t q = (uint32_t)(v * 65535.0f + 0.5f);
                        *d++ = (uint8_t)(q >> 8);
                        *d++ = (uint8_t)q;
                    }
                }
            }
        }
    });
    // Adaptive filtering (per row: None / Sub / Up / Paeth, minimum sum of absolute values).
    std::vector<uint8_t> filtered((size_t)h * (stride + 1));
    parallelFor(0, h, 16, [&](int64_t y0, int64_t y1) {
        std::vector<uint8_t> cand[4];
        for (auto& c : cand) c.resize(stride);
        for (int y = (int)y0; y < (int)y1; ++y) {
            const uint8_t* cur = &raw[(size_t)y * stride];
            const uint8_t* up = y > 0 ? &raw[(size_t)(y - 1) * stride] : nullptr;
            long best = -1;
            int bestF = 0;
            static const int types[4] = {0, 1, 2, 4};
            for (int t = 0; t < 4; ++t) {
                long sum = 0;
                uint8_t* o = cand[t].data();
                for (size_t i = 0; i < stride; ++i) {
                    int a = i >= (size_t)bpp ? cur[i - bpp] : 0;
                    int b = up ? up[i] : 0;
                    int c = (up && i >= (size_t)bpp) ? up[i - bpp] : 0;
                    int pred = types[t] == 0 ? 0 : types[t] == 1 ? a : types[t] == 2 ? b : paeth(a, b, c);
                    uint8_t v = (uint8_t)(cur[i] - pred);
                    o[i] = v;
                    sum += v < 128 ? v : 256 - v;
                }
                if (best < 0 || sum < best) { best = sum; bestF = t; }
            }
            uint8_t* dst = &filtered[(size_t)y * (stride + 1)];
            dst[0] = (uint8_t)types[bestF];
            std::memcpy(dst + 1, cand[bestF].data(), stride);
        }
    });
    int zlen = 0;
    unsigned char* z = stbi_zlib_compress(filtered.data(), (int)filtered.size(), &zlen, 6);
    std::vector<uint8_t> out;
    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    out.insert(out.end(), sig, sig + 8);
    uint8_t ihdr[13];
    auto be = [](uint8_t* p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; };
    be(ihdr, (uint32_t)w);
    be(ihdr + 4, (uint32_t)h);
    ihdr[8] = (uint8_t)(bps * 8);
    ihdr[9] = channels == 1 ? 0 : channels == 2 ? 4 : channels == 3 ? 2 : 6;
    ihdr[10] = ihdr[11] = ihdr[12] = 0;
    pngChunk(out, "IHDR", ihdr, 13);
    pngChunk(out, "IDAT", z, (size_t)zlen);
    pngChunk(out, "IEND", nullptr, 0);
    STBIW_FREE(z);
    return out;
}

// ---------------------------------------------------------------- OpenEXR

namespace {

void putLE32(std::vector<uint8_t>& v, uint32_t x) { for (int s = 0; s < 32; s += 8) v.push_back((uint8_t)(x >> s)); }
void putLE64(std::vector<uint8_t>& v, uint64_t x) { for (int s = 0; s < 64; s += 8) v.push_back((uint8_t)(x >> s)); }
void putStr(std::vector<uint8_t>& v, const char* s) { v.insert(v.end(), s, s + std::strlen(s) + 1); }
void exrAttr(std::vector<uint8_t>& v, const char* name, const char* type, const std::vector<uint8_t>& value) {
    putStr(v, name);
    putStr(v, type);
    putLE32(v, (uint32_t)value.size());
    v.insert(v.end(), value.begin(), value.end());
}
const int kExrBlockLines = 16; // ZIP compression block height

} // namespace

std::vector<uint8_t> encodeExr(const Image& img, int channels, bool halfFloat) {
    channels = clampT(channels, 1, 4);
    const int w = img.width, h = img.height;
    // EXR stores channels in alphabetical order. Map: name -> source channel.
    struct Ch { const char* name; int src; };
    std::vector<Ch> chs;
    switch (channels) {
        case 1: chs = {{"Y", 0}}; break;
        case 2: chs = {{"A", 3}, {"Y", 0}}; break;
        case 3: chs = {{"B", 2}, {"G", 1}, {"R", 0}}; break;
        default: chs = {{"A", 3}, {"B", 2}, {"G", 1}, {"R", 0}}; break;
    }
    const int sampleBytes = halfFloat ? 2 : 4;
    std::vector<uint8_t> out;
    putLE32(out, 20000630u); // magic
    putLE32(out, 2u);        // version 2, scanline
    {
        std::vector<uint8_t> v;
        for (const Ch& c : chs) {
            putStr(v, c.name);
            putLE32(v, halfFloat ? 1u : 2u);
            v.push_back(0); v.push_back(0); v.push_back(0); v.push_back(0); // pLinear + reserved
            putLE32(v, 1u);
            putLE32(v, 1u);
        }
        v.push_back(0);
        exrAttr(out, "channels", "chlist", v);
    }
    exrAttr(out, "compression", "compression", {3}); // ZIP (16 scanlines per block)
    {
        std::vector<uint8_t> v;
        putLE32(v, 0); putLE32(v, 0); putLE32(v, (uint32_t)(w - 1)); putLE32(v, (uint32_t)(h - 1));
        exrAttr(out, "dataWindow", "box2i", v);
        exrAttr(out, "displayWindow", "box2i", v);
    }
    exrAttr(out, "lineOrder", "lineOrder", {0});
    {
        std::vector<uint8_t> v;
        float one = 1.0f;
        uint32_t u;
        std::memcpy(&u, &one, 4);
        putLE32(v, u);
        exrAttr(out, "pixelAspectRatio", "float", v);
        exrAttr(out, "screenWindowWidth", "float", v);
        std::vector<uint8_t> c;
        putLE32(c, 0); putLE32(c, 0);
        exrAttr(out, "screenWindowCenter", "v2f", c);
    }
    out.push_back(0); // end of header

    const int blocks = (h + kExrBlockLines - 1) / kExrBlockLines;
    const size_t lineBytes = (size_t)w * chs.size() * sampleBytes;
    std::vector<std::vector<uint8_t>> chunks((size_t)blocks);
    parallelFor(0, blocks, 1, [&](int64_t b0, int64_t b1) {
        std::vector<uint8_t> raw, tmp;
        for (int b = (int)b0; b < (int)b1; ++b) {
            int y0 = b * kExrBlockLines, y1 = std::min(h, y0 + kExrBlockLines);
            raw.resize(lineBytes * (size_t)(y1 - y0));
            uint8_t* d = raw.data();
            for (int y = y0; y < y1; ++y)
                for (const Ch& c : chs)
                    for (int x = 0; x < w; ++x) {
                        float f = img.px(x, y)[c.src];
                        if (halfFloat) {
                            uint16_t hv = floatToHalf(f);
                            *d++ = (uint8_t)hv; *d++ = (uint8_t)(hv >> 8);
                        } else {
                            uint32_t u;
                            std::memcpy(&u, &f, 4);
                            *d++ = (uint8_t)u; *d++ = (uint8_t)(u >> 8); *d++ = (uint8_t)(u >> 16); *d++ = (uint8_t)(u >> 24);
                        }
                    }
            // Reorder (even bytes first, then odd bytes) and delta-predict, as required by EXR ZIP.
            const size_t n = raw.size();
            tmp.resize(n);
            {
                uint8_t* t1 = tmp.data();
                uint8_t* t2 = tmp.data() + (n + 1) / 2;
                for (size_t i = 0; i < n;) {
                    *t1++ = raw[i++];
                    if (i < n) *t2++ = raw[i++];
                }
                int p = tmp[0];
                for (size_t i = 1; i < n; ++i) {
                    int dlt = (int)tmp[i] - p + (128 + 256);
                    p = tmp[i];
                    tmp[i] = (uint8_t)dlt;
                }
            }
            int zlen = 0;
            unsigned char* z = stbi_zlib_compress(tmp.data(), (int)n, &zlen, 6);
            std::vector<uint8_t>& chunk = chunks[(size_t)b];
            putLE32(chunk, (uint32_t)y0);
            if (z && (size_t)zlen < n) {
                putLE32(chunk, (uint32_t)zlen);
                chunk.insert(chunk.end(), z, z + zlen);
            } else { // incompressible blocks are stored raw
                putLE32(chunk, (uint32_t)n);
                chunk.insert(chunk.end(), raw.begin(), raw.end());
            }
            if (z) STBIW_FREE(z);
        }
    });
    uint64_t offset = out.size() + (uint64_t)blocks * 8;
    for (int b = 0; b < blocks; ++b) {
        putLE64(out, offset);
        offset += chunks[(size_t)b].size();
    }
    for (auto& c : chunks) out.insert(out.end(), c.begin(), c.end());
    return out;
}

std::shared_ptr<Image> decodeExr(const uint8_t* data, size_t size, std::string* error) {
    auto fail = [&](const char* m) -> std::shared_ptr<Image> {
        if (error) *error = m;
        return nullptr;
    };
    size_t pos = 0;
    auto u32 = [&](size_t at) -> uint32_t {
        return at + 4 <= size ? (uint32_t)data[at] | ((uint32_t)data[at + 1] << 8) | ((uint32_t)data[at + 2] << 16) | ((uint32_t)data[at + 3] << 24) : 0u;
    };
    if (size < 8 || u32(0) != 20000630u) return fail("not an OpenEXR file");
    if ((u32(4) & 0xFFFFFF00u) != 0) return fail("only single-part scanline OpenEXR files are supported");
    pos = 8;
    struct Ch { std::string name; int type; };
    std::vector<Ch> chs;
    int compression = -1, x0 = 0, y0 = 0, x1 = -1, y1 = -1;
    // Reads a NUL-terminated string that must end before `end`; false when the terminator is missing.
    auto cstr = [&](size_t& at, size_t end, std::string& out) {
        size_t e = at;
        while (e < end && data[e] != 0) ++e;
        if (e >= end) return false;
        out.assign((const char*)data + at, e - at);
        at = e + 1;
        return true;
    };
    for (;;) {
        if (pos >= size) return fail("truncated EXR header");
        if (data[pos] == 0) { ++pos; break; }
        std::string name, type;
        if (!cstr(pos, size, name) || !cstr(pos, size, type) || pos + 4 > size) return fail("truncated EXR header");
        uint32_t len = u32(pos);
        pos += 4;
        if (len > size - pos) return fail("truncated EXR attribute");
        if (name == "channels") {
            size_t p = pos;
            while (p < pos + len && data[p] != 0) {
                Ch c;
                if (!cstr(p, pos + len, c.name) || p + 16 > pos + len) return fail("bad EXR channel list");
                c.type = (int)u32(p);
                p += 16;
                chs.push_back(c);
            }
        } else if (name == "compression") {
            if (len < 1) return fail("bad EXR attribute");
            compression = data[pos];
        } else if (name == "dataWindow") {
            if (len < 16) return fail("bad EXR attribute");
            x0 = (int)u32(pos); y0 = (int)u32(pos + 4); x1 = (int)u32(pos + 8); y1 = (int)u32(pos + 12);
        }
        pos += len;
    }
    if (chs.empty() || x1 < x0 || y1 < y0) return fail("EXR header is missing channels or dataWindow");
    // The size comes from the file: check it before allocating (and before int arithmetic can overflow).
    if ((long long)x1 - x0 >= 32768 || (long long)y1 - y0 >= 32768) return fail("EXR image is too large (limit 32768 x 32768)");
    if (compression != 0 && compression != 2 && compression != 3) return fail("unsupported EXR compression (only NONE, ZIPS, ZIP)");
    const int w = x1 - x0 + 1, h = y1 - y0 + 1;
    const int blockLines = compression == 3 ? 16 : 1;
    const int blocks = (h + blockLines - 1) / blockLines;
    size_t lineBytes = 0;
    for (const Ch& c : chs) {
        if (c.type != 1 && c.type != 2) return fail("unsupported EXR channel type (UINT)");
        lineBytes += (size_t)w * (c.type == 1 ? 2 : 4);
    }
    if ((long long)w * h > (1ll << 28)) return fail("EXR image is too large (limit 2^28 pixels)");
    if (pos + (size_t)blocks * 8 > size) return fail("truncated EXR offset table"); // before allocating w x h
    auto img = std::make_shared<Image>(w, h, Vec4(0, 0, 0, 1));
    const bool grey = chs.size() <= 2 && std::any_of(chs.begin(), chs.end(), [](const Ch& c) { return c.name == "Y"; });
    size_t table = pos;
    std::vector<uint8_t> raw, tmp;
    for (int b = 0; b < blocks; ++b) {
        if (table + (size_t)b * 8 + 8 > size) return fail("truncated EXR offset table");
        uint64_t off = (uint64_t)u32(table + (size_t)b * 8) | ((uint64_t)u32(table + (size_t)b * 8 + 4) << 32);
        if (off + 8 > size) return fail("bad EXR chunk offset");
        int y = (int)u32((size_t)off) - y0;
        uint32_t csize = u32((size_t)off + 4);
        if (off + 8 + csize > size || y < 0 || y >= h) return fail("bad EXR chunk");
        int lines = std::min(blockLines, h - y);
        size_t n = lineBytes * (size_t)lines;
        raw.resize(n);
        const uint8_t* src = data + off + 8;
        if (compression == 0 || csize == n) {
            if (csize != n) return fail("bad EXR raw chunk size");
            std::memcpy(raw.data(), src, n);
        } else {
            tmp.resize(n);
            int got = stbi_zlib_decode_buffer((char*)tmp.data(), (int)n, (const char*)src, (int)csize);
            if (got != (int)n) return fail("EXR zlib decode failed");
            for (size_t i = 1; i < n; ++i) tmp[i] = (uint8_t)(tmp[i - 1] + tmp[i] - 128);
            const uint8_t* t1 = tmp.data();
            const uint8_t* t2 = tmp.data() + (n + 1) / 2;
            for (size_t i = 0; i < n;) {
                raw[i++] = *t1++;
                if (i < n) raw[i++] = *t2++;
            }
        }
        const uint8_t* s = raw.data();
        for (int ly = 0; ly < lines; ++ly)
            for (const Ch& c : chs) {
                int dst = c.name == "R" || c.name == "Y" ? 0 : c.name == "G" ? 1 : c.name == "B" ? 2 : c.name == "A" ? 3 : -1;
                for (int x = 0; x < w; ++x) {
                    float f;
                    if (c.type == 1) { f = halfToFloat((uint16_t)(s[0] | (s[1] << 8))); s += 2; }
                    else { std::memcpy(&f, s, 4); s += 4; }
                    if (dst >= 0) img->px(x, y + ly)[dst] = f;
                }
            }
    }
    if (grey)
        for (size_t i = 0, np = img->pixelCount(); i < np; ++i) img->data[i * 4 + 1] = img->data[i * 4 + 2] = img->data[i * 4];
    return img;
}

// ---------------------------------------------------------------- files

bool writeImageFile(const std::string& path, const Image& img, const ImageWriteOptions& opt, std::string* error) {
    if (img.empty()) {
        if (error) *error = "image is empty";
        return false;
    }
    int ch = clampT(opt.channels, 1, 4);
    switch (opt.format) {
        case ImageFileFormat::PNG8:
        case ImageFileFormat::PNG16: {
            std::vector<uint8_t> bytes = encodePng(img, ch, opt.format == ImageFileFormat::PNG16 ? 16 : 8, opt.srgbEncode);
            return writeFileBytes(path, bytes.data(), bytes.size(), error);
        }
        case ImageFileFormat::EXR16:
        case ImageFileFormat::EXR32: {
            std::vector<uint8_t> bytes = encodeExr(img, ch, opt.format == ImageFileFormat::EXR16);
            return writeFileBytes(path, bytes.data(), bytes.size(), error);
        }
        case ImageFileFormat::TGA: {
            if (ch == 2) ch = 4;
            int map[4];
            channelMap(ch, map);
            std::vector<uint8_t> buf(img.pixelCount() * (size_t)ch);
            for (size_t i = 0, n = img.pixelCount(); i < n; ++i)
                for (int c = 0; c < ch; ++c) {
                    float v = saturate(img.data[i * 4 + (size_t)map[c]]);
                    if (opt.srgbEncode && isColorChannel(ch, c)) v = linearToSrgb(v);
                    buf[i * (size_t)ch + (size_t)c] = (uint8_t)(v * 255.0f + 0.5f);
                }
            if (!stbi_write_tga(path.c_str(), img.width, img.height, ch, buf.data())) {
                if (error) *error = "failed to write '" + path + "'";
                return false;
            }
            return true;
        }
        default: {
            std::vector<float> buf(img.pixelCount() * 3);
            for (size_t i = 0, n = img.pixelCount(); i < n; ++i)
                for (int c = 0; c < 3; ++c) buf[i * 3 + (size_t)c] = std::max(0.0f, img.data[i * 4 + (size_t)(ch == 1 ? 0 : c)]);
            if (!stbi_write_hdr(path.c_str(), img.width, img.height, 3, buf.data())) {
                if (error) *error = "failed to write '" + path + "'";
                return false;
            }
            return true;
        }
    }
}

std::shared_ptr<Image> loadImageFile(const std::string& path, bool srgbToLin, std::string* error) {
    std::vector<uint8_t> bytes;
    if (!readFileBytes(path, bytes, error)) return nullptr;
    if (bytes.size() >= 4 && bytes[0] == 0x76 && bytes[1] == 0x2f && bytes[2] == 0x31 && bytes[3] == 0x01)
        return decodeExr(bytes.data(), bytes.size(), error);
    int w = 0, h = 0, n = 0;
    const stbi_uc* mem = bytes.data();
    const int len = (int)bytes.size();
    auto img = std::make_shared<Image>();
    if (stbi_is_hdr_from_memory(mem, len)) {
        float* f = stbi_loadf_from_memory(mem, len, &w, &h, &n, 4);
        if (!f) { if (error) *error = std::string("cannot decode '") + path + "': " + stbi_failure_reason(); return nullptr; }
        *img = Image(w, h);
        std::memcpy(img->data.data(), f, img->data.size() * sizeof(float));
        stbi_image_free(f);
        return img;
    }
    if (stbi_is_16_bit_from_memory(mem, len)) {
        stbi_us* p = stbi_load_16_from_memory(mem, len, &w, &h, &n, 4);
        if (!p) { if (error) *error = std::string("cannot decode '") + path + "': " + stbi_failure_reason(); return nullptr; }
        *img = Image(w, h);
        for (size_t i = 0, c = img->data.size(); i < c; ++i) img->data[i] = (float)p[i] / 65535.0f;
        stbi_image_free(p);
        return img; // 16-bit sources are treated as linear data
    }
    stbi_uc* p = stbi_load_from_memory(mem, len, &w, &h, &n, 4);
    if (!p) { if (error) *error = std::string("cannot decode '") + path + "': " + stbi_failure_reason(); return nullptr; }
    *img = Image(w, h);
    for (size_t i = 0, np = img->pixelCount(); i < np; ++i)
        for (int c = 0; c < 4; ++c) {
            float v = (float)p[i * 4 + (size_t)c] / 255.0f;
            if (srgbToLin && c < 3) v = srgbToLinear(v);
            img->data[i * 4 + (size_t)c] = v;
        }
    stbi_image_free(p);
    return img;
}

} // namespace vfx

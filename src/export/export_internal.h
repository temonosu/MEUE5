// Helpers shared by the export writers and the out.* nodes (internal to src/export).
#pragma once
#include "core/image_io.h"
#include "core/node.h"
#include "export/export.h"

#include <cctype>
#include <functional>
#include <filesystem>
#include <string>
#include <vector>

namespace vfx::exportutil {

// Replace characters that are not valid in file names / UE asset names with '_'.
inline std::string sanitizeName(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) out += (std::isalnum(c) || c == '_' || c == '-') ? (char)c : '_';
    if (out.empty()) out = "Unnamed";
    return out;
}

// The node's `name` parameter, or the node name when empty; sanitised.
inline std::string baseName(const CookContext& ctx) {
    const std::string& n = ctx.params().has("name") ? ctx.s("name") : std::string();
    return sanitizeName(n.empty() ? ctx.node().name : n);
}

inline std::string joinPath(const std::string& dir, const std::string& file) {
    return (std::filesystem::path(dir) / file).string();
}

inline void writeBytesOrFail(const CookContext& ctx, const std::string& path, const void* data, size_t size) {
    std::string err;
    if (!writeFileBytes(path, data, size, &err)) ctx.fail("cannot write '" + path + "': " + err + " (check the export directory permissions)");
}

inline void writeImageOrFail(const CookContext& ctx, const std::string& path, const Image& img, const ImageWriteOptions& opt) {
    std::string err;
    if (!writeImageFile(path, img, opt, &err)) ctx.fail("cannot write image '" + path + "': " + err);
}

inline void reportProgress(ExportSink& sink, float fraction, const std::string& message) {
    if (sink.progress) sink.progress(fraction, message);
}

inline json vec3Json(Vec3 v) { return json::array({v.x, v.y, v.z}); }

// Frames start, start+step, ... <= end (inclusive, with a small tolerance). Fails on bad ranges.
inline std::vector<double> frameRange(const CookContext& ctx, double start, double end, double step) {
    if (!(step > 0)) ctx.fail("frame_step must be > 0");
    if (end < start) ctx.fail("end_frame (" + std::to_string(end) + ") is before start_frame (" + std::to_string(start) + ")");
    std::vector<double> frames;
    for (int k = 0;; ++k) {
        const double f = start + k * step;
        if (f > end + 1e-6) break;
        frames.push_back(f);
        if (frames.size() > 100000) ctx.fail("frame range too long (more than 100000 frames)");
    }
    return frames;
}

inline int channelCount(const std::string& channels) {
    if (channels == "rgb") return 3;
    if (channels == "grey") return 1;
    if (channels == "grey_alpha") return 2;
    return 4;
}

// Point-cache attribute layout: name + component count + integer flag (see point_cache.cpp).
struct CacheAttrib {
    std::string name;
    int size = 1;
    bool isInt = false;
    float def[4] = {0, 0, 0, 0};
};
// The attributes encodePointCache writes for these frames (built-in set first, then `extra`), in order.
std::vector<CacheAttrib> pointCacheAttributes(const std::vector<GeometryPtr>& frames, const std::vector<std::string>& extra);
// Like encodePointCache but with explicit frame numbers (time = frameNumber / fps).
std::vector<uint8_t> encodePointCacheFrames(const std::vector<GeometryPtr>& frames, const std::vector<double>& frameNumbers,
                                            const PointCacheOptions& opt);

// Dense optical flow a -> b (pyramidal Horn-Schunck on luminance + alpha). The result has one
// displacement per pixel of `a`, in pixels (x right, y down). Both images must have the same size.
std::vector<Vec2> opticalFlow(const Image& a, const Image& b, int levels = 4, int iterations = 30, float smoothness = 1.0f);
// Higher-quality flow for flipbook motion vectors (out.flipbook mv_quality = high, docs/spec/21-quality.md §7):
// blurred pyramid, bilinear level up-sampling, `warps` re-warps per level, 3x3 median. Same units as
// opticalFlow; polls `cancelled` between warps.
std::vector<Vec2> opticalFlowHQ(const Image& a, const Image& b, int levels, int iterations, float smoothness, int warps,
                                const std::function<bool()>& cancelled);

// Texture metadata shared by texture-writing nodes (§4 of the spec).
inline json textureMeta(const std::string& assetName, const std::string& node, const Image& img, const std::string& format, int channels,
                        bool srgb, const std::string& compression, const std::string& address, bool mipmaps, const std::string& role) {
    json m = json::object();
    m["name"] = assetName;
    m["node"] = node;
    m["width"] = img.width;
    m["height"] = img.height;
    m["format"] = format;
    m["channels"] = channels;
    m["srgb"] = srgb;
    m["compression"] = compression;
    m["address"] = address;
    m["mipmaps"] = mipmaps;
    m["role"] = role;
    return m;
}

} // namespace vfx::exportutil

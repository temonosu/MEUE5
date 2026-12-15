// OpenGL helpers of the GPU renderer: error checks, cached programs, reusable render targets, cached
// textures and streaming buffers. Everything here requires the renderer's context to be current.
// Spec: docs/spec/18-gpu-renderer.md (REQ-GPU-011, 012). The pieces are generic (float targets,
// blend states, a fullscreen pass) so that the scene renderer (bloom, tone mapping) can reuse them.
#pragma once
#if defined(VFX_GPU_CGL)
#define VFX_GPU_HAS_GL 1
#include <OpenGL/gl3.h>
#endif

#if defined(VFX_GPU_HAS_GL)
#include "core/image.h"
#include "core/math.h"

#include <cstdint>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace vfx::gpu {

// Throws std::runtime_error when a GL error is pending (GL_OUT_OF_MEMORY is reported as such).
void checkGl(const char* what);

// A colour (+ optional depth) framebuffer of a fixed size.
struct RenderTarget {
    GLuint fbo = 0, color = 0, depth = 0;
    int w = 0, h = 0;
    GLenum format = 0;
    bool hasDepth = false;
};

struct Texture3D {
    GLuint tex = 0;
    int nx = 0, ny = 0, nz = 0;
    GLenum format = 0;
};

class Resources {
public:
    ~Resources();
    // Compiled + linked program, cached by key. Throws with the info log on failure.
    GLuint program(const std::string& key, const char* vs, const char* fs);
    // Render target `slot`, reallocated only when the size / format changes.
    RenderTarget& target(int slot, int w, int h, GLenum colorFormat, bool depth);
    // 3D texture `slot` with the given size and internal format (contents undefined).
    Texture3D& texture3D(int slot, int nx, int ny, int nz, GLenum internalFormat);
    // 3D R32F texture holding `data` (component 0 of a volume). Cached by content hash (LRU, bounded).
    GLuint volumeTexture(const float* data, int comps, int nx, int ny, int nz, uint64_t hash);
    // 1D / 2D textures for small tables and images (re-uploaded every call).
    GLuint table1D(int slot, const float* rgba, int n);
    GLuint image2D(int slot, const float* rgba, int w, int h);
    // RGBA32F 2D texture of `img` with the CPU scene renderer's mip chain (each level = the previous one
    // resized to max(1, w/2) x max(1, h/2) with Image::resized). Cached by image (weak reference) with an
    // LRU bound of kImageCacheBytes. `levels` receives the number of mip levels.
    GLuint imageMipTexture(const ImagePtr& img, int& levels);
    GLuint vao();
    GLuint buffer(int slot);
    void release(); // deletes everything (after a failure or at shutdown)
    size_t volumeCacheBytes() const;

private:
    std::map<std::string, GLuint> programs_;
    std::map<int, RenderTarget> targets_;
    std::map<int, Texture3D> tex3d_;
    std::map<int, GLuint> tex1d_, tex2d_, buffers_;
    struct CachedVolume {
        uint64_t hash = 0;
        int nx = 0, ny = 0, nz = 0;
        GLuint tex = 0;
        size_t bytes = 0;
        uint64_t lastUse = 0;
    };
    std::vector<CachedVolume> volumes_;
    struct CachedImage {
        const Image* key = nullptr;
        std::weak_ptr<const Image> ref;
        GLuint tex = 0;
        int levels = 0;
        size_t bytes = 0;
        uint64_t lastUse = 0;
    };
    std::vector<CachedImage> images_;
    uint64_t useCounter_ = 0;
    GLuint vao_ = 0;
};

// Limits (bounded GPU memory).
constexpr int kMaxTile = 2048;                         // render targets are at most kMaxTile^2 pixels
constexpr int kMaxVolumeAxis = 1024;                   // voxels per axis
constexpr size_t kMaxVolumeVoxels = (size_t)512 * 512 * 512;
constexpr size_t kVolumeCacheBytes = (size_t)1 << 30;  // cached volume textures in total
constexpr size_t kImageCacheBytes = (size_t)512 << 20; // cached scene textures (with mips) in total
constexpr int kMaxSceneTarget = 4096;                  // scene renders: internal (supersampled) pixels per axis

uint64_t hashFloats(const float* data, size_t count, int stride);

// Blend state helpers.
void blendOver();     // premultiplied accumulation of straight colour: rgb = c*a + d*(1-a), a = a + d.a*(1-a)
void blendAdditive(); // rgb = c*a + d, a = a + d.a*(1-a)
void blendNone();

// Reads an RGBA float rectangle of the bound read framebuffer into `dst` (row-major, top row first),
// at (dstX, dstY) of an image `dstW` pixels wide.
void readPixelsFlipped(int w, int h, float* dst, int dstW, int dstX, int dstY);

} // namespace vfx::gpu
#endif

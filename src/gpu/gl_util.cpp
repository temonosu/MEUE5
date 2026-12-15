// OpenGL helpers of the GPU renderer. Spec: docs/spec/18-gpu-renderer.md (REQ-GPU-011, 012)
#include "gpu/gl_util.h"

#if defined(VFX_GPU_HAS_GL)
#include "core/parallel.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace vfx::gpu {

void checkGl(const char* what) {
    GLenum e = glGetError();
    if (e == GL_NO_ERROR) return;
    while (glGetError() != GL_NO_ERROR) {}
    if (e == GL_OUT_OF_MEMORY) throw std::runtime_error(std::string("out of GPU memory (") + what + ")");
    char buf[96];
    std::snprintf(buf, sizeof buf, "OpenGL error 0x%04x in %s", (unsigned)e, what);
    throw std::runtime_error(buf);
}

namespace {
GLuint compile(GLenum type, const char* src, const std::string& key) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        GLint len = 0;
        glGetShaderiv(s, GL_INFO_LOG_LENGTH, &len);
        std::string log((size_t)std::max(len, 1), '\0');
        glGetShaderInfoLog(s, len, nullptr, log.data());
        glDeleteShader(s);
        throw std::runtime_error("shader '" + key + "' (" + (type == GL_VERTEX_SHADER ? "vertex" : "fragment") + ") failed to compile: " + log);
    }
    return s;
}
} // namespace

Resources::~Resources() {} // GL objects die with the context; release() is called while it is current

GLuint Resources::program(const std::string& key, const char* vs, const char* fs) {
    auto it = programs_.find(key);
    if (it != programs_.end()) return it->second;
    GLuint v = compile(GL_VERTEX_SHADER, vs, key);
    GLuint f = 0;
    try {
        f = compile(GL_FRAGMENT_SHADER, fs, key);
    } catch (...) {
        glDeleteShader(v);
        throw;
    }
    GLuint p = glCreateProgram();
    glAttachShader(p, v);
    glAttachShader(p, f);
    glBindFragDataLocation(p, 0, "oCol");
    glLinkProgram(p);
    glDeleteShader(v);
    glDeleteShader(f);
    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        GLint len = 0;
        glGetProgramiv(p, GL_INFO_LOG_LENGTH, &len);
        std::string log((size_t)std::max(len, 1), '\0');
        glGetProgramInfoLog(p, len, nullptr, log.data());
        glDeleteProgram(p);
        throw std::runtime_error("program '" + key + "' failed to link: " + log);
    }
    programs_[key] = p;
    return p;
}

RenderTarget& Resources::target(int slot, int w, int h, GLenum colorFormat, bool depth) {
    RenderTarget& t = targets_[slot];
    if (t.fbo && t.w == w && t.h == h && t.format == colorFormat && t.hasDepth == depth) return t;
    if (t.fbo) glDeleteFramebuffers(1, &t.fbo);
    if (t.color) glDeleteTextures(1, &t.color);
    if (t.depth) glDeleteRenderbuffers(1, &t.depth);
    t = RenderTarget{};
    glGenTextures(1, &t.color);
    glBindTexture(GL_TEXTURE_2D, t.color);
    glTexImage2D(GL_TEXTURE_2D, 0, (GLint)colorFormat, w, h, 0, GL_RGBA, GL_FLOAT, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glGenFramebuffers(1, &t.fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, t.fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t.color, 0);
    if (depth) {
        glGenRenderbuffers(1, &t.depth);
        glBindRenderbuffer(GL_RENDERBUFFER, t.depth);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT32F, w, h);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, t.depth);
    }
    const GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    checkGl("render target allocation");
    if (status != GL_FRAMEBUFFER_COMPLETE) {
        char buf[96];
        std::snprintf(buf, sizeof buf, "framebuffer %dx%d incomplete (status 0x%04x)", w, h, (unsigned)status);
        throw std::runtime_error(buf);
    }
    t.w = w;
    t.h = h;
    t.format = colorFormat;
    t.hasDepth = depth;
    return t;
}

Texture3D& Resources::texture3D(int slot, int nx, int ny, int nz, GLenum internalFormat) {
    Texture3D& t = tex3d_[slot];
    if (t.tex && t.nx == nx && t.ny == ny && t.nz == nz && t.format == internalFormat) return t;
    if (!t.tex) glGenTextures(1, &t.tex);
    glBindTexture(GL_TEXTURE_3D, t.tex);
    const GLenum fmt = internalFormat == GL_R32F ? GL_RED : internalFormat == GL_RGB32F ? GL_RGB : GL_RGBA;
    glTexImage3D(GL_TEXTURE_3D, 0, (GLint)internalFormat, nx, ny, nz, 0, fmt, GL_FLOAT, nullptr);
    glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_EDGE);
    checkGl("3D texture allocation");
    t.nx = nx;
    t.ny = ny;
    t.nz = nz;
    t.format = internalFormat;
    return t;
}

uint64_t hashFloats(const float* data, size_t count, int stride) {
    // Chunked so that it runs in parallel; the chunk hashes are combined in order (deterministic).
    constexpr size_t kChunk = 1 << 18;
    const size_t chunks = (count + kChunk - 1) / kChunk;
    std::vector<uint64_t> part(chunks, 0);
    parallelFor(0, (int64_t)chunks, 1, [&](int64_t b, int64_t e) {
        for (int64_t c = b; c < e; ++c) {
            uint64_t h = 0x9e3779b97f4a7c15ull ^ (uint64_t)c;
            const size_t i0 = (size_t)c * kChunk, i1 = std::min(count, i0 + kChunk);
            for (size_t i = i0; i < i1; ++i) {
                uint32_t bits;
                std::memcpy(&bits, &data[i * (size_t)stride], 4);
                h = (h ^ bits) * 0x100000001b3ull;
                h ^= h >> 29;
            }
            part[(size_t)c] = h;
        }
    });
    uint64_t h = 0xcbf29ce484222325ull ^ count;
    for (uint64_t p : part) h = (h ^ p) * 0x9e3779b97f4a7c15ull + (h >> 31);
    return h;
}

GLuint Resources::volumeTexture(const float* data, int comps, int nx, int ny, int nz, uint64_t hash) {
    ++useCounter_;
    for (CachedVolume& c : volumes_)
        if (c.hash == hash && c.nx == nx && c.ny == ny && c.nz == nz) {
            c.lastUse = useCounter_;
            return c.tex;
        }
    const size_t voxels = (size_t)nx * ny * nz;
    const size_t bytes = voxels * 4;
    // Evict least recently used entries until the new one fits the budget.
    auto total = [&] { size_t s = 0; for (auto& c : volumes_) s += c.bytes; return s; };
    while (!volumes_.empty() && (total() + bytes > kVolumeCacheBytes || volumes_.size() >= 6)) {
        auto lru = std::min_element(volumes_.begin(), volumes_.end(), [](auto& a, auto& b) { return a.lastUse < b.lastUse; });
        glDeleteTextures(1, &lru->tex);
        volumes_.erase(lru);
    }
    // Component 0 only; each non-finite voxel becomes 0 before filtering (the CPU ScalarField::at does the same).
    std::vector<float> packed(voxels);
    parallelFor(0, (int64_t)voxels, 1 << 16, [&](int64_t b, int64_t e) {
        for (int64_t i = b; i < e; ++i) {
            const float v = data[(size_t)i * (size_t)comps];
            packed[(size_t)i] = std::isfinite(v) ? v : 0.0f;
        }
    });
    CachedVolume c;
    glGenTextures(1, &c.tex);
    glBindTexture(GL_TEXTURE_3D, c.tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glTexImage3D(GL_TEXTURE_3D, 0, GL_R32F, nx, ny, nz, 0, GL_RED, GL_FLOAT, packed.data());
    glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_EDGE);
    const GLenum err = glGetError();
    if (err != GL_NO_ERROR) {
        glDeleteTextures(1, &c.tex);
        if (err == GL_OUT_OF_MEMORY) throw std::runtime_error("out of GPU memory uploading a volume");
        throw std::runtime_error("volume upload failed");
    }
    c.hash = hash;
    c.nx = nx;
    c.ny = ny;
    c.nz = nz;
    c.bytes = bytes;
    c.lastUse = useCounter_;
    volumes_.push_back(c);
    return c.tex;
}

size_t Resources::volumeCacheBytes() const {
    size_t s = 0;
    for (auto& c : volumes_) s += c.bytes;
    return s;
}

GLuint Resources::table1D(int slot, const float* rgba, int n) {
    GLuint& t = tex1d_[slot];
    if (!t) glGenTextures(1, &t);
    glBindTexture(GL_TEXTURE_1D, t);
    glTexImage1D(GL_TEXTURE_1D, 0, GL_RGBA32F, n, 0, GL_RGBA, GL_FLOAT, rgba);
    glTexParameteri(GL_TEXTURE_1D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_1D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_1D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    return t;
}

GLuint Resources::image2D(int slot, const float* rgba, int w, int h) {
    GLuint& t = tex2d_[slot];
    if (!t) glGenTextures(1, &t);
    glBindTexture(GL_TEXTURE_2D, t);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, w, h, 0, GL_RGBA, GL_FLOAT, rgba);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    return t;
}

GLuint Resources::vao() {
    if (!vao_) glGenVertexArrays(1, &vao_);
    return vao_;
}

GLuint Resources::buffer(int slot) {
    GLuint& b = buffers_[slot];
    if (!b) glGenBuffers(1, &b);
    return b;
}

GLuint Resources::imageMipTexture(const ImagePtr& img, int& levels) {
    levels = 0;
    if (!img || img->empty()) return 0;
    ++useCounter_;
    for (size_t i = 0; i < images_.size(); ++i) {
        CachedImage& c = images_[i];
        if (c.key == img.get() && c.ref.lock() == img) {
            c.lastUse = useCounter_;
            levels = c.levels;
            return c.tex;
        }
    }
    // Drop entries whose image is gone, then the least recently used ones until the new one fits.
    std::vector<std::shared_ptr<const Image>> chain{img};
    while (chain.back()->width > 1 || chain.back()->height > 1) {
        const Image& prev = *chain.back();
        chain.push_back(std::make_shared<Image>(prev.resized(std::max(1, prev.width / 2), std::max(1, prev.height / 2))));
        if (chain.size() > 14) break;
    }
    size_t bytes = 0;
    for (const auto& l : chain) bytes += (size_t)l->width * l->height * 16;
    auto erase = [&](size_t i) {
        glDeleteTextures(1, &images_[i].tex);
        images_.erase(images_.begin() + (ptrdiff_t)i);
    };
    for (size_t i = images_.size(); i-- > 0;)
        if (images_[i].ref.expired()) erase(i);
    for (;;) {
        size_t total = bytes;
        for (const auto& c : images_) total += c.bytes;
        if (total <= kImageCacheBytes || images_.empty()) break;
        size_t lru = 0;
        for (size_t i = 1; i < images_.size(); ++i)
            if (images_[i].lastUse < images_[lru].lastUse) lru = i;
        erase(lru);
    }
    CachedImage c;
    c.key = img.get();
    c.ref = img;
    c.levels = (int)chain.size();
    c.bytes = bytes;
    c.lastUse = useCounter_;
    glGenTextures(1, &c.tex);
    glBindTexture(GL_TEXTURE_2D, c.tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    for (int l = 0; l < c.levels; ++l) {
        const Image& im = *chain[(size_t)l];
        const float* src = im.data.data();
        glTexImage2D(GL_TEXTURE_2D, l, GL_RGBA32F, im.width, im.height, 0, GL_RGBA, GL_FLOAT, src);
    }
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, 0);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, c.levels - 1);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    checkGl("scene texture upload");
    images_.push_back(c);
    levels = c.levels;
    return c.tex;
}

void Resources::release() {
    for (auto& c : images_) glDeleteTextures(1, &c.tex);
    images_.clear();
    for (auto& [k, p] : programs_) glDeleteProgram(p);
    programs_.clear();
    for (auto& [k, t] : targets_) {
        if (t.fbo) glDeleteFramebuffers(1, &t.fbo);
        if (t.color) glDeleteTextures(1, &t.color);
        if (t.depth) glDeleteRenderbuffers(1, &t.depth);
    }
    targets_.clear();
    for (auto& [k, t] : tex3d_) glDeleteTextures(1, &t.tex);
    tex3d_.clear();
    for (auto& [k, t] : tex1d_) glDeleteTextures(1, &t);
    tex1d_.clear();
    for (auto& [k, t] : tex2d_) glDeleteTextures(1, &t);
    tex2d_.clear();
    for (auto& [k, b] : buffers_) glDeleteBuffers(1, &b);
    buffers_.clear();
    for (auto& c : volumes_) glDeleteTextures(1, &c.tex);
    volumes_.clear();
    if (vao_) glDeleteVertexArrays(1, &vao_);
    vao_ = 0;
    while (glGetError() != GL_NO_ERROR) {}
}

void blendOver() {
    glEnable(GL_BLEND);
    glBlendEquation(GL_FUNC_ADD);
    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
}
void blendAdditive() {
    glEnable(GL_BLEND);
    glBlendEquation(GL_FUNC_ADD);
    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
}
void blendNone() { glDisable(GL_BLEND); }

void readPixelsFlipped(int w, int h, float* dst, int dstW, int dstX, int dstY) {
    std::vector<float> rows((size_t)w * h * 4);
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    glReadPixels(0, 0, w, h, GL_RGBA, GL_FLOAT, rows.data());
    checkGl("glReadPixels");
    for (int y = 0; y < h; ++y)
        std::memcpy(dst + ((size_t)(dstY + y) * dstW + dstX) * 4, rows.data() + (size_t)(h - 1 - y) * w * 4, (size_t)w * 4 * sizeof(float));
}

} // namespace vfx::gpu
#endif

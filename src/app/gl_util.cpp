#include "app/gl_util.h"

#include "app/gl_headers.h"
#include "core/image_io.h"
#include "core/math.h"

#include <algorithm>
#include <array>
#include <vector>

namespace vfx::app {

uint8_t linearToSrgb8(float v) {
    static const std::array<uint8_t, 4097> lut = [] {
        std::array<uint8_t, 4097> t{};
        for (int k = 0; k <= 4096; ++k) t[(size_t)k] = (uint8_t)std::clamp((int)std::lround(linearToSrgb((float)k / 4096.0f) * 255.0f), 0, 255);
        return t;
    }();
    if (!(v > 0.0f)) return 0;
    if (v >= 1.0f) return 255;
    return lut[(size_t)(v * 4096.0f + 0.5f)];
}

Texture::~Texture() { release(); }

void Texture::release() {
    if (id_) glDeleteTextures(1, &id_);
    id_ = 0;
    w_ = h_ = 0;
}

void Texture::upload(const Image& img, bool nearest) {
    if (img.empty()) {
        release();
        return;
    }
    std::vector<uint8_t> px(img.pixelCount() * 4);
    const size_t n = img.pixelCount();
    for (size_t k = 0; k < n; ++k) {
        const float* p = &img.data[k * 4];
        px[k * 4 + 0] = linearToSrgb8(p[0]);
        px[k * 4 + 1] = linearToSrgb8(p[1]);
        px[k * 4 + 2] = linearToSrgb8(p[2]);
        px[k * 4 + 3] = (uint8_t)std::clamp((int)std::lround(p[3] * 255.0f), 0, 255);
    }
    if (!id_) glGenTextures(1, &id_);
    glBindTexture(GL_TEXTURE_2D, id_);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, nearest ? GL_NEAREST : GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, img.width, img.height, 0, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
    glBindTexture(GL_TEXTURE_2D, 0);
    w_ = img.width;
    h_ = img.height;
}

bool Texture::readBack(std::vector<uint8_t>& rgba) const {
    if (!id_) return false;
    while (glGetError() != GL_NO_ERROR) {}
    rgba.assign((size_t)w_ * (size_t)h_ * 4, 0);
    glBindTexture(GL_TEXTURE_2D, id_);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
    glBindTexture(GL_TEXTURE_2D, 0);
    return glGetError() == GL_NO_ERROR;
}

Offscreen::~Offscreen() {
    if (fbo_) glDeleteFramebuffers(1, &fbo_);
    if (color_) glDeleteRenderbuffers(1, &color_);
}

bool Offscreen::ensure(int width, int height) {
    if (fbo_ && width == w_ && height == h_) return true;
    if (fbo_) glDeleteFramebuffers(1, &fbo_);
    if (color_) glDeleteRenderbuffers(1, &color_);
    glGenFramebuffers(1, &fbo_);
    glGenRenderbuffers(1, &color_);
    glBindRenderbuffer(GL_RENDERBUFFER, color_);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, width, height);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo_);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, color_);
    const bool ok = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    w_ = width;
    h_ = height;
    return ok;
}

void Offscreen::bind() { glBindFramebuffer(GL_FRAMEBUFFER, fbo_); }
void Offscreen::unbind() { glBindFramebuffer(GL_FRAMEBUFFER, 0); }

std::shared_ptr<Image> Offscreen::read() {
    if (!fbo_) return nullptr;
    std::vector<uint8_t> px((size_t)w_ * (size_t)h_ * 4);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo_);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, w_, h_, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    auto img = std::make_shared<Image>(w_, h_);
    for (int y = 0; y < h_; ++y) {
        const uint8_t* row = &px[(size_t)(h_ - 1 - y) * (size_t)w_ * 4]; // GL rows are bottom-up
        for (int x = 0; x < w_; ++x) {
            float* p = img->px(x, y);
            for (int c = 0; c < 3; ++c) p[c] = (float)row[x * 4 + c] / 255.0f;
            p[3] = 1.0f;
        }
    }
    return img;
}

bool Offscreen::writePng(const std::string& path, std::string* error) {
    auto img = read();
    if (!img) {
        if (error) *error = "no framebuffer";
        return false;
    }
    const std::vector<uint8_t> png = encodePng(*img, 3, 8, false);
    return writeFileBytes(path, png.data(), png.size(), error);
}

} // namespace vfx::app

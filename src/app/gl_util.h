// Small OpenGL helpers: textures for previews and an offscreen framebuffer for --screenshot / --selftest.
#pragma once
#include "core/image.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace vfx::app {

// RGBA8 texture uploaded from a linear float image (converted to sRGB for display).
class Texture {
public:
    Texture() = default;
    ~Texture();
    Texture(const Texture&) = delete;
    Texture& operator=(const Texture&) = delete;

    // `nearest` selects GL_NEAREST magnification (pixel-exact zoom).
    void upload(const Image& img, bool nearest);
    void release();
    unsigned int id() const { return id_; }
    int width() const { return w_; }
    int height() const { return h_; }
    bool valid() const { return id_ != 0; }
    // Reads the texture back (RGBA8, top row first). False when there is none or GL reports an error.
    bool readBack(std::vector<uint8_t>& rgba) const;

private:
    unsigned int id_ = 0;
    int w_ = 0, h_ = 0;
};

// Colour framebuffer object the UI is rendered into when the window is hidden.
class Offscreen {
public:
    ~Offscreen();
    bool ensure(int width, int height); // (re)creates on size change; false when incomplete
    void bind();
    static void unbind();
    // Reads the framebuffer back as an 8-bit sRGB RGBA image stored in a float Image (0-1, top row first)
    // and writes a PNG. The UI is already in display (sRGB) space, so no transfer curve is applied.
    bool writePng(const std::string& path, std::string* error = nullptr);
    std::shared_ptr<Image> read();
    int width() const { return w_; }
    int height() const { return h_; }

private:
    unsigned int fbo_ = 0, color_ = 0;
    int w_ = 0, h_ = 0;
};

// sRGB encode with a lookup table (fast path for texture uploads).
uint8_t linearToSrgb8(float v);

} // namespace vfx::app

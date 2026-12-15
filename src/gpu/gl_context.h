// Off-screen OpenGL context without any window (docs/spec/18-gpu-renderer.md REQ-GPU-002).
// macOS: CGL with an OpenGL 4.1 Core Profile, hardware-accelerated pixel format and no drawable (all
// rendering goes to framebuffer objects). Other platforms: not implemented yet; create() fails with a
// reason so that the renderer reports itself unavailable. A Linux (EGL, surfaceless) or Windows (WGL,
// hidden dummy window) implementation only has to provide the same four functions.
#pragma once
#include <string>

namespace vfx::gpu {

class GlContext {
public:
    GlContext() = default;
    ~GlContext();
    GlContext(const GlContext&) = delete;
    GlContext& operator=(const GlContext&) = delete;

    bool create(std::string& error); // false with a reason when no usable context can be made
    bool valid() const { return handle_ != nullptr; }
    void destroy();

    // Makes the context current on the calling thread for the lifetime of the scope and restores
    // whatever context was current before (including "none") when it ends.
    class Scope {
    public:
        explicit Scope(GlContext& c);
        ~Scope();
        Scope(const Scope&) = delete;
        Scope& operator=(const Scope&) = delete;

    private:
        GlContext& ctx_;
        void* previous_ = nullptr;
    };

private:
    void* handle_ = nullptr; // CGLContextObj on macOS
};

} // namespace vfx::gpu

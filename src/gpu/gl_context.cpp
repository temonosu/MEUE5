// Off-screen OpenGL context. Spec: docs/spec/18-gpu-renderer.md (REQ-GPU-002, 015)
#include "gpu/gl_context.h"

#if defined(VFX_GPU_CGL)
#include <OpenGL/OpenGL.h>
#endif

namespace vfx::gpu {

#if defined(VFX_GPU_CGL)

bool GlContext::create(std::string& error) {
    if (handle_) return true;
    // OpenGL 4.1 Core Profile on a hardware renderer. No drawable is attached: everything is drawn into
    // framebuffer objects, so no window (and no Dock icon / NSApplication) is ever needed.
    const CGLPixelFormatAttribute attribs[] = {
        kCGLPFAOpenGLProfile, (CGLPixelFormatAttribute)kCGLOGLPVersion_GL4_Core,
        kCGLPFAAccelerated,
        kCGLPFANoRecovery,           // never fall back to the software renderer
        kCGLPFAAllowOfflineRenderers, // GPUs without a display attached are fine
        kCGLPFAColorSize, (CGLPixelFormatAttribute)32,
        (CGLPixelFormatAttribute)0,
    };
    CGLPixelFormatObj pix = nullptr;
    GLint npix = 0;
    CGLError err = CGLChoosePixelFormat(attribs, &pix, &npix);
    if (err != kCGLNoError || !pix || npix == 0) {
        error = std::string("no hardware-accelerated OpenGL 4.1 Core renderer (CGLChoosePixelFormat: ") +
                (err != kCGLNoError ? CGLErrorString(err) : "no matching pixel format") + ")";
        if (pix) CGLReleasePixelFormat(pix);
        return false;
    }
    CGLContextObj ctx = nullptr;
    err = CGLCreateContext(pix, nullptr, &ctx);
    CGLReleasePixelFormat(pix);
    if (err != kCGLNoError || !ctx) {
        error = std::string("CGLCreateContext failed: ") + CGLErrorString(err);
        return false;
    }
    handle_ = ctx;
    return true;
}

void GlContext::destroy() {
    if (!handle_) return;
    CGLContextObj ctx = (CGLContextObj)handle_;
    if (CGLGetCurrentContext() == ctx) CGLSetCurrentContext(nullptr);
    CGLReleaseContext(ctx);
    handle_ = nullptr;
}

GlContext::Scope::Scope(GlContext& c) : ctx_(c) {
    previous_ = CGLGetCurrentContext();
    CGLLockContext((CGLContextObj)ctx_.handle_);
    CGLSetCurrentContext((CGLContextObj)ctx_.handle_);
}

GlContext::Scope::~Scope() {
    CGLSetCurrentContext((CGLContextObj)previous_);
    CGLUnlockContext((CGLContextObj)ctx_.handle_);
}

#else // no implementation for this platform yet

bool GlContext::create(std::string& error) {
#if defined(_WIN32)
    error = "the GPU renderer has no Windows (WGL) backend yet; rendering uses the CPU";
#elif defined(__linux__)
    error = "the GPU renderer has no Linux (EGL) backend yet; rendering uses the CPU";
#else
    error = "the GPU renderer has no backend for this platform; rendering uses the CPU";
#endif
    return false;
}
void GlContext::destroy() { handle_ = nullptr; }
GlContext::Scope::Scope(GlContext& c) : ctx_(c) {}
GlContext::Scope::~Scope() {}

#endif

GlContext::~GlContext() { destroy(); }

} // namespace vfx::gpu

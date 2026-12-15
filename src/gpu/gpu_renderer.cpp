// The GPU renderer: probing, context protection, resource lifetime and registration with the
// dispatcher in src/render/backend.cpp. Spec: docs/spec/18-gpu-renderer.md (REQ-GPU-001..003, 011..013)
#include "gpu/gl_context.h"
#include "gpu/gpu_internal.h"
#include "gpu/gpu_test_hooks.h"
#include "render/render.h"

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <stdexcept>

namespace vfx::gpu {
namespace {

std::atomic<int> gInjectFailures{0};
std::atomic<int> gResets{0};

class GlRenderer final : public GpuRenderer {
public:
    ~GlRenderer() override = default; // the context is intentionally leaked at exit (no GL calls during static destruction)

    GpuInfo info() override {
        std::lock_guard<std::mutex> lock(m_);
        probe();
        return info_;
    }

    std::shared_ptr<Image> renderGeometry(const Geometry& geo, const GeoRenderOptions& opt) override {
#if defined(VFX_GPU_HAS_GL)
        return run([&](Resources& r) { return renderGeometryGl(r, geo, opt); });
#else
        return nullptr;
#endif
    }

    std::shared_ptr<Image> renderVolume(const Volume& density, const VolumeRenderOptions& opt) override {
#if defined(VFX_GPU_HAS_GL)
        return run([&](Resources& r) { return renderVolumeGl(r, density, opt); });
#else
        return nullptr;
#endif
    }

    // Scene rendering (docs/spec/19-effect-preview.md §4): src/gpu/gpu_scene.cpp.
    std::shared_ptr<Image> renderScene(const Scene& scene, const SceneRenderOptions& opt) override {
#if defined(VFX_GPU_HAS_GL)
        return run([&](Resources& r) { return renderSceneGl(r, scene, opt); });
#else
        (void)scene;
        (void)opt;
        return nullptr;
#endif
    }

private:
    void probe() {
        if (probed_) return;
        probed_ = true;
        const char* env = std::getenv("VFXTOOL_GPU");
        if (env && (std::strcmp(env, "off") == 0 || std::strcmp(env, "0") == 0)) {
            info_.reason = "the GPU renderer is disabled by VFXTOOL_GPU=off";
            return;
        }
        std::string err;
        if (!ctx_.create(err)) {
            info_.reason = err;
            return;
        }
#if defined(VFX_GPU_HAS_GL)
        GlContext::Scope scope(ctx_);
        const char* renderer = (const char*)glGetString(GL_RENDERER);
        const char* version = (const char*)glGetString(GL_VERSION);
        GLint major = 0, minor = 0;
        glGetIntegerv(GL_MAJOR_VERSION, &major);
        glGetIntegerv(GL_MINOR_VERSION, &minor);
        GLint max3d = 0, maxTex = 0;
        glGetIntegerv(GL_MAX_3D_TEXTURE_SIZE, &max3d);
        glGetIntegerv(GL_MAX_TEXTURE_SIZE, &maxTex);
        while (glGetError() != GL_NO_ERROR) {}
        info_.device = renderer ? renderer : "unknown GPU";
        info_.api = std::string("OpenGL ") + (version ? version : "?");
        if (major * 10 + minor < 41) {
            info_.reason = "OpenGL 4.1 is required (the context offers " + std::to_string(major) + "." + std::to_string(minor) + ")";
            return;
        }
        if (max3d < 256 || maxTex < kMaxTile) {
            info_.reason = "the GPU's texture limits are too small (3D " + std::to_string(max3d) + ", 2D " + std::to_string(maxTex) + ")";
            return;
        }
        info_.available = true;
#else
        info_.reason = "the GPU renderer was built without OpenGL support";
#endif
    }

#if defined(VFX_GPU_HAS_GL)
    template <class Fn>
    std::shared_ptr<Image> run(Fn&& fn) {
        std::lock_guard<std::mutex> lock(m_);
        probe();
        if (!info_.available) return nullptr;
        GlContext::Scope scope(ctx_); // restores the caller's current context on every exit path
        try {
            if (gInjectFailures.load() > 0) {
                gInjectFailures.fetch_sub(1);
                throw std::runtime_error("simulated GPU failure (test hook)");
            }
            std::shared_ptr<Image> img = fn(res_);
            checkGl("render");
            return img;
        } catch (const std::invalid_argument&) {
            throw; // not supported: nothing is wrong with the GPU state
        } catch (...) {
            // Shader / framebuffer / memory failure: drop every resource so the next call starts clean.
            res_.release();
            gResets.fetch_add(1);
            throw;
        }
    }
#endif

    std::mutex m_;
    bool probed_ = false;
    GpuInfo info_;
    GlContext ctx_;
#if defined(VFX_GPU_HAS_GL)
    Resources res_;
#endif
};

struct Registrar {
    Registrar() {
        static GlRenderer* renderer = new GlRenderer(); // lives for the whole process
        registerGpuRenderer(renderer);
    }
} gRegistrar;

} // namespace

void testInjectFailures(int count) { gInjectFailures.store(count); }
int testResourceResets() { return gResets.load(); }

} // namespace vfx::gpu

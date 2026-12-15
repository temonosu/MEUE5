// Backend selection: routes renderGeometry / renderVolume / renderScene to the CPU reference renderer
// or to the registered GPU renderer. See docs/spec/18-gpu-renderer.md (REQ-GPU-001).
//
// GPU calls are serialised by one mutex (there is one graphics context). A GPU method that returns
// nullptr or throws makes the call fall back to the CPU; renderFallbackReason() says why:
// std::invalid_argument = "does not support this request: <what>", any other exception = "failed: <what>".
#include "render/render.h"

#include <atomic>
#include <exception>
#include <mutex>
#include <stdexcept>

namespace vfx {

namespace {
std::atomic<RenderBackend> gPreference{RenderBackend::Cpu};
std::atomic<GpuRenderer*> gGpu{nullptr};
std::mutex gMutex; // guards gFallback and serialises GPU calls (one graphics context)
std::string gFallback;

// Runs `gpuCall` when the preference asks for the GPU; returns nullptr when the CPU must draw.
template <class Fn>
std::shared_ptr<Image> tryGpu(Fn&& gpuCall) {
    const RenderBackend pref = gPreference.load();
    if (pref == RenderBackend::Cpu) return nullptr;
    std::lock_guard<std::mutex> lock(gMutex);
    gFallback.clear();
    GpuRenderer* gpu = gGpu.load();
    if (!gpu) {
        if (pref == RenderBackend::Gpu) gFallback = "this build has no GPU renderer";
        return nullptr;
    }
    try {
        const GpuInfo info = gpu->info();
        if (!info.available) {
            if (pref == RenderBackend::Gpu) gFallback = info.reason.empty() ? "the GPU renderer is unavailable" : info.reason;
            return nullptr;
        }
        std::shared_ptr<Image> img = gpuCall(*gpu);
        if (!img) gFallback = "the GPU renderer does not support this request";
        return img;
    } catch (const std::invalid_argument& e) {
        // The GPU renderer declines requests it cannot draw (limits, unsupported inputs) this way.
        gFallback = std::string("the GPU renderer does not support this request: ") + e.what();
        return nullptr;
    } catch (const std::exception& e) {
        gFallback = std::string("the GPU renderer failed: ") + e.what();
        return nullptr;
    }
}
} // namespace

bool parseRenderBackend(std::string_view s, RenderBackend& out) {
    if (s == "cpu") out = RenderBackend::Cpu;
    else if (s == "gpu") out = RenderBackend::Gpu;
    else if (s == "auto") out = RenderBackend::Auto;
    else return false;
    return true;
}

const char* renderBackendName(RenderBackend b) {
    switch (b) {
        case RenderBackend::Gpu: return "gpu";
        case RenderBackend::Auto: return "auto";
        default: return "cpu";
    }
}

void setRenderBackend(RenderBackend b) { gPreference.store(b); }
RenderBackend renderBackend() { return gPreference.load(); }

GpuInfo gpuInfo() {
    std::lock_guard<std::mutex> lock(gMutex);
    GpuRenderer* gpu = gGpu.load();
    if (!gpu) {
        GpuInfo none;
        none.reason = "this build has no GPU renderer";
        return none;
    }
    try {
        return gpu->info();
    } catch (const std::exception& e) {
        GpuInfo failed;
        failed.reason = std::string("the GPU renderer failed to start: ") + e.what();
        return failed;
    }
}

RenderBackend activeRenderBackend() {
    if (gPreference.load() == RenderBackend::Cpu) return RenderBackend::Cpu;
    return gpuInfo().available ? RenderBackend::Gpu : RenderBackend::Cpu;
}

std::string renderFallbackReason() {
    std::lock_guard<std::mutex> lock(gMutex);
    return gFallback;
}

void registerGpuRenderer(GpuRenderer* renderer) { gGpu.store(renderer); }

std::shared_ptr<Image> renderGeometry(const Geometry& geo, const GeoRenderOptions& opt) {
    if (auto img = tryGpu([&](GpuRenderer& g) { return g.renderGeometry(geo, opt); })) return img;
    return renderGeometryCpu(geo, opt);
}

std::shared_ptr<Image> renderVolume(const Volume& density, const VolumeRenderOptions& opt) {
    if (auto img = tryGpu([&](GpuRenderer& g) { return g.renderVolume(density, opt); })) return img;
    return renderVolumeCpu(density, opt);
}

std::shared_ptr<Image> renderScene(const Scene& scene, const SceneRenderOptions& opt) {
    if (auto img = tryGpu([&](GpuRenderer& g) { return g.renderScene(scene, opt); })) return img;
    return renderSceneCpu(scene, opt);
}

} // namespace vfx

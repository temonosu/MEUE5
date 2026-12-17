// Data of a ray-marched volume layer in a Scene (SceneItemKind::Volume, built by fx.volume).
// The renderers march it into the composed effect (render/scene_volume_pass.h, gpu/gpu_scene_volume.h) and out.effect
// exports it as a Heterogeneous Volume and / or a flipbook sprite. Everything is already evaluated for the frame the
// scene was cooked at. Spec: docs/spec/26-fx-volume.md (§1.3 of the plan; §3 / §4 of the spec).
#pragma once
#include "core/math.h"
#include "core/ramp.h"
#include "core/volume.h"

#include <cstdint>
#include <memory>
#include <string>

namespace vfx {

// Toon shading of a volume layer: the img.rendervolume toon options (render.h VolumeToonOptions), ramp by value.
struct SceneVolumeToon {
    bool enabled = false;
    int bands = 3;
    float bandSoftness = 0.0f;
    Ramp ramp;            // empty = toon::defaultRamp()
    float smoothing = 0.0f;
    int emissionBands = 4;
    bool hardAlpha = true;
    float alphaThreshold = 0.5f;
    float alphaSoftness = 0.0f;
    float outlineWidth = 1.5f;
    bool outlineOutside = false;
    Vec4 lineColor{0.08f, 0.05f, 0.12f, 1.0f};
    float innerLineWidth = 1.0f;
    float lineDepthThreshold = 0.08f;
    float rimWidth = 0.0f;
    Vec4 rimColor{1, 1, 1, 1};
    float rimFacing = 0.3f;
};

// Shading options. The field names are those of VolumeRenderOptions (render.h), so one reader fills both
// (render/volume_params.h). Extinction and emission are per metre of the volume's local space.
struct SceneVolumeShading {
    float densityScale = 8.0f, shadowDensity = 1.0f;
    int steps = 96, shadowSteps = 24;
    Vec3 albedo{1, 1, 1};
    Ramp emissionRamp;    // empty = the built-in fire ramp
    float emissionScale = 1.0f;
    float multiScatter = 0.0f, anisotropy = 0.0f;
    bool blackbody = false;
    float blackbodyKelvin = 1500.0f, blackbodyIntensity = 1.0f;
    float fireLight = 0.0f, fireLightRadius = 0.3f;
    bool skyAmbient = false;
    Vec3 groundColor{0.06f, 0.05f, 0.045f};
    float ambientOcclusion = 1.0f;
    bool jitter = false;
    uint32_t jitterSeed = 0;
    bool adaptive = false;
    float adaptiveThreshold = 0.02f;
    int adaptiveRefine = 4;
    float detailAmount = 0.0f, detailScale = 0.1f;
    int detailOctaves = 3;
    Vec3 detailOffset{0, 0, 0};
    Vec3 shadowTint{1, 1, 1};
    Vec3 albedoDense{1, 1, 1};
    Vec3 flameColor{1.0f, 0.35f, 0.08f};
    float flameIntensity = 10.0f; // flame emission per metre per unit flame
    float ambientScale = 1.0f;    // x environment.ambient (0 = UE's Heterogeneous Volume default: no ambient)
    SceneVolumeToon toon;
};

// out.effect settings (export only).
struct SceneVolumeExport {
    int ueOutput = 2;          // 0 vdb, 1 flipbook, 2 both
    bool halfPrecision = true; // VDB grids as half floats
    float clip = 0.001f;       // VDB voxels below this are inactive
    int columns = 8, rows = 8; // flipbook atlas
    int cell = 256;            // flipbook cell size in pixels
    int supersample = 1;
};

struct SceneVolume {
    VolumePtr density;              // scalar, required (non-empty); local space = its own bounds
    VolumePtr temperature, flame;   // scalar or null; any resolution, own bounds, same local space
    SceneVolumeShading shading;
    float densityMul = 1.0f;        // over-life multipliers already evaluated at the cook frame
    float emissiveMul = 1.0f;
    double inputFrame = 0;          // frame the inputs were cooked at (export curves)
    std::string densitySource, temperatureSource, flameSource; // upstream node names (export only)
    SceneVolumeExport exportSettings;
};

} // namespace vfx

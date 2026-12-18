// out.effect export of fx.volume layers (docs/spec/26-fx-volume.md §5): an OpenVDB sequence per layer with a
// Volume-domain material and Heterogeneous Volume placement / timing steps (ue_output vdb / both), and a flipbook
// fallback rendered from the preview and exported as a synthetic sprite layer "<layer>_Flipbook" (flipbook / both).
#pragma once
#include "core/json.h"
#include "core/node.h"
#include "core/scene.h"

#include <map>
#include <memory>
#include <string>
#include <vector>

namespace vfx::fxvol {

// One sample of a synthetic flipbook sprite layer (out.effect samples it like any other item).
struct FlipbookSample {
    std::string layer; // "<volume layer>_Flipbook"
    SceneItem item;
    int frame = 0;
    double f = 0; // the sampled frame and its number in out.effect's loop
    int si = 0;
};

class VolumeLayerExporter {
public:
    VolumeLayerExporter(CookContext& ctx, ExportSink& sink, std::string fxName, double start, double step);
    ~VolumeLayerExporter();
    VolumeLayerExporter(const VolumeLayerExporter&) = delete;
    VolumeLayerExporter& operator=(const VolumeLayerExporter&) = delete;

    // A Volume item of the sampled frame `f` (sample number `si` of out.effect's loop, frame rounded `fi`); `key`
    // is the layer name out.effect gives the item. Writes the VDB frame now (ue_output vdb / both).
    void sample(const std::string& key, const SceneItem& it, double f, int si, int fi);
    // After the loop: VDB manifest entries, emission LUTs, flipbook atlases. Returns the samples of the synthetic
    // flipbook sprite layers (none for ue_output vdb).
    std::vector<FlipbookSample> finish(const Scene* firstScene);
    // Sets textures.color of a synthetic flipbook layer (its atlas); other layers are unchanged.
    void patchTextures(const std::string& layer, json& textures) const;
    // The volume layers of FX_<name>.json (with curves), in first-appearance order.
    std::vector<json> layerJson() const;
    bool any() const { return !layers_.empty(); }

private:
    struct Layer;
    CookContext& ctx_;
    ExportSink& sink_;
    std::string fx_;
    double start_ = 0, step_ = 1;
    std::vector<std::unique_ptr<Layer>> layers_;
    std::map<std::string, size_t> index_;
    std::map<std::string, json> flipbookRefs_; // "<layer>_Flipbook" -> colour texture reference
};

// The niagara_steps line of a volume layer (placement, material, timing, translucency setting), step number k.
std::string volumeNiagaraStep(const json& layer, int k);

// Volume-domain material plan of an effect volume layer (Extinction / Albedo / Emissive, per-voxel defaults).
struct VolumeMaterialOptions {
    std::string material, svtAsset, outNode;
    json svtChannels;         // grid -> "A.r" ...
    double voxelM = 0.01;     // voxel edge in metres
    double densityScaleM = 8; // extinction per metre at density 1
    Vec3 albedo{1, 1, 1};
    bool temperature = false, flame = false;
    bool blackbody = false;
    double emissionScale = 1; // the layer's emission_scale
    double lutMin = 0, lutRange = 1;
    std::string lutAsset;     // emission LUT texture (temperature)
    Vec3 flameColor{1, 0.35f, 0.08f};
    double flameIntensity = 10;
    std::vector<std::string> previewOnly; // shading options UE does not have (notes)
    bool toon = false;
};
json buildVolumeMaterialPlan(const VolumeMaterialOptions& o);

} // namespace vfx::fxvol

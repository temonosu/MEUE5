// out.effect helpers for ribbon / beam layers (fx.ribbon, fx.beam): per-frame curves, the layer's "ribbon"
// block, the Niagara Ribbon / Dynamic Beam emitter step and the baked-mesh reference.
// Spec: docs/spec/23-ribbons.md §5 (REQ-RIB-020, 021)
#pragma once
#include "core/graph.h"
#include "core/json.h"
#include "core/scene.h"

#include <string>

namespace vfx {

// Per-frame samples of one ribbon layer (world metres; UE vectors in centimetres, Z up).
struct RibbonAcc {
    json headPosition = json::array(), headPositionUe = json::array(), sideUe = json::array(), width = json::array();
    json beamStart = json::array(), beamEnd = json::array(), beamStartUe = json::array(), beamEndUe = json::array();
    float widthMax = 0, bladeLengthMax = 0;
    float twistHead = 0, twistTail = 0; // degrees, first ribbon of the first frame that draws one
    int ribbonsMax = 0;
    bool beam = false, hasTwist = false;
};

const char* ribbonFacingName(RibbonFacing f);
// Mean full width of the item's ribbon points in metres (size scale and transform included).
float ribbonMeanWidth(const SceneItem& item);
void sampleRibbon(RibbonAcc& acc, const SceneItem& item);
// The layer's "ribbon" block (source, UV distribution, history, widths, beam ends, the ramps of the layer node).
json ribbonLayerJson(const Graph& g, const SceneItem& item, const RibbonAcc& acc);
// Extra curves of a ribbon layer (merged into the layer's "curves").
json ribbonCurves(const RibbonAcc& acc);
// The emitter-specific part of the layer's niagara_steps line (layer = the manifest copy of the layer).
std::string ribbonNiagaraStep(const json& layer);
// out.mesh / out.vat that bakes the layer node's 'geometry' output; null when there is none.
json bakedMeshRef(const Graph& g, const std::string& layerNode);

} // namespace vfx

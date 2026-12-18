// fx.impact for Unreal: the post-process material plan (PP_), the parameter collection (MPC_) and the camera shake (CS_)
// that the generated import script builds, and the script's functions for them. Spec: docs/spec/29-impact.md §5.2-5.4
#pragma once
#include "core/json.h"

#include <string>

namespace vfx {

// Adds `collection`, `material_plan`, `gameplay_steps` and, when a hit has a shake or a lens punch, `camera_shake` to meta["impact"] (written by
// out.effect); without one `assets.shake` is removed. No-op without an impact block.
void addImpactAssets(json& meta);

// Body of the Custom node of PP_: the same formula as src/render/impact_post.cpp (a test compiles it and compares pictures).
const std::string& impactPostHlsl();

// Python functions of import_to_unreal.py: import_impact and add_impact_tracks.
const char* impactImportScript();

} // namespace vfx

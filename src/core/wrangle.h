// Hosts that run VEXpr snippets over geometry attributes, image pixels and volume voxels.
// Variables available in each context are specified in docs/spec/05-expression-language.md.
#pragma once
#include "core/node.h"

#include <string>
#include <vector>

namespace vfx {

// Run a snippet once per element of `owner`. @attributes bind to that owner's attributes; attributes
// that are written but do not exist are created (float dim from the type prefix, default float).
// ch("p") / chramp("p", t) read the cooking node's own parameters. Throws CookError on errors.
void runAttribWrangle(CookContext& ctx, Geometry& geo, AttribOwner owner, const std::string& code);

// Evaluate one expression per element of `owner` and return its first component for each element.
std::vector<float> evalAttribExpression(CookContext& ctx, const Geometry& geo, AttribOwner owner, const std::string& expression);

// Run a snippet once per pixel of `img` (modified in place).
//   @C (vec4, read/write) pixel colour;  @uv (vec2) pixel-centre UV;  @x @y pixel coordinates;
//   @resx @resy image size;  tex(i, u, v) samples inputs[i] (bilinear, repeat).
void runImageWrangle(CookContext& ctx, Image& img, const std::string& code, const std::vector<const Image*>& inputs);

// Run a snippet once per voxel of `vol` (modified in place).
//   @P (vec3) voxel centre in world space;  @ix @iy @iz voxel coordinates;
//   scalar volumes: @density (float, read/write);  vector volumes: @v (vec3, read/write).
void runVolumeWrangle(CookContext& ctx, Volume& vol, const std::string& code);

} // namespace vfx

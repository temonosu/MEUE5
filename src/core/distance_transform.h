// Exact 2D Euclidean distance transform (Felzenszwalb & Huttenlocher, linear time). Shared by the image
// filters (img.sdf, img.edgepad through imgfx::distanceTransform) and the toon line extraction
// (core/toon.h). Spec: docs/spec/07-nodes-image.md (REQ-IMG-050/051), docs/spec/25-toon.md §2.
#pragma once
#include <cstdint>
#include <vector>

namespace vfx {

// Exact squared Euclidean distance from every pixel to the nearest pixel with feature[i] != 0. `periodic`
// treats the image as a torus. Pixels with no feature anywhere get +inf. If `nearest` is given it
// receives the index (y*w+x) of the nearest feature pixel (-1 if none). Deterministic (fixed tie-breaking,
// independent of the thread count).
void distanceTransform(const std::vector<uint8_t>& feature, int w, int h, bool periodic, std::vector<float>& dist2,
                       std::vector<int>* nearest = nullptr);

} // namespace vfx

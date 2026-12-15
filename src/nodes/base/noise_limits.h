// Keeps fractal noise finite for any parameter value. Shared by the noise nodes of every module
// (img.noise, img.noisewarp, geo.mountain, geo.attribnoise, vol.noise, vol.curlnoise). Header only.
//
// The noise basis converts lattice coordinates to int, so an octave whose coordinates leave the int range
// (huge scale / frequency / offset, or lacunarity^octaves) returns NaN, and a huge gain overflows the
// amplitude sum (inf / inf). Octaves that would leave the safe range are dropped: at those frequencies
// float coordinates have no fractional part left, so they could not add detail anyway.
#pragma once
#include "core/geometry.h"
#include "core/noise.h"

#include <algorithm>
#include <cmath>

namespace vfx {

inline constexpr double kNoiseCoordLimit = 1e9; // largest absolute lattice coordinate the basis handles

// `maxCoord`: the largest absolute lattice coordinate the first octave is sampled at (position x frequency
// + offset). Reduces np.octaves so that every octave stays inside +-kNoiseCoordLimit and makes gain and
// lacunarity finite. Returns false when even the first octave is out of range (or maxCoord is not finite):
// the caller fails with a message that names its own frequency / offset parameters.
inline bool limitNoise(NoiseParams& np, double maxCoord) {
    if (!std::isfinite(np.lacunarity)) np.lacunarity = 2.0f;
    np.lacunarity = clampT(np.lacunarity, -16.0f, 16.0f);
    np.gain = std::isfinite(np.gain) ? clampT(np.gain, -64.0f, 64.0f) : 0.5f;
    double c = std::max(maxCoord, 1.0);
    for (int p : np.period) c = std::max(c, (double)p); // the periods grow with the octaves as well
    if (!(c <= kNoiseCoordLimit)) return false;
    const double grow = std::max(1.0, std::ceil(std::abs((double)np.lacunarity)));
    int octaves = 1;
    while (octaves < np.octaves && c * grow <= kNoiseCoordLimit) { c *= grow; ++octaves; }
    np.octaves = octaves;
    return true;
}

// Largest absolute component of a vector (for maxCoord).
inline double maxAbsComponent(Vec3 v) { return std::max({std::abs((double)v.x), std::abs((double)v.y), std::abs((double)v.z)}); }

// Largest absolute finite point coordinate of a geometry (0 when it has no points).
inline double maxAbsPosition(const Geometry& g) {
    double m = 0;
    for (size_t i = 0; i < g.pointCount(); ++i) {
        const double a = maxAbsComponent(g.P(i));
        if (std::isfinite(a)) m = std::max(m, a);
    }
    return m;
}

} // namespace vfx

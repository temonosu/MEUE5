// Procedural noise library. All functions are deterministic, thread-safe and optionally periodic
// (tileable). See docs/spec/03-data-model.md §Noise.
#pragma once
#include "core/math.h"

#include <cstdint>
#include <string_view>

namespace vfx {

// Gradient (Perlin) noise, range ~[-1, 1]. period == 0 means non-periodic on that axis; a positive
// integer period makes the noise repeat exactly every `period` lattice units.
float perlin2(float x, float y, int px = 0, int py = 0, uint32_t seed = 0);
float perlin3(float x, float y, float z, int px = 0, int py = 0, int pz = 0, uint32_t seed = 0);
float perlin4(float x, float y, float z, float w, int px = 0, int py = 0, int pz = 0, int pw = 0, uint32_t seed = 0);
// Value noise (smooth interpolation of lattice random values), range [-1, 1].
float value3(float x, float y, float z, int px = 0, int py = 0, int pz = 0, uint32_t seed = 0);

struct WorleyResult {
    float f1 = 0, f2 = 0; // distance to nearest / second nearest feature point (Euclidean, lattice units)
    uint32_t id = 0;      // hash of the nearest cell
    Vec3 nearest;         // position of the nearest feature point
};
WorleyResult worley2(float x, float y, int px = 0, int py = 0, uint32_t seed = 0, float jitter = 1.0f);
WorleyResult worley3(float x, float y, float z, int px = 0, int py = 0, int pz = 0, uint32_t seed = 0, float jitter = 1.0f);

enum class NoiseBasis : uint8_t { Perlin = 0, Value, WorleyF1, WorleyF2, WorleyF2F1, Cell };
enum class FractalMode : uint8_t { FBM = 0, Turbulence, Ridged, Billow };
bool parseNoiseBasis(std::string_view s, NoiseBasis& out);
bool parseFractalMode(std::string_view s, FractalMode& out);

struct NoiseParams {
    NoiseBasis basis = NoiseBasis::Perlin;
    FractalMode fractal = FractalMode::FBM;
    int octaves = 4;
    float lacunarity = 2.0f; // rounded to an integer when a period is set (keeps the result tileable)
    float gain = 0.5f;
    uint32_t seed = 0;
    int period[3] = {0, 0, 0}; // base-octave period per axis in lattice units (0 = none)
    float jitter = 1.0f;       // Worley feature point jitter
};

// Fractal noise normalised to [0, 1] (approximately for gradient bases, exactly clamped for Worley/Cell).
float fractalNoise3(const NoiseParams& np, Vec3 p);
// Three decorrelated fractal noises, each in [-1, 1].
Vec3 fractalNoise3v(const NoiseParams& np, Vec3 p);
// Divergence-free vector noise (curl of a vector potential made of fractal noise).
Vec3 curlNoise3(const NoiseParams& np, Vec3 p);

} // namespace vfx

// Ray-marched volume renderer (smoke, fire, six-way lighting bakes). The CPU reference implementation;
// the GPU renderer (src/gpu/gpu_volume.cpp) mirrors it.
// Spec: docs/spec/09-render-preview.md (REQ-RENDER-006, 007, 030..038)
//
// Model: Beer-Lambert extinction sigma = density * densityScale, single scattering of a directional
// light (isotropic phase, albedo), shadow transmittance from a pre-computed light-transmittance grid,
// optional emission from a temperature volume through a colour ramp. Emission per metre is
// ramp(temperature) * emissionScale * densityScale (it shares the extinction scale, so the emission of
// a thick fire region is roughly the ramp colour).
//
// Quality options (all neutral by default; with the defaults the original code path runs unchanged):
// multiple-scattering octaves, Henyey-Greenstein phase, black-body emission, fire light, a second
// light, sky / ground ambient with occlusion, jittered ray starts, adaptive step refinement, noise
// erosion, shadow tint and density-dependent albedo.
#include "core/parallel.h"
#include "gpu/volume_shared.h"
#include "render/render.h"
#include "render/render_internal.h"

#include <cmath>
#include <limits>
#include <mutex>

namespace vfx {
namespace {

// Fast trilinear scalar sampler in world space (component 0; same convention as Volume::sampleGrid).
struct ScalarField {
    const Volume* v = nullptr;
    Vec3 bmin, invCell;
    int nx = 0, ny = 0, nz = 0, comps = 1;
    bool outsideZero = false; // false: clamp to the edge value (density inside its own bounds)

    explicit ScalarField(const Volume* vol, bool zeroOutside = false) : v(vol), outsideZero(zeroOutside) {
        if (!v || v->empty() || v->data.size() < v->voxelCount() * (size_t)std::max(1, v->components)) { v = nullptr; return; }
        bmin = v->bmin;
        const Vec3 cs = v->cellSize();
        invCell = Vec3(cs.x != 0 ? 1.0f / cs.x : 0.0f, cs.y != 0 ? 1.0f / cs.y : 0.0f, cs.z != 0 ? 1.0f / cs.z : 0.0f);
        nx = v->nx; ny = v->ny; nz = v->nz;
        comps = std::max(1, v->components);
    }
    bool valid() const { return v != nullptr; }
    // A non-finite voxel counts as 0 on its own (its neighbours still interpolate), the same rule as the GPU
    // upload (src/gpu/gl_util.cpp volumeTexture), so both backends agree near NaN / Inf data (REQ-GPU-008).
    float at(int x, int y, int z) const {
        const float f = v->data[(((size_t)z * ny + y) * nx + x) * comps];
        return std::isfinite(f) ? f : 0.0f;
    }
    float sample(Vec3 p) const {
        float gx = (p.x - bmin.x) * invCell.x, gy = (p.y - bmin.y) * invCell.y, gz = (p.z - bmin.z) * invCell.z;
        if (outsideZero && (gx < 0 || gy < 0 || gz < 0 || gx > nx || gy > ny || gz > nz)) return 0.0f;
        if (!(gx == gx) || !(gy == gy) || !(gz == gz)) return 0.0f;
        gx = clampT(gx - 0.5f, 0.0f, (float)(nx - 1));
        gy = clampT(gy - 0.5f, 0.0f, (float)(ny - 1));
        gz = clampT(gz - 0.5f, 0.0f, (float)(nz - 1));
        const int x0 = (int)gx, y0 = (int)gy, z0 = (int)gz;
        const int x1 = std::min(x0 + 1, nx - 1), y1 = std::min(y0 + 1, ny - 1), z1 = std::min(z0 + 1, nz - 1);
        const float tx = gx - x0, ty = gy - y0, tz = gz - z0;
        const float c00 = lerp(at(x0, y0, z0), at(x1, y0, z0), tx), c10 = lerp(at(x0, y1, z0), at(x1, y1, z0), tx);
        const float c01 = lerp(at(x0, y0, z1), at(x1, y0, z1), tx), c11 = lerp(at(x0, y1, z1), at(x1, y1, z1), tx);
        const float r = lerp(lerp(c00, c10, ty), lerp(c01, c11, ty), tz);
        return std::isfinite(r) ? r : 0.0f;
    }
};

// Ray / box intersection. Returns false when the ray misses.
bool intersectBox(Vec3 o, Vec3 d, Vec3 bmin, Vec3 bmax, float& t0, float& t1) {
    t0 = 0;
    t1 = std::numeric_limits<float>::infinity();
    for (int a = 0; a < 3; ++a) {
        if (std::abs(d[a]) < 1e-12f) {
            if (o[a] < bmin[a] || o[a] > bmax[a]) return false;
            continue;
        }
        const float inv = 1.0f / d[a];
        float ta = (bmin[a] - o[a]) * inv, tb = (bmax[a] - o[a]) * inv;
        if (ta > tb) std::swap(ta, tb);
        t0 = std::max(t0, ta);
        t1 = std::min(t1, tb);
    }
    return t0 < t1;
}

// Transmittance toward a directional light, stored on a grid over the density bounds.
struct ShadowGrid {
    int nx = 1, ny = 1, nz = 1;
    Vec3 bmin, bmax, invCell;
    std::vector<float> T;

    void build(const ScalarField& den, Vec3 lightTravel, float sigmaScale, int steps, int maxRes = volq::kShadowGridMax) {
        const Volume& v = *den.v;
        nx = std::min(v.nx, maxRes);
        ny = std::min(v.ny, maxRes);
        nz = std::min(v.nz, maxRes);
        bmin = v.bmin;
        bmax = v.bmax;
        const Vec3 size = bmax - bmin;
        const Vec3 cell(size.x / nx, size.y / ny, size.z / nz);
        invCell = Vec3(cell.x != 0 ? 1.0f / cell.x : 0.0f, cell.y != 0 ? 1.0f / cell.y : 0.0f, cell.z != 0 ? 1.0f / cell.z : 0.0f);
        T.assign((size_t)nx * ny * nz, 1.0f);
        const Vec3 toLight = normalize(-lightTravel);
        if (length(toLight) < 0.5f || sigmaScale <= 0) return;
        steps = std::max(1, steps);
        parallelFor(0, (int64_t)nz * ny, 4, [&](int64_t b, int64_t e) {
            for (int64_t zy = b; zy < e; ++zy) {
                const int z = (int)(zy / ny), y = (int)(zy % ny);
                for (int x = 0; x < nx; ++x) {
                    const Vec3 p(bmin.x + (x + 0.5f) * cell.x, bmin.y + (y + 0.5f) * cell.y, bmin.z + (z + 0.5f) * cell.z);
                    float t0, t1;
                    if (!intersectBox(p, toLight, bmin, bmax, t0, t1)) continue;
                    const float ds = t1 / (float)steps;
                    float sum = 0;
                    for (int k = 0; k < steps; ++k) sum += den.sample(p + toLight * ((k + 0.5f) * ds));
                    T[((size_t)z * ny + y) * nx + x] = std::exp(-sigmaScale * sum * ds);
                }
            }
        });
    }
    float at(int x, int y, int z) const { return T[((size_t)z * ny + y) * nx + x]; }
    float sample(Vec3 p) const {
        float gx = clampT((p.x - bmin.x) * invCell.x - 0.5f, 0.0f, (float)(nx - 1));
        float gy = clampT((p.y - bmin.y) * invCell.y - 0.5f, 0.0f, (float)(ny - 1));
        float gz = clampT((p.z - bmin.z) * invCell.z - 0.5f, 0.0f, (float)(nz - 1));
        const int x0 = (int)gx, y0 = (int)gy, z0 = (int)gz;
        const int x1 = std::min(x0 + 1, nx - 1), y1 = std::min(y0 + 1, ny - 1), z1 = std::min(z0 + 1, nz - 1);
        const float tx = gx - x0, ty = gy - y0, tz = gz - z0;
        const float c00 = lerp(at(x0, y0, z0), at(x1, y0, z0), tx), c10 = lerp(at(x0, y1, z0), at(x1, y1, z0), tx);
        const float c01 = lerp(at(x0, y0, z1), at(x1, y0, z1), tx), c11 = lerp(at(x0, y1, z1), at(x1, y1, z1), tx);
        return lerp(lerp(c00, c10, ty), lerp(c01, c11, ty), tz);
    }
};

// Trilinear sampling of an RGB light grid (clamped at the border).
Vec3 sampleLightGrid(const volq::LightGrid& g, Vec3 p) {
    const Vec3 size = g.bmax - g.bmin;
    const float sx = size.x > 0 ? g.nx / size.x : 0.0f, sy = size.y > 0 ? g.ny / size.y : 0.0f, sz = size.z > 0 ? g.nz / size.z : 0.0f;
    const float gx = clampT((p.x - g.bmin.x) * sx - 0.5f, 0.0f, (float)(g.nx - 1));
    const float gy = clampT((p.y - g.bmin.y) * sy - 0.5f, 0.0f, (float)(g.ny - 1));
    const float gz = clampT((p.z - g.bmin.z) * sz - 0.5f, 0.0f, (float)(g.nz - 1));
    const int x0 = (int)gx, y0 = (int)gy, z0 = (int)gz;
    const int x1 = std::min(x0 + 1, g.nx - 1), y1 = std::min(y0 + 1, g.ny - 1), z1 = std::min(z0 + 1, g.nz - 1);
    const float tx = gx - x0, ty = gy - y0, tz = gz - z0;
    auto at = [&](int x, int y, int z) { return g.rgb[((size_t)z * g.ny + y) * g.nx + x]; };
    const Vec3 c00 = lerp(at(x0, y0, z0), at(x1, y0, z0), tx), c10 = lerp(at(x0, y1, z0), at(x1, y1, z0), tx);
    const Vec3 c01 = lerp(at(x0, y0, z1), at(x1, y0, z1), tx), c11 = lerp(at(x0, y1, z1), at(x1, y1, z1), tx);
    return lerp(lerp(c00, c10, ty), lerp(c01, c11, ty), tz);
}

// Henyey-Greenstein phase normalised so that the isotropic phase is 1.
inline float phaseHG(float g, float cosT) {
    if (g == 0.0f) return 1.0f;
    const float d = 1.0f + g * g - 2.0f * g * cosT;
    return (1.0f - g * g) / (d * std::sqrt(d));
}

// Light reaching a sample through transmittance Ts: multiple-scattering octaves, phase and shadow tint.
struct LightModel {
    float ms = 0, g = 0;
    Vec3 invTint{1, 1, 1};
    bool tinted = false;
    Vec3 eval(float Ts, float cosT, bool usePhase) const {
        const int octaves = ms > 0 ? 4 : 1;
        Vec3 sum(0);
        float w = 1.0f, e = 1.0f, gi = usePhase ? g : 0.0f;
        for (int i = 0; i < octaves; ++i) {
            const float p = phaseHG(gi, cosT);
            if (tinted) sum += Vec3(std::pow(Ts, e * invTint.x), std::pow(Ts, e * invTint.y), std::pow(Ts, e * invTint.z)) * (w * p);
            else sum += Vec3(i == 0 ? Ts : std::pow(Ts, e)) * (w * p);
            w = (i == 0 ? ms : w) * 0.5f;
            e *= 0.5f;
            gi *= 0.5f;
        }
        return sum;
    }
};

inline float erode(float d, Vec3 p, float amount, float invScale, Vec3 offset, int octaves) {
    if (d <= 0) return d;
    const float an = amount * volq::detailNoise((p - offset) * invScale, octaves);
    return std::max(0.0f, (d - an) / (1.0f - an));
}

} // namespace

// ------------------------------------------------------------------------------------------------ shared pieces
namespace volq {

Ramp defaultEmissionRamp() {
    return Ramp::colorKeys({{0.0f, Vec4(0, 0, 0, 1)},
                            {0.35f, Vec4(0.8f, 0.08f, 0.01f, 1)},
                            {0.65f, Vec4(1.0f, 0.45f, 0.05f, 1)},
                            {1.0f, Vec4(1.0f, 0.95f, 0.85f, 1)}});
}

namespace {
// CIE 1931 2-degree colour matching functions, multi-lobe Gaussian fit (Wyman, Sloan, Shirley 2013).
inline double lobe(double l, double mu, double s1, double s2) {
    const double t = (l - mu) / (l < mu ? s1 : s2);
    return std::exp(-0.5 * t * t);
}
Vec3 blackbodyChromaExact(double K) {
    double X = 0, Y = 0, Z = 0;
    for (int nm = 380; nm <= 780; ++nm) {
        const double l = nm;
        const double xb = 1.056 * lobe(l, 599.8, 37.9, 31.0) + 0.362 * lobe(l, 442.0, 16.0, 26.7) - 0.065 * lobe(l, 501.1, 20.4, 26.2);
        const double yb = 0.821 * lobe(l, 568.8, 46.9, 40.5) + 0.286 * lobe(l, 530.9, 16.3, 31.1);
        const double zb = 1.217 * lobe(l, 437.0, 11.8, 36.0) + 0.681 * lobe(l, 459.0, 26.0, 13.8);
        // Planck's law up to a constant factor (wavelength in micrometres); the factor cancels below.
        const double lm = l * 1e-3;
        const double B = 1.0 / (lm * lm * lm * lm * lm * (std::exp(14387.77 / (lm * K)) - 1.0));
        X += xb * B;
        Y += yb * B;
        Z += zb * B;
    }
    if (!(Y > 0) || !std::isfinite(Y)) return Vec3(1, 0, 0);
    X /= Y;
    Z /= Y;
    const double r = 3.2406 * X - 1.5372 - 0.4986 * Z;
    const double g = -0.9689 * X + 1.8758 + 0.0415 * Z;
    const double b = 0.0557 * X - 0.2040 + 1.0570 * Z;
    Vec3 c((float)std::max(0.0, r), (float)std::max(0.0, g), (float)std::max(0.0, b));
    const float lum = 0.2126f * c.x + 0.7152f * c.y + 0.0722f * c.z;
    return lum > 0 ? c / lum : Vec3(1, 0, 0);
}
} // namespace

const std::vector<Vec3>& blackbodyTable() {
    static const std::vector<Vec3> table = [] {
        std::vector<Vec3> t(kBlackbodyN);
        const double a = std::log2((double)kBlackbodyKMin), b = std::log2((double)kBlackbodyKMax);
        for (int i = 0; i < kBlackbodyN; ++i) t[i] = blackbodyChromaExact(std::exp2(a + (b - a) * (i + 0.5) / kBlackbodyN));
        return t;
    }();
    return table;
}

float blackbodyCoord(float kelvin) {
    const float a = std::log2(kBlackbodyKMin), b = std::log2(kBlackbodyKMax);
    const float k = std::isfinite(kelvin) ? clampT(kelvin, kBlackbodyKMin, kBlackbodyKMax) : kBlackbodyKMin;
    return (std::log2(k) - a) / (b - a);
}

Vec3 blackbodyChroma(float kelvin) {
    const std::vector<Vec3>& t = blackbodyTable();
    const float f = clampT(blackbodyCoord(kelvin) * kBlackbodyN - 0.5f, 0.0f, (float)(kBlackbodyN - 1));
    const int i0 = (int)f, i1 = std::min(i0 + 1, kBlackbodyN - 1);
    return lerp(t[i0], t[i1], f - (float)i0);
}

bool qualityActive(const VolumeRenderOptions& o) {
    const bool l2 = o.light2Color.x > 0 || o.light2Color.y > 0 || o.light2Color.z > 0;
    return o.multiScatter > 0 || o.anisotropy != 0 || o.blackbody || o.fireLight > 0 || l2 || o.skyAmbient || o.jitter || o.adaptive ||
           o.detailAmount > 0 || o.shadowTint.x != 1 || o.shadowTint.y != 1 || o.shadowTint.z != 1 || o.albedoDense.x != 1 ||
           o.albedoDense.y != 1 || o.albedoDense.z != 1;
}

uint32_t hash32(uint32_t x) {
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
    return x;
}

float jitterOffset(int x, int y, uint32_t seed) {
    const uint32_t h = hash32((uint32_t)x ^ hash32((uint32_t)y + hash32(seed)));
    return (float)(h >> 8) * (1.0f / 16777216.0f);
}

namespace {
inline float latticeValue(int x, int y, int z) {
    const uint32_t h = hash32((uint32_t)x * 0x8da6b343u ^ (uint32_t)y * 0xd8163841u ^ (uint32_t)z * 0xcb1ab31fu);
    return (float)(h >> 8) * (1.0f / 16777216.0f);
}
float valueNoise(Vec3 p) {
    const float fx = std::floor(p.x), fy = std::floor(p.y), fz = std::floor(p.z);
    const int ix = (int)fx, iy = (int)fy, iz = (int)fz;
    const float tx = p.x - fx, ty = p.y - fy, tz = p.z - fz;
    const float ux = tx * tx * tx * (tx * (tx * 6.0f - 15.0f) + 10.0f);
    const float uy = ty * ty * ty * (ty * (ty * 6.0f - 15.0f) + 10.0f);
    const float uz = tz * tz * tz * (tz * (tz * 6.0f - 15.0f) + 10.0f);
    const float c000 = latticeValue(ix, iy, iz), c100 = latticeValue(ix + 1, iy, iz);
    const float c010 = latticeValue(ix, iy + 1, iz), c110 = latticeValue(ix + 1, iy + 1, iz);
    const float c001 = latticeValue(ix, iy, iz + 1), c101 = latticeValue(ix + 1, iy, iz + 1);
    const float c011 = latticeValue(ix, iy + 1, iz + 1), c111 = latticeValue(ix + 1, iy + 1, iz + 1);
    const float x00 = c000 + (c100 - c000) * ux, x10 = c010 + (c110 - c010) * ux;
    const float x01 = c001 + (c101 - c001) * ux, x11 = c011 + (c111 - c011) * ux;
    const float y0 = x00 + (x10 - x00) * uy, y1 = x01 + (x11 - x01) * uy;
    return y0 + (y1 - y0) * uz;
}
} // namespace

float detailNoise(Vec3 p, int octaves) {
    octaves = clampT(octaves, 1, 6);
    float sum = 0, norm = 0, amp = 0.5f;
    Vec3 q = p;
    for (int o = 0; o < octaves; ++o) {
        sum += amp * valueNoise(q);
        norm += amp;
        q = q * 2.03f + Vec3(17.1f, 31.7f, 47.3f);
        amp *= 0.5f;
    }
    return sum / norm;
}

LightGrid buildFireLightGrid(const Volume& density, const VolumeRenderOptions& o) {
    LightGrid g;
    if (!(o.fireLight > 0) || !o.temperature || o.temperature->empty() || density.empty()) return g;
    const ScalarField temp(o.temperature, true);
    if (!temp.valid()) return g;
    g.nx = std::min(density.nx, kFireGridMax);
    g.ny = std::min(density.ny, kFireGridMax);
    g.nz = std::min(density.nz, kFireGridMax);
    g.bmin = density.bmin;
    g.bmax = density.bmax;
    const Vec3 size = g.bmax - g.bmin;
    const Vec3 cell(size.x / g.nx, size.y / g.ny, size.z / g.nz);
    const Ramp fallback = defaultEmissionRamp();
    const Ramp& ramp = o.emissionRamp && !o.emissionRamp->keys.empty() ? *o.emissionRamp : fallback;
    const float sigmaScale = std::max(0.0f, std::isfinite(o.densityScale) ? o.densityScale : 0.0f);
    const float emissionK = o.emissionScale * sigmaScale;
    const size_t n = (size_t)g.nx * g.ny * g.nz;
    g.rgb.assign(n, Vec3(0));
    parallelFor(0, (int64_t)g.nz, 1, [&](int64_t b, int64_t e) {
        for (int z = (int)b; z < (int)e; ++z)
            for (int y = 0; y < g.ny; ++y)
                for (int x = 0; x < g.nx; ++x) {
                    const Vec3 p(g.bmin.x + (x + 0.5f) * cell.x, g.bmin.y + (y + 0.5f) * cell.y, g.bmin.z + (z + 0.5f) * cell.z);
                    const float tv = temp.sample(p);
                    if (!(tv > 0)) continue;
                    Vec3 c = o.blackbody ? blackbodyChroma(tv * o.blackbodyKelvin) * (o.blackbodyIntensity * tv * tv * tv * tv)
                                         : ramp.eval(tv).xyz();
                    g.rgb[((size_t)z * g.ny + y) * g.nx + x] = c * emissionK;
                }
    });
    // Gaussian-like blur: three box passes per axis, zero outside the grid (light leaves at the border).
    const float radius = std::max(1e-4f, o.fireLightRadius);
    const int r[3] = {clampT((int)std::lround(radius / std::max(cell.x, 1e-6f) / 1.7320508f), 0, g.nx),
                      clampT((int)std::lround(radius / std::max(cell.y, 1e-6f) / 1.7320508f), 0, g.ny),
                      clampT((int)std::lround(radius / std::max(cell.z, 1e-6f) / 1.7320508f), 0, g.nz)};
    const int dims[3] = {g.nx, g.ny, g.nz};
    std::vector<Vec3> tmp(n);
    for (int axis = 0; axis < 3; ++axis) {
        const int R = r[axis];
        if (R == 0) continue;
        const int len = dims[axis];
        const size_t stride = axis == 0 ? 1 : axis == 1 ? (size_t)g.nx : (size_t)g.nx * g.ny;
        const int o1 = axis == 0 ? g.ny : g.nx, o2 = axis == 2 ? g.ny : g.nz;
        const float inv = 1.0f / (float)(2 * R + 1);
        for (int pass = 0; pass < 3; ++pass) {
            parallelFor(0, (int64_t)o1 * o2, 16, [&](int64_t b, int64_t e) {
                std::vector<Vec3> line((size_t)len);
                for (int64_t li = b; li < e; ++li) {
                    const int a = (int)(li % o1), c = (int)(li / o1);
                    size_t base;
                    if (axis == 0) base = ((size_t)c * g.ny + a) * g.nx;
                    else if (axis == 1) base = (size_t)c * g.nx * g.ny + a;
                    else base = (size_t)c * g.nx + a;
                    for (int i = 0; i < len; ++i) line[i] = g.rgb[base + i * stride];
                    for (int i = 0; i < len; ++i) {
                        Vec3 s(0);
                        for (int k = std::max(0, i - R); k <= std::min(len - 1, i + R); ++k) s += line[k];
                        tmp[base + i * stride] = s * inv;
                    }
                }
            });
            std::swap(tmp, g.rgb);
        }
    }
    for (Vec3& c : g.rgb) c *= radius;
    return g;
}

} // namespace volq

std::shared_ptr<Image> renderVolumeCpu(const Volume& density, const VolumeRenderOptions& opt) {
    // Toon shading (docs/spec/25-toon.md §3): march the toon G-buffer, then resolve it in screen space.
    if (opt.toon.enabled && (opt.output == VolumeOutput::Beauty || opt.output == VolumeOutput::Alpha)) {
        VolumeRenderOptions d = opt;
        d.output = VolumeOutput::ToonData;
        d.toon.enabled = false;
        const auto data = renderVolumeCpu(density, d);
        return volq::resolveToon(*data, density, opt);
    }
    const int w = clampRes(opt.width), h = clampRes(opt.height);
    const VolumeOutput mode = opt.output;
    const bool beauty = mode == VolumeOutput::Beauty;
    const bool toonData = mode == VolumeOutput::ToonData;
    // Toon data: pixels whose ray misses the bounds have opacity 0 and depth 1 ("no hit").
    const Vec4 bg = beauty ? opt.background : toonData ? Vec4(0, 0, 0, 1) : Vec4(0, 0, 0, 0);
    auto img = std::make_shared<Image>(w, h, bg);
    const ScalarField den(&density);
    const bool boundsOk = density.bmax.x > density.bmin.x && density.bmax.y > density.bmin.y && density.bmax.z > density.bmin.z &&
                          std::isfinite(density.bmin.x + density.bmin.y + density.bmin.z + density.bmax.x + density.bmax.y + density.bmax.z);
    if (!den.valid() || !boundsOk) return img;

    const float aspect = (float)w / (float)h;
    BBox bounds;
    bounds.min = density.bmin;
    bounds.max = density.bmax;
    const Camera cam = opt.autoFrame ? Camera::framing(bounds, opt.camera, aspect) : opt.camera;
    const CameraBasis cb = cameraBasis(cam);
    const float tanY = std::tan(clampT(cam.fovY, 1.0f, 170.0f) * kDegToRad * 0.5f), tanX = tanY * aspect;
    const float hh = std::max(cam.orthoHeight, 1e-6f) * 0.5f, hw = hh * aspect;

    const float sigmaScale = std::max(0.0f, std::isfinite(opt.densityScale) ? opt.densityScale : 0.0f);
    const float shadowScale = sigmaScale * std::max(0.0f, opt.shadowDensity);
    const int steps = clampT(opt.steps, 1, 4096);
    const int shadowSteps = clampT(opt.shadowSteps, 1, 1024);
    const float diag = length(density.bmax - density.bmin);
    const float dt = diag / (float)steps;

    // Lights: travel directions in world space.
    Vec3 lights[3];
    int nLights = 0;
    if (beauty || toonData) {
        lights[nLights++] = normalize(opt.lightDir);
    } else if (mode == VolumeOutput::SixWayPositive) {
        lights[nLights++] = -cb.right; // from the camera right
        lights[nLights++] = -cb.up;    // from above
        lights[nLights++] = -cb.fwd;   // from behind the volume toward the camera
    } else if (mode == VolumeOutput::SixWayNegative) {
        lights[nLights++] = cb.right;  // from the left
        lights[nLights++] = cb.up;     // from below
        lights[nLights++] = cb.fwd;    // from the camera side
    }
    ShadowGrid shadow[3];
    for (int i = 0; i < nLights; ++i) shadow[i].build(den, lights[i], shadowScale, shadowSteps);

    const ScalarField temp(opt.temperature, true);
    const bool emission = temp.valid() && mode != VolumeOutput::Alpha && mode != VolumeOutput::SixWayPositive;
    const Ramp fallbackRamp = volq::defaultEmissionRamp();
    const Ramp& ramp = opt.emissionRamp && !opt.emissionRamp->keys.empty() ? *opt.emissionRamp : fallbackRamp;
    const float emissionK = opt.emissionScale * sigmaScale;
    const Vec3 albedo = opt.albedo;

    // ---- quality options (all off by default: `fancy` stays false and the original path runs). Toon data
    // always takes the quality path (its per-step maths is the six-way branch with the key light).
    const bool fancy = volq::qualityActive(opt) || toonData;
    const float toonTheta = clampT(std::isfinite(opt.toon.alphaThreshold) ? opt.toon.alphaThreshold : 0.5f, 0.001f, 0.999f);
    const float toonRef = toonData ? volq::toonDepthRef(density, cb.pos, cb.fwd) : 0.0f;
    LightModel lm;
    lm.ms = saturate(std::isfinite(opt.multiScatter) ? opt.multiScatter : 0.0f);
    lm.g = clampT(std::isfinite(opt.anisotropy) ? opt.anisotropy : 0.0f, -0.95f, 0.95f);
    lm.tinted = beauty && (opt.shadowTint.x != 1 || opt.shadowTint.y != 1 || opt.shadowTint.z != 1);
    if (lm.tinted)
        lm.invTint = Vec3(1.0f / clampT(opt.shadowTint.x, 0.05f, 20.0f), 1.0f / clampT(opt.shadowTint.y, 0.05f, 20.0f),
                          1.0f / clampT(opt.shadowTint.z, 0.05f, 20.0f));
    const bool light2 = beauty && (opt.light2Color.x > 0 || opt.light2Color.y > 0 || opt.light2Color.z > 0) && length(opt.light2Dir) > 1e-6f;
    const Vec3 light2Travel = normalize(opt.light2Dir);
    ShadowGrid shadow2, skyT, groundT;
    if (light2) shadow2.build(den, light2Travel, shadowScale, shadowSteps);
    const bool sky = beauty && opt.skyAmbient;
    if (sky) {
        const float occ = shadowScale * std::max(0.0f, opt.ambientOcclusion);
        skyT.build(den, Vec3(0, -1, 0), occ, shadowSteps, volq::kAmbientGridMax);
        groundT.build(den, Vec3(0, 1, 0), occ, shadowSteps, volq::kAmbientGridMax);
    }
    const volq::LightGrid fire = beauty ? volq::buildFireLightGrid(density, opt) : volq::LightGrid{};
    const float fireK = std::max(0.0f, opt.fireLight);
    const bool dense = beauty && (opt.albedoDense.x != 1 || opt.albedoDense.y != 1 || opt.albedoDense.z != 1);
    const bool detail = opt.detailAmount > 0;
    const float detailA = clampT(opt.detailAmount, 0.0f, 0.95f);
    const float detailInv = 1.0f / std::max(opt.detailScale, 1e-4f);
    const int refine = clampT(opt.adaptiveRefine, 2, 16);
    const float adaptThr = clampT(opt.adaptiveThreshold, 1e-3f, 1.0f);
    const bool blackbody = opt.blackbody;
    const float bbK = std::max(0.0f, opt.blackbodyKelvin), bbI = std::max(0.0f, opt.blackbodyIntensity);
    // Six-way values stay in [0, 1]: the multiple-scattering octaves are normalised by their total weight.
    const float sixNorm = 1.0f / (1.0f + 0.875f * lm.ms);

    parallelFor(0, h, 2, [&](int64_t yb, int64_t ye) {
        for (int y = (int)yb; y < (int)ye; ++y)
            for (int x = 0; x < w; ++x) {
                const float nx = ((float)x + 0.5f) / (float)w * 2.0f - 1.0f;
                const float ny = 1.0f - ((float)y + 0.5f) / (float)h * 2.0f;
                Vec3 ro, rd;
                if (cam.ortho) {
                    ro = cb.pos + cb.right * (nx * hw) + cb.up * (ny * hh);
                    rd = cb.fwd;
                } else {
                    ro = cb.pos;
                    rd = normalize(cb.fwd + cb.right * (nx * tanX) + cb.up * (ny * tanY));
                }
                float t0, t1;
                if (!intersectBox(ro, rd, density.bmin, density.bmax, t0, t1)) continue;
                const int n = clampT((int)std::ceil((t1 - t0) / dt), 1, steps * 2);
                const float ds = (t1 - t0) / (float)n;
                float T = 1.0f;
                Vec3 L(0), E(0);
                float lc[3] = {0, 0, 0};
                float hsum = 0.0f, tHit = 0.0f; // toon data: heat integral, ray distance of the depth hit
                bool hit = false;
                if (!fancy) {
                    for (int i = 0; i < n; ++i) {
                        const Vec3 p = ro + rd * (t0 + (i + 0.5f) * ds);
                        const float d = std::max(0.0f, den.sample(p));
                        if (emission) {
                            const float tv = temp.sample(p);
                            if (tv > 0) E += ramp.eval(tv).xyz() * (emissionK * ds * T);
                        }
                        if (d <= 0) continue;
                        const float a = 1.0f - std::exp(-d * sigmaScale * ds); // opacity of this step
                        const float wgt = T * a;
                        if (beauty) {
                            const float Ts = shadow[0].sample(p);
                            L += albedo * (opt.lightColor * Ts + opt.ambient) * wgt;
                        } else {
                            for (int k = 0; k < nLights; ++k) lc[k] += shadow[k].sample(p) * wgt;
                        }
                        T *= 1.0f - a;
                        if (T < 1e-5f) { T = 0; break; }
                    }
                } else {
                    const float j = opt.jitter ? volq::jitterOffset(x, y, opt.jitterSeed) : 0.5f;
                    const float cos1 = dot(lights[0], -rd), cos2 = dot(light2Travel, -rd);
                    auto densityAt = [&](Vec3 p) {
                        float d = std::max(0.0f, den.sample(p));
                        if (detail) d = erode(d, p, detailA, detailInv, opt.detailOffset, opt.detailOctaves);
                        return d;
                    };
                    // One integration step at p (ray distance ts) with density d over length dl. Returns false when opaque.
                    auto step = [&](Vec3 p, float d, float dl, float ts) {
                        if (emission) {
                            const float tv = temp.sample(p);
                            if (tv > 0) {
                                const Vec3 c = blackbody ? volq::blackbodyChroma(tv * bbK) * (bbI * tv * tv * tv * tv) : ramp.eval(tv).xyz();
                                E += c * (emissionK * dl * T);
                                if (toonData) hsum += tv * emissionK * dl * T;
                            }
                        }
                        if (d <= 0) return true;
                        const float a = 1.0f - std::exp(-d * sigmaScale * dl);
                        const float wgt = T * a;
                        if (beauty) {
                            Vec3 Li = opt.lightColor * lm.eval(shadow[0].sample(p), cos1, true);
                            if (light2) Li += opt.light2Color * lm.eval(shadow2.sample(p), cos2, true);
                            if (sky) Li += opt.ambient * skyT.sample(p) + opt.groundColor * groundT.sample(p);
                            else Li += opt.ambient;
                            if (!fire.empty()) Li += sampleLightGrid(fire, p) * fireK;
                            Vec3 alb = albedo;
                            if (dense) alb = albedo * lerp(Vec3(1), opt.albedoDense, saturate(d));
                            L += alb * Li * wgt;
                        } else {
                            for (int k = 0; k < nLights; ++k) lc[k] += lm.eval(shadow[k].sample(p), 0.0f, false).x * (wgt * sixNorm);
                        }
                        T *= 1.0f - a;
                        if (toonData && !hit && 1.0f - T >= toonTheta) {
                            hit = true;
                            tHit = ts;
                        }
                        if (T < 1e-5f) { T = 0; return false; }
                        return true;
                    };
                    for (int i = 0; i < n; ++i) {
                        const Vec3 p = ro + rd * (t0 + (i + j) * ds);
                        const float d = densityAt(p);
                        if (opt.adaptive && 1.0f - std::exp(-d * sigmaScale * ds) > adaptThr) {
                            const float dl = ds / (float)refine;
                            bool go = true;
                            for (int k = 0; k < refine && go; ++k) {
                                const Vec3 q = ro + rd * (t0 + ((float)i + ((float)k + j) / (float)refine) * ds);
                                go = step(q, densityAt(q), dl, t0 + ((float)i + ((float)k + j) / (float)refine) * ds);
                            }
                            if (!go) break;
                        } else if (!step(p, d, ds, t0 + (i + j) * ds)) {
                            break;
                        }
                    }
                }
                const float op = 1.0f - T;
                Vec4 out;
                switch (mode) {
                    case VolumeOutput::Beauty: {
                        const float bgA = saturate(bg.w);
                        const Vec3 c = L + E + bg.xyz() * (bgA * T);
                        // Emission in thin smoke still needs coverage to show over a transparent background.
                        const float A = std::max(op + bgA * T, saturate(luminance(Vec4(E, 0))));
                        out = A > 1e-6f ? Vec4(c / A, std::min(A, 1.0f)) : Vec4(bg.xyz(), 0.0f);
                        break;
                    }
                    case VolumeOutput::Alpha: out = Vec4(op, op, op, op); break;
                    case VolumeOutput::SixWayPositive:
                    case VolumeOutput::SixWayNegative: {
                        // Straight (un-premultiplied) lighting values in [0, 1].
                        const float inv = op > 1e-6f ? 1.0f / op : 0.0f;
                        const float a = mode == VolumeOutput::SixWayPositive ? op : luminance(Vec4(E, 0));
                        out = Vec4(lc[0] * inv, lc[1] * inv, lc[2] * inv, a);
                        break;
                    }
                    case VolumeOutput::ToonData:
                        out = Vec4(op > 1e-6f ? saturate(lc[0] / op) : 0.0f, op, 1.0f - std::exp(-hsum),
                                   hit ? saturate((tHit - toonRef) / std::max(diag, 1e-6f)) : 1.0f);
                        break;
                }
                img->set(x, y, out);
            }
    });
    return img;
}

} // namespace vfx

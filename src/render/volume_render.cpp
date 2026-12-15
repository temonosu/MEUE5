// Ray-marched volume renderer (smoke, fire, six-way lighting bakes).
// Spec: docs/spec/09-render-preview.md (REQ-RENDER-006, 007)
//
// Model: Beer-Lambert extinction sigma = density * densityScale, single scattering of a directional
// light (isotropic phase, albedo), shadow transmittance from a pre-computed light-transmittance grid,
// optional emission from a temperature volume through a colour ramp. Emission per metre is
// ramp(temperature) * emissionScale * densityScale (it shares the extinction scale, so the emission of
// a thick fire region is roughly the ramp colour).
#include "core/parallel.h"
#include "render/render.h"
#include "render/render_internal.h"

#include <cmath>
#include <limits>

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
    float at(int x, int y, int z) const { return v->data[(((size_t)z * ny + y) * nx + x) * comps]; }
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

    void build(const ScalarField& den, Vec3 lightTravel, float sigmaScale, int steps) {
        const Volume& v = *den.v;
        nx = std::min(v.nx, 96);
        ny = std::min(v.ny, 96);
        nz = std::min(v.nz, 96);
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

Ramp defaultEmissionRamp() {
    return Ramp::colorKeys({{0.0f, Vec4(0, 0, 0, 1)},
                            {0.35f, Vec4(0.8f, 0.08f, 0.01f, 1)},
                            {0.65f, Vec4(1.0f, 0.45f, 0.05f, 1)},
                            {1.0f, Vec4(1.0f, 0.95f, 0.85f, 1)}});
}

} // namespace

std::shared_ptr<Image> renderVolume(const Volume& density, const VolumeRenderOptions& opt) {
    const int w = clampRes(opt.width), h = clampRes(opt.height);
    const VolumeOutput mode = opt.output;
    const bool beauty = mode == VolumeOutput::Beauty;
    const Vec4 bg = beauty ? opt.background : Vec4(0, 0, 0, 0);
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
    if (beauty) {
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
    const Ramp fallbackRamp = defaultEmissionRamp();
    const Ramp& ramp = opt.emissionRamp && !opt.emissionRamp->keys.empty() ? *opt.emissionRamp : fallbackRamp;
    const float emissionK = opt.emissionScale * sigmaScale;
    const Vec3 albedo = opt.albedo;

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
                }
                img->set(x, y, out);
            }
    });
    return img;
}

} // namespace vfx

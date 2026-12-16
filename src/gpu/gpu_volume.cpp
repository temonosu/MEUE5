// GPU version of renderVolume: fragment-shader ray marching of a 3D density texture.
// Spec: docs/spec/18-gpu-renderer.md (REQ-GPU-008, 009, 011), reference: src/render/volume_render.cpp.
//
// Mirrors the CPU renderer step for step: the same camera rays, the same step count per ray, the same
// light-transmittance grids (computed on the GPU, one fullscreen pass per grid slice, sampling the
// density texture), emission through the ramp (baked into a 4096-entry 1D texture) or the shared
// black-body table, and the quality options of 09 §3 with the same formulas, hashes and noise. The
// fire-light grid is built on the CPU by the shared code (volume_shared.h) and uploaded as is.
#include "gpu/gpu_internal.h"

#if defined(VFX_GPU_HAS_GL)
#include "gpu/volume_shared.h"
#include "render/render_internal.h"

#include <cmath>
#include <stdexcept>
#include <string>

namespace vfx::gpu {
namespace {

const char* kFullVS = R"(#version 410 core
void main() {
    vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
)";

const char* kCommon = R"(#version 410 core
uniform sampler3D uDen;
uniform vec3 uBmin, uBmax;
float denAt(vec3 p) { return texture(uDen, (p - uBmin) / (uBmax - uBmin)).r; }
bool intersectBox(vec3 o, vec3 d, vec3 bmin, vec3 bmax, out float t0, out float t1) {
    t0 = 0.0;
    t1 = 3.0e38;
    for (int a = 0; a < 3; ++a) {
        if (abs(d[a]) < 1e-12) {
            if (o[a] < bmin[a] || o[a] > bmax[a]) return false;
            continue;
        }
        float inv = 1.0 / d[a];
        float ta = (bmin[a] - o[a]) * inv, tb = (bmax[a] - o[a]) * inv;
        if (ta > tb) { float s = ta; ta = tb; tb = s; }
        t0 = max(t0, ta);
        t1 = min(t1, tb);
    }
    return t0 < t1;
}
)";

// Light transmittance grid: one slice (z = uZ) per draw.
const char* kShadowFS = R"(
uniform ivec3 uN;
uniform int uZ;
uniform vec3 uToLight;
uniform float uSigma;
uniform int uSteps;
out vec4 oCol;
void main() {
    ivec2 xy = ivec2(gl_FragCoord.xy);
    vec3 cell = (uBmax - uBmin) / vec3(uN);
    vec3 p = vec3(uBmin.x + (float(xy.x) + 0.5) * cell.x, uBmin.y + (float(xy.y) + 0.5) * cell.y, uBmin.z + (float(uZ) + 0.5) * cell.z);
    float t0, t1;
    float T = 1.0;
    if (intersectBox(p, uToLight, uBmin, uBmax, t0, t1)) {
        float ds = t1 / float(uSteps);
        float sum = 0.0;
        for (int k = 0; k < uSteps; ++k) sum += denAt(p + uToLight * ((float(k) + 0.5) * ds));
        T = exp(-uSigma * sum * ds);
    }
    oCol = vec4(T, 0.0, 0.0, 1.0);
}
)";

const char* kMarchFS = R"(
uniform ivec2 uTileOrigin; // top-left pixel of this tile in the image
uniform int uTileH;
uniform int uW, uH;
uniform vec3 uPos, uFwd, uRight, uUp;
uniform int uOrtho;
uniform float uTanX, uTanY, uHW, uHH;
uniform int uSteps;
uniform float uDt, uSigma;
uniform int uMode;          // 0 beauty, 1 alpha, 2 sixway+, 3 sixway-, 4 toon data
uniform float uDepthOp, uTRef, uDiag; // toon data: depth hit opacity, ray distance of depth 0, bounds diagonal
uniform int uNLights;
uniform vec3 uLight0, uLight1, uLight2;
uniform sampler3D uShadow0, uShadow1, uShadow2;
uniform vec3 uLightColor, uAmbient, uAlbedo;
uniform int uEmission;
uniform sampler3D uTemp;
uniform vec3 uTempBmin, uTempBmax;
uniform float uEmissionK;
uniform sampler1D uRamp;
uniform float uRampMin, uRampRange, uRampN;
uniform vec4 uBg;
// quality
uniform int uFancy, uJitter;
uniform uint uSeed;
uniform float uMS, uG;
uniform int uTinted;
uniform vec3 uInvTint;
uniform int uL2;
uniform vec3 uL2Dir, uL2Color;
uniform sampler3D uShadowL2;
uniform int uSky;
uniform sampler3D uSkyT, uGroundT;
uniform vec3 uGround;
uniform int uFire;
uniform sampler3D uFireTex;
uniform float uFireK;
uniform int uDense;
uniform vec3 uAlbedoDense;
uniform int uDetail;
uniform float uDetailA, uDetailInv;
uniform vec3 uDetailOff;
uniform int uOct;
uniform int uAdaptive, uRefine;
uniform float uThr;
uniform int uBlackbody;
uniform sampler1D uBB;
uniform float uBBK, uBBI, uBBa, uBBb;
uniform float uSixNorm;
out vec4 oCol;

vec3 boxUV(vec3 p) { return (p - uBmin) / (uBmax - uBmin); }
float tempAt(vec3 p) {
    // An axis of zero extent samples its first voxel everywhere, like the CPU sampler (cell size 0 -> invCell 0).
    vec3 ext = uTempBmax - uTempBmin;
    bvec3 zeroExt = equal(ext, vec3(0.0));
    vec3 u = mix((p - uTempBmin) / mix(ext, vec3(1.0), zeroExt), 0.5 / vec3(textureSize(uTemp, 0)), zeroExt);
    if (u.x < 0.0 || u.y < 0.0 || u.z < 0.0 || u.x > 1.0 || u.y > 1.0 || u.z > 1.0) return 0.0;
    return texture(uTemp, u).r;
}
vec3 rampAt(float tv) {
    float u = clamp((tv - uRampMin) / uRampRange, 0.0, 1.0);
    return texture(uRamp, (u * (uRampN - 1.0) + 0.5) / uRampN).rgb;
}
vec3 blackbodyAt(float tv) {
    float k = clamp(tv * uBBK, 400.0, 40000.0);
    return texture(uBB, (log2(k) - uBBa) / (uBBb - uBBa)).rgb * (uBBI * tv * tv * tv * tv);
}
uint hash32(uint x) {
    x ^= x >> 16; x *= 0x7feb352du; x ^= x >> 15; x *= 0x846ca68bu; x ^= x >> 16;
    return x;
}
float lattice(int x, int y, int z) {
    uint h = hash32(uint(x) * 0x8da6b343u ^ uint(y) * 0xd8163841u ^ uint(z) * 0xcb1ab31fu);
    return float(h >> 8u) * (1.0 / 16777216.0);
}
float valueNoise(vec3 p) {
    vec3 f = floor(p);
    int ix = int(f.x), iy = int(f.y), iz = int(f.z);
    vec3 t = p - f;
    vec3 u = t * t * t * (t * (t * 6.0 - 15.0) + 10.0);
    float c000 = lattice(ix, iy, iz), c100 = lattice(ix + 1, iy, iz);
    float c010 = lattice(ix, iy + 1, iz), c110 = lattice(ix + 1, iy + 1, iz);
    float c001 = lattice(ix, iy, iz + 1), c101 = lattice(ix + 1, iy, iz + 1);
    float c011 = lattice(ix, iy + 1, iz + 1), c111 = lattice(ix + 1, iy + 1, iz + 1);
    float x00 = c000 + (c100 - c000) * u.x, x10 = c010 + (c110 - c010) * u.x;
    float x01 = c001 + (c101 - c001) * u.x, x11 = c011 + (c111 - c011) * u.x;
    float y0 = x00 + (x10 - x00) * u.y, y1 = x01 + (x11 - x01) * u.y;
    return y0 + (y1 - y0) * u.z;
}
float detailNoise(vec3 p) {
    float sum = 0.0, norm = 0.0, amp = 0.5;
    vec3 q = p;
    for (int o = 0; o < uOct; ++o) {
        sum += amp * valueNoise(q);
        norm += amp;
        q = q * 2.03 + vec3(17.1, 31.7, 47.3);
        amp *= 0.5;
    }
    return sum / norm;
}
float phaseHG(float g, float c) {
    if (g == 0.0) return 1.0;
    float d = 1.0 + g * g - 2.0 * g * c;
    return (1.0 - g * g) / (d * sqrt(d));
}
vec3 lightEval(float Ts, float cosT, bool usePhase) {
    int oct = uMS > 0.0 ? 4 : 1;
    vec3 sum = vec3(0.0);
    float w = 1.0, e = 1.0, gi = usePhase ? uG : 0.0;
    for (int i = 0; i < oct; ++i) {
        float p = phaseHG(gi, cosT);
        if (uTinted != 0) sum += pow(vec3(Ts), e * uInvTint) * (w * p);
        else sum += vec3(i == 0 ? Ts : pow(Ts, e)) * (w * p);
        w = (i == 0 ? uMS : w) * 0.5;
        e *= 0.5;
        gi *= 0.5;
    }
    return sum;
}
float shadowK(int k, vec3 u) {
    if (k == 0) return texture(uShadow0, u).r;
    if (k == 1) return texture(uShadow1, u).r;
    return texture(uShadow2, u).r;
}
float densityAt(vec3 p) {
    float d = max(0.0, denAt(p));
    if (uDetail != 0 && d > 0.0) {
        float an = uDetailA * detailNoise((p - uDetailOff) * uDetailInv);
        d = max(0.0, (d - an) / (1.0 - an));
    }
    return d;
}

// State of one ray.
float T;
vec3 L, E;
vec3 lc;
float hSum, tHit; // toon data
bool hit;

bool fancyStep(vec3 p, float d, float dl, float cos1, float cos2, float ts) {
    if (uEmission != 0) {
        float tv = tempAt(p);
        if (tv > 0.0) {
            vec3 c = uBlackbody != 0 ? blackbodyAt(tv) : rampAt(tv);
            E += c * (uEmissionK * dl * T);
            if (uMode == 4) hSum += tv * uEmissionK * dl * T;
        }
    }
    if (d <= 0.0) return true;
    float a = 1.0 - exp(-d * uSigma * dl);
    float wgt = T * a;
    vec3 u = boxUV(p);
    if (uMode == 0) {
        vec3 Li = uLightColor * lightEval(texture(uShadow0, u).r, cos1, true);
        if (uL2 != 0) Li += uL2Color * lightEval(texture(uShadowL2, u).r, cos2, true);
        if (uSky != 0) Li += uAmbient * texture(uSkyT, u).r + uGround * texture(uGroundT, u).r;
        else Li += uAmbient;
        if (uFire != 0) Li += texture(uFireTex, u).rgb * uFireK;
        vec3 alb = uAlbedo;
        if (uDense != 0) alb = uAlbedo * mix(vec3(1.0), uAlbedoDense, clamp(d, 0.0, 1.0));
        L += alb * Li * wgt;
    } else {
        for (int k = 0; k < uNLights; ++k) lc[k] += lightEval(shadowK(k, u), 0.0, false).x * (wgt * uSixNorm);
    }
    T *= 1.0 - a;
    if (uMode == 4 && !hit && 1.0 - T >= uDepthOp) { hit = true; tHit = ts; }
    if (T < 1e-5) { T = 0.0; return false; }
    return true;
}

void main() {
    int fx = int(gl_FragCoord.x), fy = int(gl_FragCoord.y);
    int x = uTileOrigin.x + fx, y = uTileOrigin.y + (uTileH - 1 - fy);
    float nx = (float(x) + 0.5) / float(uW) * 2.0 - 1.0;
    float ny = 1.0 - (float(y) + 0.5) / float(uH) * 2.0;
    vec3 ro, rd;
    if (uOrtho != 0) {
        ro = uPos + uRight * (nx * uHW) + uUp * (ny * uHH);
        rd = uFwd;
    } else {
        ro = uPos;
        rd = normalize(uFwd + uRight * (nx * uTanX) + uUp * (ny * uTanY));
    }
    float t0, t1;
    if (!intersectBox(ro, rd, uBmin, uBmax, t0, t1)) { oCol = uBg; return; }
    int n = clamp(int(ceil((t1 - t0) / uDt)), 1, uSteps * 2);
    float ds = (t1 - t0) / float(n);
    T = 1.0;
    L = vec3(0.0);
    E = vec3(0.0);
    lc = vec3(0.0);
    hSum = 0.0;
    tHit = 0.0;
    hit = false;
    if (uFancy == 0) {
        for (int i = 0; i < n; ++i) {
            vec3 p = ro + rd * (t0 + (float(i) + 0.5) * ds);
            float d = max(0.0, denAt(p));
            if (uEmission != 0) {
                float tv = tempAt(p);
                if (tv > 0.0) E += rampAt(tv) * (uEmissionK * ds * T);
            }
            if (d <= 0.0) continue;
            float a = 1.0 - exp(-d * uSigma * ds);
            float wgt = T * a;
            vec3 u = boxUV(p);
            if (uMode == 0) {
                float Ts = texture(uShadow0, u).r;
                L += uAlbedo * (uLightColor * Ts + uAmbient) * wgt;
            } else {
                for (int k = 0; k < uNLights; ++k) lc[k] += shadowK(k, u) * wgt;
            }
            T *= 1.0 - a;
            if (T < 1e-5) { T = 0.0; break; }
        }
    } else {
        float j = 0.5;
        if (uJitter != 0) j = float(hash32(uint(x) ^ hash32(uint(y) + hash32(uSeed))) >> 8u) * (1.0 / 16777216.0);
        float cos1 = dot(uLight0, -rd), cos2 = dot(uL2Dir, -rd);
        for (int i = 0; i < n; ++i) {
            vec3 p = ro + rd * (t0 + (float(i) + j) * ds);
            float d = densityAt(p);
            if (uAdaptive != 0 && 1.0 - exp(-d * uSigma * ds) > uThr) {
                float dl = ds / float(uRefine);
                bool go = true;
                for (int k = 0; k < uRefine && go; ++k) {
                    vec3 q = ro + rd * (t0 + (float(i) + (float(k) + j) / float(uRefine)) * ds);
                    go = fancyStep(q, densityAt(q), dl, cos1, cos2, t0 + (float(i) + (float(k) + j) / float(uRefine)) * ds);
                }
                if (!go) break;
            } else if (!fancyStep(p, d, ds, cos1, cos2, t0 + (float(i) + j) * ds)) {
                break;
            }
        }
    }
    float op = 1.0 - T;
    vec4 o;
    if (uMode == 0) {
        float bgA = clamp(uBg.w, 0.0, 1.0);
        vec3 c = L + E + uBg.rgb * (bgA * T);
        float lumE = 0.2126 * E.x + 0.7152 * E.y + 0.0722 * E.z;
        float A = max(op + bgA * T, clamp(lumE, 0.0, 1.0));
        o = A > 1e-6 ? vec4(c / A, min(A, 1.0)) : vec4(uBg.rgb, 0.0);
    } else if (uMode == 1) {
        o = vec4(op);
    } else if (uMode == 4) {
        o = vec4(op > 1e-6 ? clamp(lc.x / op, 0.0, 1.0) : 0.0, op, 1.0 - exp(-hSum), hit ? clamp((tHit - uTRef) / uDiag, 0.0, 1.0) : 1.0);
    } else {
        float inv = op > 1e-6 ? 1.0 / op : 0.0;
        float a = uMode == 2 ? op : 0.2126 * E.x + 0.7152 * E.y + 0.0722 * E.z;
        o = vec4(lc * inv, a);
    }
    oCol = o;
}
)";

bool volumeUsable(const Volume& v) {
    return !v.empty() && v.data.size() >= v.voxelCount() * (size_t)std::max(1, v.components);
}

void checkLimits(const Volume& v, const char* what) {
    if (v.nx > kMaxVolumeAxis || v.ny > kMaxVolumeAxis || v.nz > kMaxVolumeAxis || v.voxelCount() > kMaxVolumeVoxels)
        throw std::invalid_argument(std::string(what) + " volume " + std::to_string(v.nx) + "x" + std::to_string(v.ny) + "x" +
                                    std::to_string(v.nz) + " exceeds the GPU limits (" + std::to_string(kMaxVolumeAxis) +
                                    " per axis, 512^3 voxels in total)");
}

GLuint uploadVolume(Resources& res, const Volume& v) {
    const int comps = std::max(1, v.components);
    const uint64_t h = hashFloats(v.data.data(), v.voxelCount(), comps) ^ ((uint64_t)comps << 56);
    return res.volumeTexture(v.data.data(), comps, v.nx, v.ny, v.nz, h);
}

struct Uniforms {
    GLuint p;
    GLint loc(const char* n) const { return glGetUniformLocation(p, n); }
    void i(const char* n, int v) const { glUniform1i(loc(n), v); }
    void u(const char* n, uint32_t v) const { glUniform1ui(loc(n), v); }
    void f(const char* n, float v) const { glUniform1f(loc(n), v); }
    void v3(const char* n, Vec3 v) const { glUniform3f(loc(n), v.x, v.y, v.z); }
    void v4(const char* n, Vec4 v) const { glUniform4f(loc(n), v.x, v.y, v.z, v.w); }
};

// Builds a light-transmittance grid into 3D texture `slot` (same layout and maths as ShadowGrid::build).
GLuint buildShadowGrid(Resources& res, int slot, GLuint denTex, const Volume& v, Vec3 lightTravel, float sigma, int steps, int maxRes) {
    const int nx = std::min(v.nx, maxRes), ny = std::min(v.ny, maxRes), nz = std::min(v.nz, maxRes);
    Texture3D& t = res.texture3D(slot, nx, ny, nz, GL_R32F);
    const Vec3 toLight = normalize(-lightTravel);
    GLuint fbo = 0;
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glViewport(0, 0, nx, ny);
    const bool trivial = length(toLight) < 0.5f || sigma <= 0;
    const std::string fs = std::string(kCommon) + kShadowFS;
    const GLuint prog = res.program("vol.shadow", kFullVS, fs.c_str());
    glUseProgram(prog);
    Uniforms U{prog};
    U.i("uDen", 0);
    U.v3("uBmin", v.bmin);
    U.v3("uBmax", v.bmax);
    glUniform3i(U.loc("uN"), nx, ny, nz);
    U.v3("uToLight", toLight);
    U.f("uSigma", sigma);
    U.i("uSteps", std::max(1, steps));
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_3D, denTex);
    for (int z = 0; z < nz; ++z) {
        glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, t.tex, 0, z);
        if (z == 0 && glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            glDeleteFramebuffers(1, &fbo);
            throw std::runtime_error("shadow grid framebuffer incomplete");
        }
        U.i("uZ", z);
        if (trivial) {
            glClearColor(1, 1, 1, 1);
            glClear(GL_COLOR_BUFFER_BIT);
        } else {
            glDrawArrays(GL_TRIANGLES, 0, 3);
        }
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDeleteFramebuffers(1, &fbo);
    checkGl("shadow grid");
    return t.tex;
}

} // namespace

std::shared_ptr<Image> renderVolumeGl(Resources& res, const Volume& density, const VolumeRenderOptions& opt) {
    // Toon shading (docs/spec/25-toon.md §3.5): the GPU marches the G-buffer, the shared CPU code resolves it.
    if (opt.toon.enabled && (opt.output == VolumeOutput::Beauty || opt.output == VolumeOutput::Alpha)) {
        VolumeRenderOptions d = opt;
        d.output = VolumeOutput::ToonData;
        d.toon.enabled = false;
        const auto data = renderVolumeGl(res, density, d);
        return volq::resolveToon(*data, density, opt);
    }
    const int w = clampRes(opt.width), h = clampRes(opt.height);
    const VolumeOutput mode = opt.output;
    const bool beauty = mode == VolumeOutput::Beauty;
    const bool toonData = mode == VolumeOutput::ToonData;
    const Vec4 bg = beauty ? opt.background : toonData ? Vec4(0, 0, 0, 1) : Vec4(0, 0, 0, 0);
    auto img = std::make_shared<Image>(w, h, bg);
    const bool boundsOk = density.bmax.x > density.bmin.x && density.bmax.y > density.bmin.y && density.bmax.z > density.bmin.z &&
                          std::isfinite(density.bmin.x + density.bmin.y + density.bmin.z + density.bmax.x + density.bmax.y + density.bmax.z);
    if (!volumeUsable(density) || !boundsOk) return img;
    checkLimits(density, "density");
    const Volume* tempVol = opt.temperature && volumeUsable(*opt.temperature) ? opt.temperature : nullptr;
    if (tempVol) checkLimits(*tempVol, "temperature");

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

    Vec3 lights[3] = {Vec3(0), Vec3(0), Vec3(0)};
    int nLights = 0;
    if (beauty || toonData) {
        lights[nLights++] = normalize(opt.lightDir);
    } else if (mode == VolumeOutput::SixWayPositive) {
        lights[nLights++] = -cb.right;
        lights[nLights++] = -cb.up;
        lights[nLights++] = -cb.fwd;
    } else if (mode == VolumeOutput::SixWayNegative) {
        lights[nLights++] = cb.right;
        lights[nLights++] = cb.up;
        lights[nLights++] = cb.fwd;
    }
    const bool emission = tempVol && mode != VolumeOutput::Alpha && mode != VolumeOutput::SixWayPositive;
    const float emissionK = opt.emissionScale * sigmaScale;

    // Quality options: identical derivation to the CPU renderer.
    const bool fancy = volq::qualityActive(opt) || toonData;
    const float ms = saturate(std::isfinite(opt.multiScatter) ? opt.multiScatter : 0.0f);
    const float g = clampT(std::isfinite(opt.anisotropy) ? opt.anisotropy : 0.0f, -0.95f, 0.95f);
    const bool tinted = beauty && (opt.shadowTint.x != 1 || opt.shadowTint.y != 1 || opt.shadowTint.z != 1);
    Vec3 invTint(1);
    if (tinted)
        invTint = Vec3(1.0f / clampT(opt.shadowTint.x, 0.05f, 20.0f), 1.0f / clampT(opt.shadowTint.y, 0.05f, 20.0f),
                       1.0f / clampT(opt.shadowTint.z, 0.05f, 20.0f));
    const bool light2 = beauty && (opt.light2Color.x > 0 || opt.light2Color.y > 0 || opt.light2Color.z > 0) && length(opt.light2Dir) > 1e-6f;
    const Vec3 light2Travel = normalize(opt.light2Dir);
    const bool sky = beauty && opt.skyAmbient;
    const volq::LightGrid fire = beauty ? volq::buildFireLightGrid(density, opt) : volq::LightGrid{};
    const bool dense = beauty && (opt.albedoDense.x != 1 || opt.albedoDense.y != 1 || opt.albedoDense.z != 1);

    // ---- uploads
    const GLuint denTex = uploadVolume(res, density);
    const GLuint tempTex = tempVol ? uploadVolume(res, *tempVol) : 0;
    glBindVertexArray(res.vao());
    glDisable(GL_DEPTH_TEST);
    glDepthMask(GL_FALSE);
    blendNone();
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);

    GLuint shadowTex[3] = {0, 0, 0};
    for (int i = 0; i < nLights; ++i) shadowTex[i] = buildShadowGrid(res, kSlotShadow0 + i, denTex, density, lights[i], shadowScale, shadowSteps, volq::kShadowGridMax);
    GLuint l2Tex = 0, skyTex = 0, groundTex = 0, fireTex = 0;
    if (light2) l2Tex = buildShadowGrid(res, kSlotShadow0 + 3, denTex, density, light2Travel, shadowScale, shadowSteps, volq::kShadowGridMax);
    if (sky) {
        const float occ = shadowScale * std::max(0.0f, opt.ambientOcclusion);
        skyTex = buildShadowGrid(res, kSlotShadow0 + 4, denTex, density, Vec3(0, -1, 0), occ, shadowSteps, volq::kAmbientGridMax);
        groundTex = buildShadowGrid(res, kSlotShadow0 + 5, denTex, density, Vec3(0, 1, 0), occ, shadowSteps, volq::kAmbientGridMax);
    }
    if (!fire.empty()) {
        Texture3D& t = res.texture3D(kSlotFire, fire.nx, fire.ny, fire.nz, GL_RGB32F);
        glBindTexture(GL_TEXTURE_3D, t.tex);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        glTexSubImage3D(GL_TEXTURE_3D, 0, 0, 0, 0, fire.nx, fire.ny, fire.nz, GL_RGB, GL_FLOAT, fire.rgb.data());
        fireTex = t.tex;
    }
    // Emission ramp table: entries at kmin + i / (N - 1) * range so that the end keys are exact.
    constexpr int kRampN = 4096;
    const Ramp fallbackRamp = volq::defaultEmissionRamp();
    const Ramp& ramp = opt.emissionRamp && !opt.emissionRamp->keys.empty() ? *opt.emissionRamp : fallbackRamp;
    float rampMin = ramp.keys.front().pos, rampMax = ramp.keys.back().pos;
    for (const Ramp::Key& k : ramp.keys) {
        rampMin = std::min(rampMin, k.pos);
        rampMax = std::max(rampMax, k.pos);
    }
    if (!(rampMax > rampMin)) rampMax = rampMin + 1.0f;
    std::vector<float> rampTab((size_t)kRampN * 4);
    for (int i = 0; i < kRampN; ++i) {
        const Vec4 c = ramp.eval(rampMin + (rampMax - rampMin) * (float)i / (float)(kRampN - 1));
        rampTab[(size_t)i * 4] = c.x;
        rampTab[(size_t)i * 4 + 1] = c.y;
        rampTab[(size_t)i * 4 + 2] = c.z;
        rampTab[(size_t)i * 4 + 3] = 1.0f;
    }
    const GLuint rampTex = res.table1D(0, rampTab.data(), kRampN);
    const std::vector<Vec3>& bb = volq::blackbodyTable();
    std::vector<float> bbTab((size_t)volq::kBlackbodyN * 4);
    for (int i = 0; i < volq::kBlackbodyN; ++i) {
        bbTab[(size_t)i * 4] = bb[i].x;
        bbTab[(size_t)i * 4 + 1] = bb[i].y;
        bbTab[(size_t)i * 4 + 2] = bb[i].z;
        bbTab[(size_t)i * 4 + 3] = 1.0f;
    }
    const GLuint bbTex = res.table1D(1, bbTab.data(), volq::kBlackbodyN);
    checkGl("volume uploads");

    // ---- ray-march pass
    const std::string fs = std::string(kCommon) + kMarchFS;
    const GLuint prog = res.program("vol.march", kFullVS, fs.c_str());
    glUseProgram(prog);
    Uniforms U{prog};
    // Texture units.
    struct Bind { const char* name; GLenum target; GLuint tex; };
    const Bind binds[] = {
        {"uDen", GL_TEXTURE_3D, denTex},        {"uTemp", GL_TEXTURE_3D, tempTex},          {"uShadow0", GL_TEXTURE_3D, shadowTex[0]},
        {"uShadow1", GL_TEXTURE_3D, shadowTex[1]}, {"uShadow2", GL_TEXTURE_3D, shadowTex[2]}, {"uShadowL2", GL_TEXTURE_3D, l2Tex},
        {"uSkyT", GL_TEXTURE_3D, skyTex},       {"uGroundT", GL_TEXTURE_3D, groundTex},    {"uFireTex", GL_TEXTURE_3D, fireTex},
        {"uRamp", GL_TEXTURE_1D, rampTex},      {"uBB", GL_TEXTURE_1D, bbTex},
    };
    int unit = 0;
    for (const Bind& b : binds) {
        glActiveTexture(GL_TEXTURE0 + unit);
        glBindTexture(b.target, b.tex ? b.tex : (b.target == GL_TEXTURE_3D ? denTex : rampTex));
        U.i(b.name, unit);
        ++unit;
    }
    glActiveTexture(GL_TEXTURE0);
    U.i("uW", w);
    U.i("uH", h);
    U.v3("uPos", cb.pos);
    U.v3("uFwd", cb.fwd);
    U.v3("uRight", cb.right);
    U.v3("uUp", cb.up);
    U.i("uOrtho", cam.ortho ? 1 : 0);
    U.f("uTanX", tanX);
    U.f("uTanY", tanY);
    U.f("uHW", hw);
    U.f("uHH", hh);
    U.v3("uBmin", density.bmin);
    U.v3("uBmax", density.bmax);
    U.i("uSteps", steps);
    U.f("uDt", dt);
    U.f("uSigma", sigmaScale);
    U.i("uMode", (int)mode);
    U.i("uNLights", beauty ? 0 : nLights);
    U.v3("uLight0", lights[0]);
    U.v3("uLight1", lights[1]);
    U.v3("uLight2", lights[2]);
    U.v3("uLightColor", opt.lightColor);
    U.v3("uAmbient", opt.ambient);
    U.v3("uAlbedo", opt.albedo);
    U.i("uEmission", emission ? 1 : 0);
    if (tempVol) {
        U.v3("uTempBmin", tempVol->bmin);
        U.v3("uTempBmax", tempVol->bmax);
    }
    U.f("uEmissionK", emissionK);
    U.f("uRampMin", rampMin);
    U.f("uRampRange", rampMax - rampMin);
    U.f("uRampN", (float)kRampN);
    U.v4("uBg", bg);
    U.i("uFancy", fancy ? 1 : 0);
    U.i("uJitter", opt.jitter ? 1 : 0);
    U.u("uSeed", opt.jitterSeed);
    U.f("uMS", ms);
    U.f("uG", g);
    U.i("uTinted", tinted ? 1 : 0);
    U.v3("uInvTint", invTint);
    U.i("uL2", light2 ? 1 : 0);
    U.v3("uL2Dir", light2Travel);
    U.v3("uL2Color", opt.light2Color);
    U.i("uSky", sky ? 1 : 0);
    U.v3("uGround", opt.groundColor);
    U.i("uFire", fire.empty() ? 0 : 1);
    U.f("uFireK", std::max(0.0f, opt.fireLight));
    U.i("uDense", dense ? 1 : 0);
    U.v3("uAlbedoDense", opt.albedoDense);
    U.i("uDetail", opt.detailAmount > 0 ? 1 : 0);
    U.f("uDetailA", clampT(opt.detailAmount, 0.0f, 0.95f));
    U.f("uDetailInv", 1.0f / std::max(opt.detailScale, 1e-4f));
    U.v3("uDetailOff", opt.detailOffset);
    U.i("uOct", clampT(opt.detailOctaves, 1, 6));
    U.i("uAdaptive", opt.adaptive ? 1 : 0);
    U.i("uRefine", clampT(opt.adaptiveRefine, 2, 16));
    U.f("uThr", clampT(opt.adaptiveThreshold, 1e-3f, 1.0f));
    U.i("uBlackbody", opt.blackbody ? 1 : 0);
    U.f("uBBK", std::max(0.0f, opt.blackbodyKelvin));
    U.f("uBBI", std::max(0.0f, opt.blackbodyIntensity));
    U.f("uBBa", std::log2(volq::kBlackbodyKMin));
    U.f("uBBb", std::log2(volq::kBlackbodyKMax));
    U.f("uSixNorm", 1.0f / (1.0f + 0.875f * ms));
    U.f("uDepthOp", clampT(std::isfinite(opt.toon.alphaThreshold) ? opt.toon.alphaThreshold : 0.5f, 0.001f, 0.999f));
    U.f("uTRef", toonData ? volq::toonDepthRef(density, cb.pos, cb.fwd) : 0.0f);
    U.f("uDiag", std::max(diag, 1e-6f));

    // Tiles keep each draw short (GPU watchdog) and the target bounded.
    constexpr int kVolTile = 512;
    for (int oy = 0; oy < h; oy += kVolTile)
        for (int ox = 0; ox < w; ox += kVolTile) {
            const int tw = std::min(kVolTile, w - ox), th = std::min(kVolTile, h - oy);
            RenderTarget& t = res.target(kSlotVolume, tw, th, GL_RGBA32F, false);
            glBindFramebuffer(GL_FRAMEBUFFER, t.fbo);
            glViewport(0, 0, tw, th);
            glUseProgram(prog);
            glUniform2i(U.loc("uTileOrigin"), ox, oy);
            U.i("uTileH", th);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            glBindFramebuffer(GL_READ_FRAMEBUFFER, t.fbo);
            readPixelsFlipped(tw, th, img->data.data(), w, ox, oy);
        }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glUseProgram(0);
    glBindVertexArray(0);
    checkGl("volume render");
    return img;
}

} // namespace vfx::gpu
#endif

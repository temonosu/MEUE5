// GPU pass of the fx.volume scene layers (docs/spec/26-fx-volume.md §4.8). Mirrors the CPU pass
// (src/render/scene_volume_pass.cpp, src/render/volume_march.cpp) step for step: the same setup (ordering, screen
// rectangles, lights), the same light transmittance grids (one fullscreen pass per slice, all lights of a volume in
// one RGBA texture), the same per-ray march with hold-out, and the same far -> near composite through blending.
#include "gpu/gpu_scene_volume.h"

#include <atomic>

namespace vfx::gpu {
namespace {
std::atomic<int> gFogPasses{0};
} // namespace
int testSceneVolumeFogPasses() { return gFogPasses.load(); }
} // namespace vfx::gpu

#if defined(VFX_GPU_HAS_GL)
#include "gpu/gpu_internal.h"
#include "gpu/volume_glsl.h"
#include "gpu/volume_shared.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

namespace vfx::gpu {
namespace {

const char* kVolFullVS = R"(#version 410 core
void main() {
    vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
)";

// Light transmittance of up to 4 lights (directional: uVec = direction toward the light; point: uVec = light
// position), one slice per draw: the maths of volq::ShadowGrid::build / volq::buildPointShadow.
const char* kVolShadowFS = R"(
uniform ivec3 uN;
uniform int uZ;
uniform float uSigma;
uniform int uSteps;
uniform int uNL;
uniform int uPoint[4];
uniform vec3 uVec[4];
out vec4 oCol;
float transmit(vec3 p, int l) {
    vec3 dir;
    float tmax = 3.0e38;
    if (uPoint[l] != 0) {
        vec3 dv = uVec[l] - p;
        float dist = length(dv);
        if (!(dist > 1e-6)) return 1.0;
        dir = dv / dist;
        tmax = dist;
    } else {
        dir = uVec[l];
    }
    float t0, t1;
    if (!intersectBox(p, dir, uBmin, uBmax, t0, t1)) return 1.0;
    float ds = min(t1, tmax) / float(uSteps);
    float sum = 0.0;
    for (int k = 0; k < uSteps; ++k) sum += denAt(p + dir * ((float(k) + 0.5) * ds));
    return exp(-uSigma * sum * ds);
}
void main() {
    ivec2 xy = ivec2(gl_FragCoord.xy);
    vec3 cell = (uBmax - uBmin) / vec3(uN);
    vec3 p = vec3(uBmin.x + (float(xy.x) + 0.5) * cell.x, uBmin.y + (float(xy.y) + 0.5) * cell.y, uBmin.z + (float(uZ) + 0.5) * cell.z);
    vec4 T = vec4(1.0);
    if (uSigma > 0.0)
        for (int l = 0; l < uNL; ++l) T[l] = transmit(p, l);
    oCol = T;
}
)";

// Uniforms read by kVolLibGLSL plus the scene march's own.
const char* kVolMarchHead = R"(
uniform int uW, uH;
uniform vec3 uPos, uFwd, uRight, uUp;
uniform int uOrtho;
uniform float uTanX, uTanY, uHW, uHH;
uniform float uFarD; // far clipping plane (view depth)
uniform mat4 uM, uMi;
uniform int uSteps;
uniform float uDt, uSigma, uEmissionK;
uniform int uNL;
uniform int uLPoint[4];
uniform vec3 uLRad[4], uLTravelW[4], uLPosW[4];
uniform float uLRadius[4];
uniform sampler3D uLightPack, uSkyGround, uFireTex;
uniform vec3 uAmbient, uGround, uAlbedo, uAlbedoDense;
uniform int uSky, uFire, uDense;
uniform float uFireK;
uniform int uEmission;
uniform sampler3D uTemp;
uniform vec3 uTempBmin, uTempBmax;
uniform int uFlameOn;
uniform sampler3D uFlame;
uniform vec3 uFlameBmin, uFlameBmax, uFlameK;
uniform sampler1D uRamp;
uniform float uRampMin, uRampRange, uRampN;
uniform int uBlackbody;
uniform sampler1D uBB;
uniform float uBBK, uBBI, uBBa, uBBb;
uniform int uJitter;
uniform uint uSeed;
uniform float uMS, uG;
uniform int uTinted;
uniform vec3 uInvTint;
uniform int uDetail;
uniform float uDetailA, uDetailInv;
uniform vec3 uDetailOff;
uniform int uOct;
uniform int uAdaptive, uRefine;
uniform float uThr;
uniform sampler2D uOpDepth;
layout(location = 0) out vec4 oLT;
layout(location = 1) out vec4 oBeer;
layout(location = 2) out vec4 oE;
)";

const char* kVolMarchTail = R"(
float flameAt(vec3 p) {
    vec3 ext = uFlameBmax - uFlameBmin;
    bvec3 zeroExt = equal(ext, vec3(0.0));
    vec3 u = mix((p - uFlameBmin) / mix(ext, vec3(1.0), zeroExt), 0.5 / vec3(textureSize(uFlame, 0)), zeroExt);
    if (u.x < 0.0 || u.y < 0.0 || u.z < 0.0 || u.x > 1.0 || u.y > 1.0 || u.z > 1.0) return 0.0;
    return texture(uFlame, u).r;
}
float densityAt(vec3 p) {
    float d = max(0.0, denAt(p));
    if (uDetail != 0 && d > 0.0) {
        float an = uDetailA * detailNoise((p - uDetailOff) * uDetailInv);
        d = max(0.0, (d - an) / (1.0 - an));
    }
    return d;
}

float T, sFirst;
vec3 L, E, gRd;
float cosL[4];

bool stepV(vec3 p, float d, float dl, float sStart) {
    if (uEmission != 0) {
        float tv = tempAt(p);
        if (tv > 0.0) {
            vec3 c = uBlackbody != 0 ? blackbodyAt(tv) : rampAt(tv);
            E += c * (uEmissionK * dl * T);
            if (sFirst < 0.0 && (c.x + c.y + c.z) * (uEmissionK * dl) > 1e-6) sFirst = sStart; // Beer map start (§4.5)
        }
    }
    if (uFlameOn != 0) {
        float fv = flameAt(p);
        if (fv > 0.0) {
            E += uFlameK * (fv * dl * T);
            if (sFirst < 0.0 && (uFlameK.x + uFlameK.y + uFlameK.z) * (fv * dl) > 1e-6) sFirst = sStart;
        }
    }
    if (d <= 0.0) return true;
    float a = 1.0 - exp(-d * uSigma * dl);
    float wgt = T * a;
    if (sFirst < 0.0 && d * uSigma * dl > 1e-6) sFirst = sStart;
    vec3 u = boxUV(p);
    vec4 ts = texture(uLightPack, u);
    vec3 Li = vec3(0.0);
    vec3 pW = (uM * vec4(p, 1.0)).xyz;
    for (int l = 0; l < uNL; ++l) {
        if (uLPoint[l] == 0) {
            Li += uLRad[l] * lightEval(ts[l], cosL[l], true);
            continue;
        }
        vec3 dv = pW - uLPosW[l];
        float dist = length(dv);
        float f = 1.0 - clamp(dist / uLRadius[l], 0.0, 1.0);
        float att = f * f;
        if (!(att > 0.0)) continue;
        bool usePhase = uG != 0.0 && dist > 1e-6;
        float c = usePhase ? dot(dv / dist, -gRd) : 0.0;
        Li += uLRad[l] * (lightEval(ts[l], c, usePhase) * att);
    }
    if (uSky != 0) {
        vec2 sg = texture(uSkyGround, u).rg;
        Li += uAmbient * sg.r + uGround * sg.g;
    } else {
        Li += uAmbient;
    }
    if (uFire != 0) Li += texture(uFireTex, u).rgb * uFireK;
    vec3 alb = uAlbedo;
    if (uDense != 0) alb = uAlbedo * mix(vec3(1.0), uAlbedoDense, clamp(d, 0.0, 1.0));
    L += alb * Li * wgt;
    T *= 1.0 - a;
    if (T < 1e-5) { T = 0.0; return false; }
    return true;
}

void inert() {
    oLT = vec4(0.0, 0.0, 0.0, 1.0);
    oE = vec4(0.0, 0.0, 0.0, 1.0);
    oBeer = vec4(1e30, 1e30, 0.0, 0.0);
}

void main() {
    int x = int(gl_FragCoord.x), yg = int(gl_FragCoord.y);
    int y = uH - 1 - yg; // CPU row (y down)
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
    gRd = rd;
    float tEnd = 3.0e38;
    float sd = min(texelFetch(uOpDepth, ivec2(x, yg), 0).r, uFarD);
    if (sd < 1e29) {
        float c = dot(rd, uFwd);
        if (c > 1e-6) tEnd = (sd - dot(ro - uPos, uFwd)) / c;
    }
    vec3 roL = (uMi * vec4(ro, 1.0)).xyz;
    vec3 dL = mat3(uMi) * rd;
    float k = length(dL);
    if (!(k > 1e-12)) { inert(); return; }
    vec3 rdL = dL / k;
    float sEnd = tEnd >= 3.0e38 ? 3.0e38 : tEnd * k;
    float s0, s1;
    if (!intersectBox(roL, rdL, uBmin, uBmax, s0, s1) || !(s0 < sEnd)) { inert(); return; }
    int n = clamp(int(ceil((s1 - s0) / uDt)), 1, uSteps * 2);
    float ds = (s1 - s0) / float(n);
    float j = 0.5;
    if (uJitter != 0) j = float(hash32(uint(x) ^ hash32(uint(y) + hash32(uSeed))) >> 8u) * (1.0 / 16777216.0);
    for (int l = 0; l < 4; ++l) cosL[l] = l < uNL && uLPoint[l] == 0 ? dot(uLTravelW[l], -rd) : 0.0;
    T = 1.0;
    L = vec3(0.0);
    E = vec3(0.0);
    sFirst = -1.0;
    float sLast = s0;
    for (int i = 0; i < n; ++i) {
        float a0 = s0 + float(i) * ds;
        if (!(a0 < sEnd)) break;
        bool last = a0 + ds > sEnd;
        float len = last ? sEnd - a0 : ds;
        float sS = last ? a0 + j * len : s0 + (float(i) + j) * ds;
        vec3 p = roL + rdL * sS;
        float d = densityAt(p);
        sLast = a0 + len;
        if (uAdaptive != 0 && 1.0 - exp(-d * uSigma * len) > uThr) {
            float dl = len / float(uRefine);
            bool go = true;
            for (int q = 0; q < uRefine && go; ++q) {
                float sq = last ? a0 + (float(q) + j) * dl : s0 + (float(i) + (float(q) + j) / float(uRefine)) * ds;
                vec3 pq = roL + rdL * sq;
                go = stepV(pq, densityAt(pq), dl, a0 + float(q) * dl);
            }
            if (!go) break;
        } else if (!stepV(p, d, len, a0)) {
            break;
        }
        if (last) break;
    }
    oLT = vec4(L + E, T);
    oE = vec4(E, T);
    if (sFirst >= 0.0) {
        float vd0 = dot(ro - uPos, uFwd), vdK = dot(rd, uFwd) / k;
        oBeer = vec4(vd0 + sFirst * vdK, -(vd0 + sLast * vdK), 0.0, 0.0);
    } else {
        oBeer = vec4(1e30, 1e30, 0.0, 0.0);
    }
}
)";

// Toon volume: the CPU-resolved colour (straight, alpha) and surface depth as a layer of the composite.
const char* kVolToonFS = R"(#version 410 core
uniform sampler2D uToonC, uToonD;
layout(location = 0) out vec4 oLT;
layout(location = 1) out vec4 oBeer;
layout(location = 2) out vec4 oE;
void main() {
    ivec2 pc = ivec2(gl_FragCoord.xy);
    vec4 c = texelFetch(uToonC, pc, 0);
    float a = clamp(c.a, 0.0, 1.0);
    if (!(a > 0.0)) {
        oLT = vec4(0.0, 0.0, 0.0, 1.0);
        oE = vec4(0.0, 0.0, 0.0, 1.0);
        oBeer = vec4(1e30, 1e30, 0.0, 0.0);
        return;
    }
    oLT = vec4(c.rgb * a, 1.0 - a);
    oE = vec4(0.0, 0.0, 0.0, 1.0 - a);
    float vh = texelFetch(uToonD, pc, 0).r;
    oBeer = vh >= 0.0 ? vec4(vh, -(vh + 1e-4), 0.0, 0.0) : vec4(1e30, 1e30, 0.0, 0.0);
}
)";

// Composite into the accumulator with dual-source blending: acc.rgb = Lc + Tc acc.rgb, acc.a = Av + (1 - Av) acc.a.
const char* kVolCompFS = R"(#version 410 core
uniform sampler2D uLT, uE;
layout(location = 0, index = 0) out vec4 oCol;
layout(location = 0, index = 1) out vec4 oK;
void main() {
    ivec2 pc = ivec2(gl_FragCoord.xy);
    vec4 lt = texelFetch(uLT, pc, 0);
    if (lt.a == 1.0 && lt.r == 0.0 && lt.g == 0.0 && lt.b == 0.0) discard;
    vec3 e = texelFetch(uE, pc, 0).rgb;
    float Tc = lt.a;
    float Av = clamp(max(1.0 - Tc, 0.2126 * e.r + 0.7152 * e.g + 0.0722 * e.b), 0.0, 1.0);
    oCol = vec4(lt.rgb, Av);
    oK = vec4(vec3(1.0 - Tc), Av);
}
)";

struct Uni {
    GLuint p;
    GLint loc(const char* n) const { return glGetUniformLocation(p, n); }
    void i(const char* n, int v) const { glUniform1i(loc(n), v); }
    void u(const char* n, uint32_t v) const { glUniform1ui(loc(n), v); }
    void f(const char* n, float v) const { glUniform1f(loc(n), v); }
    void v3(const char* n, Vec3 v) const { glUniform3f(loc(n), v.x, v.y, v.z); }
    void m4(const char* n, const Mat4& m) const { glUniformMatrix4fv(loc(n), 1, GL_FALSE, m.m); }
};

struct MrtFbo {
    GLuint id = 0;
    explicit MrtFbo(std::initializer_list<GLuint> colors) {
        glGenFramebuffers(1, &id);
        glBindFramebuffer(GL_FRAMEBUFFER, id);
        std::vector<GLenum> bufs;
        int k = 0;
        for (GLuint c : colors) {
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0 + k, GL_TEXTURE_2D, c, 0);
            bufs.push_back(GL_COLOR_ATTACHMENT0 + k);
            ++k;
        }
        glDrawBuffers((GLsizei)bufs.size(), bufs.data());
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) throw std::runtime_error("volume framebuffer incomplete");
    }
    ~MrtFbo() { if (id) glDeleteFramebuffers(1, &id); }
    MrtFbo(const MrtFbo&) = delete;
    MrtFbo& operator=(const MrtFbo&) = delete;
};

bool usable(const Volume* v) { return v && !v->empty() && v->data.size() >= v->voxelCount() * (size_t)std::max(1, v->components); }

void checkVolumeLimits(const Volume& v, const char* what) {
    if (v.nx > kMaxVolumeAxis || v.ny > kMaxVolumeAxis || v.nz > kMaxVolumeAxis || v.voxelCount() > kMaxVolumeVoxels)
        throw std::invalid_argument(std::string("fx.volume ") + what + " volume " + std::to_string(v.nx) + "x" + std::to_string(v.ny) + "x" +
                                    std::to_string(v.nz) + " exceeds the GPU limits (" + std::to_string(kMaxVolumeAxis) +
                                    " per axis, 512^3 voxels in total)");
}

GLuint upload(Resources& res, const Volume& v) {
    const int comps = std::max(1, v.components);
    const uint64_t h = hashFloats(v.data.data(), v.voxelCount(), comps) ^ ((uint64_t)comps << 56);
    return res.volumeTexture(v.data.data(), comps, v.nx, v.ny, v.nz, h);
}

// One 3D RGBA32F grid over the density bounds with the transmittance toward up to 4 lights.
GLuint buildPack(Resources& res, int slot, GLuint denTex, const Volume& den, int maxRes, float sigma, int steps, int nl, const int* point,
                 const Vec3* vec) {
    const int nx = std::min(den.nx, maxRes), ny = std::min(den.ny, maxRes), nz = std::min(den.nz, maxRes);
    Texture3D& t = res.texture3D(slot, nx, ny, nz, GL_RGBA32F);
    GLuint fbo = 0;
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glViewport(0, 0, nx, ny);
    const GLuint prog = res.program("scene-vol-shadow", kVolFullVS, (std::string(kVolCommonGLSL) + kVolShadowFS).c_str());
    glUseProgram(prog);
    Uni U{prog};
    U.i("uDen", 0);
    U.v3("uBmin", den.bmin);
    U.v3("uBmax", den.bmax);
    glUniform3i(U.loc("uN"), nx, ny, nz);
    U.f("uSigma", sigma > 0 && std::isfinite(sigma) ? sigma : 0.0f);
    U.i("uSteps", std::max(1, steps));
    U.i("uNL", nl);
    int pt[4] = {0, 0, 0, 0};
    float vv[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    for (int l = 0; l < nl && l < 4; ++l) {
        pt[l] = point[l];
        vv[l * 3] = vec[l].x;
        vv[l * 3 + 1] = vec[l].y;
        vv[l * 3 + 2] = vec[l].z;
    }
    glUniform1iv(U.loc("uPoint"), 4, pt);
    glUniform3fv(U.loc("uVec"), 4, vv);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_3D, denTex);
    for (int z = 0; z < nz; ++z) {
        glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, t.tex, 0, z);
        if (z == 0 && glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            glDeleteFramebuffers(1, &fbo);
            throw std::runtime_error("volume light grid framebuffer incomplete");
        }
        U.i("uZ", z);
        glDrawArrays(GL_TRIANGLES, 0, 3);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDeleteFramebuffers(1, &fbo);
    checkGl("volume light grid");
    return t.tex;
}

// Rows of a CPU image (top row first) as a GL texture (bottom row first).
std::vector<float> flipRows(const float* src, int w, int h, int comps) {
    std::vector<float> out((size_t)w * h * 4, 0.0f);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
            for (int c = 0; c < comps; ++c) out[((size_t)(h - 1 - y) * w + x) * 4 + c] = src[((size_t)y * w + x) * comps + c];
    return out;
}

} // namespace

SceneVolumesGl::SceneVolumesGl(Resources& res, const Scene& s, const Camera& cam, int w, int h, int ss) : res_(res) {
    bool any = false;
    for (const SceneItem& it : s.items) any = any || it.kind == SceneItemKind::Volume;
    if (!any) return;
    view_ = makeVolumeView(cam, w, h, ss);
    setupSceneVolumes(pass_, s, view_, false);
    for (const SceneVolumeEntry& e : pass_.vols) {
        const SceneVolume& v = *e.m->vol;
        checkVolumeLimits(*v.density, "density");
        if (usable(e.m->temp.v)) checkVolumeLimits(*e.m->temp.v, "temperature");
        if (usable(e.m->flame.v)) checkVolumeLimits(*e.m->flame.v, "flame");
    }
}

void SceneVolumesGl::draw(GLuint accFbo, GLuint opDepth, GLuint dummy2D) {
    if (pass_.empty()) return;
    const int W = view_.W, H = view_.H;
    glBindVertexArray(res_.vao());
    glDisable(GL_DEPTH_TEST);
    glDepthMask(GL_FALSE);
    glBlendFunc(GL_ONE, GL_ZERO); // a dual-source function left behind is rejected with several draw buffers (Apple GL)
    glDisable(GL_BLEND);
    glDisable(GL_SCISSOR_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);

    // Toon volumes: march + resolve on the CPU (shared code) against the opaque depth read back from the GPU.
    bool anyToon = false;
    for (const SceneVolumeEntry& e : pass_.vols) anyToon = anyToon || e.toon;
    if (anyToon) {
        std::vector<float> rgba((size_t)W * H * 4), depth((size_t)W * H);
        MrtFbo rd({opDepth});
        glBindFramebuffer(GL_READ_FRAMEBUFFER, rd.id);
        readPixelsFlipped(W, H, rgba.data(), W, 0, 0);
        for (size_t i = 0; i < depth.size(); ++i) {
            const float d = rgba[i * 4];
            depth[i] = d < 1e29f ? d : std::numeric_limits<float>::infinity();
        }
        // The toon marcher needs the key-light grid (built on the CPU for toon volumes only).
        for (SceneVolumeEntry& e : pass_.vols)
            if (e.toon) {
                volq::VolumeMarcher& m = *e.m;
                m.keyShadow.build(m.den, normalize(m.Mi.transformDir(m.keyTravelW)), m.shadowScale, m.opts.shadowSteps);
            }
        toonPrePass(pass_, view_, depth.data());
    }

    // Composite targets.
    const GLuint ltTex = res_.target(kSlotSceneVolLT, W, H, GL_RGBA32F, false).color;
    const GLuint beerTex = res_.target(kSlotSceneVolBeer, W, H, GL_RGBA32F, false).color;
    const GLuint eTex = res_.target(kSlotSceneVolEmit, W, H, GL_RGBA32F, false).color;
    lt_ = ltTex;
    beer_ = beerTex;
    {
        MrtFbo clr({ltTex, beerTex, eTex});
        const GLfloat one[4] = {0, 0, 0, 1}, far[4] = {1e30f, 1e30f, 0, 0};
        glClearBufferfv(GL_COLOR, 0, one);
        glClearBufferfv(GL_COLOR, 1, far);
        glClearBufferfv(GL_COLOR, 2, one);
    }
    // Shared tables.
    const std::vector<Vec3>& bb = volq::blackbodyTable();
    std::vector<float> bbTab((size_t)volq::kBlackbodyN * 4);
    for (int i = 0; i < volq::kBlackbodyN; ++i) {
        bbTab[(size_t)i * 4] = bb[i].x;
        bbTab[(size_t)i * 4 + 1] = bb[i].y;
        bbTab[(size_t)i * 4 + 2] = bb[i].z;
        bbTab[(size_t)i * 4 + 3] = 1.0f;
    }
    const GLuint bbTex = res_.table1D(kSlotSceneVolBB, bbTab.data(), volq::kBlackbodyN);
    const GLuint progM = res_.program("scene-vol-march", kVolFullVS,
                                      (std::string(kVolCommonGLSL) + kVolMarchHead + kVolLibGLSL + kVolMarchTail).c_str());
    const GLuint progToon = anyToon ? res_.program("scene-vol-toon", kVolFullVS, kVolToonFS) : 0;

    for (const SceneVolumeEntry& e : pass_.vols) {
        const volq::VolumeMarcher& m = *e.m;
        const SceneVolume& v = *m.vol;
        const int sx = e.x0, sy = H - e.y1, sw = e.x1 - e.x0, sh = e.y1 - e.y0;
        if (e.toon) {
            std::vector<float> tc = flipRows(e.toonColor->data.data(), W, H, 4);
            std::vector<float> td = flipRows(e.toonDepth.data(), W, H, 1);
            const GLuint tcTex = res_.image2D(kSlotSceneVolToonC, tc.data(), W, H);
            const GLuint tdTex = res_.image2D(kSlotSceneVolToonD, td.data(), W, H);
            MrtFbo fbo({ltTex, beerTex, eTex});
            glViewport(0, 0, W, H);
            glUseProgram(progToon);
            Uni U{progToon};
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, tcTex);
            glActiveTexture(GL_TEXTURE1);
            glBindTexture(GL_TEXTURE_2D, tdTex);
            U.i("uToonC", 0);
            U.i("uToonD", 1);
            glEnable(GL_SCISSOR_TEST);
            glScissor(sx, sy, sw, sh);
            glBlendFunc(GL_ONE, GL_ZERO);
            glEnablei(GL_BLEND, 0);
            glEnablei(GL_BLEND, 1);
            glEnablei(GL_BLEND, 2);
            glBlendEquationSeparatei(0, GL_FUNC_ADD, GL_FUNC_ADD);
            glBlendEquationSeparatei(2, GL_FUNC_ADD, GL_FUNC_ADD);
            glBlendFuncSeparatei(0, GL_ONE, GL_SRC_ALPHA, GL_ZERO, GL_SRC_ALPHA);
            glBlendFuncSeparatei(2, GL_ONE, GL_SRC_ALPHA, GL_ZERO, GL_SRC_ALPHA);
            glBlendEquationSeparatei(1, GL_MIN, GL_MIN);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            glDisable(GL_BLEND);
            glDisable(GL_SCISSOR_TEST);
            checkGl("volume toon layer");
            continue;
        }
        // (a) light transmittance pack, (b) sky / ground occlusion, (c) fire light grid.
        const GLuint denTex = upload(res_, *v.density);
        const Volume* tempV = usable(m.temp.v) ? m.temp.v : nullptr;
        const Volume* flameV = usable(m.flame.v) ? m.flame.v : nullptr;
        const GLuint tempTex = tempV ? upload(res_, *tempV) : 0;
        const GLuint flameTex = flameV ? upload(res_, *flameV) : 0;
        const int nl = (int)m.lights.size();
        int pt[4] = {0, 0, 0, 0};
        Vec3 vec[4];
        for (int l = 0; l < nl; ++l) {
            const volq::MarchLight& ml = m.lights[(size_t)l];
            pt[l] = ml.point ? 1 : 0;
            vec[l] = ml.point ? ml.posL : normalize(-ml.travelL);
        }
        const GLuint lightTex = buildPack(res_, kSlotSceneVolLight, denTex, *v.density, volq::kShadowGridMax, m.shadowScale, m.opts.shadowSteps, nl, pt, vec);
        GLuint skyTex = 0;
        if (m.sky) {
            const int p2[2] = {0, 0};
            const Vec3 v2[2] = {normalize(-normalize(m.Mi.transformDir(Vec3(0, -1, 0)))), normalize(-normalize(m.Mi.transformDir(Vec3(0, 1, 0))))};
            skyTex = buildPack(res_, kSlotSceneVolAmbient, denTex, *v.density, volq::kAmbientGridMax,
                               m.shadowScale * std::max(0.0f, m.opts.ambientOcclusion), m.opts.shadowSteps, 2, p2, v2);
        }
        GLuint fireTex = 0;
        volq::LightGrid fire;
        fire = volq::buildFireLightGrid(*v.density, m.opts); // empty without fire_light or temperature
        if (!fire.empty()) {
            Texture3D& t = res_.texture3D(kSlotSceneVolFire, fire.nx, fire.ny, fire.nz, GL_RGB32F);
            glBindTexture(GL_TEXTURE_3D, t.tex);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
            glTexSubImage3D(GL_TEXTURE_3D, 0, 0, 0, 0, fire.nx, fire.ny, fire.nz, GL_RGB, GL_FLOAT, fire.rgb.data());
            fireTex = t.tex;
        }
        // Emission ramp table (as vol.march: entries at kmin + i / (N - 1) * range).
        constexpr int kRampN = 4096;
        const Ramp& ramp = *m.ramp;
        float rampMin = ramp.keys.empty() ? 0.0f : ramp.keys.front().pos, rampMax = ramp.keys.empty() ? 1.0f : ramp.keys.back().pos;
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
        const GLuint rampTex = res_.table1D(kSlotSceneVolRamp, rampTab.data(), kRampN);
        checkGl("volume uploads");

        // (d) march into the composite targets.
        MrtFbo fbo({ltTex, beerTex, eTex});
        glViewport(0, 0, W, H);
        glUseProgram(progM);
        Uni U{progM};
        struct Bind {
            const char* name;
            GLenum target;
            GLuint tex;
        };
        const Bind binds[] = {
            {"uDen", GL_TEXTURE_3D, denTex},          {"uTemp", GL_TEXTURE_3D, tempTex},     {"uFlame", GL_TEXTURE_3D, flameTex},
            {"uLightPack", GL_TEXTURE_3D, lightTex},  {"uSkyGround", GL_TEXTURE_3D, skyTex}, {"uFireTex", GL_TEXTURE_3D, fireTex},
            {"uRamp", GL_TEXTURE_1D, rampTex},        {"uBB", GL_TEXTURE_1D, bbTex},         {"uOpDepth", GL_TEXTURE_2D, opDepth},
        };
        int unit = 0;
        for (const Bind& b : binds) {
            glActiveTexture(GL_TEXTURE0 + unit);
            glBindTexture(b.target, b.tex ? b.tex : (b.target == GL_TEXTURE_3D ? denTex : b.target == GL_TEXTURE_1D ? rampTex : dummy2D));
            U.i(b.name, unit);
            ++unit;
        }
        glActiveTexture(GL_TEXTURE0);
        U.i("uW", W);
        U.i("uH", H);
        U.v3("uPos", view_.pos);
        U.v3("uFwd", view_.fwd);
        U.v3("uRight", view_.right);
        U.v3("uUp", view_.up);
        U.i("uOrtho", view_.ortho ? 1 : 0);
        U.f("uTanX", view_.tanX);
        U.f("uTanY", view_.tanY);
        U.f("uHW", view_.hw);
        U.f("uHH", view_.hh);
        U.f("uFarD", std::isfinite(view_.farD) ? view_.farD : 1e30f);
        U.m4("uM", m.M);
        U.m4("uMi", m.Mi);
        U.v3("uBmin", m.bmin);
        U.v3("uBmax", m.bmax);
        U.i("uSteps", m.steps);
        U.f("uDt", m.dt);
        U.f("uSigma", m.sigmaScale);
        U.f("uEmissionK", m.emissionK);
        U.i("uNL", nl);
        {
            int lp[4] = {0, 0, 0, 0};
            float rad[12] = {0}, trav[12] = {0}, pos[12] = {0}, radius[4] = {1, 1, 1, 1};
            for (int l = 0; l < nl; ++l) {
                const volq::MarchLight& ml = m.lights[(size_t)l];
                lp[l] = ml.point ? 1 : 0;
                const Vec3 vals[3] = {ml.rad, ml.travelW, ml.posW};
                float* dst[3] = {rad, trav, pos};
                for (int q = 0; q < 3; ++q) {
                    dst[q][l * 3] = vals[q].x;
                    dst[q][l * 3 + 1] = vals[q].y;
                    dst[q][l * 3 + 2] = vals[q].z;
                }
                radius[l] = ml.radius;
            }
            glUniform1iv(U.loc("uLPoint"), 4, lp);
            glUniform3fv(U.loc("uLRad"), 4, rad);
            glUniform3fv(U.loc("uLTravelW"), 4, trav);
            glUniform3fv(U.loc("uLPosW"), 4, pos);
            glUniform1fv(U.loc("uLRadius"), 4, radius);
        }
        U.v3("uAmbient", m.ambient);
        U.v3("uGround", m.groundColor);
        U.i("uSky", skyTex ? 1 : 0);
        U.i("uFire", fireTex ? 1 : 0);
        U.f("uFireK", m.fireK);
        U.v3("uAlbedo", m.albedo);
        U.i("uDense", m.dense ? 1 : 0);
        U.v3("uAlbedoDense", m.albedoDense);
        U.i("uEmission", tempTex ? 1 : 0);
        if (tempV) {
            U.v3("uTempBmin", tempV->bmin);
            U.v3("uTempBmax", tempV->bmax);
        }
        U.i("uFlameOn", flameTex && m.flameOn ? 1 : 0);
        if (flameV) {
            U.v3("uFlameBmin", flameV->bmin);
            U.v3("uFlameBmax", flameV->bmax);
        }
        U.v3("uFlameK", m.flameK);
        U.f("uRampMin", rampMin);
        U.f("uRampRange", rampMax - rampMin);
        U.f("uRampN", (float)kRampN);
        U.i("uBlackbody", m.blackbody ? 1 : 0);
        U.f("uBBK", m.bbK);
        U.f("uBBI", m.bbI);
        U.f("uBBa", std::log2(volq::kBlackbodyKMin));
        U.f("uBBb", std::log2(volq::kBlackbodyKMax));
        U.i("uJitter", m.jitter ? 1 : 0);
        U.u("uSeed", m.jitterSeed);
        U.f("uMS", m.lm.ms);
        U.f("uG", m.lm.g);
        U.i("uTinted", m.lm.tinted ? 1 : 0);
        U.v3("uInvTint", m.lm.invTint);
        U.i("uDetail", m.detail ? 1 : 0);
        U.f("uDetailA", m.detailA);
        U.f("uDetailInv", m.detailInv);
        U.v3("uDetailOff", m.detailOffset);
        U.i("uOct", clampT(m.detailOctaves, 1, 6));
        U.i("uAdaptive", m.adaptive ? 1 : 0);
        U.i("uRefine", m.refine);
        U.f("uThr", m.adaptThr);
        glEnable(GL_SCISSOR_TEST);
        glScissor(sx, sy, sw, sh);
        glBlendFunc(GL_ONE, GL_ZERO);
        glEnablei(GL_BLEND, 0);
        glEnablei(GL_BLEND, 1);
        glEnablei(GL_BLEND, 2);
        glBlendEquationSeparatei(0, GL_FUNC_ADD, GL_FUNC_ADD);
        glBlendEquationSeparatei(2, GL_FUNC_ADD, GL_FUNC_ADD);
        glBlendFuncSeparatei(0, GL_ONE, GL_SRC_ALPHA, GL_ZERO, GL_SRC_ALPHA);
        glBlendFuncSeparatei(2, GL_ONE, GL_SRC_ALPHA, GL_ZERO, GL_SRC_ALPHA);
        glBlendEquationSeparatei(1, GL_MIN, GL_MIN);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glDisable(GL_BLEND);
        glDisable(GL_SCISSOR_TEST);
        glBlendEquation(GL_FUNC_ADD);
        checkGl("volume march");
    }

    // Composite into the accumulator (union of the rectangles; untouched pixels are discarded).
    int rx0 = W, ry0 = H, rx1 = 0, ry1 = 0;
    for (const SceneVolumeEntry& e : pass_.vols) {
        rx0 = std::min(rx0, e.x0);
        ry0 = std::min(ry0, e.y0);
        rx1 = std::max(rx1, e.x1);
        ry1 = std::max(ry1, e.y1);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, accFbo);
    glViewport(0, 0, W, H);
    const GLuint progC = res_.program("scene-vol-comp", kVolFullVS, kVolCompFS);
    glUseProgram(progC);
    Uni C{progC};
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, ltTex);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, eTex);
    C.i("uLT", 0);
    C.i("uE", 1);
    if (rx1 > rx0 && ry1 > ry0) {
        glEnable(GL_SCISSOR_TEST);
        glScissor(rx0, H - ry1, rx1 - rx0, ry1 - ry0);
        glEnable(GL_BLEND);
        glBlendEquation(GL_FUNC_ADD);
        glBlendFuncSeparate(GL_ONE, GL_ONE_MINUS_SRC1_COLOR, GL_ONE, GL_ONE_MINUS_SRC1_ALPHA);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glDisable(GL_SCISSOR_TEST);
    }
    glBlendFunc(GL_ONE, GL_ZERO);
    glDisable(GL_BLEND);
    // Rebind the dummy to the 2D units this pass used (the scene programs read 2D samplers there) and unbind the
    // 3D / 1D tables.
    for (int u = 0; u < 9; ++u) {
        glActiveTexture(GL_TEXTURE0 + u);
        glBindTexture(GL_TEXTURE_3D, 0);
        glBindTexture(GL_TEXTURE_1D, 0);
        if (u != 7) glBindTexture(GL_TEXTURE_2D, dummy2D);
    }
    glActiveTexture(GL_TEXTURE7);
    glBindTexture(GL_TEXTURE_2D, opDepth);
    glActiveTexture(GL_TEXTURE0);
    glBindFramebuffer(GL_FRAMEBUFFER, accFbo);
    checkGl("volume composite");
}

void SceneVolumesGl::bindFog() const {
    if (!pass_.fog || !lt_ || !beer_) return;
    ++gFogPasses;
    glActiveTexture(GL_TEXTURE9);
    glBindTexture(GL_TEXTURE_2D, beer_);
    glActiveTexture(GL_TEXTURE10);
    glBindTexture(GL_TEXTURE_2D, lt_);
    glActiveTexture(GL_TEXTURE0);
}

} // namespace vfx::gpu
#endif

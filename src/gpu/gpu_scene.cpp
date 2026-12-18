// GPU scene renderer (complete effects). Semantics: docs/spec/19-effect-preview.md §4; the CPU reference
// is src/render/scene_render.cpp and this file mirrors it step by step. Spec of this implementation and its
// tolerances: docs/spec/18-gpu-renderer.md §5.
//
//  1. setup (CPU, same code path as the reference): camera, ground item, lights; mesh triangles, sprite quads
//     and ribbon quads (core/ribbon.h, shared with the CPU) -> world-space vertices, clipped (near / far / 8x guard band), projected to internal pixels, with
//     per-primitive texture LODs, flipbook frame, front flag and sort depth. Translucent primitives are sorted
//     by (sortPriority, view depth desc, submission index) exactly as on the CPU.
//  2. opaque pass (GPU): triangles in submission order, perspective-correct varyings (clip w), hardware depth
//     test on the linear view depth (gl_FragDepth), alpha test 0.5. MRT: colour + linear view depth.
//  3. grid (GPU): the CPU's DDA pixel list drawn as ordered 1-pixel points, depth tested in the shader.
//  4. translucent pass (GPU): sorted triangles, tested against the opaque view depth in the shader, depth
//     fade, refraction from a copy of the opaque result. Every blend mode (and the refraction offset that the
//     CPU adds to the destination first) is one dual-source blend: dst = src0 + dst * (1 - src1).
//  5. resolve + post (GPU): ss x ss box filter, exposure, bloom (bright pass, separable Gaussian with the
//     CPU's kernel), tone map on straight colour, straight-alpha output; read back once.
// Textures are sampled with texelFetch and a hand-written bilinear filter (same formula, wrap and mip chain
// as Image::sample on the CPU), so texture lookups match to float rounding.
#include "gpu/gpu_internal.h"
#include "gpu/gpu_scene_volume.h"

#if defined(VFX_GPU_HAS_GL)
#include "core/parallel.h"
#include "core/ribbon.h"
#include "core/scene.h"
#include "render/impact_post.h"
#include "render/render_internal.h"
#include "render/scene_decal.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>

namespace vfx::gpu {
namespace {

constexpr float kGuard = 8.0f;
constexpr float kDefaultPscale = 0.05f;
constexpr int kMaxLights = 32;
constexpr size_t kChunkPrims = 65536;

inline bool finite3(Vec3 p) { return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z); }
inline bool finite4(const Vec4& p) { return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z) && std::isfinite(p.w); }
using Clock = std::chrono::steady_clock;
inline double msSince(Clock::time_point t0) { return std::chrono::duration<double, std::milli>(Clock::now() - t0).count(); }

// ------------------------------------------------------------------------------------------------ setup (CPU)

struct SV {
    Vec4 c;
    Vec3 p, n;
    Vec2 uv;
    Vec4 col;
};

inline float planeDist(const Vec4& c, int k) {
    switch (k) {
        case 0: return c.z + c.w;
        case 1: return c.w - c.z;
        case 2: return kGuard * c.w - c.x;
        case 3: return kGuard * c.w + c.x;
        case 4: return kGuard * c.w - c.y;
        default: return kGuard * c.w + c.y;
    }
}
constexpr int kPlanes = 6;

inline SV lerpSV(const SV& a, const SV& b, float t) {
    return {lerp(a.c, b.c, t), lerp(a.p, b.p, t), lerp(a.n, b.n, t), lerp(a.uv, b.uv, t), lerp(a.col, b.col, t)};
}

int clipPolygon(SV* poly, int n) {
    SV tmp[16];
    for (int k = 0; k < kPlanes && n > 0; ++k) {
        int m = 0;
        for (int i = 0; i < n; ++i) {
            const SV& a = poly[i];
            const SV& b = poly[(i + 1) % n];
            const float da = planeDist(a.c, k), db = planeDist(b.c, k);
            if (da >= 0) tmp[m++] = a;
            if ((da >= 0) != (db >= 0)) tmp[m++] = lerpSV(a, b, da / (da - db));
        }
        n = std::min(m, 15);
        for (int i = 0; i < n; ++i) poly[i] = tmp[i];
    }
    return n;
}

// One screen triangle: 3 vertices of 6 vec4 (the GPU vertex layout) + ordering data.
struct GVert {
    float a0[4]; // screen x, y (internal pixels, y down), q = 1 / w, view depth
    float a1[4]; // world p, flipbook frame
    float a2[4]; // normal, front (1 / 0)
    float a3[4]; // uv, lod base, lod motion vectors
    float a4[4]; // colour
    float a5[4]; // lod erosion, lod distortion, lod flow map (docs/spec/27), 0
};
struct Prim {
    GVert v[3];
    int item;
    float depth;
};

struct Tex {
    GLuint tex = 0;
    int levels = 0, w = 0, h = 0;
    bool ok() const { return tex != 0; }
};

struct ItemC {
    const SceneItem* item = nullptr;
    const SceneMaterial* m = nullptr;
    Tex base, mv, ero, dist, sixP, sixN;
    bool sprite = false, sixWay = false, translucent = false;
    int cols = 1, rows = 1;
    bool ribbon = false;
    Tex flow;             // flow map (docs/spec/27), texture unit 8
    SceneFlowUse flowUse;
};

struct LightC {
    bool point;
    Vec3 pos, L;
    Vec3 rad;
    float radius;
};

struct AttrRef {
    const Attribute* a = nullptr;
    bool onVertex = false;
    size_t index(const Geometry& g, int vtx) const { return onVertex ? (size_t)vtx : (size_t)g.vertexPoint[vtx]; }
};
AttrRef findFloatAttr(const Geometry& g, const char* name, int minTuple = 1) {
    AttribOwner o = AttribOwner::Point;
    const Attribute* a = g.findPointOrVertex(name, &o, true);
    if (!a || a->type != AttribType::Float || a->f.empty() || a->tupleSize < minTuple) return {};
    return {a, o == AttribOwner::Vertex};
}
inline Vec3 attrColor(const Attribute* a, size_t i) { return a->tupleSize == 1 ? Vec3(a->f[i]) : a->getVec3(i); }

// ------------------------------------------------------------------------------------------------ shaders

const char* kSceneVS = R"(#version 410 core
layout(location = 0) in vec4 a0;
layout(location = 1) in vec4 a1;
layout(location = 2) in vec4 a2;
layout(location = 3) in vec4 a3;
layout(location = 4) in vec4 a4;
layout(location = 5) in vec4 a5;
uniform vec2 uFull; // internal W, H
out vec3 vP; out vec3 vN; out vec2 vUv; out vec4 vCol; out float vVd;
flat out float vFrame; flat out float vFront; flat out ivec4 vLod;
flat out int vLodF; // flow map LOD (docs/spec/27 §4.6)
void main() {
    float w = 1.0 / a0.z;
    vec2 ndc = vec2(a0.x / uFull.x * 2.0 - 1.0, 1.0 - a0.y / uFull.y * 2.0);
    gl_Position = vec4(ndc * w, 0.0, w);
    vP = a1.xyz; vN = a2.xyz; vUv = a3.xy; vCol = a4; vVd = a0.w;
    vFrame = a1.w; vFront = a2.w;
    vLod = ivec4(int(a3.z), int(a3.w), int(a5.x), int(a5.y));
    vLodF = int(a5.z);
}
)";

// Material evaluation (spec 19 §4.4), mirrors SceneRenderer::shade.
const char* kSceneFSCommon = R"(
in vec3 vP; in vec3 vN; in vec2 vUv; in vec4 vCol; in float vVd;
flat in float vFrame; flat in float vFront; flat in ivec4 vLod;
uniform sampler2D uBase, uMv, uEroTex, uDist, uSixP, uSixN, uSceneCol, uOpDepth;
// Flow map (docs/spec/27 §4.6): texture unit 8, LOD in vLodF.
flat in int vLodF;
uniform sampler2D uFlow;
uniform ivec2 uFlowOn;  // base, erosion
uniform int uFlowLevels;
uniform vec4 uFlowUv;   // scale.xy, offset.xy
uniform vec3 uFlowP;    // strength, phase, phase noise
uniform ivec4 uHas;   // base, mv, erosion, distortion
uniform ivec4 uLevels; // mip levels: base (six-way: positive), mv, erosion, distortion
uniform int uSixNLevels;
uniform int uSixWay, uSprite, uLit, uUseVC, uBlend, uCols, uRows, uFrameBlend;
uniform int uRibbon;
uniform vec4 uTint;
uniform float uEmissive, uMvScale;
uniform vec4 uUv;     // scale.xy, offset.xy
uniform vec4 uEroUv;
uniform vec4 uDistUv;
uniform vec4 uEro;    // threshold, softness, edge width, hard edge (1/0)
uniform vec3 uEdgeColor, uEmissionColor, uAmbient;
uniform float uDistStrength, uFresPow, uFresStr, uDepthFade, uRefr, uRefrScale;
uniform int uNumLights;
uniform vec4 uLP[32]; // position, point flag
uniform vec4 uLL[32]; // direction toward the light (directional)
uniform vec4 uLR[32]; // radiance, radius
uniform vec3 uCamPos, uFwd, uRight, uUp;
uniform int uOrtho;
uniform vec2 uFull;

float sat(float x) { return clamp(x, 0.0, 1.0); }
float smoothstepC(float e0, float e1, float x) {
    if (e0 == e1) return x < e0 ? 0.0 : 1.0;
    float t = sat((x - e0) / (e1 - e0));
    return t * t * (3.0 - 2.0 * t);
}
int wrapI(int v, int p) { int r = v % p; return r < 0 ? r + p : r; }
vec4 fetchT(sampler2D s, int lod, ivec2 size, int x, int y, bool rep) {
    if (rep) { x = wrapI(x, size.x); y = wrapI(y, size.y); }
    else { x = clamp(x, 0, size.x - 1); y = clamp(y, 0, size.y - 1); }
    return texelFetch(s, ivec2(x, y), lod);
}
// Image::sample(u, v, wrap, Bilinear) at mip level `lod` (clamped to the chain).
vec4 sampleT(sampler2D s, int levels, vec2 uv, int lod, bool rep) {
    lod = clamp(lod, 0, levels - 1);
    ivec2 size = textureSize(s, lod);
    float fx = uv.x * float(size.x) - 0.5, fy = uv.y * float(size.y) - 0.5;
    float x0f = floor(fx), y0f = floor(fy);
    int x0 = int(x0f), y0 = int(y0f);
    float tx = fx - x0f, ty = fy - y0f;
    vec4 a = fetchT(s, lod, size, x0, y0, rep), b = fetchT(s, lod, size, x0 + 1, y0, rep);
    vec4 c = fetchT(s, lod, size, x0, y0 + 1, rep), d = fetchT(s, lod, size, x0 + 1, y0 + 1, rep);
    return mix(mix(a, b, tx), mix(c, d, tx), ty);
}
vec4 cellT(sampler2D s, int levels, int cols, int rows, int idx, vec2 luv, int lod, bool wrapLocal) {
    int l = clamp(lod, 0, levels - 1);
    ivec2 size = textureSize(s, l);
    if (wrapLocal) luv = luv - floor(luv);
    float cw = float(size.x) / float(cols), ch = float(size.y) / float(rows);
    float mx = min(0.5, 0.5 / max(cw, 1e-6)), my = min(0.5, 0.5 / max(ch, 1e-6));
    luv.x = clamp(luv.x, mx, 1.0 - mx);
    luv.y = clamp(luv.y, my, 1.0 - my);
    int c = idx % cols, r = idx / cols;
    return sampleT(s, levels, vec2((float(c) + luv.x) / float(cols), (float(r) + luv.y) / float(rows)), lod, false);
}
vec4 flipbook(sampler2D s, int levels, bool useMv, float frame, vec2 luv, int lod, bool wrapLocal) {
    int n = uCols * uRows;
    if (n <= 1) return wrapLocal ? sampleT(s, levels, luv, lod, true) : cellT(s, levels, 1, 1, 0, luv, lod, false);
    if (isnan(frame) || isinf(frame)) frame = 0.0;
    float f0 = floor(frame);
    float t = frame - f0;
    float fm = f0 - float(n) * trunc(f0 / float(n));
    int i0 = wrapI(int(fm), n);
    if (uFrameBlend == 0 || t <= 0.0) return cellT(s, levels, uCols, uRows, i0, luv, lod, wrapLocal);
    int i1 = (i0 + 1) % n;
    if (useMv) {
        vec4 m0 = cellT(uMv, uLevels.y, uCols, uRows, i0, luv, lod, wrapLocal), m1 = cellT(uMv, uLevels.y, uCols, uRows, i1, luv, lod, wrapLocal);
        vec2 d0 = vec2((m0.x - 0.5) * 2.0 * uMvScale, (m0.y - 0.5) * 2.0 * uMvScale);
        vec2 d1 = vec2((m1.x - 0.5) * 2.0 * uMvScale, (m1.y - 0.5) * 2.0 * uMvScale);
        vec4 a = cellT(s, levels, uCols, uRows, i0, luv - d0 * t, lod, wrapLocal);
        vec4 b = cellT(s, levels, uCols, uRows, i1, luv + d1 * (1.0 - t), lod, wrapLocal);
        return mix(a, b, t);
    }
    return mix(cellT(s, levels, uCols, uRows, i0, luv, lod, wrapLocal), cellT(s, levels, uCols, uRows, i1, luv, lod, wrapLocal), t);
}
// Flow map (docs/spec/27 §4): mirrors flowAt in scene_render.cpp.
struct FlowS { vec2 F; float p0; float p1; float w; };
FlowS flowAt() {
    vec4 s = sampleT(uFlow, uFlowLevels, vUv * uFlowUv.xy + uFlowUv.zw, vLodF, true);
    FlowS f;
    f.F = vec2((s.x - 0.5) * 2.0, (s.y - 0.5) * 2.0) * uFlowP.x;
    float c = uFlowP.y + uFlowP.z * s.z;
    f.p0 = c - floor(c);
    float c1 = c + 0.5;
    f.p1 = c1 - floor(c1);
    f.w = abs(2.0 * f.p0 - 1.0);
    return f;
}
vec3 lighting(vec3 p, vec3 n) {
    vec3 sum = uAmbient;
    for (int i = 0; i < uNumLights; ++i) {
        vec3 L = uLL[i].xyz;
        float att = 1.0;
        if (uLP[i].w > 0.5) {
            vec3 d = uLP[i].xyz - p;
            float dist = length(d);
            if (dist <= 1e-6) continue;
            L = d / dist;
            float f = 1.0 - sat(dist / uLR[i].w);
            att = f * f;
        }
        sum += uLR[i].xyz * (att * max(0.0, dot(n, L)));
    }
    return sum;
}
vec3 safeNormalize(vec3 v) { float l = length(v); return l > 0.0 ? v / l : vec3(0.0); }

// G-buffer terms for the decal pass (docs/spec/24-decals.md §4.1), set by shade().
vec3 gAlbedo = vec3(0.0);
vec3 gNormal = vec3(0.0, 1.0, 0.0);
float gRecv = 0.5;

// Returns false when the fragment contributes nothing.
bool shade(out vec3 c, out float a, out vec2 nview) {
    nview = vec2(0.0);
    bool sprite = uSprite != 0;
    vec2 dist = vec2(0.0);
    vec4 dtex = vec4(0.5, 0.5, 0.0, 1.0);
    if (uHas.w != 0) {
        dtex = sampleT(uDist, uLevels.w, vUv * uDistUv.xy + uDistUv.zw, vLod.w, true);
        if (uDistStrength != 0.0) dist = vec2((dtex.x - 0.5) * 2.0, (dtex.y - 0.5) * 2.0) * uDistStrength;
    }
    vec2 uvb = vUv * uUv.xy + uUv.zw + dist;
    bool wrapLocal = !sprite;
    FlowS fl = FlowS(vec2(0.0), 0.0, 0.0, 0.0);
    if (uFlowOn.x != 0 || uFlowOn.y != 0) fl = flowAt();
    vec3 vc = vec3(1.0);
    float va = 1.0;
    if (uUseVC != 0) { vc = vCol.xyz; va = vCol.w; }
    vec3 n = safeNormalize(vN);
    if (dot(n, n) < 0.25) n = -uFwd;
    if (!sprite && vFront < 0.5) n = -n;
    if (uSixWay != 0) {
        vec4 P = flipbook(uSixP, uLevels.x, false, vFrame, uvb, vLod.x, wrapLocal);
        vec4 N = flipbook(uSixN, uSixNLevels, false, vFrame, uvb, vLod.x, wrapLocal);
        vec3 sum = uAmbient * ((P.x + N.x + P.y + N.y + P.z + N.z) / 6.0);
        for (int i = 0; i < uNumLights; ++i) {
            vec3 L = uLL[i].xyz;
            float att = 1.0;
            if (uLP[i].w > 0.5) {
                vec3 d = uLP[i].xyz - vP;
                float dd = length(d);
                if (dd <= 1e-6) continue;
                L = d / dd;
                float k = 1.0 - sat(dd / uLR[i].w);
                att = k * k;
            }
            float lx = dot(L, uRight), ly = dot(L, uUp), lz = dot(L, uFwd);
            float e = max(lx, 0.0) * P.x + max(-lx, 0.0) * N.x + max(ly, 0.0) * P.y + max(-ly, 0.0) * N.y + max(lz, 0.0) * P.z +
                      max(-lz, 0.0) * N.z;
            sum += uLR[i].xyz * (att * e);
        }
        c = sum * uTint.xyz * vc + uEmissionColor * (N.w * uEmissive);
        a = P.w * uTint.w * va;
    } else {
        vec4 base = vec4(1.0);
        if (uHas.x != 0 && uFlowOn.x != 0) {
            vec4 A = flipbook(uBase, uLevels.x, uHas.y != 0 && uMvScale != 0.0, vFrame, uvb - fl.F * fl.p0, vLod.x, wrapLocal);
            vec4 B = flipbook(uBase, uLevels.x, uHas.y != 0 && uMvScale != 0.0, vFrame, uvb - fl.F * fl.p1, vLod.x, wrapLocal);
            base = A + (B - A) * fl.w;
        } else if (uHas.x != 0) {
            base = flipbook(uBase, uLevels.x, uHas.y != 0 && uMvScale != 0.0, vFrame, uvb, vLod.x, wrapLocal);
        } else if (sprite) {
            float d = 2.0 * length(vUv - vec2(0.5));
            base.w = smoothstepC(1.0, 0.5, d);
        } else if (uRibbon != 0) {
            base.w = smoothstepC(1.0, 0.5, abs(2.0 * vUv.y - 1.0));
        }
        c = base.xyz * uTint.xyz * vc;
        a = base.w * uTint.w * va;
        gAlbedo = c;
        gRecv = uLit != 0 ? 1.0 : 0.5;
        if (uLit != 0) c = c * lighting(vP, n);
        else c = c * uEmissive;
    }
    if (uHas.z != 0 && uEro.x > 0.0) {
        float e;
        if (uFlowOn.y != 0) {
            vec2 uve = vUv * uEroUv.xy + uEroUv.zw + dist;
            float eA = sampleT(uEroTex, uLevels.z, uve - fl.F * fl.p0, vLod.z, true).x;
            float eB = sampleT(uEroTex, uLevels.z, uve - fl.F * fl.p1, vLod.z, true).x;
            e = eA + (eB - eA) * fl.w;
        } else {
            e = sampleT(uEroTex, uLevels.z, vUv * uEroUv.xy + uEroUv.zw + dist, vLod.z, true).x;
        }
        float th = uEro.x;
        float mask = uEro.y > 0.0 ? smoothstepC(th, th + uEro.y, e) : (e >= th ? 1.0 : 0.0);
        a *= mask;
        float band = uEro.w > 0.5 ? ((e - th) < uEro.z ? 1.0 : 0.0) : (1.0 - sat((e - th) / uEro.z));
        if (uEro.z > 0.0 && mask > 0.0) c += uEdgeColor * (band * mask);
    }
    if (uFresPow > 0.0 && uFresStr != 0.0) {
        vec3 V = uOrtho != 0 ? -uFwd : safeNormalize(uCamPos - vP);
        float fr = pow(sat(1.0 - abs(dot(n, V))), uFresPow);
        float s = clamp(uFresStr, -1.0, 1.0);
        a *= s >= 0.0 ? mix(1.0, fr, s) : mix(1.0, 1.0 - fr, -s);
    }
    if (uRefr > 0.0) {
        if (sprite) nview = uHas.w != 0 ? vec2((dtex.x - 0.5) * 2.0, (dtex.y - 0.5) * 2.0) : vec2(2.0 * vUv.x - 1.0, 1.0 - 2.0 * vUv.y);
        else if (uRibbon != 0 && uHas.w != 0) nview = vec2((dtex.x - 0.5) * 2.0, (dtex.y - 0.5) * 2.0);
        else nview = vec2(dot(n, uRight), dot(n, uUp));
    }
    if (!(a > 0.0) && uBlend != 3) return false;
    if (any(isnan(c)) || any(isinf(c)) || isnan(a) || isinf(a)) return false;
    a = min(a, 1.0);
    gNormal = n;
    return true;
}
)";

const char* kOpaqueFSMain = R"(
uniform float uDepthK;
layout(location = 0) out vec4 oCol;
layout(location = 1) out vec4 oVd;
void main() {
    gl_FragDepth = clamp(vVd * uDepthK, 0.0, 1.0); // written on every path (see gpu_geometry.cpp)
    vec3 c; float a; vec2 nv;
    if (!shade(c, a, nv)) discard;
    if (a < 0.5) discard; // alpha test (UE Masked)
    oCol = vec4(c, 1.0);
    oVd = vec4(vVd);
}
)";

// Opaque pass with the decal G-buffer (docs/spec/24-decals.md §4.1).
const char* kOpaqueGbFSMain = R"(
uniform float uDepthK;
layout(location = 0) out vec4 oCol;
layout(location = 1) out vec4 oVd;
layout(location = 2) out vec4 oAlb;
layout(location = 3) out vec4 oNrm;
layout(location = 4) out vec4 oPos;
void main() {
    gl_FragDepth = clamp(vVd * uDepthK, 0.0, 1.0);
    vec3 c; float a; vec2 nv;
    if (!shade(c, a, nv)) discard;
    if (a < 0.5) discard;
    oCol = vec4(c, 1.0);
    oVd = vec4(vVd);
    oAlb = vec4(gAlbedo, gRecv);
    oNrm = vec4(gNormal, 0.0);
    oPos = vec4(vP, 1.0);
}
)";

// Shared by the decal shaders: the CPU's Image::sample on a mip level and the scene lighting.
const char* kDecalHelpers = R"(#version 410 core
float sat(float x) { return clamp(x, 0.0, 1.0); }
float smoothstepC(float e0, float e1, float x) {
    if (e0 == e1) return x < e0 ? 0.0 : 1.0;
    float t = sat((x - e0) / (e1 - e0));
    return t * t * (3.0 - 2.0 * t);
}
int wrapI(int v, int p) { int r = v % p; return r < 0 ? r + p : r; }
vec4 fetchT(sampler2D s, int lod, ivec2 size, int x, int y, bool rep) {
    if (rep) { x = wrapI(x, size.x); y = wrapI(y, size.y); }
    else { x = clamp(x, 0, size.x - 1); y = clamp(y, 0, size.y - 1); }
    return texelFetch(s, ivec2(x, y), lod);
}
vec4 sampleT(sampler2D s, int levels, vec2 uv, int lod, bool rep) {
    lod = clamp(lod, 0, levels - 1);
    ivec2 size = textureSize(s, lod);
    float fx = uv.x * float(size.x) - 0.5, fy = uv.y * float(size.y) - 0.5;
    float x0f = floor(fx), y0f = floor(fy);
    int x0 = int(x0f), y0 = int(y0f);
    float tx = fx - x0f, ty = fy - y0f;
    vec4 a = fetchT(s, lod, size, x0, y0, rep), b = fetchT(s, lod, size, x0 + 1, y0, rep);
    vec4 c = fetchT(s, lod, size, x0, y0 + 1, rep), d = fetchT(s, lod, size, x0 + 1, y0 + 1, rep);
    return mix(mix(a, b, tx), mix(c, d, tx), ty);
}
uniform vec3 uAmbient;
uniform int uNumLights;
uniform vec4 uLP[32];
uniform vec4 uLL[32];
uniform vec4 uLR[32];
vec3 lighting(vec3 p, vec3 n) {
    vec3 sum = uAmbient;
    for (int i = 0; i < uNumLights; ++i) {
        vec3 L = uLL[i].xyz;
        float att = 1.0;
        if (uLP[i].w > 0.5) {
            vec3 d = uLP[i].xyz - p;
            float dist = length(d);
            if (dist <= 1e-6) continue;
            L = d / dist;
            float f = 1.0 - sat(dist / uLR[i].w);
            att = f * f;
        }
        sum += uLR[i].xyz * (att * max(0.0, dot(n, L)));
    }
    return sum;
}
)";

// One decal over the DBuffer (docs/spec/24-decals.md §4.3 steps 1-8); blending does the lerps.
const char* kDecalFS = R"(
uniform sampler2D uGAlb, uGPos, uDBase, uDNrm, uDEmis, uDEro;
uniform ivec4 uDHas;   // base, normal, emissive, erosion
uniform ivec4 uDLev;   // mip levels
uniform ivec4 uDLod;   // mip level used
uniform mat4 uW2B;
uniform vec3 uU, uV, uD;
uniform vec4 uTint;
uniform vec3 uGlow;    // emissionColor * emissive
uniform vec4 uEro;     // threshold, softness, edge width, hard edge (1/0)
uniform vec4 uEroUv;   // scale.xy, offset.xy
uniform vec3 uEdgeColor;
uniform int uAffect;
uniform float uNStr;
layout(location = 0) out vec4 oA;
layout(location = 1) out vec4 oN;
layout(location = 2) out vec4 oE;
void main() {
    ivec2 pc = ivec2(gl_FragCoord.xy);
    if (!(texelFetch(uGAlb, pc, 0).w > 0.0)) discard;
    vec3 p = texelFetch(uGPos, pc, 0).xyz;
    vec3 q = (uW2B * vec4(p, 1.0)).xyz;
    if (!(abs(q.x) <= 0.5 && abs(q.y) <= 0.5 && abs(q.z) <= 0.5)) discard;
    vec2 uv = vec2(q.x + 0.5, q.z + 0.5);
    float fz = sat(4.0 - 4.0 * abs(2.0 * (0.5 - q.y) - 1.0));
    vec4 s = vec4(1.0);
    if (uDHas.x != 0) s = sampleT(uDBase, uDLev.x, uv, uDLod.x, false);
    else s.w = smoothstepC(1.0, 0.5, 2.0 * length(uv - vec2(0.5)));
    float mk = 1.0, band = 0.0;
    if (uDHas.w != 0 && uEro.x > 0.0) {
        float e = sampleT(uDEro, uDLev.w, uv * uEroUv.xy + uEroUv.zw, uDLod.w, true).x;
        float th = uEro.x;
        mk = uEro.y > 0.0 ? smoothstepC(th, th + uEro.y, e) : (e >= th ? 1.0 : 0.0);
        float eb = uEro.w > 0.5 ? ((e - th) < uEro.z ? 1.0 : 0.0) : (1.0 - sat((e - th) / uEro.z));
        band = uEro.z > 0.0 ? eb * mk : 0.0;
    }
    float a = sat(s.w * uTint.w * fz * mk);
    if (!(a > 0.0)) discard;
    oA = uAffect != 0 ? vec4(s.xyz * uTint.xyz * a, a) : vec4(0.0);
    oN = vec4(0.0);
    if (uDHas.y != 0) {
        vec3 t = sampleT(uDNrm, uDLev.y, uv, uDLod.y, false).xyz * 2.0 - 1.0;
        t.xy *= uNStr;
        vec3 nd = normalize(t.x * uU + t.y * uV - t.z * uD);
        oN = vec4(nd * a, a);
    }
    vec3 em = uGlow;
    if (uDHas.z != 0) em *= sampleT(uDEmis, uDLev.z, uv, uDLod.z, false).xyz;
    oE = vec4((em + uEdgeColor * band) * a, 1.0);
}
)";

// Relight with the decal result: acc.rgb += A' L(p, n') - A L(p, n) + E (lit) or E (other opaque).
const char* kDecalRelightFS = R"(
uniform sampler2D uGAlb, uGNrm, uGPos, uDA, uDN, uDE;
out vec4 oCol;
void main() {
    ivec2 pc = ivec2(gl_FragCoord.xy);
    vec4 g = texelFetch(uGAlb, pc, 0);
    if (!(g.w > 0.0)) discard;
    vec4 de = texelFetch(uDE, pc, 0);
    if (!(de.w > 0.0)) discard;
    vec3 delta = de.xyz;
    if (g.w > 0.75) {
        vec3 A = g.xyz, n = texelFetch(uGNrm, pc, 0).xyz, p = texelFetch(uGPos, pc, 0).xyz;
        vec4 da = texelFetch(uDA, pc, 0), dn = texelFetch(uDN, pc, 0);
        vec3 A2 = A * da.w + da.xyz;
        vec3 n2 = n;
        if (dn.w < 1.0) {
            n2 = n * dn.w + dn.xyz;
            float l2 = length(n2);
            n2 = (l2 > 0.0 && !isinf(l2)) ? n2 / l2 : n;
        }
        delta = A2 * lighting(p, n2) - A * lighting(p, n) + de.xyz;
    }
    if (any(isnan(delta)) || any(isinf(delta))) discard;
    oCol = vec4(delta, 0.0);
}
)";

const char* kTransFSMain = R"(
layout(location = 0, index = 0) out vec4 oCol;
layout(location = 0, index = 1) out vec4 oK;
#ifdef VFX_VOLUME_FOG
uniform sampler2D uVolBeer, uVolLT; // units 9, 10: fx.volume Beer map and composite (docs/spec/26 §4.5)
float volOneMinusExp(float y) { return y < 1e-3 ? y * (1.0 - y * (0.5 - y * (1.0 / 6.0))) : 1.0 - exp(-y); }
#endif
vec4 sceneAt(int x, int y) { // CPU pixel (y down) of the opaque copy
    return texelFetch(uSceneCol, ivec2(x, int(uFull.y) - 1 - y), 0);
}
void main() {
    ivec2 pc = ivec2(gl_FragCoord.xy);
    float d = vVd;
    float sd = texelFetch(uOpDepth, pc, 0).r;
    if (!(d < sd)) discard;
    vec3 c; float a; vec2 nv;
    if (!shade(c, a, nv)) discard;
    if (uDepthFade > 0.0 && sd < 1e29) a *= sat((sd - d) / uDepthFade);
#ifdef VFX_VOLUME_FOG
    { // fog by the fx.volume layers in front of the fragment (docs/spec/26 §4.5, applyVolumeFog on the CPU)
        vec2 vb = texelFetch(uVolBeer, pc, 0).xy;
        float bA = vb.x, bB = -vb.y;
        if (d > bA) {
            vec4 lt = texelFetch(uVolLT, pc, 0);
            float Tc = lt.a;
            float Td = Tc, w = 1.0;
            if (d < bB) {
                float f = (d - bA) / (bB - bA);
                float tau = -log(max(Tc, 1e-7));
                Td = exp(-tau * f);
                w = tau > 1e-9 ? sat(volOneMinusExp(tau * f) / volOneMinusExp(tau)) : f;
            }
            if (uBlend == 2) c *= Td;
            else if (uBlend == 3) c = c * Td + lt.rgb * (sat(a) * w);
            else c = c * Td + lt.rgb * w;
        }
    }
#endif
    vec4 delta = vec4(0.0);
    if (uRefr > 0.0 && a > 0.0) {
        int W = int(uFull.x), H = int(uFull.y);
        int x = pc.x, y = H - 1 - pc.y;
        float ox = uRefr * a * nv.x * uRefrScale, oy = -uRefr * a * nv.y * uRefrScale;
        float sx = clamp(float(x) + ox, 0.0, float(W - 1)), sy = clamp(float(y) + oy, 0.0, float(H - 1));
        int ix = int(floor(sx)), iy = int(floor(sy));
        int jx = min(ix + 1, W - 1), jy = min(iy + 1, H - 1);
        float fx = sx - float(ix), fy = sy - float(iy);
        vec4 sh = mix(mix(sceneAt(ix, iy), sceneAt(jx, iy), fx), mix(sceneAt(ix, jy), sceneAt(jx, jy), fx), fy);
        delta = sh - sceneAt(x, y);
    }
    // dst' = src0 + dst * (1 - k), with the CPU's dst += delta folded in.
    if (uBlend == 2) { // additive
        oCol = vec4(c * a + delta.xyz, a + delta.w * (1.0 - a));
        oK = vec4(0.0, 0.0, 0.0, a);
    } else if (uBlend == 3) { // premultiplied
        a = sat(a);
        oCol = vec4(c + delta.xyz * (1.0 - a), a + delta.w * (1.0 - a));
        oK = vec4(a);
    } else { // alpha
        oCol = vec4(c * a + delta.xyz * (1.0 - a), a + delta.w * (1.0 - a));
        oK = vec4(a);
    }
}
)";

const char* kGridVS = R"(#version 410 core
layout(location = 0) in vec4 aP;   // x, y (internal pixels, y down), view depth, 0
layout(location = 1) in vec4 aCol;
uniform vec2 uFull;
out float vD; out vec4 vC;
void main() {
    gl_Position = vec4((aP.x + 0.5) / uFull.x * 2.0 - 1.0, 1.0 - (aP.y + 0.5) / uFull.y * 2.0, 0.0, 1.0);
    gl_PointSize = 1.0;
    vD = aP.z; vC = aCol;
}
)";
const char* kGridFS = R"(#version 410 core
in float vD; in vec4 vC;
uniform sampler2D uOpDepth;
out vec4 oCol;
void main() {
    float sd = texelFetch(uOpDepth, ivec2(gl_FragCoord.xy), 0).r;
    if (!(vD < sd * 1.002 + 0.002)) discard; // the grid lies on the ground plane
    oCol = vC;
}
)";

const char* kPostVS = R"(#version 410 core
void main() {
    vec2 p = vec2((gl_VertexID & 1) != 0 ? 3.0 : -1.0, (gl_VertexID & 2) != 0 ? 3.0 : -1.0);
    gl_Position = vec4(p, 0.0, 1.0);
}
)";
// Resolve (ss x ss box of premultiplied colour) + exposure gain on RGB.
const char* kResolveFS = R"(#version 410 core
uniform sampler2D uSrc;
uniform int uSs;
uniform float uGain;
out vec4 oCol;
void main() {
    ivec2 p = ivec2(gl_FragCoord.xy) * uSs;
    vec4 s = vec4(0.0);
    for (int y = 0; y < uSs; ++y)
        for (int x = 0; x < uSs; ++x) s += texelFetch(uSrc, p + ivec2(x, y), 0);
    s *= 1.0 / float(uSs * uSs);
    oCol = vec4(s.xyz * uGain, s.w);
}
)";
const char* kBrightFS = R"(#version 410 core
uniform sampler2D uSrc;
uniform float uT;
out vec4 oCol;
void main() {
    vec4 p = texelFetch(uSrc, ivec2(gl_FragCoord.xy), 0);
    float L = 0.2126 * p.x + 0.7152 * p.y + 0.0722 * p.z;
    oCol = vec4((L > uT && L > 0.0) ? p.xyz * ((L - uT) / L) : vec3(0.0), 0.0);
}
)";
// Separable Gaussian (weights in a 1D table, taps outside the image count as 0). uDir = (1,0) or (0,1).
// With uCombine the blurred light is scaled by uIntensity and added to uBase (alpha gains coverage).
const char* kBlurFS = R"(#version 410 core
uniform sampler2D uSrc;
uniform sampler2D uBase;
uniform sampler1D uKer;
uniform int uR;
uniform ivec2 uDir;
uniform int uCombine;
uniform float uIntensity;
out vec4 oCol;
void main() {
    ivec2 p = ivec2(gl_FragCoord.xy);
    ivec2 size = textureSize(uSrc, 0);
    int pos = uDir.x != 0 ? p.x : p.y, n = uDir.x != 0 ? size.x : size.y;
    int a = max(-uR, -pos), b = min(uR, n - 1 - pos);
    vec3 s = vec3(0.0);
    for (int i = a; i <= b; ++i) s += texelFetch(uSrc, p + uDir * i, 0).xyz * texelFetch(uKer, i + uR, 0).x;
    if (uCombine == 0) { oCol = vec4(s, 0.0); return; }
    vec3 add = s * uIntensity;
    vec4 q = texelFetch(uBase, p, 0);
    float cov = clamp(0.2126 * add.x + 0.7152 * add.y + 0.0722 * add.z, 0.0, 1.0);
    oCol = vec4(q.xyz + add, q.w + (1.0 - q.w) * cov);
}
)";
// Straight alpha + tone map (0 none, 1 ACES, 2 Reinhard).
const char* kFinalFS = R"(#version 410 core
uniform sampler2D uSrc;
uniform int uTm;
uniform vec3 uBg;
out vec4 oCol;
float aces(float v) { v = max(v, 0.0); return clamp((v * (2.51 * v + 0.03)) / (v * (2.43 * v + 0.59) + 0.14), 0.0, 1.0); }
float reinhard(float v) { v = max(v, 0.0); return v / (1.0 + v); }
void main() {
    vec4 p = texelFetch(uSrc, ivec2(gl_FragCoord.xy), 0);
    vec4 o;
    if (p.w > 1e-6) {
        float a = min(p.w, 1.0);
        vec3 sc = p.xyz / p.w;
        if (uTm == 1) sc = vec3(aces(sc.x), aces(sc.y), aces(sc.z));
        else if (uTm == 2) sc = vec3(reinhard(sc.x), reinhard(sc.y), reinhard(sc.z));
        o = vec4(sc, a);
    } else {
        o = vec4(uBg, 0.0);
    }
    if (any(isnan(o)) || any(isinf(o))) o = vec4(0.0);
    oCol = o;
}
)";

// ------------------------------------------------------------------------------------------------ renderer

struct Uniforms {
    GLuint p;
    GLint loc(const char* n) const { return glGetUniformLocation(p, n); }
    void i(const char* n, int v) const { glUniform1i(loc(n), v); }
    void f(const char* n, float v) const { glUniform1f(loc(n), v); }
    void v2(const char* n, Vec2 v) const { glUniform2f(loc(n), v.x, v.y); }
    void v3(const char* n, Vec3 v) const { glUniform3f(loc(n), v.x, v.y, v.z); }
    void v4(const char* n, Vec4 v) const { glUniform4f(loc(n), v.x, v.y, v.z, v.w); }
};

class SceneGl {
public:
    SceneGl(Resources& res, const Scene& s, const SceneRenderOptions& o) : res_(res), s_(s), o_(o) {}
    std::shared_ptr<Image> run();

private:
    void setupView();
    void setupItems();
    void setupMesh(int idx, std::vector<Prim>& out);
    void setupSprites(int idx, std::vector<Prim>& out);
    void setupRibbons(int idx, std::vector<Prim>& out);
    void emitPoly(const ItemC& ic, int idx, SV* poly, int n, float depth, float frame, bool cull, std::vector<Prim>& out) const;
    void gridPoints(std::vector<float>& pts) const;
    void setCommonUniforms(const Uniforms& U) const;
    void setItemUniforms(const Uniforms& U, const ItemC& ic) const;
    void drawPrims(const std::vector<int32_t>& order, GLuint prog);
    void drawDecals(const RenderTarget& acc, GLuint gAlb, GLuint gNrm, GLuint gPos);

    Resources& res_;
    const Scene& s_;
    const SceneRenderOptions& o_;
    int w_ = 1, h_ = 1, ss_ = 1, W_ = 1, H_ = 1;
    bool ortho_ = false;
    Mat4 vp_;
    CameraBasis cam_;
    Camera camera_;
    std::vector<SceneItem> extra_;
    std::vector<ItemC> items_;
    std::vector<LightC> lights_;
    std::vector<Prim> prims_;
    size_t spriteCount_ = 0;
    GLuint dummy_ = 0; // bound to unused sampler units (the driver complains about texture 0 on active samplers)
    std::vector<DecalSetup> decals_; // docs/spec/24-decals.md §4.2
};

void SceneGl::setupView() {
    w_ = clampRes(o_.width);
    h_ = clampRes(o_.height);
    ss_ = clampT(o_.supersample, 1, 2);
    while (ss_ > 1 && (w_ * ss_ > 8192 || h_ * ss_ > 8192)) --ss_;
    W_ = w_ * ss_;
    H_ = h_ * ss_;
    GLint maxTex = 0;
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &maxTex);
    if (W_ > kMaxSceneTarget || H_ > kMaxSceneTarget || W_ > maxTex || H_ > maxTex)
        throw std::invalid_argument("scene images above " + std::to_string(kMaxSceneTarget) + " internal pixels per axis (" + std::to_string(W_) +
                                    "x" + std::to_string(H_) + ")");
    const float aspect = (float)w_ / (float)h_;
    Camera cam = o_.camera;
    if (o_.autoFrame) {
        if (o_.useSceneCamera && s_.camera.valid) {
            cam.target = s_.camera.target;
            cam.yaw = s_.camera.yaw;
            cam.pitch = clampT(s_.camera.pitch, -89.0f, 89.0f);
            cam.distance = std::max(s_.camera.distance, 1e-3f);
            cam.fovY = clampT(s_.camera.fovY, 1.0f, 170.0f);
            cam.orthoHeight = cam.distance;
        } else {
            cam = Camera::framing(sceneRenderBounds(s_), o_.camera, aspect);
        }
    }
    cam.farZ = std::max(cam.farZ, cam.distance + s_.environment.groundSize * 2.0f);
    applyImpactCamera(cam, s_, o_); // fx.impact: shake and fov punch (docs/spec/29-impact.md §4.1)
    camera_ = cam;
    ortho_ = cam.ortho;
    vp_ = cam.projection(aspect) * cam.view();
    cam_ = cameraBasis(cam);
}

void SceneGl::setupItems() {
    if (s_.environment.ground) {
        const BBox b = sceneRenderBounds(s_);
        Vec3 c = b.valid() ? b.center() : Vec3(0);
        if (!finite3(c)) c = Vec3(0);
        const float half = std::max(0.01f, s_.environment.groundSize) * 0.5f, y = s_.environment.groundHeight;
        auto g = std::make_shared<Geometry>();
        constexpr int N = 16;
        Attribute& Nn = g->points.addFloat("N", 3);
        for (int j = 0; j <= N; ++j)
            for (int i = 0; i <= N; ++i) {
                const int p = g->addPoint(Vec3(c.x - half + 2 * half * i / N, y, c.z - half + 2 * half * j / N));
                Nn.setVec3((size_t)p, Vec3(0, 1, 0));
            }
        for (int j = 0; j < N; ++j)
            for (int i = 0; i < N; ++i) {
                const int a = j * (N + 1) + i;
                g->addQuad(a, a + N + 1, a + N + 2, a + 1);
            }
        SceneItem gi;
        gi.name = "ground";
        gi.kind = SceneItemKind::Mesh;
        gi.geometry = g;
        gi.material.blend = SceneBlend::Opaque;
        gi.material.lit = true;
        gi.material.tint = Vec4(s_.environment.groundColor, 1.0f);
        extra_.push_back(std::move(gi));
    }
    auto tex = [&](const ImagePtr& img) {
        Tex t;
        if (!img || img->empty()) return t;
        t.tex = res_.imageMipTexture(img, t.levels);
        t.w = img->width;
        t.h = img->height;
        return t;
    };
    auto add = [&](const SceneItem& it) {
        ItemC c;
        c.item = &it;
        c.m = &it.material;
        c.sprite = it.kind == SceneItemKind::Sprites;
        c.ribbon = it.kind == SceneItemKind::Ribbons;
        c.base = tex(it.material.texture);
        c.mv = tex(it.material.motionVectors);
        c.ero = tex(it.material.erosionTexture);
        c.dist = tex(it.material.distortionTexture);
        c.flowUse = sceneFlowUse(it.material);
        if (c.flowUse.any()) c.flow = tex(it.material.flowTexture);
        c.sixP = tex(it.material.sixWayPositive);
        c.sixN = tex(it.material.sixWayNegative);
        c.sixWay = c.sixP.ok() && c.sixN.ok();
        c.cols = clampT(it.material.subUVColumns, 1, 256);
        c.rows = clampT(it.material.subUVRows, 1, 256);
        c.translucent = it.material.blend != SceneBlend::Opaque;
        items_.push_back(std::move(c));
    };
    for (const SceneItem& it : extra_) add(it);
    for (const SceneItem& it : s_.items) add(it);
    for (const SceneLight& l : s_.lights) {
        LightC c;
        c.point = l.type == SceneLight::Type::Point;
        c.pos = l.position;
        c.L = normalize(-l.direction);
        if (length(c.L) < 0.5f) c.L = Vec3(0, 1, 0);
        c.rad = l.color * (std::isfinite(l.intensity) ? std::max(0.0f, l.intensity) : 0.0f);
        c.radius = std::max(l.radius, 1e-4f);
        if (!finite3(c.rad) || !finite3(c.pos)) continue;
        lights_.push_back(c);
    }
    if ((int)lights_.size() > kMaxLights) throw std::invalid_argument("more than " + std::to_string(kMaxLights) + " scene lights");
}

void SceneGl::emitPoly(const ItemC& ic, int idx, SV* poly, int n, float depth, float frame, bool cull, std::vector<Prim>& out) const {
    bool inside = true;
    for (int k = 0; k < kPlanes && inside; ++k)
        for (int i = 0; i < n; ++i)
            if (planeDist(poly[i].c, k) < 0) { inside = false; break; }
    if (!inside) {
        for (int k = 0; k < kPlanes; ++k) {
            bool all = true;
            for (int i = 0; i < n && all; ++i) all = planeDist(poly[i].c, k) < 0;
            if (all) return;
        }
        n = clipPolygon(poly, n);
        if (n < 3) return;
    }
    float sx[16], sy[16], q[16], vd[16];
    for (int i = 0; i < n; ++i) {
        q[i] = 1.0f / poly[i].c.w;
        sx[i] = (poly[i].c.x * q[i] * 0.5f + 0.5f) * (float)W_;
        sy[i] = (0.5f - poly[i].c.y * q[i] * 0.5f) * (float)H_;
        vd[i] = dot(poly[i].p - cam_.pos, cam_.fwd);
    }
    const SceneMaterial& m = *ic.m;
    for (int i = 1; i + 1 < n; ++i) {
        const int id[3] = {0, i, i + 1};
        float x[3], y[3];
        Vec2 uv[3];
        for (int k = 0; k < 3; ++k) {
            x[k] = sx[id[k]];
            y[k] = sy[id[k]];
            uv[k] = poly[id[k]].uv;
        }
        // Same acceptance test as the CPU's setupEdges (area, finite, inside the image).
        const double area = ((double)x[1] - x[0]) * ((double)y[2] - y[0]) - ((double)x[2] - x[0]) * ((double)y[1] - y[0]);
        if (!(std::abs(area) > 1e-10) || !std::isfinite(area)) continue;
        const bool front = area < 0;
        const double minx = std::min((double)x[0], std::min((double)x[1], (double)x[2])), maxx = std::max((double)x[0], std::max((double)x[1], (double)x[2]));
        const double miny = std::min((double)y[0], std::min((double)y[1], (double)y[2])), maxy = std::max((double)y[0], std::max((double)y[1], (double)y[2]));
        const int bx0 = (int)std::max(0.0, std::ceil(minx - 0.5)), by0 = (int)std::max(0.0, std::ceil(miny - 0.5));
        const int bx1 = (int)std::min((double)W_ - 1, std::floor(maxx - 0.5)), by1 = (int)std::min((double)H_ - 1, std::floor(maxy - 0.5));
        if (!(bx0 <= bx1 && by0 <= by1)) continue;
        if (cull && !front) continue;
        const float pxArea = 0.5f * (float)std::abs((x[1] - x[0]) * (y[2] - y[0]) - (x[2] - x[0]) * (y[1] - y[0]));
        const Vec2 du = uv[1] - uv[0], dv = uv[2] - uv[0];
        const float uvArea = 0.5f * std::abs(du.x * dv.y - du.y * dv.x);
        auto lodFor = [&](const Tex& t, float cellsX, float cellsY, Vec2 scale) -> int {
            if (!t.ok() || !(pxArea > 0)) return 0;
            const float texels = uvArea * std::abs(scale.x * scale.y) * ((float)t.w / cellsX) * ((float)t.h / cellsY);
            const float r = texels / pxArea;
            if (!(r > 1.0f) || !std::isfinite(r)) return 0;
            return clampT((int)std::floor(0.5f * std::log2(r)), 0, 13);
        };
        const Tex& baseT = ic.sixWay ? ic.sixP : ic.base;
        const int l0 = lodFor(baseT, (float)ic.cols, (float)ic.rows, m.uvScale);
        const int l1 = lodFor(ic.mv, (float)ic.cols, (float)ic.rows, m.uvScale);
        const int l2 = lodFor(ic.ero, 1, 1, m.erosionUvScale);
        const int l3 = lodFor(ic.dist, 1, 1, m.distortionUvScale);
        const int lF = ic.flowUse.any() ? lodFor(ic.flow, 1, 1, m.flowUvScale) : 0;
        Prim pr;
        pr.item = idx;
        pr.depth = depth;
        for (int k = 0; k < 3; ++k) {
            const SV& v = poly[id[k]];
            GVert& g = pr.v[k];
            g.a0[0] = x[k]; g.a0[1] = y[k]; g.a0[2] = q[id[k]]; g.a0[3] = vd[id[k]];
            g.a1[0] = v.p.x; g.a1[1] = v.p.y; g.a1[2] = v.p.z; g.a1[3] = frame;
            g.a2[0] = v.n.x; g.a2[1] = v.n.y; g.a2[2] = v.n.z; g.a2[3] = front ? 1.0f : 0.0f;
            g.a3[0] = v.uv.x; g.a3[1] = v.uv.y; g.a3[2] = (float)l0; g.a3[3] = (float)l1;
            g.a4[0] = v.col.x; g.a4[1] = v.col.y; g.a4[2] = v.col.z; g.a4[3] = v.col.w;
            g.a5[0] = (float)l2; g.a5[1] = (float)l3; g.a5[2] = (float)lF; g.a5[3] = 0;
        }
        out.push_back(pr);
    }
}

void SceneGl::setupMesh(int idx, std::vector<Prim>& out) {
    const ItemC& ic = items_[(size_t)idx];
    const SceneItem& it = *ic.item;
    const Geometry& g = *it.geometry;
    const size_t np = g.pointCount();
    std::vector<Vec3> P(np);
    std::vector<uint8_t> ok(np);
    for (size_t i = 0; i < np; ++i) {
        P[i] = it.transform.transformPoint(g.P(i));
        ok[i] = finite3(P[i]) ? 1 : 0;
    }
    std::vector<int32_t> triV;
    g.triangleVertices(triV);
    const AttrRef Cd = findFloatAttr(g, "Cd"), Alpha = findFloatAttr(g, "Alpha"), uv = findFloatAttr(g, "uv", 2), N = findFloatAttr(g, "N", 3);
    const Mat4 nm = it.transform.normalMatrix();
    std::vector<Vec3> pointN;
    if (!N.a) {
        pointN.assign(np, Vec3(0));
        for (size_t t = 0; t + 2 < triV.size(); t += 3) {
            const int a = g.vertexPoint[triV[t]], b = g.vertexPoint[triV[t + 1]], c = g.vertexPoint[triV[t + 2]];
            if (!ok[a] || !ok[b] || !ok[c]) continue;
            const Vec3 fn = cross(P[b] - P[a], P[c] - P[a]);
            pointN[a] += fn;
            pointN[b] += fn;
            pointN[c] += fn;
        }
        for (Vec3& v : pointN) v = normalize(v);
    }
    const bool useVC = it.material.useVertexColor;
    const bool cull = !it.material.doubleSided;
    const size_t nt = triV.size() / 3;
    constexpr size_t kBlock = 2048;
    const size_t nb = (nt + kBlock - 1) / kBlock;
    std::vector<std::vector<Prim>> blocks(nb);
    parallelFor(0, (int64_t)nb, 1, [&](int64_t b0, int64_t b1) {
        for (int64_t blk = b0; blk < b1; ++blk) {
            std::vector<Prim>& bo = blocks[(size_t)blk];
            for (size_t t = (size_t)blk * kBlock; t < std::min(nt, (size_t)(blk + 1) * kBlock); ++t) {
                SV poly[16];
                int pts[3];
                bool good = true;
                for (int k = 0; k < 3; ++k) {
                    pts[k] = g.vertexPoint[triV[t * 3 + k]];
                    good = good && ok[pts[k]];
                }
                if (!good) continue;
                const Vec3 fn = normalize(cross(P[pts[1]] - P[pts[0]], P[pts[2]] - P[pts[0]]));
                float depth = 0;
                for (int k = 0; k < 3; ++k) {
                    const int vtx = triV[t * 3 + k];
                    SV& v = poly[k];
                    v.p = P[pts[k]];
                    v.c = vp_.transform(Vec4(v.p, 1.0f));
                    if (N.a) v.n = normalize(nm.transformDir(N.a->getVec3(N.index(g, vtx))));
                    else {
                        v.n = pointN[pts[k]];
                        if (dot(v.n, fn) < 0.5f) v.n = fn;
                    }
                    if (length2(v.n) < 0.25f) v.n = fn;
                    v.uv = uv.a ? uv.a->getVec2(uv.index(g, vtx)) : Vec2(0, 0);
                    v.col = Vec4(1, 1, 1, 1);
                    if (useVC) {
                        if (Cd.a) v.col = Vec4(attrColor(Cd.a, Cd.index(g, vtx)), 1.0f);
                        if (Alpha.a) v.col.w = Alpha.a->getFloat(Alpha.index(g, vtx));
                    }
                    depth += dot(v.p - cam_.pos, cam_.fwd) / 3.0f;
                }
                if (!finite4(poly[0].c) || !finite4(poly[1].c) || !finite4(poly[2].c)) continue;
                emitPoly(ic, idx, poly, 3, depth, it.material.frame, cull, bo);
            }
        }
    });
    for (auto& b : blocks) out.insert(out.end(), b.begin(), b.end());
}

void SceneGl::setupSprites(int idx, std::vector<Prim>& out) {
    const ItemC& ic = items_[(size_t)idx];
    const SceneItem& it = *ic.item;
    const Geometry& g = *it.geometry;
    const size_t np = g.pointCount();
    auto pointAttr = [&](const char* name, int minTuple) -> const Attribute* {
        const Attribute* a = g.points.find(name);
        return a && a->type == AttribType::Float && !a->f.empty() && a->tupleSize >= minTuple ? a : nullptr;
    };
    const Attribute *Cd = pointAttr("Cd", 1), *Alpha = pointAttr("Alpha", 1), *pscale = pointAttr("pscale", 1), *vel = pointAttr("v", 3),
                    *rot = pointAttr("spriterot", 1), *frameA = pointAttr("frame", 1);
    const Mat4& M = it.transform;
    const Vec3 ax = M.transformDir(Vec3(1, 0, 0)), ay = M.transformDir(Vec3(0, 1, 0)), az = M.transformDir(Vec3(0, 0, 1));
    const float det = std::abs(dot(ax, cross(ay, az)));
    const float uscale = std::isfinite(det) ? std::cbrt(det) : 1.0f;
    const float sizeMul = it.sizeScale * uscale;
    const float aspect = std::isfinite(it.aspect) && it.aspect > 0 ? it.aspect : 1.0f;
    const bool useVC = it.material.useVertexColor;
    const float tintA = it.material.tint.w;
    constexpr size_t kBlock = 1024;
    const size_t nb = (np + kBlock - 1) / kBlock;
    std::vector<std::vector<Prim>> blocks(nb);
    std::vector<size_t> counts(nb, 0);
    parallelFor(0, (int64_t)nb, 1, [&](int64_t b0, int64_t b1) {
        for (int64_t blk = b0; blk < b1; ++blk) {
            std::vector<Prim>& bo = blocks[(size_t)blk];
            for (size_t i = (size_t)blk * kBlock; i < std::min(np, (size_t)(blk + 1) * kBlock); ++i) {
                const Vec3 c = M.transformPoint(g.P(i));
                if (!finite3(c)) continue;
                const float r = (pscale ? pscale->getFloat(i) : kDefaultPscale) * sizeMul;
                if (!(r > 0) || !std::isfinite(r)) continue;
                Vec4 col(1, 1, 1, 1);
                if (useVC) {
                    if (Cd) col = Vec4(attrColor(Cd, i), 1.0f);
                    if (Alpha) col.w = Alpha->getFloat(i);
                }
                if (!(col.w * tintA > 0) && it.material.blend != SceneBlend::Premultiplied) continue;
                const float rotDeg = rot ? rot->getFloat(i) : 0.0f;
                const float th = (std::isfinite(rotDeg) ? rotDeg : 0.0f) * kDegToRad;
                const float cs = std::cos(th), sn = std::sin(th);
                Vec3 U, V, nrm = -cam_.fwd;
                switch (it.facing) {
                    case SpriteFacing::Horizontal: {
                        const Vec3 R(cs, 0, -sn), F(sn, 0, cs);
                        U = R * r;
                        V = F * (r * aspect);
                        nrm = Vec3(0, 1, 0);
                        break;
                    }
                    case SpriteFacing::Velocity: {
                        Vec3 v = vel ? M.transformDir(vel->getVec3(i)) : Vec3(0);
                        if (!finite3(v)) v = Vec3(0);
                        const Vec3 vp = v - cam_.fwd * dot(v, cam_.fwd);
                        const float len = length(vp);
                        if (len > 1e-6f) {
                            const Vec3 A = vp / len;
                            const Vec3 B = normalize(cross(cam_.fwd, A));
                            U = A * (r + 0.5f * std::max(0.0f, it.stretch) * len);
                            V = -B * (r * aspect);
                            break;
                        }
                        [[fallthrough]];
                    }
                    default: {
                        const Vec3 R = cam_.right * cs + cam_.up * sn, Up = cam_.up * cs - cam_.right * sn;
                        U = R * r;
                        V = -Up * (r * aspect);
                        break;
                    }
                }
                SV poly[16];
                const Vec3 corner[4] = {c - U - V, c + U - V, c + U + V, c - U + V};
                const Vec2 cuv[4] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
                bool good = true;
                for (int k = 0; k < 4; ++k) {
                    poly[k].p = corner[k];
                    poly[k].c = vp_.transform(Vec4(corner[k], 1.0f));
                    poly[k].n = nrm;
                    poly[k].uv = cuv[k];
                    poly[k].col = col;
                    good = good && finite4(poly[k].c);
                }
                if (!good) continue;
                const float depth = dot(c - cam_.pos, cam_.fwd);
                const float fr = frameA ? frameA->getFloat(i) : it.material.frame;
                ++counts[(size_t)blk];
                emitPoly(ic, idx, poly, 4, depth, fr, false, bo);
            }
        }
    });
    for (size_t b = 0; b < nb; ++b) {
        out.insert(out.end(), blocks[b].begin(), blocks[b].end());
        spriteCount_ += counts[b];
    }
}

// Ribbon quads: the CPU's SceneRenderer::setupRibbons (same shared expansion, core/ribbon.h).
void SceneGl::setupRibbons(int idx, std::vector<Prim>& out) {
    const ItemC& ic = items_[(size_t)idx];
    const SceneItem& it = *ic.item;
    std::vector<RibbonQuad> quads;
    buildRibbonQuads(it, RibbonView{cam_.pos, cam_.fwd, ortho_}, quads);
    constexpr size_t kBlock = 1024;
    const size_t nq = quads.size(), nb = (nq + kBlock - 1) / kBlock;
    std::vector<std::vector<Prim>> blocks(nb);
    parallelFor(0, (int64_t)nb, 1, [&](int64_t b0, int64_t b1) {
        for (int64_t blk = b0; blk < b1; ++blk) {
            std::vector<Prim>& bo = blocks[(size_t)blk];
            for (size_t i = (size_t)blk * kBlock; i < std::min(nq, (size_t)(blk + 1) * kBlock); ++i) {
                const RibbonQuad& q = quads[i];
                SV poly[16];
                bool good = true;
                for (int k = 0; k < 4; ++k) {
                    poly[k].p = q.v[k].p;
                    poly[k].c = vp_.transform(Vec4(q.v[k].p, 1.0f));
                    poly[k].n = q.v[k].n;
                    poly[k].uv = q.v[k].uv;
                    poly[k].col = q.v[k].col;
                    good = good && finite4(poly[k].c) && finite4(poly[k].col);
                }
                if (!good || !std::isfinite(q.depth)) continue;
                emitPoly(ic, idx, poly, 4, q.depth, it.material.frame, false, bo);
            }
        }
    });
    for (auto& b : blocks) out.insert(out.end(), b.begin(), b.end());
}

// The CPU's grid DDA (SceneRenderer::drawGrid) without the depth test: x, y, view depth, 0, colour.
void SceneGl::gridPoints(std::vector<float>& pts) const {
    if (!o_.showGrid) return;
    Vec3 centre = camera_.target;
    if (!finite3(centre)) centre = Vec3(0);
    const float dist = length(cam_.pos - centre);
    const int half = clampT((int)std::ceil(std::max(10.0f, dist * 2.0f)), 10, 100);
    const float cx = std::round(centre.x), cz = std::round(centre.z);
    const float nearD = std::max(camera_.nearZ, 1e-4f) * 1.01f;
    auto line = [&](Vec3 a, Vec3 b, Vec4 col) {
        float da = dot(a - cam_.pos, cam_.fwd), db = dot(b - cam_.pos, cam_.fwd);
        if (!ortho_) {
            if (da < nearD && db < nearD) return;
            if (da < nearD) { a = lerp(a, b, (nearD - da) / (db - da)); da = nearD; }
            if (db < nearD) { b = lerp(a, b, (nearD - da) / (db - da)); db = nearD; }
        }
        const Vec4 ca = vp_.transform(Vec4(a, 1)), cb = vp_.transform(Vec4(b, 1));
        if (!finite4(ca) || !finite4(cb) || ca.w <= 0 || cb.w <= 0) return;
        const float ax = (ca.x / ca.w * 0.5f + 0.5f) * W_, ay = (0.5f - ca.y / ca.w * 0.5f) * H_;
        const float bx = (cb.x / cb.w * 0.5f + 0.5f) * W_, by = (0.5f - cb.y / cb.w * 0.5f) * H_;
        const float steps = std::min(4.0f * (W_ + H_), std::ceil(std::max(std::abs(bx - ax), std::abs(by - ay))));
        for (int k = 0; k <= (int)steps; ++k) {
            const float t = steps > 0 ? (float)k / steps : 0.0f;
            const int x = (int)std::floor(ax + (bx - ax) * t), y = (int)std::floor(ay + (by - ay) * t);
            if (x < 0 || y < 0 || x >= W_ || y >= H_) continue;
            const float qa = 1.0f / ca.w, qb = 1.0f / cb.w;
            const float tq = (t * qb) / ((1 - t) * qa + t * qb);
            const float d = lerp(da, db, tq);
            const float v[8] = {(float)x, (float)y, d, 0, col.x, col.y, col.z, col.w};
            pts.insert(pts.end(), v, v + 8);
        }
    };
    const Vec4 gc(0.30f, 0.30f, 0.33f, 0.6f);
    for (int i = -half; i <= half; ++i) {
        const float x = cx + (float)i, z = cz + (float)i;
        if (x != 0.0f) line(Vec3(x, 0, cz - half), Vec3(x, 0, cz + half), gc);
        if (z != 0.0f) line(Vec3(cx - half, 0, z), Vec3(cx + half, 0, z), gc);
    }
    line(Vec3(cx - half, 0, 0), Vec3(cx + half, 0, 0), Vec4(0.85f, 0.15f, 0.12f, 1.0f));
    line(Vec3(0, 0, cz - half), Vec3(0, 0, cz + half), Vec4(0.15f, 0.35f, 0.9f, 1.0f));
}

void SceneGl::setCommonUniforms(const Uniforms& U) const {
    U.v2("uFull", Vec2((float)W_, (float)H_));
    U.v3("uAmbient", s_.environment.ambient);
    U.v3("uCamPos", cam_.pos);
    U.v3("uFwd", cam_.fwd);
    U.v3("uRight", cam_.right);
    U.v3("uUp", cam_.up);
    U.i("uOrtho", ortho_ ? 1 : 0);
    U.f("uRefrScale", 0.1f * (float)H_);
    const int nl = (int)lights_.size();
    U.i("uNumLights", nl);
    std::vector<float> lp((size_t)4 * kMaxLights, 0.0f), ll = lp, lr = lp;
    for (int i = 0; i < nl; ++i) {
        const LightC& l = lights_[(size_t)i];
        lp[(size_t)i * 4 + 0] = l.pos.x; lp[(size_t)i * 4 + 1] = l.pos.y; lp[(size_t)i * 4 + 2] = l.pos.z; lp[(size_t)i * 4 + 3] = l.point ? 1.0f : 0.0f;
        ll[(size_t)i * 4 + 0] = l.L.x; ll[(size_t)i * 4 + 1] = l.L.y; ll[(size_t)i * 4 + 2] = l.L.z;
        lr[(size_t)i * 4 + 0] = l.rad.x; lr[(size_t)i * 4 + 1] = l.rad.y; lr[(size_t)i * 4 + 2] = l.rad.z; lr[(size_t)i * 4 + 3] = l.radius;
    }
    glUniform4fv(U.loc("uLP"), kMaxLights, lp.data());
    glUniform4fv(U.loc("uLL"), kMaxLights, ll.data());
    glUniform4fv(U.loc("uLR"), kMaxLights, lr.data());
    const char* names[11] = {"uBase", "uMv", "uEroTex", "uDist", "uSixP", "uSixN", "uSceneCol", "uOpDepth", "uFlow",
                             "uVolBeer", "uVolLT"}; // 9, 10: fx.volume fog (docs/spec/26 §4.8)
    for (int i = 0; i < 11; ++i) U.i(names[i], i);
}

void SceneGl::setItemUniforms(const Uniforms& U, const ItemC& ic) const {
    const SceneMaterial& m = *ic.m;
    // Unit 0..5: textures of this item (missing ones get the dummy; the shader does not read them).
    const Tex* t[6] = {&ic.base, &ic.mv, &ic.ero, &ic.dist, &ic.sixP, &ic.sixN};
    for (int i = 0; i < 6; ++i) {
        glActiveTexture(GL_TEXTURE0 + i);
        glBindTexture(GL_TEXTURE_2D, t[i]->ok() ? t[i]->tex : dummy_);
    }
    // Unit 8: the flow map (docs/spec/27 §4.6); the dummy when the item has none.
    glActiveTexture(GL_TEXTURE8);
    glBindTexture(GL_TEXTURE_2D, ic.flow.ok() ? ic.flow.tex : dummy_);
    glActiveTexture(GL_TEXTURE0);
    const Tex& baseT = ic.sixWay ? ic.sixP : ic.base;
    glUniform4i(U.loc("uHas"), ic.base.ok() ? 1 : 0, ic.mv.ok() ? 1 : 0, ic.ero.ok() ? 1 : 0, ic.dist.ok() ? 1 : 0);
    glUniform4i(U.loc("uLevels"), std::max(1, baseT.levels), std::max(1, ic.mv.levels), std::max(1, ic.ero.levels), std::max(1, ic.dist.levels));
    U.i("uSixNLevels", std::max(1, ic.sixN.levels));
    U.i("uSixWay", ic.sixWay ? 1 : 0);
    U.i("uSprite", ic.sprite ? 1 : 0);
    U.i("uRibbon", ic.ribbon ? 1 : 0);
    U.i("uLit", m.lit ? 1 : 0);
    U.i("uUseVC", m.useVertexColor ? 1 : 0);
    U.i("uBlend", (int)m.blend);
    U.i("uCols", ic.cols);
    U.i("uRows", ic.rows);
    U.i("uFrameBlend", m.frameBlend ? 1 : 0);
    U.v4("uTint", m.tint);
    U.f("uEmissive", m.emissive);
    U.f("uMvScale", m.motionVectorScale);
    U.v4("uUv", Vec4(m.uvScale.x, m.uvScale.y, m.uvOffset.x, m.uvOffset.y));
    U.v4("uEroUv", Vec4(m.erosionUvScale.x, m.erosionUvScale.y, m.erosionUvOffset.x, m.erosionUvOffset.y));
    U.v4("uDistUv", Vec4(m.distortionUvScale.x, m.distortionUvScale.y, m.distortionUvOffset.x, m.distortionUvOffset.y));
    U.v4("uEro", Vec4(m.erosionThreshold, m.erosionSoftness, m.edgeWidth, m.edgeHard ? 1.0f : 0.0f));
    U.v3("uEdgeColor", m.edgeColor.xyz());
    U.v3("uEmissionColor", m.emissionColor);
    U.f("uDistStrength", m.distortionStrength);
    U.f("uFresPow", m.fresnelPower);
    U.f("uFresStr", m.fresnelStrength);
    U.f("uDepthFade", m.depthFade);
    U.f("uRefr", m.refraction);
    glUniform2i(U.loc("uFlowOn"), ic.flowUse.base ? 1 : 0, ic.flowUse.erosion ? 1 : 0);
    U.i("uFlowLevels", std::max(1, ic.flow.levels));
    const bool flowOn = ic.flowUse.any();
    U.v4("uFlowUv", flowOn ? Vec4(m.flowUvScale.x, m.flowUvScale.y, m.flowUvOffset.x, m.flowUvOffset.y) : Vec4(1, 1, 0, 0));
    U.v3("uFlowP", flowOn ? Vec3(m.flowStrength, m.flowPhase, m.flowPhaseNoise) : Vec3(0));
}

// Draws the primitives of `order` in that order: consecutive primitives of one item share a draw call.
void SceneGl::drawPrims(const std::vector<int32_t>& order, GLuint prog) {
    if (order.empty()) return;
    const Uniforms U{prog};
    glBindVertexArray(res_.vao());
    const GLuint buf = res_.buffer(1);
    glBindBuffer(GL_ARRAY_BUFFER, buf);
    for (int a = 0; a < 6; ++a) {
        glEnableVertexAttribArray(a);
        glVertexAttribPointer(a, 4, GL_FLOAT, GL_FALSE, (GLsizei)sizeof(GVert), (void*)(size_t)(a * 16));
        glVertexAttribDivisor(a, 0);
    }
    std::vector<GVert> verts;
    int lastItem = -1;
    for (size_t s = 0; s < order.size(); s += kChunkPrims) {
        const size_t e = std::min(order.size(), s + kChunkPrims);
        verts.resize((e - s) * 3);
        for (size_t i = s; i < e; ++i) {
            const Prim& p = prims_[(size_t)order[i]];
            std::copy(p.v, p.v + 3, verts.begin() + (ptrdiff_t)((i - s) * 3));
        }
        glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(verts.size() * sizeof(GVert)), verts.data(), GL_STREAM_DRAW);
        size_t runStart = s;
        for (size_t i = s; i <= e; ++i) {
            const bool end = i == e || prims_[(size_t)order[i]].item != prims_[(size_t)order[runStart]].item;
            if (!end) continue;
            const int item = prims_[(size_t)order[runStart]].item;
            if (item != lastItem) {
                setItemUniforms(U, items_[(size_t)item]);
                lastItem = item;
            }
            glDrawArrays(GL_TRIANGLES, (GLint)((runStart - s) * 3), (GLsizei)((i - runStart) * 3));
            runStart = i;
        }
    }
    for (int a = 0; a < 6; ++a) glDisableVertexAttribArray(a);
}

// Framebuffer made of existing textures (deleted with the object).
struct Fbo {
    GLuint id = 0;
    Fbo(std::initializer_list<GLuint> colors, GLuint depthRb) {
        glGenFramebuffers(1, &id);
        glBindFramebuffer(GL_FRAMEBUFFER, id);
        int k = 0;
        std::vector<GLenum> bufs;
        for (GLuint c : colors) {
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0 + k, GL_TEXTURE_2D, c, 0);
            bufs.push_back(GL_COLOR_ATTACHMENT0 + k);
            ++k;
        }
        if (depthRb) glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, depthRb);
        glDrawBuffers((GLsizei)bufs.size(), bufs.data());
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) throw std::runtime_error("scene framebuffer incomplete");
    }
    ~Fbo() { if (id) glDeleteFramebuffers(1, &id); }
    Fbo(const Fbo&) = delete;
    Fbo& operator=(const Fbo&) = delete;
};

// Decal pass (docs/spec/24-decals.md §4.3, §4.5): each decal is blended into the DBuffer with a fullscreen
// triangle, then the accumulator is relit with the difference.
void SceneGl::drawDecals(const RenderTarget& acc, GLuint gAlb, GLuint gNrm, GLuint gPos) {
    const GLuint dbA = res_.target(kSlotSceneDbA, W_, H_, GL_RGBA32F, false).color;
    const GLuint dbN = res_.target(kSlotSceneDbN, W_, H_, GL_RGBA32F, false).color;
    const GLuint dbE = res_.target(kSlotSceneDbE, W_, H_, GL_RGBA32F, false).color;
    Fbo dbFbo({dbA, dbN, dbE}, 0);
    const GLfloat one[4] = {0, 0, 0, 1}, zero[4] = {0, 0, 0, 0};
    glClearBufferfv(GL_COLOR, 0, one);
    glClearBufferfv(GL_COLOR, 1, one);
    glClearBufferfv(GL_COLOR, 2, zero);
    glBindVertexArray(res_.vao());
    const GLuint pd = res_.program("scene-decal", kPostVS, (std::string(kDecalHelpers) + kDecalFS).c_str());
    glUseProgram(pd);
    const Uniforms U{pd};
    const char* names[6] = {"uGAlb", "uGPos", "uDBase", "uDNrm", "uDEmis", "uDEro"};
    for (int i = 0; i < 6; ++i) U.i(names[i], i);
    auto bind = [&](int unit, GLuint tex) {
        glActiveTexture(GL_TEXTURE0 + unit);
        glBindTexture(GL_TEXTURE_2D, tex ? tex : dummy_);
    };
    // Upload every decal texture before binding anything: an upload binds to the active unit.
    struct DecalTex {
        GLuint tex[4] = {0, 0, 0, 0};
        int has[4] = {0, 0, 0, 0}, lev[4] = {1, 1, 1, 1};
    };
    std::vector<DecalTex> dtex(decals_.size());
    for (size_t i = 0; i < decals_.size(); ++i) {
        const SceneItem& it = *decals_[i].item;
        const ImagePtr imgs[4] = {it.material.texture, it.decal.normal, it.decal.emissive, it.material.erosionTexture};
        for (int k = 0; k < 4; ++k)
            if (imgs[k] && !imgs[k]->empty()) {
                DecalTex& t = dtex[i];
                t.tex[k] = res_.imageMipTexture(imgs[k], t.lev[k]);
                t.has[k] = 1;
                t.lev[k] = std::max(1, t.lev[k]);
            }
    }
    bind(0, gAlb);
    bind(1, gPos);
    glEnable(GL_BLEND);
    glBlendEquation(GL_FUNC_ADD);
    glBlendFuncSeparatei(0, GL_ONE, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE_MINUS_SRC_ALPHA);
    glBlendFuncSeparatei(1, GL_ONE, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE_MINUS_SRC_ALPHA);
    glBlendFuncSeparatei(2, GL_ONE, GL_ONE, GL_ONE, GL_ONE);
    for (size_t i = 0; i < decals_.size(); ++i) {
        const DecalSetup& d = decals_[i];
        const SceneItem& it = *d.item;
        const SceneMaterial& m = it.material;
        const int* has = dtex[i].has;
        const int* lev = dtex[i].lev;
        for (int k = 0; k < 4; ++k) bind(2 + k, dtex[i].tex[k]);
        glUniform4i(U.loc("uDHas"), has[0], has[1], has[2], has[3]);
        glUniform4i(U.loc("uDLev"), lev[0], lev[1], lev[2], lev[3]);
        glUniform4i(U.loc("uDLod"), d.lod[0], d.lod[1], d.lod[2], d.lod[3]);
        glUniformMatrix4fv(U.loc("uW2B"), 1, GL_FALSE, d.worldToBox.m);
        U.v3("uU", d.U);
        U.v3("uV", d.V);
        U.v3("uD", d.D);
        U.v4("uTint", m.tint);
        U.v3("uGlow", m.emissionColor * m.emissive);
        U.v4("uEro", Vec4(m.erosionThreshold, m.erosionSoftness, m.edgeWidth, m.edgeHard ? 1.0f : 0.0f));
        U.v4("uEroUv", Vec4(m.erosionUvScale.x, m.erosionUvScale.y, m.erosionUvOffset.x, m.erosionUvOffset.y));
        U.v3("uEdgeColor", m.edgeColor.xyz());
        U.i("uAffect", it.decal.affectColor ? 1 : 0);
        U.f("uNStr", it.decal.normalStrength);
        glDrawArrays(GL_TRIANGLES, 0, 3);
    }
    checkGl("scene decal pass");
    // Relight into the accumulator.
    glBindFramebuffer(GL_FRAMEBUFFER, acc.fbo);
    const GLuint pr = res_.program("scene-decal-relight", kPostVS, (std::string(kDecalHelpers) + kDecalRelightFS).c_str());
    glUseProgram(pr);
    setCommonUniforms(Uniforms{pr});
    const Uniforms R{pr};
    const char* rn[6] = {"uGAlb", "uGNrm", "uGPos", "uDA", "uDN", "uDE"};
    const GLuint rt[6] = {gAlb, gNrm, gPos, dbA, dbN, dbE};
    for (int i = 0; i < 6; ++i) {
        R.i(rn[i], i);
        bind(i, rt[i]);
    }
    glBlendFunc(GL_ONE, GL_ONE);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glBlendFunc(GL_ONE, GL_ZERO);
    blendNone();
    for (int i = 0; i < 6; ++i) bind(i, dummy_);
    glActiveTexture(GL_TEXTURE0);
    checkGl("scene decal relight");
}

std::shared_ptr<Image> SceneGl::run() {
    const auto t0 = Clock::now();
    setupView();
    setupItems();
    decals_ = setupDecals(s_, vp_, W_, H_);
    SceneVolumesGl vols(res_, s_, camera_, w_, h_, ss_); // fx.volume layers (docs/spec/26 §4.8)
    std::vector<std::vector<Prim>> perItem(items_.size());
    for (size_t i = 0; i < items_.size(); ++i) {
        const SceneItem& it = *items_[i].item;
        if (!it.geometry) continue;
        if (it.kind == SceneItemKind::Sprites) setupSprites((int)i, perItem[i]);
        else if (it.kind == SceneItemKind::Ribbons) setupRibbons((int)i, perItem[i]);
        else setupMesh((int)i, perItem[i]);
    }
    size_t total = 0;
    for (auto& v : perItem) total += v.size();
    prims_.reserve(total);
    for (auto& v : perItem) prims_.insert(prims_.end(), v.begin(), v.end());
    perItem.clear();
    std::vector<int32_t> opaque, trans;
    for (size_t i = 0; i < prims_.size(); ++i) (items_[(size_t)prims_[i].item].translucent ? trans : opaque).push_back((int32_t)i);
    std::sort(trans.begin(), trans.end(), [&](int32_t a, int32_t b) {
        const Prim &pa = prims_[(size_t)a], &pb = prims_[(size_t)b];
        const int qa = items_[(size_t)pa.item].item->sortPriority, qb = items_[(size_t)pb.item].item->sortPriority;
        if (qa != qb) return qa < qb;
        if (pa.depth != pb.depth) return pa.depth > pb.depth;
        return a < b;
    });
    std::vector<float> grid;
    gridPoints(grid);
    const double setupMs = msSince(t0);

    // --- targets (no texture of a previous pass may stay bound while it is a render target)
    const auto t1 = Clock::now();
    const float zero[4] = {0, 0, 0, 0};
    dummy_ = res_.image2D(kSlotSceneDummy, zero, 1, 1);
    for (int u = 0; u < 11; ++u) { // unit 8: flow map (docs/spec/27); 9, 10: volume fog (docs/spec/26)
        glActiveTexture(GL_TEXTURE0 + u);
        glBindTexture(GL_TEXTURE_2D, dummy_);
    }
    glActiveTexture(GL_TEXTURE0);
    RenderTarget& acc = res_.target(kSlotSceneAcc, W_, H_, GL_RGBA32F, true);
    RenderTarget& vdT = res_.target(kSlotSceneDepth, W_, H_, GL_R32F, false);
    const bool hasDecals = !decals_.empty();
    GLuint gAlb = 0, gNrm = 0, gPos = 0;
    if (hasDecals) {
        gAlb = res_.target(kSlotSceneGbAlb, W_, H_, GL_RGBA32F, false).color;
        gNrm = res_.target(kSlotSceneGbNrm, W_, H_, GL_RGBA32F, false).color;
        gPos = res_.target(kSlotSceneGbPos, W_, H_, GL_RGBA32F, false).color;
    }
    Fbo opaqueFbo(hasDecals ? std::initializer_list<GLuint>{acc.color, vdT.color, gAlb, gNrm, gPos}
                            : std::initializer_list<GLuint>{acc.color, vdT.color},
                  acc.depth);
    glViewport(0, 0, W_, H_);
    // Background: the premultiplied gradient rows (CPU row y = GL row H - 1 - y) as a 1-pixel-wide image,
    // stretched over the accumulator with a nearest blit.
    {
        const SceneEnvironment& env = s_.environment;
        const Vec4 bot = o_.overrideBackground ? o_.background : env.background;
        const Vec4 top = o_.overrideBackground || !env.backgroundGradient ? bot : env.backgroundTop;
        std::vector<float> col((size_t)H_ * 4);
        for (int y = 0; y < H_; ++y) {
            Vec4 b = lerp(top, bot, ((float)y + 0.5f) / (float)H_);
            if (!finite4(b)) b = Vec4(0);
            const float a = saturate(b.w);
            float* d = &col[(size_t)(H_ - 1 - y) * 4];
            d[0] = b.x * a; d[1] = b.y * a; d[2] = b.z * a; d[3] = a;
        }
        const GLuint bgTex = res_.image2D(kSlotSceneBg, col.data(), 1, H_);
        Fbo bgFbo({bgTex}, 0);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, bgFbo.id);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, acc.fbo);
        glBlitFramebuffer(0, 0, 1, H_, 0, 0, W_, H_, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        glBindTexture(GL_TEXTURE_2D, dummy_);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, opaqueFbo.id);
    const float inf = 1e30f;
    const GLfloat vdClear[4] = {inf, inf, inf, inf};
    glClearBufferfv(GL_COLOR, 1, vdClear);
    if (hasDecals) {
        const GLfloat gbClear[4] = {0, 0, 0, 0};
        glClearBufferfv(GL_COLOR, 2, gbClear);
    }
    glDisable(GL_SCISSOR_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glDepthMask(GL_TRUE); // glClear honours the write masks other passes leave behind
    glClearDepth(1.0);
    glClear(GL_DEPTH_BUFFER_BIT);

    const std::string fsCommon = std::string("#version 410 core\n") + kSceneFSCommon;
    const GLuint progO = res_.program("scene-opaque", kSceneVS, (fsCommon + kOpaqueFSMain).c_str());
    const GLuint progT = res_.program("scene-trans", kSceneVS, (fsCommon + kTransFSMain).c_str());

    // --- opaque pass (with the decal G-buffer when the scene has decals)
    const GLuint progOp = hasDecals ? res_.program("scene-opaque-gb", kSceneVS, (fsCommon + kOpaqueGbFSMain).c_str()) : progO;
    glUseProgram(progOp);
    setCommonUniforms(Uniforms{progOp});
    const float depthK = 1.0f / std::max(1e-3f, camera_.farZ * 4.0f);
    Uniforms{progOp}.f("uDepthK", depthK);
    // A dual-source blend function left from a translucent pass is rejected with two draw buffers even
    // while blending is disabled (Apple GL), so the function is reset as well.
    glBlendFunc(GL_ONE, GL_ZERO);
    blendNone();
    glDisable(GL_CULL_FACE);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LESS);
    glDepthMask(GL_TRUE);
    drawPrims(opaque, progOp);
    glDisable(GL_DEPTH_TEST);
    glDepthMask(GL_FALSE);
    checkGl("scene opaque pass");
    if (hasDecals) drawDecals(acc, gAlb, gNrm, gPos);

    // --- grid (blended over the accumulator, depth tested against the opaque view depth)
    glBindFramebuffer(GL_FRAMEBUFFER, acc.fbo);
    glActiveTexture(GL_TEXTURE7);
    glBindTexture(GL_TEXTURE_2D, vdT.color);
    glActiveTexture(GL_TEXTURE0);
    if (!grid.empty()) {
        const GLuint pg = res_.program("scene-grid", kGridVS, kGridFS);
        glUseProgram(pg);
        Uniforms G{pg};
        G.v2("uFull", Vec2((float)W_, (float)H_));
        G.i("uOpDepth", 7);
        glEnable(GL_PROGRAM_POINT_SIZE);
        blendOver();
        glBindVertexArray(res_.vao());
        glBindBuffer(GL_ARRAY_BUFFER, res_.buffer(1));
        glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(grid.size() * sizeof(float)), grid.data(), GL_STREAM_DRAW);
        glEnableVertexAttribArray(0);
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 32, (void*)0);
        glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, 32, (void*)16);
        glDrawArrays(GL_POINTS, 0, (GLsizei)(grid.size() / 8));
        glDisableVertexAttribArray(0);
        glDisableVertexAttribArray(1);
        glDisable(GL_PROGRAM_POINT_SIZE);
        checkGl("scene grid");
    }
    glFinish();
    const double opaqueMs = msSince(t1);
    double volumeMs = 0;
    if (!vols.empty()) { // before the refraction copy and the translucent pass (docs/spec/26 §4.1)
        const auto tv = Clock::now();
        vols.draw(acc.fbo, vdT.color, dummy_);
        glFinish();
        volumeMs = msSince(tv);
    }

    // --- translucent pass
    const auto t2 = Clock::now();
    bool anyRefraction = false;
    for (const ItemC& ic : items_) anyRefraction = anyRefraction || (ic.translucent && ic.m->refraction > 0);
    if (anyRefraction && !trans.empty()) {
        RenderTarget& copy = res_.target(kSlotSceneCopy, W_, H_, GL_RGBA32F, false);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, acc.fbo);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, copy.fbo);
        glBlitFramebuffer(0, 0, W_, H_, 0, 0, W_, H_, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        glActiveTexture(GL_TEXTURE6);
        glBindTexture(GL_TEXTURE_2D, copy.color);
        glActiveTexture(GL_TEXTURE0);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, acc.fbo);
    if (!trans.empty()) {
        // per_pixel volume ordering: the fog variant reads the volume composite (units 9, 10; docs/spec/26 §4.5).
        const GLuint progTr = vols.fog() ? res_.program("scene-trans-vol", kSceneVS,
                                                        (std::string("#version 410 core\n#define VFX_VOLUME_FOG 1\n") + kSceneFSCommon + kTransFSMain).c_str())
                                         : progT;
        glUseProgram(progTr);
        setCommonUniforms(Uniforms{progTr});
        if (vols.fog()) vols.bindFog();
        glEnable(GL_BLEND);
        glBlendEquation(GL_FUNC_ADD);
        glBlendFuncSeparate(GL_ONE, GL_ONE_MINUS_SRC1_COLOR, GL_ONE, GL_ONE_MINUS_SRC1_ALPHA);
        drawPrims(trans, progTr);
        glBlendFunc(GL_ONE, GL_ZERO);
        blendNone();
        checkGl("scene translucent pass");
    }
    glFinish();
    const double transMs = msSince(t2);

    // --- resolve + post
    const auto t3 = Clock::now();
    glBindVertexArray(res_.vao());
    RenderTarget& A = res_.target(kSlotScenePost0, w_, h_, GL_RGBA32F, false);
    glViewport(0, 0, w_, h_);
    {
        const GLuint p = res_.program("scene-resolve", kPostVS, kResolveFS);
        glUseProgram(p);
        Uniforms R{p};
        const ScenePost& post = s_.post;
        float ex = std::isfinite(o_.exposure) ? o_.exposure : 0.0f;
        if (o_.applyPost && std::isfinite(post.exposure)) ex += post.exposure;
        R.f("uGain", std::exp2(clampT(ex, -32.0f, 32.0f)));
        R.i("uSs", ss_);
        R.i("uSrc", 0);
        glBindFramebuffer(GL_FRAMEBUFFER, A.fbo);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, acc.color);
        glDrawArrays(GL_TRIANGLES, 0, 3);
    }
    RenderTarget* cur = &A;
    const ScenePost& post = s_.post;
    if (o_.applyPost) {
        const float sigma = (std::isfinite(post.bloomRadius) ? std::max(0.0f, post.bloomRadius) : 0.0f) * (float)h_;
        if (post.bloomIntensity > 0 && std::isfinite(post.bloomIntensity) && sigma > 0.05f) {
            const float T = std::isfinite(post.bloomThreshold) ? std::max(0.0f, post.bloomThreshold) : 1.0f;
            const int R = std::min((int)std::ceil(3.0f * sigma), std::max(w_, h_));
            GLint max1d = 0;
            glGetIntegerv(GL_MAX_TEXTURE_SIZE, &max1d);
            if (2 * R + 1 > max1d) throw std::invalid_argument("bloom radius above " + std::to_string(max1d / 2) + " pixels");
            std::vector<float> ker((size_t)(2 * R + 1));
            float ks = 0;
            for (int i = -R; i <= R; ++i) ks += ker[(size_t)(i + R)] = std::exp(-0.5f * (float)(i * i) / (sigma * sigma));
            for (float& k : ker) k /= ks;
            std::vector<float> ker4(ker.size() * 4, 0.0f);
            for (size_t i = 0; i < ker.size(); ++i) ker4[i * 4] = ker[i];
            const GLuint kerTex = res_.table1D(kSlotSceneKernel, ker4.data(), (int)ker.size());
            RenderTarget& B = res_.target(kSlotScenePost1, w_, h_, GL_RGBA32F, false);
            RenderTarget& C = res_.target(kSlotScenePost2, w_, h_, GL_RGBA32F, false);
            RenderTarget& D = res_.target(kSlotScenePost3, w_, h_, GL_RGBA32F, false);
            {
                const GLuint p = res_.program("scene-bright", kPostVS, kBrightFS);
                glUseProgram(p);
                Uniforms{p}.f("uT", T);
                Uniforms{p}.i("uSrc", 0);
                glBindFramebuffer(GL_FRAMEBUFFER, B.fbo);
                glActiveTexture(GL_TEXTURE0);
                glBindTexture(GL_TEXTURE_2D, A.color);
                glDrawArrays(GL_TRIANGLES, 0, 3);
            }
            const GLuint pb = res_.program("scene-blur", kPostVS, kBlurFS);
            glUseProgram(pb);
            Uniforms Bu{pb};
            Bu.i("uSrc", 0);
            Bu.i("uBase", 1);
            Bu.i("uKer", 2);
            Bu.i("uR", R);
            Bu.f("uIntensity", post.bloomIntensity);
            glActiveTexture(GL_TEXTURE2);
            glBindTexture(GL_TEXTURE_1D, kerTex);
            glActiveTexture(GL_TEXTURE1);
            glBindTexture(GL_TEXTURE_2D, A.color);
            // Horizontal: B -> C.
            glUniform2i(Bu.loc("uDir"), 1, 0);
            Bu.i("uCombine", 0);
            glBindFramebuffer(GL_FRAMEBUFFER, C.fbo);
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, B.color);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            // Vertical + combine with A: C -> D.
            glUniform2i(Bu.loc("uDir"), 0, 1);
            Bu.i("uCombine", 1);
            glBindFramebuffer(GL_FRAMEBUFFER, D.fbo);
            glBindTexture(GL_TEXTURE_2D, C.color);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            cur = &D;
        }
    }
    RenderTarget& E = res_.target(kSlotSceneFinal, w_, h_, GL_RGBA32F, false);
    {
        const GLuint p = res_.program("scene-final", kPostVS, kFinalFS);
        glUseProgram(p);
        Uniforms F{p};
        const bool tm = o_.applyPost && post.tonemap != ScenePost::Tonemap::None;
        F.i("uTm", !tm ? 0 : post.tonemap == ScenePost::Tonemap::Aces ? 1 : 2);
        const Vec4 bot = o_.overrideBackground ? o_.background : s_.environment.background;
        F.v3("uBg", bot.xyz());
        F.i("uSrc", 0);
        glBindFramebuffer(GL_FRAMEBUFFER, E.fbo);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, cur->color);
        glDrawArrays(GL_TRIANGLES, 0, 3);
    }
    checkGl("scene post");
    auto out = std::make_shared<Image>(w_, h_);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, E.fbo);
    readPixelsFlipped(w_, h_, out->data.data(), w_, 0, 0);
    checkGl("scene readback");
    applyImpactPost(*out, s_, o_, vp_); // fx.impact screen effects, the same CPU pass as the reference (docs/spec/29-impact.md §4.2)
    if (o_.stats) {
        SceneRenderStats& st = *o_.stats;
        st.setupMs = setupMs;
        st.opaqueMs = opaqueMs;
        st.translucentMs = transMs;
        st.postMs = msSince(t3);
        st.totalMs = msSince(t0);
        st.primitives = prims_.size();
        st.sprites = spriteCount_;
        st.fragments = 0; // not counted on the GPU
        st.volumeMs = volumeMs;
        st.volumes = vols.count();
        st.droppedVolumeLights = vols.droppedLights();
    }
    return out;
}

} // namespace

std::shared_ptr<Image> renderSceneGl(Resources& res, const Scene& scene, const SceneRenderOptions& opt) {
    SceneGl r(res, scene, opt);
    return r.run();
}

} // namespace vfx::gpu
#endif

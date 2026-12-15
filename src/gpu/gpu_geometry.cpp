// GPU version of renderGeometry (polygons, polylines, loose points, overlays).
// Spec: docs/spec/18-gpu-renderer.md (REQ-GPU-004..007), reference: src/render/raster.cpp.
//
// The CPU side does what is cheap and order-defining exactly like the CPU renderer: the camera
// (Camera::framing over geometryRenderBounds), the clipping / projection of line segments and sprites
// to screen-space items, and the drawing order (opaque: triangles, lines, sprites back to front, grid,
// wire; alpha: one stable back-to-front sort of triangles, lines and sprites; additive: submission
// order). The GPU rasterises: triangles through the normal pipeline (perspective-correct attributes,
// 32-bit float depth), lines and sprites as instanced screen-space quads whose fragment shader evaluates
// the same coverage functions as the CPU. Colour is accumulated premultiplied in an RGBA32F target that
// starts at the premultiplied background; a resolve pass box-filters the supersamples, un-premultiplies
// and applies the exposure. Large images are rendered in tiles of at most kMaxTile^2 internal pixels.
//
// Known difference (documented in 18 §3): in opaque mode the CPU lets a line / sprite with alpha >= 0.5
// write depth that hides later lines / sprites at exactly the same depth; the GPU draws lines and
// sprites with a colour pass followed by a depth pass, so equal-depth overlaps within one pass blend.
#include "gpu/gpu_internal.h"

#if defined(VFX_GPU_HAS_GL)
#include "core/parallel.h"
#include "render/render_internal.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace vfx::gpu {
namespace {

constexpr float kGuard = 8.0f;
constexpr float kDefaultPscale = 0.05f;

inline bool finite3(Vec3 p) { return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z); }
inline bool finite4(const Vec4& p) { return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z) && std::isfinite(p.w); }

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

bool clipSegment(const Vec4& a, const Vec4& b, float& t0, float& t1) {
    t0 = 0;
    t1 = 1;
    for (int k = 0; k < 6; ++k) {
        const float da = planeDist(a, k), db = planeDist(b, k);
        if (da < 0 && db < 0) return false;
        if (da < 0) t0 = std::max(t0, da / (da - db));
        else if (db < 0) t1 = std::min(t1, da / (da - db));
    }
    return t0 < t1 || (t0 == t1 && t0 == 0);
}

struct AttrRef {
    const Attribute* a = nullptr;
    bool onVertex = false;
    int index(const Geometry& g, int vtx) const { return onVertex ? vtx : g.vertexPoint[vtx]; }
};
AttrRef findFloatAttr(const Geometry& g, const char* name) {
    AttribOwner o = AttribOwner::Point;
    const Attribute* a = g.findPointOrVertex(name, &o, true);
    if (!a || a->type != AttribType::Float || a->f.empty()) return {};
    return {a, o == AttribOwner::Vertex};
}
inline Vec3 attrColor(const Attribute* a, size_t i) {
    if (a->tupleSize == 1) return Vec3(a->f[i]);
    return a->getVec3(i);
}

// ------------------------------------------------------------------------------------------------ items
enum class LineRole : uint8_t { Geo = 0, Grid, Wire };

struct LineInst { // 6 x vec4 per instance
    float x0, y0, x1, y1;
    float z0, z1, q0, q1;
    float c0[4], c1[4];
    float hw, last, role, pad;
    float bx0, by0, bx1, by1;
};
struct SpriteInst { // 4 x vec4
    float cx, cy, r, z;
    float col[4];
    float hard, textured, pad0, pad1;
    float bx0, by0, bx1, by1;
};
struct Corner { // 16 floats
    float p[3];
    float c[4];
    float uv[2];
    float n[3];
    float fn[3];
    float pad;
};

struct LineItem {
    LineInst inst;
    LineRole role;
    float sort;
};
struct SpriteItem {
    SpriteInst inst;
    float sort;
};

enum class Kind : uint8_t { Tri = 0, Line, Sprite };
struct ItemRef {
    Kind kind;
    int idx;
};

// A contiguous range of one kind, drawn with one GL state.
enum class Pass : uint8_t { Tris, LinesColor, LinesDepth, SpritesColor, SpritesDepth };
struct Run {
    Pass pass;
    int start, count;
    LineRole role; // lines: role of the whole run (Geo for mixed runs of the alpha sort)
};

// ------------------------------------------------------------------------------------------------ shaders
const char* kTriVS = R"(#version 410 core
layout(location = 0) in vec3 aPos;
layout(location = 1) in vec4 aCol;
layout(location = 2) in vec2 aUv;
layout(location = 3) in vec3 aN;
layout(location = 4) in vec3 aFn;
uniform mat4 uVP;
uniform vec4 uTile;
out vec4 vCol;
out vec2 vUv;
out vec3 vN;
flat out vec3 vFn;
void main() {
    vec4 c = uVP * vec4(aPos, 1.0);
    c.xy = c.xy * uTile.xy + uTile.zw * c.w;
    gl_Position = c;
    vCol = aCol; vUv = aUv; vN = aN; vFn = aFn;
}
)";

const char* kCommonFS = R"(
vec3 safeNorm(vec3 v) { float l = length(v); return l > 1e-20 ? v / l : vec3(0.0); }
vec3 uvChecker(vec2 uv) {
    float cu = floor(uv.x * 8.0), cv = floor(uv.y * 8.0);
    bool odd = (int(cu) + int(cv)) % 2 != 0;
    vec3 grad = vec3(clamp(fract(uv.x) * 0.9 + 0.1, 0.0, 1.0), clamp(fract(uv.y) * 0.9 + 0.1, 0.0, 1.0), 0.3);
    return odd ? grad : grad * 0.45;
}
)";

const char* kTriFS = R"(
in vec4 vCol;
in vec2 vUv;
in vec3 vN;
flat in vec3 vFn;
uniform int uShade;  // 0 lit, 1 unlit, 2 uv, 3 normals
uniform int uOpaque;
uniform int uHasN;
uniform int uTex;
uniform sampler2D uTexture;
uniform vec3 uL;
uniform float uAmb;
out vec4 oCol;
vec3 shadeNormal(vec3 fn) {
    vec3 n = safeNorm(vN);
    if (uHasN == 0 && dot(n, fn) < 0.5) n = fn;
    if (dot(n, n) < 0.25) n = fn;
    return n;
}
void main() {
    vec3 cd = vCol.rgb;
    float a = vCol.a;
    vec4 r;
    if (uShade == 2) {
        r = vec4(uvChecker(vUv), a);
    } else if (uShade == 3) {
        r = vec4(shadeNormal(vFn) * 0.5 + 0.5, a);
    } else {
        if (uTex != 0) { vec4 t = texture(uTexture, vUv); cd *= t.rgb; a *= t.a; }
        if (uShade == 0) {
            vec3 n = shadeNormal(vFn);
            if (!gl_FrontFacing) n = -n;
            float diff = max(0.0, dot(n, uL));
            float amb = clamp(uAmb, 0.0, 1.0);
            cd = cd * (amb + (1.0 - amb) * diff);
        }
        r = vec4(cd, a);
    }
    oCol = uOpaque != 0 ? vec4(r.rgb, 1.0) : vec4(r.rgb, clamp(r.a, 0.0, 1.0));
}
)";

// Screen-space quad of an instance's pixel bounds (bx0..bx1, by0..by1 inclusive, y down).
const char* kQuadVS = R"(
uniform vec2 uFull;     // internal image size W, H
uniform vec4 uTile;
vec4 quadCorner(vec4 bbox, float zndc) {
    vec2 k = vec2(float(gl_VertexID & 1), float((gl_VertexID >> 1) & 1));
    vec2 px = mix(bbox.xy, bbox.zw + 1.0, k);
    vec4 c = vec4(px.x / uFull.x * 2.0 - 1.0, 1.0 - px.y / uFull.y * 2.0, zndc, 1.0);
    c.xy = c.xy * uTile.xy + uTile.zw;
    return c;
}
)";

const char* kLineVS = R"(
layout(location = 0) in vec4 iSeg;
layout(location = 1) in vec4 iZq;
layout(location = 2) in vec4 iC0;
layout(location = 3) in vec4 iC1;
layout(location = 4) in vec4 iMisc;
layout(location = 5) in vec4 iBox;
flat out vec4 vSeg; flat out vec4 vZq; flat out vec4 vC0; flat out vec4 vC1; flat out vec4 vMisc;
void main() {
    vSeg = iSeg; vZq = iZq; vC0 = iC0; vC1 = iC1; vMisc = iMisc;
    gl_Position = quadCorner(iBox, 0.0);
}
)";

const char* kDepthFS = R"(
uniform int uOrtho;
uniform float uP22, uP23;
float keyToDepth(float key) {
    float zndc = uOrtho != 0 ? key : (-uP22 - uP23 * key);
    return clamp(0.5 * zndc + 0.5, 0.0, 1.0);
}
)";

// Note: gl_FragDepth is written on every path before any discard (Apple's GL drops the blended output of
// a shader that writes it only on some paths).
const char* kLineFS = R"(
flat in vec4 vSeg; flat in vec4 vZq; flat in vec4 vC0; flat in vec4 vC1; flat in vec4 vMisc;
uniform vec2 uFull;
uniform vec2 uOrigin;   // tile origin in internal GL pixels (x, y up)
uniform int uDepthPass;
out vec4 oCol;
void main() {
    float gx = gl_FragCoord.x + uOrigin.x;
    float gy = uFull.y - (gl_FragCoord.y + uOrigin.y);
    float dx = vSeg.z - vSeg.x, dy = vSeg.w - vSeg.y;
    float len2 = dx * dx + dy * dy;
    float px = gx - vSeg.x, py = gy - vSeg.y;
    float t = (px * dx + py * dy) / len2;
    float dist = abs(px * dy - py * dx) * (1.0 / sqrt(len2));
    float cov = clamp(vMisc.x + 0.5 - dist, 0.0, 1.0);
    bool outside = t < 0.0 || t > 1.0 || (t == 1.0 && vMisc.y == 0.0) || cov <= 0.0;
    float key = vZq.x + (vZq.y - vZq.x) * clamp(t, 0.0, 1.0);
    if (vMisc.z == 2.0) key -= uOrtho != 0 ? 2e-3 : abs(key) * 4e-3; // wireframe depth bias
    gl_FragDepth = keyToDepth(key);
    float wq0 = (1.0 - t) * vZq.z, wq1 = t * vZq.w;
    float tc = (wq0 + wq1) != 0.0 ? wq1 / (wq0 + wq1) : t;
    vec4 c = mix(vC0, vC1, tc);
    float a = outside ? 0.0 : c.a * cov;
    if (uDepthPass != 0) { if (a < 0.5) discard; oCol = vec4(0.0); return; }
    if (outside) discard;
    oCol = vec4(c.rgb, clamp(a, 0.0, 1.0));
}
)";

const char* kSpriteVS = R"(
layout(location = 0) in vec4 iS;    // cx, cy, r, key
layout(location = 1) in vec4 iCol;
layout(location = 2) in vec4 iFlags;
layout(location = 3) in vec4 iBox;
uniform int uOrtho;
uniform float uP22, uP23;
flat out vec4 vS; flat out vec4 vCol; flat out vec4 vFlags;
void main() {
    vS = iS; vCol = iCol; vFlags = iFlags;
    float zndc = uOrtho != 0 ? iS.w : (-uP22 - uP23 * iS.w);
    gl_Position = quadCorner(iBox, zndc);
}
)";

const char* kSpriteFS = R"(
flat in vec4 vS; flat in vec4 vCol; flat in vec4 vFlags;
uniform vec2 uFull;
uniform vec2 uOrigin;
uniform int uDepthPass;
uniform int uShade;
uniform sampler2D uTexture;
out vec4 oCol;
void main() {
    float gx = gl_FragCoord.x + uOrigin.x;
    float gy = uFull.y - (gl_FragCoord.y + uOrigin.y);
    float r = vS.z, amul = 1.0;
    if (r < 0.75) { amul = (r * r) / (0.75 * 0.75); r = 0.75; }
    float invR = 1.0 / r;
    float dx = gx - vS.x, dy = gy - vS.y;
    vec3 col = vCol.rgb;
    float a = vCol.a, f;
    if (vFlags.y != 0.0) {
        float u = dx * invR * 0.5 + 0.5, v = dy * invR * 0.5 + 0.5;
        if (u < 0.0 || u >= 1.0 || v < 0.0 || v >= 1.0) discard;
        vec4 t = texture(uTexture, vec2(u, v));
        col *= t.rgb;
        a *= t.a;
        f = 1.0;
    } else {
        float d = sqrt(dx * dx + dy * dy);
        if (vFlags.x != 0.0) f = clamp(r + 0.5 - d, 0.0, 1.0);
        else { float s = clamp((d * invR - 1.0) / (0.5 - 1.0), 0.0, 1.0); f = s * s * (3.0 - 2.0 * s); }
        if (uShade == 2) col = uvChecker(vec2(dx * invR * 0.5 + 0.5, dy * invR * 0.5 + 0.5));
    }
    a *= f * amul;
    if (a <= 0.0) discard;
    if (uDepthPass != 0) { if (a < 0.5) discard; oCol = vec4(0.0); return; }
    oCol = vec4(col, clamp(a, 0.0, 1.0));
}
)";

const char* kFullVS = R"(#version 410 core
void main() {
    vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
)";

const char* kResolveFS = R"(#version 410 core
uniform sampler2D uAcc;
uniform int uSS;
uniform float uGain;
uniform vec3 uBg;
out vec4 oCol;
void main() {
    ivec2 o = ivec2(gl_FragCoord.xy) * uSS;
    vec4 s = vec4(0.0);
    for (int sy = uSS - 1; sy >= 0; --sy)
        for (int sx = 0; sx < uSS; ++sx) s += texelFetch(uAcc, o + ivec2(sx, sy), 0);
    s *= 1.0 / float(uSS * uSS);
    oCol = s.w > 1e-6 ? vec4(s.rgb / s.w * uGain, min(s.w, 1.0)) : vec4(uBg * uGain, 0.0);
}
)";

std::string withHeader(const char* a, const char* b = "", const char* c = "") {
    return std::string("#version 410 core\n") + a + b + c;
}

// ------------------------------------------------------------------------------------------------ renderer
class GeoGl {
public:
    GeoGl(Resources& r, const Geometry& g, const GeoRenderOptions& o) : res_(r), g_(g), o_(o) {}
    std::shared_ptr<Image> run();

private:
    void setupView();
    void setupPoints();
    void setupTriangles();
    void addClipLine(const Vec4& ca, const Vec4& cb, Vec4 cola, Vec4 colb, float hw, bool last, LineRole role);
    void addWorldLine(Vec3 a, Vec3 b, Vec4 ca, Vec4 cb, float hw, bool last, LineRole role);
    void setupLines();
    void setupSprites();
    void setupGrid();
    void setupWire();
    void order();
    void fillCorners(const int* tris, int count, Corner* out) const;
    void drawTile(int ox, int oy, int tw, int th, Image& img);
    void drawRun(const Run& run, GLuint progTri, GLuint progLine, GLuint progSprite);

    Resources& res_;
    const Geometry& g_;
    const GeoRenderOptions& o_;
    int w_ = 1, h_ = 1, ss_ = 1, W_ = 1, H_ = 1;
    bool ortho_ = false;
    Mat4 vp_, proj_;
    CameraBasis basis_;
    float pxPerUnit_ = 1;
    std::vector<Vec4> clipP_;
    std::vector<uint8_t> okP_;
    std::vector<int32_t> triV_;
    std::vector<float> triSort_;
    std::vector<uint8_t> triOk_;
    std::vector<Vec3> pointN_, faceN_;
    AttrRef Cd_, Alpha_, uv_, N_;
    std::vector<LineItem> lines_, gridLines_, wireLines_;
    std::vector<SpriteItem> sprites_;
    // Final draw order.
    std::vector<int> drawTris_;
    std::vector<LineInst> drawLines_;
    std::vector<SpriteInst> drawSprites_;
    std::vector<Run> runs_;
    bool textured_ = false;
    // Tile state for the shaders.
    float tile_[4] = {1, 1, 0, 0};
    float origin_[2] = {0, 0};
};

inline void projectClip(const Vec4& c, int W, int H, bool ortho, float& sx, float& sy, float& key, float& q) {
    q = 1.0f / c.w;
    const float nx = c.x * q, ny = c.y * q;
    sx = (nx * 0.5f + 0.5f) * (float)W;
    sy = (0.5f - ny * 0.5f) * (float)H;
    key = ortho ? c.z * q : -q;
}

void GeoGl::setupView() {
    w_ = clampRes(o_.width);
    h_ = clampRes(o_.height);
    ss_ = clampT(o_.supersample, 1, 2);
    while (ss_ > 1 && (w_ * ss_ > 8192 || h_ * ss_ > 8192)) --ss_;
    W_ = w_ * ss_;
    H_ = h_ * ss_;
    const float aspect = (float)w_ / (float)h_;
    Camera cam = o_.camera;
    if (o_.autoFrame) cam = Camera::framing(geometryRenderBounds(g_, o_.sprites), o_.camera, aspect);
    ortho_ = cam.ortho;
    proj_ = cam.projection(aspect);
    vp_ = proj_ * cam.view();
    basis_ = cameraBasis(cam);
    pxPerUnit_ = proj_.at(1, 1) * 0.5f * (float)H_;
}

void GeoGl::setupPoints() {
    const size_t np = g_.pointCount();
    clipP_.resize(np);
    okP_.resize(np);
    parallelFor(0, (int64_t)np, 4096, [&](int64_t b, int64_t e) {
        for (int64_t i = b; i < e; ++i) {
            const Vec3 p = g_.P((size_t)i);
            clipP_[i] = vp_.transform(Vec4(p, 1.0f));
            okP_[i] = finite3(p) && finite4(clipP_[i]);
        }
    });
}

void GeoGl::setupTriangles() {
    g_.triangleVertices(triV_);
    const int64_t nt = (int64_t)triV_.size() / 3;
    Cd_ = findFloatAttr(g_, "Cd");
    Alpha_ = findFloatAttr(g_, "Alpha");
    uv_ = findFloatAttr(g_, "uv");
    N_ = findFloatAttr(g_, "N");
    if (N_.a && N_.a->tupleSize < 3) N_ = {};
    const bool needN = o_.shading == ShadeMode::Lit || o_.shading == ShadeMode::Normals;
    triSort_.resize((size_t)nt);
    triOk_.resize((size_t)nt);
    faceN_.resize((size_t)nt);
    parallelFor(0, nt, 4096, [&](int64_t b, int64_t e) {
        for (int64_t t = b; t < e; ++t) {
            const int p0 = g_.vertexPoint[triV_[t * 3]], p1 = g_.vertexPoint[triV_[t * 3 + 1]], p2 = g_.vertexPoint[triV_[t * 3 + 2]];
            const bool ok = okP_[p0] && okP_[p1] && okP_[p2];
            triOk_[t] = ok;
            const Vec4 &a = clipP_[p0], &bb = clipP_[p1], &c = clipP_[p2];
            triSort_[t] = ortho_ ? (a.z + bb.z + c.z) / 3.0f : (a.w + bb.w + c.w) / 3.0f;
            const Vec3 A = g_.P(p0), B = g_.P(p1), C = g_.P(p2);
            faceN_[t] = normalize(cross(B - A, C - A));
        }
    });
    if (!N_.a && needN) {
        pointN_.assign(g_.pointCount(), Vec3(0));
        for (size_t t = 0; t + 2 < triV_.size(); t += 3) {
            const int p0 = g_.vertexPoint[triV_[t]], p1 = g_.vertexPoint[triV_[t + 1]], p2 = g_.vertexPoint[triV_[t + 2]];
            const Vec3 a = g_.P(p0), b = g_.P(p1), c = g_.P(p2);
            if (!finite3(a) || !finite3(b) || !finite3(c)) continue;
            const Vec3 n = cross(b - a, c - a);
            pointN_[p0] += n;
            pointN_[p1] += n;
            pointN_[p2] += n;
        }
        for (Vec3& n : pointN_) n = normalize(n);
    }
}

void GeoGl::fillCorners(const int* tris, int count, Corner* out) const {
    const bool needN = o_.shading == ShadeMode::Lit || o_.shading == ShadeMode::Normals;
    parallelFor(0, count, 2048, [&](int64_t b, int64_t e) {
        for (int64_t k = b; k < e; ++k) {
            const int t = tris[k];
            const Vec3 fn = faceN_[t];
            for (int c = 0; c < 3; ++c) {
                const int vtx = triV_[(size_t)t * 3 + c];
                const int pt = g_.vertexPoint[vtx];
                Corner& o = out[k * 3 + c];
                const Vec3 p = g_.P(pt);
                o.p[0] = p.x; o.p[1] = p.y; o.p[2] = p.z;
                Vec3 cd(1.0f);
                float a = 1.0f;
                Vec2 tc(0.0f);
                if (Cd_.a) cd = attrColor(Cd_.a, Cd_.index(g_, vtx));
                if (Alpha_.a) a = Alpha_.a->getFloat(Alpha_.index(g_, vtx));
                if (uv_.a) tc = uv_.a->getVec2(uv_.index(g_, vtx));
                o.c[0] = cd.x; o.c[1] = cd.y; o.c[2] = cd.z; o.c[3] = a;
                o.uv[0] = tc.x; o.uv[1] = tc.y;
                Vec3 n(0);
                if (N_.a) n = N_.a->getVec3(N_.index(g_, vtx));
                else if (needN) n = pointN_[pt];
                o.n[0] = n.x; o.n[1] = n.y; o.n[2] = n.z;
                o.fn[0] = fn.x; o.fn[1] = fn.y; o.fn[2] = fn.z;
                o.pad = 0;
            }
        }
    });
}

void GeoGl::addClipLine(const Vec4& ca, const Vec4& cb, Vec4 cola, Vec4 colb, float hw, bool last, LineRole role) {
    if (!finite4(ca) || !finite4(cb)) return;
    float t0, t1;
    if (!clipSegment(ca, cb, t0, t1)) return;
    const Vec4 a = lerp(ca, cb, t0), b = lerp(ca, cb, t1);
    LineItem l;
    LineInst& L = l.inst;
    projectClip(a, W_, H_, ortho_, L.x0, L.y0, L.z0, L.q0);
    projectClip(b, W_, H_, ortho_, L.x1, L.y1, L.z1, L.q1);
    const Vec4 c0 = lerp(cola, colb, t0), c1 = lerp(cola, colb, t1);
    std::memcpy(L.c0, &c0, sizeof L.c0);
    std::memcpy(L.c1, &c1, sizeof L.c1);
    L.hw = hw;
    L.last = (last || t1 < 1.0f) ? 1.0f : 0.0f;
    L.role = (float)(int)role;
    L.pad = 0;
    l.role = role;
    l.sort = 0.5f * ((ortho_ ? a.z : a.w) + (ortho_ ? b.z : b.w));
    const float pad = hw + 1.0f;
    const int bx0 = (int)std::max(0.0f, std::floor(std::min(L.x0, L.x1) - pad));
    const int by0 = (int)std::max(0.0f, std::floor(std::min(L.y0, L.y1) - pad));
    const int bx1 = (int)std::min((float)W_ - 1, std::ceil(std::max(L.x0, L.x1) + pad));
    const int by1 = (int)std::min((float)H_ - 1, std::ceil(std::max(L.y0, L.y1) + pad));
    if (bx0 > bx1 || by0 > by1) return;
    const float dx = L.x1 - L.x0, dy = L.y1 - L.y0;
    if (dx * dx + dy * dy < 1e-8f) return;
    L.bx0 = (float)bx0; L.by0 = (float)by0; L.bx1 = (float)bx1; L.by1 = (float)by1;
    switch (role) {
        case LineRole::Geo: lines_.push_back(l); break;
        case LineRole::Grid: gridLines_.push_back(l); break;
        case LineRole::Wire: wireLines_.push_back(l); break;
    }
}

void GeoGl::addWorldLine(Vec3 a, Vec3 b, Vec4 ca, Vec4 cb, float hw, bool last, LineRole role) {
    if (!finite3(a) || !finite3(b)) return;
    addClipLine(vp_.transform(Vec4(a, 1)), vp_.transform(Vec4(b, 1)), ca, cb, hw, last, role);
}

void GeoGl::setupLines() {
    if (g_.polylineCount() == 0) return;
    const AttrRef Cd = findFloatAttr(g_, "Cd"), Alpha = findFloatAttr(g_, "Alpha"), width = findFloatAttr(g_, "width");
    const float baseHw = std::max(0.0f, o_.lineWidth) * 0.5f * (float)ss_;
    auto color = [&](int vtx) {
        Vec4 c(1, 1, 1, 1);
        if (Cd.a) { const Vec3 v = attrColor(Cd.a, Cd.index(g_, vtx)); c.x = v.x; c.y = v.y; c.z = v.z; }
        if (Alpha.a) c.w = Alpha.a->getFloat(Alpha.index(g_, vtx));
        if (o_.shading == ShadeMode::Normals) c = Vec4(-basis_.fwd * 0.5f + Vec3(0.5f), c.w);
        return c;
    };
    for (size_t r = 0; r < g_.primCount(); ++r) {
        if (g_.primClosed[r]) continue;
        const int s = g_.primVertexStart(r), n = g_.primVertexCount(r);
        for (int k = 0; k + 1 < n; ++k) {
            const int va = s + k, vb = s + k + 1;
            const int pa = g_.vertexPoint[va], pb = g_.vertexPoint[vb];
            if (!okP_[pa] || !okP_[pb]) continue;
            float wmul = 1.0f;
            if (width.a) wmul = 0.5f * (width.a->getFloat(width.index(g_, va)) + width.a->getFloat(width.index(g_, vb)));
            if (!(wmul > 0)) continue;
            addClipLine(clipP_[pa], clipP_[pb], color(va), color(vb), baseHw * wmul, k + 2 == n, LineRole::Geo);
        }
    }
}

void GeoGl::setupSprites() {
    const size_t np = g_.pointCount();
    std::vector<uint8_t> used(np, 0);
    for (int32_t p : g_.vertexPoint)
        if (p >= 0 && (size_t)p < np) used[p] = 1;
    std::vector<int> loose;
    for (size_t i = 0; i < np; ++i)
        if (!used[i] && okP_[i]) loose.push_back((int)i);
    if (loose.empty()) return;
    const Attribute* Cd = g_.points.find("Cd");
    const Attribute* Alpha = g_.points.find("Alpha");
    const Attribute* pscale = g_.points.find("pscale");
    if (Cd && (Cd->type != AttribType::Float || Cd->f.empty())) Cd = nullptr;
    if (Alpha && (Alpha->type != AttribType::Float || Alpha->f.empty())) Alpha = nullptr;
    if (pscale && (pscale->type != AttribType::Float || pscale->f.empty())) pscale = nullptr;
    const bool textured = o_.sprites && o_.texture && !o_.texture->empty() && o_.shading != ShadeMode::UV && o_.shading != ShadeMode::Normals;
    textured_ = textured_ || textured;
    std::vector<SpriteItem> all(loose.size());
    std::vector<uint8_t> keep(loose.size(), 0);
    parallelFor(0, (int64_t)loose.size(), 4096, [&](int64_t b, int64_t e) {
        for (int64_t k = b; k < e; ++k) {
            const int i = loose[k];
            const Vec4& c = clipP_[i];
            if (planeDist(c, 0) < 0 || planeDist(c, 1) < 0) continue;
            SpriteItem s;
            SpriteInst& S = s.inst;
            float q;
            projectClip(c, W_, H_, ortho_, S.cx, S.cy, S.z, q);
            bool hard;
            if (o_.sprites) {
                const float ps = pscale ? pscale->getFloat(i) : kDefaultPscale;
                if (!(ps > 0)) continue;
                S.r = ps * pxPerUnit_ * q;
                hard = false;
            } else {
                S.r = std::max(0.0f, o_.pointSize) * (float)ss_;
                hard = true;
            }
            if (!std::isfinite(S.r) || !(S.r > 0)) continue;
            Vec4 col(1, 1, 1, 1);
            if (Cd) { const Vec3 v = attrColor(Cd, i); col.x = v.x; col.y = v.y; col.z = v.z; }
            if (Alpha) col.w = Alpha->getFloat(i);
            if (o_.shading == ShadeMode::Normals) col = Vec4(-basis_.fwd * 0.5f + Vec3(0.5f), col.w);
            std::memcpy(S.col, &col, sizeof S.col);
            S.hard = hard ? 1.0f : 0.0f;
            S.textured = textured ? 1.0f : 0.0f;
            S.pad0 = S.pad1 = 0;
            s.sort = ortho_ ? c.z : c.w;
            const float pad = std::max(S.r, 0.75f) + 1.0f;
            if (!(std::abs(S.cx) < 1e7f && std::abs(S.cy) < 1e7f)) continue;
            const int bx0 = (int)std::max(0.0f, std::floor(S.cx - pad));
            const int by0 = (int)std::max(0.0f, std::floor(S.cy - pad));
            const int bx1 = (int)std::min((float)W_ - 1, std::ceil(S.cx + pad));
            const int by1 = (int)std::min((float)H_ - 1, std::ceil(S.cy + pad));
            if (bx0 > bx1 || by0 > by1) continue;
            S.bx0 = (float)bx0; S.by0 = (float)by0; S.bx1 = (float)bx1; S.by1 = (float)by1;
            all[k] = s;
            keep[k] = 1;
        }
    });
    for (size_t k = 0; k < loose.size(); ++k)
        if (keep[k]) sprites_.push_back(all[k]);
}

void GeoGl::setupGrid() {
    if (!o_.showGrid) return;
    Vec3 centre = o_.camera.target;
    if (o_.autoFrame) {
        const BBox b = geometryRenderBounds(g_, o_.sprites);
        if (b.valid()) centre = b.center();
    }
    if (!finite3(centre)) centre = Vec3(0);
    const Vec3 eye = basis_.pos;
    const float dist = finite3(eye) ? length(eye - centre) : 5.0f;
    const int half = clampT((int)std::ceil(std::max(10.0f, dist * 2.0f)), 10, 100);
    const float cx = std::round(centre.x), cz = std::round(centre.z);
    const float hw = 0.5f * (float)ss_;
    const Vec4 gc(0.30f, 0.30f, 0.33f, 1.0f);
    for (int i = -half; i <= half; ++i) {
        const float x = cx + (float)i, z = cz + (float)i;
        if (x != 0.0f) addWorldLine(Vec3(x, 0, cz - half), Vec3(x, 0, cz + half), gc, gc, hw, true, LineRole::Grid);
        if (z != 0.0f) addWorldLine(Vec3(cx - half, 0, z), Vec3(cx + half, 0, z), gc, gc, hw, true, LineRole::Grid);
    }
    const Vec4 red(0.85f, 0.15f, 0.12f, 1.0f), blue(0.15f, 0.35f, 0.9f, 1.0f);
    addWorldLine(Vec3(cx - half, 0, 0), Vec3(cx + half, 0, 0), red, red, hw * 1.5f, true, LineRole::Grid);
    addWorldLine(Vec3(0, 0, cz - half), Vec3(0, 0, cz + half), blue, blue, hw * 1.5f, true, LineRole::Grid);
}

void GeoGl::setupWire() {
    if (!o_.wireframe) return;
    std::vector<std::pair<int, int>> edges;
    for (size_t r = 0; r < g_.primCount(); ++r) {
        if (!g_.primClosed[r]) continue;
        const int s = g_.primVertexStart(r), n = g_.primVertexCount(r);
        if (n < 2) continue;
        for (int k = 0; k < n; ++k) {
            const int a = g_.vertexPoint[s + k], b = g_.vertexPoint[s + (k + 1) % n];
            if (a == b) continue;
            edges.emplace_back(std::min(a, b), std::max(a, b));
        }
    }
    std::sort(edges.begin(), edges.end());
    edges.erase(std::unique(edges.begin(), edges.end()), edges.end());
    const Vec4 wc(1.0f, 0.82f, 0.35f, 0.9f);
    const float hw = 0.5f * (float)ss_;
    for (const auto& [a, b] : edges)
        if (okP_[a] && okP_[b]) addClipLine(clipP_[a], clipP_[b], wc, wc, hw, true, LineRole::Wire);
}

void GeoGl::order() {
    auto addTris = [&](const std::vector<int>& list) {
        if (list.empty()) return;
        runs_.push_back({Pass::Tris, (int)drawTris_.size(), (int)list.size(), LineRole::Geo});
        drawTris_.insert(drawTris_.end(), list.begin(), list.end());
    };
    auto addLines = [&](const std::vector<LineItem>& list, LineRole role, bool depthToo) {
        if (list.empty()) return;
        const int start = (int)drawLines_.size();
        for (const LineItem& l : list) drawLines_.push_back(l.inst);
        runs_.push_back({Pass::LinesColor, start, (int)list.size(), role});
        if (depthToo) runs_.push_back({Pass::LinesDepth, start, (int)list.size(), role});
    };
    std::vector<int> spriteOrder(sprites_.size());
    for (size_t i = 0; i < spriteOrder.size(); ++i) spriteOrder[i] = (int)i;
    std::stable_sort(spriteOrder.begin(), spriteOrder.end(), [&](int a, int b) { return sprites_[a].sort > sprites_[b].sort; });
    auto addSprites = [&](bool depthToo) {
        if (sprites_.empty()) return;
        const int start = (int)drawSprites_.size();
        for (int i : spriteOrder) drawSprites_.push_back(sprites_[i].inst);
        runs_.push_back({Pass::SpritesColor, start, (int)spriteOrder.size(), LineRole::Geo});
        if (depthToo) runs_.push_back({Pass::SpritesDepth, start, (int)spriteOrder.size(), LineRole::Geo});
    };
    std::vector<int> tris;
    for (size_t t = 0; t < triOk_.size(); ++t)
        if (triOk_[t]) tris.push_back((int)t);

    if (o_.blend == BlendMode::Opaque) {
        addTris(tris);
        // The CPU lets each opaque line write depth as it is drawn, so a nearer line hides a farther one
        // whatever their order. The GPU's colour pass does not see those writes; drawing the lines back to
        // front gives the same picture except at equal depths and anti-aliased edges.
        std::vector<LineItem> sorted = lines_;
        std::stable_sort(sorted.begin(), sorted.end(), [](const LineItem& a, const LineItem& b) { return a.sort > b.sort; });
        addLines(sorted, LineRole::Geo, true);
        addSprites(true);
        addLines(gridLines_, LineRole::Grid, false);
    } else {
        addLines(gridLines_, LineRole::Grid, false);
        if (o_.blend == BlendMode::Alpha) {
            // One stable back-to-front sort over triangles, lines and sprites (push order as the CPU).
            std::vector<ItemRef> items;
            items.reserve(tris.size() + lines_.size() + sprites_.size());
            for (int t : tris) items.push_back({Kind::Tri, t});
            for (size_t i = 0; i < lines_.size(); ++i) items.push_back({Kind::Line, (int)i});
            for (size_t i = 0; i < sprites_.size(); ++i) items.push_back({Kind::Sprite, (int)i});
            auto key = [&](const ItemRef& r) {
                switch (r.kind) {
                    case Kind::Tri: return triSort_[r.idx];
                    case Kind::Line: return lines_[r.idx].sort;
                    default: return sprites_[r.idx].sort;
                }
            };
            std::stable_sort(items.begin(), items.end(), [&](const ItemRef& a, const ItemRef& b) { return key(a) > key(b); });
            for (size_t i = 0; i < items.size();) {
                size_t j = i;
                while (j < items.size() && items[j].kind == items[i].kind) ++j;
                const Kind k = items[i].kind;
                if (k == Kind::Tri) {
                    const int start = (int)drawTris_.size();
                    for (size_t m = i; m < j; ++m) drawTris_.push_back(items[m].idx);
                    runs_.push_back({Pass::Tris, start, (int)(j - i), LineRole::Geo});
                } else if (k == Kind::Line) {
                    const int start = (int)drawLines_.size();
                    for (size_t m = i; m < j; ++m) drawLines_.push_back(lines_[items[m].idx].inst);
                    runs_.push_back({Pass::LinesColor, start, (int)(j - i), LineRole::Geo});
                } else {
                    const int start = (int)drawSprites_.size();
                    for (size_t m = i; m < j; ++m) drawSprites_.push_back(sprites_[items[m].idx].inst);
                    runs_.push_back({Pass::SpritesColor, start, (int)(j - i), LineRole::Geo});
                }
                i = j;
            }
        } else {
            addTris(tris);
            addLines(lines_, LineRole::Geo, false);
            addSprites(false);
        }
    }
    addLines(wireLines_, LineRole::Wire, false);
}

constexpr int kTriChunk = 65536;     // triangles per upload
constexpr int kInstChunk = 131072;   // line / sprite instances per upload

void GeoGl::drawRun(const Run& run, GLuint progTri, GLuint progLine, GLuint progSprite) {
    const bool opaque = o_.blend == BlendMode::Opaque;
    auto modeBlend = [&] {
        if (o_.blend == BlendMode::Additive) blendAdditive();
        else blendOver();
    };
    const GLuint buf = res_.buffer(0);
    glBindBuffer(GL_ARRAY_BUFFER, buf);
    if (run.pass == Pass::Tris) {
        glUseProgram(progTri);
        if (opaque) {
            blendNone();
            glEnable(GL_DEPTH_TEST);
            glDepthFunc(GL_LESS);
            glDepthMask(GL_TRUE);
        } else {
            modeBlend();
            glDisable(GL_DEPTH_TEST);
            glDepthMask(GL_FALSE);
        }
        if (!o_.doubleSided) {
            glEnable(GL_CULL_FACE);
            glCullFace(GL_BACK);
            glFrontFace(GL_CCW);
        }
        std::vector<Corner> corners((size_t)std::min(run.count, kTriChunk) * 3);
        for (int s = 0; s < run.count; s += kTriChunk) {
            const int n = std::min(kTriChunk, run.count - s);
            fillCorners(drawTris_.data() + run.start + s, n, corners.data());
            glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)((size_t)n * 3 * sizeof(Corner)), nullptr, GL_STREAM_DRAW);
            glBufferSubData(GL_ARRAY_BUFFER, 0, (GLsizeiptr)((size_t)n * 3 * sizeof(Corner)), corners.data());
            const GLsizei st = sizeof(Corner);
            glEnableVertexAttribArray(0); glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, st, (void*)offsetof(Corner, p));
            glEnableVertexAttribArray(1); glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, st, (void*)offsetof(Corner, c));
            glEnableVertexAttribArray(2); glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, st, (void*)offsetof(Corner, uv));
            glEnableVertexAttribArray(3); glVertexAttribPointer(3, 3, GL_FLOAT, GL_FALSE, st, (void*)offsetof(Corner, n));
            glEnableVertexAttribArray(4); glVertexAttribPointer(4, 3, GL_FLOAT, GL_FALSE, st, (void*)offsetof(Corner, fn));
            for (int a = 0; a < 5; ++a) glVertexAttribDivisor(a, 0);
            glDrawArrays(GL_TRIANGLES, 0, n * 3);
        }
        glDisable(GL_CULL_FACE);
        for (int a = 0; a < 5; ++a) glDisableVertexAttribArray(a);
        return;
    }
    const bool isLine = run.pass == Pass::LinesColor || run.pass == Pass::LinesDepth;
    const bool depthPass = run.pass == Pass::LinesDepth || run.pass == Pass::SpritesDepth;
    const GLuint prog = isLine ? progLine : progSprite;
    glUseProgram(prog);
    glUniform1i(glGetUniformLocation(prog, "uDepthPass"), depthPass ? 1 : 0);
    // State: depth only matters in opaque mode (the CPU never writes depth otherwise).
    if (opaque) {
        glEnable(GL_DEPTH_TEST);
        glDepthFunc(isLine && run.role == LineRole::Wire ? GL_LEQUAL : GL_LESS);
        glDepthMask(depthPass ? GL_TRUE : GL_FALSE);
    } else {
        glDisable(GL_DEPTH_TEST);
        glDepthMask(GL_FALSE);
    }
    if (depthPass) {
        glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
        blendNone();
    } else if (isLine && run.role != LineRole::Geo) {
        blendOver();
    } else {
        modeBlend();
    }
    const int vec4s = isLine ? 6 : 4;
    const size_t stride = isLine ? sizeof(LineInst) : sizeof(SpriteInst);
    const char* base = isLine ? (const char*)(drawLines_.data() + run.start) : (const char*)(drawSprites_.data() + run.start);
    for (int s = 0; s < run.count; s += kInstChunk) {
        const int n = std::min(kInstChunk, run.count - s);
        glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(n * stride), nullptr, GL_STREAM_DRAW);
        glBufferSubData(GL_ARRAY_BUFFER, 0, (GLsizeiptr)(n * stride), base + (size_t)s * stride);
        for (int a = 0; a < vec4s; ++a) {
            glEnableVertexAttribArray(a);
            glVertexAttribPointer(a, 4, GL_FLOAT, GL_FALSE, (GLsizei)stride, (void*)(size_t)(a * 16));
            glVertexAttribDivisor(a, 1);
        }
        glDrawArraysInstanced(GL_TRIANGLE_STRIP, 0, 4, n);
    }
    for (int a = 0; a < vec4s; ++a) {
        glVertexAttribDivisor(a, 0);
        glDisableVertexAttribArray(a);
    }
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
}

void GeoGl::drawTile(int ox, int oy, int tw, int th, Image& img) {
    const int X0 = ox * ss_, Y0 = oy * ss_, TW = tw * ss_, TH = th * ss_;
    const int Ygl0 = H_ - Y0 - TH;
    const float sx = (float)W_ / (float)TW, sy = (float)H_ / (float)TH;
    tile_[0] = sx;
    tile_[1] = sy;
    tile_[2] = -((2.0f * X0 + TW) / (float)W_ - 1.0f) * sx;
    tile_[3] = -((2.0f * Ygl0 + TH) / (float)H_ - 1.0f) * sy;
    origin_[0] = (float)X0;
    origin_[1] = (float)Ygl0;

    const std::string commonVS = std::string("#version 410 core\n") + kQuadVS;
    const GLuint progTri = res_.program("geo.tri", kTriVS, withHeader(kCommonFS, kTriFS).c_str());
    const GLuint progLine = res_.program("geo.line", (commonVS + kLineVS).c_str(), withHeader(kDepthFS, kLineFS).c_str());
    const GLuint progSprite = res_.program("geo.sprite", (commonVS + kSpriteVS).c_str(), withHeader(kCommonFS, kSpriteFS).c_str());

    // Shared uniforms.
    const Vec3 L0 = normalize(-o_.lightDir);
    const Vec3 L = length(L0) < 0.5f ? Vec3(0, 1, 0) : L0;
    const int shade = (int)o_.shading;
    const bool triTex = o_.texture && !o_.texture->empty();
    const GLuint tex = (triTex || textured_) ? res_.image2D(0, o_.texture->data.data(), o_.texture->width, o_.texture->height) : 0;
    for (GLuint p : {progTri, progLine, progSprite}) {
        glUseProgram(p);
        glUniform4fv(glGetUniformLocation(p, "uTile"), 1, tile_);
        glUniform2f(glGetUniformLocation(p, "uFull"), (float)W_, (float)H_);
        glUniform2f(glGetUniformLocation(p, "uOrigin"), origin_[0], origin_[1]);
        glUniform1i(glGetUniformLocation(p, "uOrtho"), ortho_ ? 1 : 0);
        glUniform1f(glGetUniformLocation(p, "uP22"), proj_.at(2, 2));
        glUniform1f(glGetUniformLocation(p, "uP23"), proj_.at(2, 3));
        glUniform1i(glGetUniformLocation(p, "uShade"), shade);
        glUniform1i(glGetUniformLocation(p, "uTexture"), 0);
    }
    glUseProgram(progTri);
    glUniformMatrix4fv(glGetUniformLocation(progTri, "uVP"), 1, GL_FALSE, vp_.m);
    glUniform1i(glGetUniformLocation(progTri, "uOpaque"), o_.blend == BlendMode::Opaque ? 1 : 0);
    glUniform1i(glGetUniformLocation(progTri, "uHasN"), N_.a ? 1 : 0);
    glUniform1i(glGetUniformLocation(progTri, "uTex"), triTex && shade <= 1 ? 1 : 0);
    glUniform3f(glGetUniformLocation(progTri, "uL"), L.x, L.y, L.z);
    glUniform1f(glGetUniformLocation(progTri, "uAmb"), o_.ambient);

    // (Allocating a target binds its colour texture, so the input texture is bound afterwards.)
    RenderTarget& acc = res_.target(kSlotGeoAccum, TW, TH, GL_RGBA32F, true);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, tex);
    glBindFramebuffer(GL_FRAMEBUFFER, acc.fbo);
    glViewport(0, 0, TW, TH);
    const float bgA = saturate(o_.background.w);
    glClearColor(o_.background.x * bgA, o_.background.y * bgA, o_.background.z * bgA, bgA);
    glClearDepth(1.0);
    glDepthMask(GL_TRUE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glBindVertexArray(res_.vao());
    for (const Run& r : runs_) {
        if (tex) {
            const GLint wrap = r.pass == Pass::Tris ? GL_REPEAT : GL_CLAMP_TO_EDGE;
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, wrap);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wrap);
        }
        drawRun(r, progTri, progLine, progSprite);
    }
    checkGl("geometry draw");

    // Resolve: box filter, un-premultiply, exposure.
    RenderTarget& out = res_.target(kSlotGeoResolve, tw, th, GL_RGBA32F, false);
    const GLuint progResolve = res_.program("geo.resolve", kFullVS, kResolveFS);
    glBindFramebuffer(GL_FRAMEBUFFER, out.fbo);
    glViewport(0, 0, tw, th);
    glDisable(GL_DEPTH_TEST);
    glDepthMask(GL_FALSE);
    blendNone();
    glUseProgram(progResolve);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, acc.color);
    glUniform1i(glGetUniformLocation(progResolve, "uAcc"), 0);
    glUniform1i(glGetUniformLocation(progResolve, "uSS"), ss_);
    const float gain = std::exp2(std::isfinite(o_.exposure) ? clampT(o_.exposure, -32.0f, 32.0f) : 0.0f);
    glUniform1f(glGetUniformLocation(progResolve, "uGain"), gain);
    glUniform3f(glGetUniformLocation(progResolve, "uBg"), o_.background.x, o_.background.y, o_.background.z);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, out.fbo);
    readPixelsFlipped(tw, th, img.data.data(), img.width, ox, oy);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

std::shared_ptr<Image> GeoGl::run() {
    setupView();
    setupPoints();
    setupTriangles();
    setupLines();
    setupSprites();
    setupGrid();
    setupWire();
    order();
    auto img = std::make_shared<Image>(w_, h_);
    const int tileOut = std::max(1, kMaxTile / ss_);
    for (int oy = 0; oy < h_; oy += tileOut)
        for (int ox = 0; ox < w_; ox += tileOut) drawTile(ox, oy, std::min(tileOut, w_ - ox), std::min(tileOut, h_ - oy), *img);
    glUseProgram(0);
    glBindVertexArray(0);
    return img;
}

} // namespace

std::shared_ptr<Image> renderGeometryGl(Resources& res, const Geometry& geo, const GeoRenderOptions& opt) {
    GeoGl r(res, geo, opt);
    return r.run();
}

} // namespace vfx::gpu
#endif

// CPU reference renderer for scenes (complete effects). Spec: docs/spec/19-effect-preview.md §4
// (REQ-FX-001 .. 016). The semantics written down there are what a GPU implementation must match.
//
// Pipeline:
//  1. setup        (parallel per item block) mesh triangles and sprite quads -> world-space vertices with
//                  P, N, uv, colour; clipped against near / far / guard band, projected, edge functions
//                  set up. Each screen triangle ("prim") carries its item, texture LODs and sort key.
//                  Ribbon quads come from core/ribbon.h (docs/spec/23-ribbons.md §3), shared with the GPU.
//  2. order        opaque prims in submission order; translucent prims sorted by (sortPriority asc,
//                  view depth desc, submission index asc). Prims are binned to 32 x 32 tiles in order.
//  3. opaque pass  (parallel per tile) depth-tested, alpha-tested (0.5) shading into an HDR premultiplied
//                  accumulator initialised with the background; linear view depth is kept.
//  4. grid         (optional viewport helper) depth-tested lines.
//  5. translucent  (parallel per tile) the opaque result is copied (refraction source), then translucent
//                  prims are shaded and blended in sorted order, depth tested against the opaque depth
//                  (no depth writes), with depth fade and refraction.
//  6. resolve      2 x 2 box filter of the premultiplied accumulator (supersampling).
//  7. post         exposure -> bloom (threshold, Gaussian) -> tone map on straight colour -> straight alpha.
// Every tile is owned by one task, so the result is bit-identical for any thread count.
#include "core/parallel.h"
#include "core/ribbon.h"
#include "render/impact_post.h"
#include "render/render.h"
#include "render/render_internal.h"
#include "render/scene_decal.h"
#include "render/scene_volume_pass.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <mutex>
#include <unordered_map>

namespace vfx {
namespace {

constexpr int kTile = 32;
constexpr float kGuard = 8.0f;
constexpr float kDefaultPscale = 0.05f;

inline bool finite3(Vec3 p) { return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z); }
inline bool finite4(const Vec4& p) { return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z) && std::isfinite(p.w); }

// Erosion edge band for `d` = e - threshold (>= 0 where the texel survives) and edge width `w` > 0:
// soft fades the edge colour out across w, hard (toon dissolve) is a solid band d < w.
inline float erosionEdgeBand(float d, float w, bool hard) { return hard ? (d < w ? 1.0f : 0.0f) : (1.0f - saturate(d / w)); }

using Clock = std::chrono::steady_clock;
inline double msSince(Clock::time_point t0) { return std::chrono::duration<double, std::milli>(Clock::now() - t0).count(); }

// ------------------------------------------------------------------------------------------------ mip chains
// Box-filtered mip levels per texture, cached across renders (keyed by the image, checked by weak_ptr).

struct MipChain {
    std::weak_ptr<const Image> src;
    std::vector<ImagePtr> levels;
};
std::mutex gMipMutex;
std::unordered_map<const Image*, MipChain> gMips;

std::vector<ImagePtr> mipsFor(const ImagePtr& img) {
    if (!img || img->empty()) return {};
    {
        std::lock_guard<std::mutex> lock(gMipMutex);
        auto it = gMips.find(img.get());
        if (it != gMips.end() && it->second.src.lock() == img) return it->second.levels;
    }
    std::vector<ImagePtr> levels{img};
    while (levels.back()->width > 1 || levels.back()->height > 1) {
        const Image& prev = *levels.back();
        levels.push_back(std::make_shared<Image>(prev.resized(std::max(1, prev.width / 2), std::max(1, prev.height / 2))));
        if (levels.size() > 14) break;
    }
    std::lock_guard<std::mutex> lock(gMipMutex);
    if (gMips.size() > 256)
        for (auto it = gMips.begin(); it != gMips.end();) it = it->second.src.expired() ? gMips.erase(it) : std::next(it);
    gMips[img.get()] = MipChain{img, levels};
    return levels;
}

struct Tex {
    std::vector<ImagePtr> mips;
    bool ok() const { return !mips.empty(); }
    int w() const { return mips.empty() ? 0 : mips[0]->width; }
    int h() const { return mips.empty() ? 0 : mips[0]->height; }
    const Image& level(int lod) const { return *mips[(size_t)clampT(lod, 0, (int)mips.size() - 1)]; }
    Vec4 sample(Vec2 uv, int lod, WrapMode wrap) const { return level(lod).sample(uv.x, uv.y, wrap, FilterMode::Bilinear); }
    // Cell `cell` of a cols x rows atlas at local uv; local uv is clamped half a texel inside the cell
    // (sprites) or wrapped first (meshes) so neighbouring cells never bleed in.
    Vec4 cell(int cols, int rows, int cellIndex, Vec2 luv, int lod, bool wrapLocal) const {
        const Image& im = level(lod);
        if (wrapLocal) luv = Vec2(fract(luv.x), fract(luv.y));
        const float cw = (float)im.width / (float)cols, ch = (float)im.height / (float)rows;
        const float mx = std::min(0.5f, 0.5f / std::max(cw, 1e-6f)), my = std::min(0.5f, 0.5f / std::max(ch, 1e-6f));
        luv.x = clampT(luv.x, mx, 1.0f - mx);
        luv.y = clampT(luv.y, my, 1.0f - my);
        const int c = cellIndex % cols, r = cellIndex / cols;
        return im.sample(((float)c + luv.x) / (float)cols, ((float)r + luv.y) / (float)rows, WrapMode::Clamp, FilterMode::Bilinear);
    }
};

// Flipbook lookup (docs/spec/19 §4.3): frame f -> cells i0 = floor(f) mod n, i1 = i0 + 1 mod n, t = frac(f).
Vec4 sampleFlipbook(const Tex& tex, const Tex* mv, float mvScale, int cols, int rows, float frame, bool blend, Vec2 luv, int lod,
                    bool wrapLocal) {
    const int n = cols * rows;
    if (n <= 1) return wrapLocal ? tex.sample(luv, lod, WrapMode::Repeat) : tex.cell(1, 1, 0, luv, lod, false);
    if (!std::isfinite(frame)) frame = 0;
    const float f0 = std::floor(frame);
    const float t = frame - f0;
    const int i0 = wrapi((int)std::fmod(f0, (float)n), n);
    if (!blend || t <= 0.0f) return tex.cell(cols, rows, i0, luv, lod, wrapLocal);
    const int i1 = (i0 + 1) % n;
    if (mv && mv->ok() && mvScale != 0.0f) {
        // Same rule as img.subuv and UE's flipbook motion-vector blending: warp cell i0 forward along its
        // vectors and cell i1 backward along its own, then cross-fade.
        const Vec4 m0 = mv->cell(cols, rows, i0, luv, lod, wrapLocal), m1 = mv->cell(cols, rows, i1, luv, lod, wrapLocal);
        const Vec2 d0((m0.x - 0.5f) * 2.0f * mvScale, (m0.y - 0.5f) * 2.0f * mvScale);
        const Vec2 d1((m1.x - 0.5f) * 2.0f * mvScale, (m1.y - 0.5f) * 2.0f * mvScale);
        const Vec4 a = tex.cell(cols, rows, i0, luv - d0 * t, lod, wrapLocal);
        const Vec4 b = tex.cell(cols, rows, i1, luv + d1 * (1.0f - t), lod, wrapLocal);
        return lerp(a, b, t);
    }
    return lerp(tex.cell(cols, rows, i0, luv, lod, wrapLocal), tex.cell(cols, rows, i1, luv, lod, wrapLocal), t);
}

// Flow map (docs/spec/27-flowmap.md §4): the offset F and the two phases at surface uv. The targeted texture is
// sampled at uv' - F * p0 and uv' - F * p1 and the two lookups are blended by w (continuous at both phase wraps).
struct FlowSample {
    Vec2 F{0, 0};
    float p0 = 0, p1 = 0, w = 0;
};
FlowSample flowAt(const Tex& t, const SceneMaterial& m, Vec2 uv, int lod) {
    const Vec4 s = t.sample(uv * m.flowUvScale + m.flowUvOffset, lod, WrapMode::Repeat);
    FlowSample f;
    f.F = Vec2((s.x - 0.5f) * 2.0f, (s.y - 0.5f) * 2.0f) * m.flowStrength;
    const float c = m.flowPhase + m.flowPhaseNoise * s.z;
    f.p0 = fract(c);
    f.p1 = fract(c + 0.5f);
    f.w = std::abs(2.0f * f.p0 - 1.0f);
    return f;
}

// ------------------------------------------------------------------------------------------------ clipping

struct SV { // vertex: clip position + world-space attributes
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

// ------------------------------------------------------------------------------------------------ prims

struct Prim {
    double A[3], B[3], C[3];
    double invArea;
    float q[3];  // 1 / w per corner
    float vd[3]; // linear view depth per corner
    Vec3 p[3], n[3];
    Vec2 uv[3];
    Vec4 col[3];
    int item;
    int bx0, by0, bx1, by1;
    float frame;       // flipbook frame (sprites: per point; meshes: material.frame)
    float depth;       // sort depth (view depth of the sprite centre / triangle centroid)
    int8_t lod[4];     // base (and six-way), motion vectors, erosion, distortion
    int8_t lodFlow = 0; // flow map (docs/spec/27)
    bool front;
    bool sprite;
};

bool setupEdges(Prim& t, const float* x, const float* y, int W, int H) {
    double sx[3], sy[3];
    for (int k = 0; k < 3; ++k) { sx[k] = x[k]; sy[k] = y[k]; }
    for (int k = 0; k < 3; ++k) {
        const int a = (k + 1) % 3, b = (k + 2) % 3;
        t.A[k] = sy[a] - sy[b];
        t.B[k] = sx[b] - sx[a];
        t.C[k] = sx[a] * sy[b] - sx[b] * sy[a];
    }
    const double area = (sx[1] - sx[0]) * (sy[2] - sy[0]) - (sx[2] - sx[0]) * (sy[1] - sy[0]);
    if (!(std::abs(area) > 1e-10) || !std::isfinite(area)) return false;
    t.front = area < 0; // screen y points down: counter-clockwise (front) has negative area
    const double s = area < 0 ? -1.0 : 1.0;
    for (int k = 0; k < 3; ++k) { t.A[k] *= s; t.B[k] *= s; t.C[k] *= s; }
    t.invArea = 1.0 / std::abs(area);
    const double minx = std::min(sx[0], std::min(sx[1], sx[2])), maxx = std::max(sx[0], std::max(sx[1], sx[2]));
    const double miny = std::min(sy[0], std::min(sy[1], sy[2])), maxy = std::max(sy[0], std::max(sy[1], sy[2]));
    t.bx0 = (int)std::max(0.0, std::ceil(minx - 0.5));
    t.by0 = (int)std::max(0.0, std::ceil(miny - 0.5));
    t.bx1 = (int)std::min((double)W - 1, std::floor(maxx - 0.5));
    t.by1 = (int)std::min((double)H - 1, std::floor(maxy - 0.5));
    return t.bx0 <= t.bx1 && t.by0 <= t.by1;
}

template <class F> inline void rasterPrim(const Prim& t, int x0, int y0, int x1, int y1, F&& frag) {
    x0 = std::max(x0, t.bx0);
    y0 = std::max(y0, t.by0);
    x1 = std::min(x1, t.bx1);
    y1 = std::min(y1, t.by1);
    bool tie[3];
    for (int k = 0; k < 3; ++k) tie[k] = t.A[k] > 0 || (t.A[k] == 0 && t.B[k] > 0);
    for (int y = y0; y <= y1; ++y) {
        const double py = y + 0.5;
        double r[3];
        for (int k = 0; k < 3; ++k) r[k] = t.B[k] * py + t.C[k];
        for (int x = x0; x <= x1; ++x) {
            const double px = x + 0.5;
            const double e0 = t.A[0] * px + r[0], e1 = t.A[1] * px + r[1], e2 = t.A[2] * px + r[2];
            if (e0 < 0 || e1 < 0 || e2 < 0) continue;
            if ((e0 == 0 && !tie[0]) || (e1 == 0 && !tie[1]) || (e2 == 0 && !tie[2])) continue;
            // Perspective-correct weights.
            const float w0 = (float)(e0 * t.invArea) * t.q[0], w1 = (float)(e1 * t.invArea) * t.q[1], w2 = (float)(e2 * t.invArea) * t.q[2];
            const float s = w0 + w1 + w2;
            if (!(s > 0)) continue;
            const float inv = 1.0f / s;
            frag(x, y, w0 * inv, w1 * inv, w2 * inv);
        }
    }
}

// ------------------------------------------------------------------------------------------------ renderer

struct LightC {
    bool point;
    Vec3 pos, L; // L: direction toward the light (directional)
    Vec3 rad;    // colour * intensity
    float radius;
};

struct ItemC {
    const SceneItem* item = nullptr;
    const SceneMaterial* m = nullptr;
    Tex base, mv, ero, dist, sixP, sixN;
    bool sprite = false, sixWay = false, translucent = false;
    int cols = 1, rows = 1;
    bool ribbon = false;
    Tex flow;            // flow map (docs/spec/27), loaded only when flowUse says so
    SceneFlowUse flowUse;
};

struct Frag {
    Vec3 p, n;
    Vec2 uv;
    Vec4 col;
};

// G-buffer terms of an opaque fragment for the decal pass (docs/spec/24-decals.md §4.1).
struct ShadeGb {
    Vec3 albedo{0};    // base.rgb * tint.rgb * vc (before lighting)
    Vec3 n{0, 1, 0};   // the normal shade() used (back faces flipped)
    float flag = 0.5f; // 1: lit, not six-way; 0.5: other opaque
};

// A decal of the frame with its textures (CPU mip chains).
struct DecalC {
    DecalSetup s;
    Tex base, nrm, emis, ero;
};

class SceneRenderer {
public:
    SceneRenderer(const Scene& s, const SceneRenderOptions& o) : s_(s), o_(o) {}
    std::shared_ptr<Image> run();

private:
    void setupView();
    void setupItems();
    void setupMesh(int idx, std::vector<Prim>& out);
    void setupSprites(int idx, std::vector<Prim>& out);
    void setupRibbons(int idx, std::vector<Prim>& out);
    void emitPoly(const ItemC& ic, int idx, SV* poly, int n, float depth, float frame, bool cull, std::vector<Prim>& out) const;
    void order();
    void opaqueTile(int tile);
    void translucentTile(int tile);
    void drawGrid();
    void volumePass(); // fx.volume layers (docs/spec/26-fx-volume.md §4)
    bool shade(const ItemC& ic, const Prim& pr, const Frag& f, Vec3& c, float& a, Vec2& nview, ShadeGb* gb = nullptr) const;
    Vec3 lighting(Vec3 p, Vec3 n) const;
    void setupDecalsCpu();
    void decalTile(int tile);
    std::shared_ptr<Image> resolveAndPost();

    const Scene& s_;
    const SceneRenderOptions& o_;
    int w_ = 1, h_ = 1, ss_ = 1, W_ = 1, H_ = 1;
    bool ortho_ = false;
    Mat4 vp_;
    CameraBasis cam_;
    Camera camera_;
    std::vector<SceneItem> extra_; // the ground plane
    std::vector<ItemC> items_;
    std::vector<LightC> lights_;
    std::vector<Prim> prims_;
    std::vector<int32_t> opaque_, trans_;
    int tilesX_ = 0, tilesY_ = 0;
    std::vector<std::vector<int32_t>> binsO_, binsT_;
    std::vector<Vec4> acc_, sceneCol_;
    std::vector<float> depth_;
    std::vector<size_t> fragCount_;
    Vec4 bgFlat_;
    size_t spriteCount_ = 0;
    // Decals (docs/spec/24-decals.md §4): G-buffer of the opaque pass, only allocated when decals exist.
    std::vector<DecalC> decals_;
    std::vector<Vec4> gAlb_; // (albedo, flag); flag 0 = no opaque surface
    std::vector<Vec3> gNrm_, gPos_;
    // fx.volume layers (docs/spec/26-fx-volume.md §4): only filled when the scene has Volume items.
    ScenePassVolumes vols_;
};

void SceneRenderer::setupView() {
    w_ = clampRes(o_.width);
    h_ = clampRes(o_.height);
    ss_ = clampT(o_.supersample, 1, 2);
    while (ss_ > 1 && (w_ * ss_ > 8192 || h_ * ss_ > 8192)) --ss_;
    W_ = w_ * ss_;
    H_ = h_ * ss_;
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

void SceneRenderer::setupItems() {
    if (s_.environment.ground) {
        // Opaque lit ground: a 16 x 16 grid (keeps clipping well conditioned) centred under the content.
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
                g->addQuad(a, a + N + 1, a + N + 2, a + 1); // counter-clockwise seen from +Y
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
    auto add = [&](const SceneItem& it) {
        ItemC c;
        c.item = &it;
        c.m = &it.material;
        c.sprite = it.kind == SceneItemKind::Sprites;
        c.ribbon = it.kind == SceneItemKind::Ribbons;
        c.base.mips = mipsFor(it.material.texture);
        c.mv.mips = mipsFor(it.material.motionVectors);
        c.ero.mips = mipsFor(it.material.erosionTexture);
        c.dist.mips = mipsFor(it.material.distortionTexture);
        c.flowUse = sceneFlowUse(it.material);
        if (c.flowUse.any()) c.flow.mips = mipsFor(it.material.flowTexture);
        c.sixP.mips = mipsFor(it.material.sixWayPositive);
        c.sixN.mips = mipsFor(it.material.sixWayNegative);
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
}

// Clips, projects and appends one world-space polygon (3 or 4 vertices) as fan triangles.
void SceneRenderer::emitPoly(const ItemC& ic, int idx, SV* poly, int n, float depth, float frame, bool cull, std::vector<Prim>& out) const {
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
        Prim pr;
        float x[3], y[3];
        for (int k = 0; k < 3; ++k) {
            const SV& v = poly[id[k]];
            x[k] = sx[id[k]];
            y[k] = sy[id[k]];
            pr.q[k] = q[id[k]];
            pr.vd[k] = vd[id[k]];
            pr.p[k] = v.p;
            pr.n[k] = v.n;
            pr.uv[k] = v.uv;
            pr.col[k] = v.col;
        }
        if (!setupEdges(pr, x, y, W_, H_)) continue;
        if (cull && !pr.front) continue;
        pr.item = idx;
        pr.frame = frame;
        pr.depth = depth;
        pr.sprite = ic.sprite;
        // Texture LOD (docs/spec/19 §4.3): floor(0.5 * log2(texels^2 per pixel^2)) of this screen triangle.
        const float pxArea = 0.5f * (float)std::abs((x[1] - x[0]) * (y[2] - y[0]) - (x[2] - x[0]) * (y[1] - y[0]));
        const Vec2 du = pr.uv[1] - pr.uv[0], dv = pr.uv[2] - pr.uv[0];
        const float uvArea = 0.5f * std::abs(du.x * dv.y - du.y * dv.x);
        auto lodFor = [&](const Tex& t, float cellsX, float cellsY, Vec2 scale) -> int8_t {
            if (!t.ok() || !(pxArea > 0)) return 0;
            const float texels = uvArea * std::abs(scale.x * scale.y) * ((float)t.w() / cellsX) * ((float)t.h() / cellsY);
            const float r = texels / pxArea;
            if (!(r > 1.0f) || !std::isfinite(r)) return 0;
            return (int8_t)clampT((int)std::floor(0.5f * std::log2(r)), 0, 13);
        };
        const Tex& baseT = ic.sixWay ? ic.sixP : ic.base;
        pr.lod[0] = lodFor(baseT, (float)ic.cols, (float)ic.rows, m.uvScale);
        pr.lod[1] = lodFor(ic.mv, (float)ic.cols, (float)ic.rows, m.uvScale);
        pr.lod[2] = lodFor(ic.ero, 1, 1, m.erosionUvScale);
        pr.lod[3] = lodFor(ic.dist, 1, 1, m.distortionUvScale);
        pr.lodFlow = ic.flowUse.any() ? lodFor(ic.flow, 1, 1, m.flowUvScale) : 0;
        out.push_back(pr);
    }
}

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

void SceneRenderer::setupMesh(int idx, std::vector<Prim>& out) {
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
                        if (dot(v.n, fn) < 0.5f) v.n = fn; // hard edges stay faceted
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

void SceneRenderer::setupSprites(int idx, std::vector<Prim>& out) {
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
                if (!(col.w * tintA > 0) && it.material.blend != SceneBlend::Premultiplied) continue; // contributes nothing
                const float rotDeg = rot ? rot->getFloat(i) : 0.0f;
                const float th = (std::isfinite(rotDeg) ? rotDeg : 0.0f) * kDegToRad;
                const float cs = std::cos(th), sn = std::sin(th);
                Vec3 U, V, nrm = -cam_.fwd; // U: +u half axis, V: +v half axis (v grows downward in the texture)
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
                            const Vec3 B = normalize(cross(cam_.fwd, A)); // in the view plane, 90 deg from A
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

// Ribbon quads (core/ribbon.h, docs/spec/23-ribbons.md §3): two-sided, mesh shading rules, per-quad sort depth.
void SceneRenderer::setupRibbons(int idx, std::vector<Prim>& out) {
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

void SceneRenderer::order() {
    for (size_t i = 0; i < prims_.size(); ++i) (items_[(size_t)prims_[i].item].translucent ? trans_ : opaque_).push_back((int32_t)i);
    std::sort(trans_.begin(), trans_.end(), [&](int32_t a, int32_t b) {
        const Prim &pa = prims_[(size_t)a], &pb = prims_[(size_t)b];
        const int qa = items_[(size_t)pa.item].item->sortPriority, qb = items_[(size_t)pb.item].item->sortPriority;
        if (qa != qb) return qa < qb;
        if (pa.depth != pb.depth) return pa.depth > pb.depth;
        return a < b;
    });
    tilesX_ = (W_ + kTile - 1) / kTile;
    tilesY_ = (H_ + kTile - 1) / kTile;
    binsO_.assign((size_t)tilesX_ * tilesY_, {});
    binsT_.assign((size_t)tilesX_ * tilesY_, {});
    auto bin = [&](const std::vector<int32_t>& list, std::vector<std::vector<int32_t>>& bins) {
        for (int32_t i : list) {
            const Prim& p = prims_[(size_t)i];
            for (int ty = p.by0 / kTile; ty <= p.by1 / kTile; ++ty)
                for (int tx = p.bx0 / kTile; tx <= p.bx1 / kTile; ++tx) bins[(size_t)ty * tilesX_ + tx].push_back(i);
        }
    };
    bin(opaque_, binsO_);
    bin(trans_, binsT_);
}

Vec3 SceneRenderer::lighting(Vec3 p, Vec3 n) const {
    Vec3 sum = s_.environment.ambient;
    for (const LightC& l : lights_) {
        Vec3 L = l.L;
        float att = 1.0f;
        if (l.point) {
            const Vec3 d = l.pos - p;
            const float dist = length(d);
            if (dist <= 1e-6f) continue;
            L = d / dist;
            const float f = 1.0f - saturate(dist / l.radius);
            att = f * f;
        }
        sum += l.rad * (att * std::max(0.0f, dot(n, L)));
    }
    return sum;
}

// Material evaluation (docs/spec/19 §4.4). Returns false when the fragment contributes nothing.
// `c` is the straight (not premultiplied) linear colour, `a` the alpha before depth fade.
bool SceneRenderer::shade(const ItemC& ic, const Prim& pr, const Frag& f, Vec3& c, float& a, Vec2& nview, ShadeGb* gb) const {
    const SceneMaterial& m = *ic.m;
    const bool sprite = ic.sprite;
    // Distortion.
    Vec2 dist(0, 0);
    Vec4 dtex(0.5f, 0.5f, 0, 1);
    if (ic.dist.ok()) {
        dtex = ic.dist.sample(f.uv * m.distortionUvScale + m.distortionUvOffset, pr.lod[3], WrapMode::Repeat);
        if (m.distortionStrength != 0.0f) dist = Vec2((dtex.x - 0.5f) * 2.0f, (dtex.y - 0.5f) * 2.0f) * m.distortionStrength;
    }
    const Vec2 uvb = f.uv * m.uvScale + m.uvOffset + dist;
    const bool wrapLocal = !sprite;
    FlowSample fl; // flow map (docs/spec/27 §4): read at the raw uv, never distorted
    if (ic.flowUse.any()) fl = flowAt(ic.flow, m, f.uv, pr.lodFlow);
    Vec3 vc(1.0f);
    float va = 1.0f;
    if (m.useVertexColor) {
        vc = f.col.xyz();
        va = f.col.w;
    }
    Vec3 n = normalize(f.n);
    if (length2(n) < 0.25f) n = -cam_.fwd;
    if (!sprite && !pr.front) n = -n;
    if (ic.sixWay) {
        const Vec4 P = sampleFlipbook(ic.sixP, nullptr, 0, ic.cols, ic.rows, pr.frame, m.frameBlend, uvb, pr.lod[0], wrapLocal);
        const Vec4 N = sampleFlipbook(ic.sixN, nullptr, 0, ic.cols, ic.rows, pr.frame, m.frameBlend, uvb, pr.lod[0], wrapLocal);
        Vec3 sum = s_.environment.ambient * ((P.x + N.x + P.y + N.y + P.z + N.z) / 6.0f);
        for (const LightC& l : lights_) {
            Vec3 L = l.L;
            float att = 1.0f;
            if (l.point) {
                const Vec3 d = l.pos - f.p;
                const float dd = length(d);
                if (dd <= 1e-6f) continue;
                L = d / dd;
                const float k = 1.0f - saturate(dd / l.radius);
                att = k * k;
            }
            const float lx = dot(L, cam_.right), ly = dot(L, cam_.up), lz = dot(L, cam_.fwd);
            const float e = std::max(lx, 0.0f) * P.x + std::max(-lx, 0.0f) * N.x + std::max(ly, 0.0f) * P.y + std::max(-ly, 0.0f) * N.y +
                            std::max(lz, 0.0f) * P.z + std::max(-lz, 0.0f) * N.z;
            sum += l.rad * (att * e);
        }
        c = sum * m.tint.xyz() * vc + m.emissionColor * (N.w * m.emissive);
        a = P.w * m.tint.w * va;
    } else {
        Vec4 base(1, 1, 1, 1);
        if (ic.base.ok() && ic.flowUse.base) {
            const Vec4 A = sampleFlipbook(ic.base, &ic.mv, m.motionVectorScale, ic.cols, ic.rows, pr.frame, m.frameBlend, uvb - fl.F * fl.p0, pr.lod[0], wrapLocal);
            const Vec4 B = sampleFlipbook(ic.base, &ic.mv, m.motionVectorScale, ic.cols, ic.rows, pr.frame, m.frameBlend, uvb - fl.F * fl.p1, pr.lod[0], wrapLocal);
            base = A + (B - A) * fl.w;
        } else if (ic.base.ok()) {
            base = sampleFlipbook(ic.base, &ic.mv, m.motionVectorScale, ic.cols, ic.rows, pr.frame, m.frameBlend, uvb, pr.lod[0], wrapLocal);
        } else if (sprite) {
            const float d = 2.0f * length(f.uv - Vec2(0.5f, 0.5f));
            base.w = smoothstep(1.0f, 0.5f, d); // soft disc: solid core, smooth falloff to the edge
        } else if (ic.ribbon) {
            base.w = smoothstep(1.0f, 0.5f, std::abs(2.0f * f.uv.y - 1.0f)); // soft band across the ribbon (raw v)
        }
        c = base.xyz() * m.tint.xyz() * vc;
        a = base.w * m.tint.w * va;
        if (gb) {
            gb->albedo = c;
            gb->flag = m.lit ? 1.0f : 0.5f;
        }
        if (m.lit) c = c * lighting(f.p, n);
        else c = c * m.emissive;
    }
    // Erosion.
    if (ic.ero.ok() && m.erosionThreshold > 0.0f) {
        float e;
        if (ic.flowUse.erosion) {
            const Vec2 uve = f.uv * m.erosionUvScale + m.erosionUvOffset + dist;
            const float eA = ic.ero.sample(uve - fl.F * fl.p0, pr.lod[2], WrapMode::Repeat).x;
            const float eB = ic.ero.sample(uve - fl.F * fl.p1, pr.lod[2], WrapMode::Repeat).x;
            e = eA + (eB - eA) * fl.w;
        } else {
            e = ic.ero.sample(f.uv * m.erosionUvScale + m.erosionUvOffset + dist, pr.lod[2], WrapMode::Repeat).x;
        }
        const float th = m.erosionThreshold;
        const float mask = m.erosionSoftness > 0.0f ? smoothstep(th, th + m.erosionSoftness, e) : (e >= th ? 1.0f : 0.0f);
        a *= mask;
        if (m.edgeWidth > 0.0f && mask > 0.0f) c += m.edgeColor.xyz() * (erosionEdgeBand(e - th, m.edgeWidth, m.edgeHard) * mask);
    }
    // Fresnel.
    if (m.fresnelPower > 0.0f && m.fresnelStrength != 0.0f) {
        const Vec3 V = ortho_ ? -cam_.fwd : normalize(cam_.pos - f.p);
        const float fr = std::pow(saturate(1.0f - std::abs(dot(n, V))), m.fresnelPower);
        const float s = clampT(m.fresnelStrength, -1.0f, 1.0f);
        a *= s >= 0 ? lerp(1.0f, fr, s) : lerp(1.0f, 1.0f - fr, -s);
    }
    if (m.refraction > 0.0f) {
        if (sprite) nview = ic.dist.ok() ? Vec2((dtex.x - 0.5f) * 2.0f, (dtex.y - 0.5f) * 2.0f) : Vec2(2.0f * f.uv.x - 1.0f, 1.0f - 2.0f * f.uv.y);
        else if (ic.ribbon && ic.dist.ok()) nview = Vec2((dtex.x - 0.5f) * 2.0f, (dtex.y - 0.5f) * 2.0f);
        else nview = Vec2(dot(n, cam_.right), dot(n, cam_.up));
    }
    if (!(a > 0.0f) && m.blend != SceneBlend::Premultiplied) return false;
    if (!finite3(c) || !std::isfinite(a)) return false;
    a = std::min(a, 1.0f);
    if (gb) gb->n = n;
    return true;
}

void SceneRenderer::opaqueTile(int tile) {
    const int tx = tile % tilesX_, ty = tile / tilesX_;
    const int x0 = tx * kTile, y0 = ty * kTile;
    const int x1 = std::min(W_, x0 + kTile) - 1, y1 = std::min(H_, y0 + kTile) - 1;
    for (int32_t pi : binsO_[(size_t)tile]) {
        const Prim& pr = prims_[(size_t)pi];
        const ItemC& ic = items_[(size_t)pr.item];
        rasterPrim(pr, x0, y0, x1, y1, [&](int x, int y, float w0, float w1, float w2) {
            const size_t idx = (size_t)y * W_ + x;
            const float d = w0 * pr.vd[0] + w1 * pr.vd[1] + w2 * pr.vd[2];
            if (!(d < depth_[idx])) return;
            Frag f{pr.p[0] * w0 + pr.p[1] * w1 + pr.p[2] * w2, pr.n[0] * w0 + pr.n[1] * w1 + pr.n[2] * w2,
                   pr.uv[0] * w0 + pr.uv[1] * w1 + pr.uv[2] * w2, pr.col[0] * w0 + pr.col[1] * w1 + pr.col[2] * w2};
            Vec3 c;
            float a;
            Vec2 nv;
            ShadeGb gb;
            if (!shade(ic, pr, f, c, a, nv, decals_.empty() ? nullptr : &gb)) return;
            if (a < 0.5f) return; // alpha test (UE Masked, clip value 0.5)
            acc_[idx] = Vec4(c, 1.0f);
            depth_[idx] = d;
            if (!decals_.empty()) {
                gAlb_[idx] = Vec4(gb.albedo, gb.flag);
                gNrm_[idx] = gb.n;
                gPos_[idx] = f.p;
            }
        });
    }
}

void SceneRenderer::translucentTile(int tile) {
    const int tx = tile % tilesX_, ty = tile / tilesX_;
    const int x0 = tx * kTile, y0 = ty * kTile;
    const int x1 = std::min(W_, x0 + kTile) - 1, y1 = std::min(H_, y0 + kTile) - 1;
    size_t frags = 0;
    const float refrScale = 0.1f * (float)H_;
    for (int32_t pi : binsT_[(size_t)tile]) {
        const Prim& pr = prims_[(size_t)pi];
        const ItemC& ic = items_[(size_t)pr.item];
        const SceneMaterial& m = *ic.m;
        rasterPrim(pr, x0, y0, x1, y1, [&](int x, int y, float w0, float w1, float w2) {
            const size_t idx = (size_t)y * W_ + x;
            const float d = w0 * pr.vd[0] + w1 * pr.vd[1] + w2 * pr.vd[2];
            const float sd = depth_[idx];
            if (!(d < sd)) return;
            Frag f{pr.p[0] * w0 + pr.p[1] * w1 + pr.p[2] * w2, pr.n[0] * w0 + pr.n[1] * w1 + pr.n[2] * w2,
                   pr.uv[0] * w0 + pr.uv[1] * w1 + pr.uv[2] * w2, pr.col[0] * w0 + pr.col[1] * w1 + pr.col[2] * w2};
            Vec3 c;
            float a;
            Vec2 nv(0, 0);
            if (!shade(ic, pr, f, c, a, nv)) return;
            if (m.depthFade > 0.0f && std::isfinite(sd)) a *= saturate((sd - d) / m.depthFade);
            if (vols_.fog) applyVolumeFog(vols_, idx, d, m.blend, c, a); // docs/spec/26 §4.5
            ++frags;
            Vec4& dst = acc_[idx];
            if (m.refraction > 0.0f && a > 0.0f) {
                // Shift the opaque scene seen through this pixel: dst += S(p + o) - S(p).
                const float ox = m.refraction * a * nv.x * refrScale, oy = -m.refraction * a * nv.y * refrScale;
                const float sx = clampT((float)x + ox, 0.0f, (float)(W_ - 1)), sy = clampT((float)y + oy, 0.0f, (float)(H_ - 1));
                const int ix = (int)std::floor(sx), iy = (int)std::floor(sy);
                const int jx = std::min(ix + 1, W_ - 1), jy = std::min(iy + 1, H_ - 1);
                const float fx = sx - (float)ix, fy = sy - (float)iy;
                const Vec4 s00 = sceneCol_[(size_t)iy * W_ + ix], s10 = sceneCol_[(size_t)iy * W_ + jx];
                const Vec4 s01 = sceneCol_[(size_t)jy * W_ + ix], s11 = sceneCol_[(size_t)jy * W_ + jx];
                const Vec4 sh = lerp(lerp(s00, s10, fx), lerp(s01, s11, fx), fy);
                dst += sh - sceneCol_[idx];
            }
            switch (m.blend) {
                case SceneBlend::Additive:
                    dst.x += c.x * a;
                    dst.y += c.y * a;
                    dst.z += c.z * a;
                    dst.w = a + dst.w * (1.0f - a);
                    break;
                case SceneBlend::Premultiplied:
                    a = saturate(a);
                    dst.x = c.x + dst.x * (1.0f - a);
                    dst.y = c.y + dst.y * (1.0f - a);
                    dst.z = c.z + dst.z * (1.0f - a);
                    dst.w = a + dst.w * (1.0f - a);
                    break;
                default:
                    dst.x = c.x * a + dst.x * (1.0f - a);
                    dst.y = c.y * a + dst.y * (1.0f - a);
                    dst.z = c.z * a + dst.z * (1.0f - a);
                    dst.w = a + dst.w * (1.0f - a);
                    break;
            }
        });
    }
    fragCount_[(size_t)tile] = frags;
}

void SceneRenderer::volumePass() {
    const VolumeView view = makeVolumeView(camera_, w_, h_, ss_);
    setupSceneVolumes(vols_, s_, view, true);
    runVolumePassCpu(vols_, view, acc_, depth_);
}

void SceneRenderer::drawGrid() {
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
            const size_t idx = (size_t)y * W_ + x;
            if (!(d < depth_[idx] * 1.002f + 0.002f)) continue; // bias: the grid lies on the ground plane (y = 0)
            Vec4& dst = acc_[idx];
            dst = Vec4(col.xyz() * col.w + dst.xyz() * (1 - col.w), col.w + dst.w * (1 - col.w));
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

inline Vec3 tonemapAces(Vec3 x) {
    auto f = [](float v) { v = std::max(v, 0.0f); return saturate((v * (2.51f * v + 0.03f)) / (v * (2.43f * v + 0.59f) + 0.14f)); };
    return {f(x.x), f(x.y), f(x.z)};
}
inline Vec3 tonemapReinhard(Vec3 x) {
    auto f = [](float v) { v = std::max(v, 0.0f); return v / (1.0f + v); };
    return {f(x.x), f(x.y), f(x.z)};
}

std::shared_ptr<Image> SceneRenderer::resolveAndPost() {
    // Resolve (box filter of premultiplied colour).
    std::vector<Vec4> img((size_t)w_ * h_);
    const float inv = 1.0f / (float)(ss_ * ss_);
    parallelFor(0, h_, 16, [&](int64_t yb, int64_t ye) {
        for (int y = (int)yb; y < (int)ye; ++y)
            for (int x = 0; x < w_; ++x) {
                Vec4 s(0);
                for (int sy = 0; sy < ss_; ++sy)
                    for (int sx = 0; sx < ss_; ++sx) s += acc_[(size_t)(y * ss_ + sy) * W_ + (x * ss_ + sx)];
                img[(size_t)y * w_ + x] = s * inv;
            }
    });
    const ScenePost& post = s_.post;
    {
        // Exposure: the viewer's SceneRenderOptions::exposure always, plus Scene::post.exposure with applyPost.
        float ex = std::isfinite(o_.exposure) ? o_.exposure : 0.0f;
        if (o_.applyPost && std::isfinite(post.exposure)) ex += post.exposure;
        const float gain = std::exp2(clampT(ex, -32.0f, 32.0f));
        if (gain != 1.0f)
            for (Vec4& p : img) { p.x *= gain; p.y *= gain; p.z *= gain; }
    }
    if (o_.applyPost) {
        const float sigma = (std::isfinite(post.bloomRadius) ? std::max(0.0f, post.bloomRadius) : 0.0f) * (float)h_;
        if (post.bloomIntensity > 0 && std::isfinite(post.bloomIntensity) && sigma > 0.05f) {
            const float T = std::isfinite(post.bloomThreshold) ? std::max(0.0f, post.bloomThreshold) : 1.0f;
            std::vector<Vec3> bright((size_t)w_ * h_), tmp((size_t)w_ * h_);
            for (size_t k = 0; k < img.size(); ++k) {
                const Vec3 c = img[k].xyz();
                const float L = luminance(img[k]);
                bright[k] = (L > T && L > 0) ? c * ((L - T) / L) : Vec3(0);
            }
            const int R = std::min((int)std::ceil(3.0f * sigma), std::max(w_, h_));
            std::vector<float> ker((size_t)(2 * R + 1));
            float ks = 0;
            for (int i = -R; i <= R; ++i) ks += ker[(size_t)(i + R)] = std::exp(-0.5f * (float)(i * i) / (sigma * sigma));
            for (float& k : ker) k /= ks;
            parallelFor(0, h_, 8, [&](int64_t yb, int64_t ye) {
                for (int y = (int)yb; y < (int)ye; ++y)
                    for (int x = 0; x < w_; ++x) {
                        Vec3 s(0);
                        const int a = std::max(-R, -x), b = std::min(R, w_ - 1 - x);
                        for (int i = a; i <= b; ++i) s += bright[(size_t)y * w_ + x + i] * ker[(size_t)(i + R)];
                        tmp[(size_t)y * w_ + x] = s;
                    }
            });
            parallelFor(0, h_, 8, [&](int64_t yb, int64_t ye) {
                for (int y = (int)yb; y < (int)ye; ++y)
                    for (int x = 0; x < w_; ++x) {
                        Vec3 s(0);
                        const int a = std::max(-R, -y), b = std::min(R, h_ - 1 - y);
                        for (int i = a; i <= b; ++i) s += tmp[(size_t)(y + i) * w_ + x] * ker[(size_t)(i + R)];
                        const Vec3 add = s * post.bloomIntensity;
                        Vec4& p = img[(size_t)y * w_ + x];
                        const float cov = saturate(luminance(Vec4(add, 0)));
                        p = Vec4(p.xyz() + add, p.w + (1.0f - p.w) * cov);
                    }
            });
        }
    }
    auto out = std::make_shared<Image>(w_, h_);
    const bool tm = o_.applyPost && post.tonemap != ScenePost::Tonemap::None;
    parallelFor(0, h_, 16, [&](int64_t yb, int64_t ye) {
        for (int y = (int)yb; y < (int)ye; ++y)
            for (int x = 0; x < w_; ++x) {
                const Vec4 p = img[(size_t)y * w_ + x];
                Vec4 o;
                if (p.w > 1e-6f) {
                    const float a = std::min(p.w, 1.0f);
                    Vec3 sc = p.xyz() / p.w;
                    if (tm) sc = post.tonemap == ScenePost::Tonemap::Aces ? tonemapAces(sc) : tonemapReinhard(sc);
                    o = Vec4(sc, a);
                } else {
                    o = Vec4(bgFlat_.xyz(), 0.0f);
                }
                if (!finite4(o)) o = Vec4(0, 0, 0, 0);
                out->set(x, y, o);
            }
    });
    return out;
}

// ------------------------------------------------------------------------------------------------ decals

void SceneRenderer::setupDecalsCpu() {
    decals_.clear();
    for (const DecalSetup& s : setupDecals(s_, vp_, W_, H_)) {
        DecalC d;
        d.s = s;
        d.base.mips = mipsFor(s.item->material.texture);
        d.nrm.mips = mipsFor(s.item->decal.normal);
        d.emis.mips = mipsFor(s.item->decal.emissive);
        d.ero.mips = mipsFor(s.item->material.erosionTexture);
        decals_.push_back(std::move(d));
    }
}

// Decal pass of one tile (docs/spec/24-decals.md §4.3): blends the decals' albedo / normal over the
// G-buffer in order, adds their emissive and relights the pixel with the difference.
void SceneRenderer::decalTile(int tile) {
    const int tx = tile % tilesX_, ty = tile / tilesX_;
    const int x0 = tx * kTile, y0 = ty * kTile;
    const int x1 = std::min(W_, x0 + kTile), y1 = std::min(H_, y0 + kTile);
    for (int y = y0; y < y1; ++y)
        for (int x = x0; x < x1; ++x) {
            const size_t idx = (size_t)y * W_ + x;
            const Vec4 g = gAlb_[idx];
            if (!(g.w > 0.0f)) continue;
            const Vec3 p = gPos_[idx];
            Vec4 DA(0, 0, 0, 1), DN(0, 0, 0, 1);
            Vec3 E(0);
            bool hit = false;
            for (const DecalC& d : decals_) {
                const Vec3 q = d.s.worldToBox.transformPoint(p);
                if (!(std::abs(q.x) <= 0.5f && std::abs(q.y) <= 0.5f && std::abs(q.z) <= 0.5f)) continue;
                const SceneItem& it = *d.s.item;
                const SceneMaterial& m = it.material;
                const Vec2 uv(q.x + 0.5f, q.z + 0.5f);
                const float fz = decalDepthFade(0.5f - q.y);
                Vec4 s(1, 1, 1, 1);
                if (d.base.ok()) s = d.base.sample(uv, d.s.lod[0], WrapMode::Clamp);
                else s.w = smoothstep(1.0f, 0.5f, 2.0f * length(uv - Vec2(0.5f, 0.5f)));
                float mk = 1.0f, band = 0.0f;
                if (d.ero.ok() && m.erosionThreshold > 0.0f) {
                    const float e = d.ero.sample(uv * m.erosionUvScale + m.erosionUvOffset, d.s.lod[3], WrapMode::Repeat).x;
                    const float th = m.erosionThreshold;
                    mk = m.erosionSoftness > 0.0f ? smoothstep(th, th + m.erosionSoftness, e) : (e >= th ? 1.0f : 0.0f);
                    band = m.edgeWidth > 0.0f ? erosionEdgeBand(e - th, m.edgeWidth, m.edgeHard) * mk : 0.0f;
                }
                const float a = saturate(s.w * m.tint.w * fz * mk);
                if (!(a > 0.0f)) continue;
                hit = true;
                if (it.decal.affectColor) {
                    const Vec3 rgb = s.xyz() * m.tint.xyz() * a + DA.xyz() * (1.0f - a);
                    DA = Vec4(rgb, DA.w * (1.0f - a));
                }
                if (d.nrm.ok()) {
                    Vec3 t = d.nrm.sample(uv, d.s.lod[1], WrapMode::Clamp).xyz() * 2.0f - Vec3(1.0f);
                    t.x *= it.decal.normalStrength;
                    t.y *= it.decal.normalStrength;
                    const Vec3 nd = normalize(d.s.U * t.x + d.s.V * t.y - d.s.D * t.z);
                    DN = Vec4(nd * a + DN.xyz() * (1.0f - a), DN.w * (1.0f - a));
                }
                Vec3 em = m.emissionColor * m.emissive;
                if (d.emis.ok()) em = em * d.emis.sample(uv, d.s.lod[2], WrapMode::Clamp).xyz();
                E += (em + m.edgeColor.xyz() * band) * a;
            }
            if (!hit) continue;
            Vec3 delta = E;
            if (g.w > 0.75f) {
                const Vec3 A = g.xyz(), n = gNrm_[idx];
                const Vec3 A2 = A * DA.w + DA.xyz();
                Vec3 n2 = n;
                if (DN.w < 1.0f) { // a normal map hit this pixel
                    n2 = n * DN.w + DN.xyz();
                    const float l2 = length(n2);
                    n2 = l2 > 0.0f && std::isfinite(l2) ? n2 / l2 : n;
                }
                delta = A2 * lighting(p, n2) - A * lighting(p, n) + E;
            }
            if (!finite3(delta)) continue;
            acc_[idx] = Vec4(acc_[idx].xyz() + delta, acc_[idx].w);
        }
}

std::shared_ptr<Image> SceneRenderer::run() {
    const auto t0 = Clock::now();
    setupView();
    setupItems();
    setupDecalsCpu();
    // Items in order: ground first, then the scene's items (submission order = item order).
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
    order();
    const double setupMs = msSince(t0);

    const auto t1 = Clock::now();
    const size_t n = (size_t)W_ * H_;
    const SceneEnvironment& env = s_.environment;
    const Vec4 bot = o_.overrideBackground ? o_.background : env.background;
    const Vec4 top = o_.overrideBackground || !env.backgroundGradient ? bot : env.backgroundTop;
    bgFlat_ = bot;
    acc_.resize(n);
    for (int y = 0; y < H_; ++y) {
        Vec4 b = lerp(top, bot, ((float)y + 0.5f) / (float)H_);
        if (!finite4(b)) b = Vec4(0);
        const float a = saturate(b.w);
        const Vec4 pm(b.xyz() * a, a);
        std::fill(acc_.begin() + (ptrdiff_t)y * W_, acc_.begin() + (ptrdiff_t)(y + 1) * W_, pm);
    }
    depth_.assign(n, std::numeric_limits<float>::infinity());
    if (!decals_.empty()) {
        gAlb_.assign(n, Vec4(0));
        gNrm_.assign(n, Vec3(0, 1, 0));
        gPos_.assign(n, Vec3(0));
    }
    const int64_t nTiles = (int64_t)tilesX_ * tilesY_;
    parallelFor(0, nTiles, 1, [&](int64_t b, int64_t e) {
        for (int64_t t = b; t < e; ++t) opaqueTile((int)t);
    });
    if (!decals_.empty()) {
        parallelFor(0, nTiles, 1, [&](int64_t b, int64_t e) {
            for (int64_t t = b; t < e; ++t) decalTile((int)t);
        });
    }
    drawGrid();
    const double opaqueMs = msSince(t1);
    double volumeMs = 0;
    if (std::any_of(s_.items.begin(), s_.items.end(), [](const SceneItem& it) { return it.kind == SceneItemKind::Volume; })) {
        const auto tv = Clock::now();
        volumePass(); // before the refraction copy and the translucent pass (docs/spec/26 §4.1)
        volumeMs = msSince(tv);
    }

    const auto t2 = Clock::now();
    bool anyRefraction = false;
    for (const ItemC& ic : items_) anyRefraction = anyRefraction || (ic.translucent && ic.m->refraction > 0);
    if (anyRefraction) sceneCol_ = acc_;
    fragCount_.assign((size_t)nTiles, 0);
    parallelFor(0, nTiles, 1, [&](int64_t b, int64_t e) {
        for (int64_t t = b; t < e; ++t) translucentTile((int)t);
    });
    const double transMs = msSince(t2);

    const auto t3 = Clock::now();
    auto img = resolveAndPost();
    applyImpactPost(*img, s_, o_, vp_); // fx.impact screen effects (docs/spec/29-impact.md §4.2)
    if (o_.stats) {
        SceneRenderStats& st = *o_.stats;
        st.setupMs = setupMs;
        st.opaqueMs = opaqueMs;
        st.translucentMs = transMs;
        st.postMs = msSince(t3);
        st.totalMs = msSince(t0);
        st.primitives = prims_.size();
        st.sprites = spriteCount_;
        st.fragments = 0;
        for (size_t c : fragCount_) st.fragments += c;
        st.volumeMs = volumeMs;
        st.volumes = vols_.count();
        st.droppedVolumeLights = vols_.droppedLights;
    }
    return img;
}

} // namespace

BBox sceneRenderBounds(const Scene& scene) {
    BBox box;
    for (const SceneItem& item : scene.items) {
        if (isDecal(item)) { // the footprint (docs/spec/24-decals.md §4.2); the decal has no geometry
            Vec3 c[4];
            decalFootprint(item, c);
            for (const Vec3& p : c)
                if (finite3(p)) box.expand(p);
            continue;
        }
        if (item.kind == SceneItemKind::Volume) { // the transformed density box (docs/spec/26-fx-volume.md §4.2)
            expandVolumeBounds(box, item);
            continue;
        }
        if (!item.geometry) continue;
        const Geometry& g = *item.geometry;
        if (item.kind == SceneItemKind::Sprites) {
            const Attribute* ps = g.points.find("pscale");
            if (ps && (ps->type != AttribType::Float || ps->f.empty())) ps = nullptr;
            const Mat4& M = item.transform;
            const Vec3 ax = M.transformDir(Vec3(1, 0, 0)), ay = M.transformDir(Vec3(0, 1, 0)), az = M.transformDir(Vec3(0, 0, 1));
            const float det = std::abs(dot(ax, cross(ay, az)));
            const float us = std::isfinite(det) ? std::cbrt(det) : 1.0f;
            const float k = item.sizeScale * us * std::max(1.0f, std::isfinite(item.aspect) ? item.aspect : 1.0f);
            for (size_t i = 0; i < g.pointCount(); ++i) {
                const Vec3 p = M.transformPoint(g.P(i));
                if (!finite3(p)) continue;
                float r = (ps ? ps->getFloat(i) : kDefaultPscale) * k;
                if (!std::isfinite(r) || r < 0) r = 0;
                box.expand(p - Vec3(r));
                box.expand(p + Vec3(r));
            }
        } else if (item.kind == SceneItemKind::Ribbons) {
            const BBox rb = ribbonBounds(item);
            if (rb.valid()) {
                box.expand(rb.min);
                box.expand(rb.max);
            }
        } else {
            const BBox b = geometryRenderBounds(g, false);
            if (!b.valid()) continue;
            for (int c = 0; c < 8; ++c) {
                const Vec3 corner((c & 1) ? b.max.x : b.min.x, (c & 2) ? b.max.y : b.min.y, (c & 4) ? b.max.z : b.min.z);
                box.expand(item.transform.transformPoint(corner));
            }
        }
    }
    return box;
}

std::shared_ptr<Image> renderSceneCpu(const Scene& scene, const SceneRenderOptions& opt) {
    SceneRenderer r(scene, opt);
    return r.run();
}

} // namespace vfx

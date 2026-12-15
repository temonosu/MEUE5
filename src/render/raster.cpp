// CPU rasteriser for polygons, polylines and loose points (previews and bakes).
// Spec: docs/spec/09-render-preview.md (REQ-RENDER-002 .. 005, 010)
//
// Pipeline:
//  1. setup   (parallel over fixed blocks): points -> clip space; triangles, segments and sprites are clipped
//             against the near/far planes and a guard band, projected and turned into screen-space items.
//  2. order   items are put in drawing order (opaque: triangles, lines, sprites back-to-front, overlays;
//             alpha: everything sorted back-to-front; additive: submission order).
//  3. binning items are appended to 32x32 pixel tiles in drawing order (serial, so per-tile order is fixed).
//  4. raster  tiles are processed in parallel; each tile is owned by exactly one task, so the result is
//             bit-identical for any thread count. Opaque triangles go through a visibility buffer and are
//             shaded once per pixel; everything else is blended in tile order.
//  5. resolve 2x2 box filter of premultiplied colour (supersampling), straight alpha, exposure.
#include "core/parallel.h"
#include "render/render.h"
#include "render/render_internal.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace vfx {
namespace {

constexpr int kTile = 32;
constexpr float kGuard = 8.0f;          // guard band in NDC units (keeps screen coordinates bounded)
constexpr float kDefaultPscale = 0.05f;

inline bool finite3(Vec3 p) { return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z); }
inline bool finite4(const Vec4& p) { return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z) && std::isfinite(p.w); }

// ------------------------------------------------------------------------------------------------ clipping

// A clip-space vertex plus the weights of the source vertices it was interpolated from.
struct ClipVert {
    Vec4 c;
    Vec3 b;
};

// Signed distance to clip plane k (>= 0 is inside): near, far, then the four guard-band planes.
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

inline ClipVert lerpCV(const ClipVert& a, const ClipVert& b, float t) { return {lerp(a.c, b.c, t), lerp(a.b, b.b, t)}; }

// Sutherland-Hodgman polygon clipping. `poly` holds n vertices (capacity 16); returns the new count.
int clipPolygon(ClipVert* poly, int n) {
    ClipVert tmp[16];
    for (int k = 0; k < kPlanes && n > 0; ++k) {
        int m = 0;
        for (int i = 0; i < n; ++i) {
            const ClipVert& a = poly[i];
            const ClipVert& b = poly[(i + 1) % n];
            const float da = planeDist(a.c, k), db = planeDist(b.c, k);
            if (da >= 0) tmp[m++] = a;
            if ((da >= 0) != (db >= 0)) tmp[m++] = lerpCV(a, b, da / (da - db));
        }
        n = std::min(m, 15);
        for (int i = 0; i < n; ++i) poly[i] = tmp[i];
    }
    return n;
}

// Parametric segment clipping; returns false when fully outside. t0/t1 are the kept range.
bool clipSegment(const Vec4& a, const Vec4& b, float& t0, float& t1) {
    t0 = 0;
    t1 = 1;
    for (int k = 0; k < kPlanes; ++k) {
        const float da = planeDist(a, k), db = planeDist(b, k);
        if (da < 0 && db < 0) return false;
        if (da < 0) t0 = std::max(t0, da / (da - db));
        else if (db < 0) t1 = std::min(t1, da / (da - db));
    }
    return t0 < t1 || (t0 == t1 && t0 == 0);
}

// ------------------------------------------------------------------------------------------------ view

struct View {
    int W = 1, H = 1; // internal (supersampled) resolution
    bool ortho = false;
    Mat4 vp;
    CameraBasis basis;
    float pxPerUnit = 1; // screen pixels per view-space unit at w = 1 (vertical)

    // Clip -> screen (pixels, y down), affine depth key (smaller = closer) and 1/w.
    void project(const Vec4& c, float& sx, float& sy, float& key, float& q) const {
        q = 1.0f / c.w;
        const float nx = c.x * q, ny = c.y * q;
        sx = (nx * 0.5f + 0.5f) * (float)W;
        sy = (0.5f - ny * 0.5f) * (float)H;
        key = ortho ? c.z * q : -q;
    }
    // Distance-like sort key (larger = farther).
    float sortKey(const Vec4& c) const { return ortho ? c.z : c.w; }
};

// ------------------------------------------------------------------------------------------------ items

struct STri { // screen-space triangle (a clipped piece of a source triangle)
    double A[3], B[3], C[3]; // edge functions, edge k is opposite vertex k, oriented positive inside
    double invArea;
    float z[3], q[3];
    Vec3 b[3];               // weights of the source triangle corners
    int tri;                 // source triangle index
    bool front;
    float sort;
    int bx0, by0, bx1, by1;  // inclusive pixel bounds
};

enum class LineRole : uint8_t { Geo = 0, Grid, Wire };

struct LineItem {
    float x0, y0, x1, y1, z0, z1, q0, q1;
    Vec4 c0, c1;   // straight colour + alpha at the ends
    float hw;      // half width in pixels
    bool last;     // include the end point (t == 1)
    LineRole role;
    float sort;
    int bx0, by0, bx1, by1;
};

struct SpriteItem {
    float cx, cy, r, z;
    Vec4 col;     // straight colour + alpha
    bool hard;    // pixel dot (hard disc) instead of a soft sprite
    bool textured;
    float sort;
    int bx0, by0, bx1, by1;
};

enum class Kind : uint8_t { Tri = 0, Line, Sprite };
struct ItemRef {
    Kind kind;
    int idx;
};

// ------------------------------------------------------------------------------------------------ attributes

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

Vec3 uvChecker(Vec2 uv) {
    const float u = uv.x, v = uv.y;
    const int cu = (int)std::floor(u * 8.0f), cv = (int)std::floor(v * 8.0f);
    const bool odd = ((cu + cv) & 1) != 0;
    const Vec3 grad(saturate(fract(u) * 0.9f + 0.1f), saturate(fract(v) * 0.9f + 0.1f), 0.3f);
    return odd ? grad : grad * 0.45f;
}

// Per-fragment shading of polygons (attributes, texture, lighting).
struct Shader {
    const Geometry& g;
    const GeoRenderOptions& o;
    const std::vector<int32_t>& triV;
    AttrRef Cd, Alpha, uv, N;
    std::vector<Vec3> pointN; // computed when N is missing and the shading needs normals
    Vec3 L;                   // direction toward the light
    Vec3 camFwd;

    Shader(const Geometry& g_, const GeoRenderOptions& o_, const std::vector<int32_t>& tv) : g(g_), o(o_), triV(tv) {
        Cd = findFloatAttr(g, "Cd");
        Alpha = findFloatAttr(g, "Alpha");
        uv = findFloatAttr(g, "uv");
        N = findFloatAttr(g, "N");
        if (N.a && N.a->tupleSize < 3) N = {};
        L = normalize(-o.lightDir);
        if (length(L) < 0.5f) L = Vec3(0, 1, 0);
        if (!N.a && (o.shading == ShadeMode::Lit || o.shading == ShadeMode::Normals)) computeNormals();
    }

    void computeNormals() {
        pointN.assign(g.pointCount(), Vec3(0));
        for (size_t t = 0; t + 2 < triV.size(); t += 3) {
            const int p0 = g.vertexPoint[triV[t]], p1 = g.vertexPoint[triV[t + 1]], p2 = g.vertexPoint[triV[t + 2]];
            const Vec3 a = g.P(p0), b = g.P(p1), c = g.P(p2);
            if (!finite3(a) || !finite3(b) || !finite3(c)) continue;
            const Vec3 n = cross(b - a, c - a); // area weighted
            pointN[p0] += n;
            pointN[p1] += n;
            pointN[p2] += n;
        }
        for (Vec3& n : pointN) n = normalize(n);
    }

    Vec3 faceNormal(int tri) const {
        const Vec3 a = g.P(g.vertexPoint[triV[tri * 3]]), b = g.P(g.vertexPoint[triV[tri * 3 + 1]]), c = g.P(g.vertexPoint[triV[tri * 3 + 2]]);
        return normalize(cross(b - a, c - a));
    }

    // Shading normal (not flipped for back faces).
    Vec3 normal(int tri, Vec3 B, Vec3 fn) const {
        const int v0 = triV[tri * 3], v1 = triV[tri * 3 + 1], v2 = triV[tri * 3 + 2];
        Vec3 n;
        if (N.a) {
            n = normalize(N.a->getVec3(N.index(g, v0)) * B.x + N.a->getVec3(N.index(g, v1)) * B.y + N.a->getVec3(N.index(g, v2)) * B.z);
        } else {
            n = normalize(pointN[g.vertexPoint[v0]] * B.x + pointN[g.vertexPoint[v1]] * B.y + pointN[g.vertexPoint[v2]] * B.z);
            if (dot(n, fn) < 0.5f) n = fn; // cusp: hard edges stay faceted
        }
        if (length2(n) < 0.25f) n = fn;
        return n;
    }

    Vec4 shade(int tri, Vec3 B, bool front) const {
        const int v0 = triV[tri * 3], v1 = triV[tri * 3 + 1], v2 = triV[tri * 3 + 2];
        Vec3 cd(1.0f);
        float a = 1.0f;
        Vec2 tc(0.0f);
        if (Cd.a) cd = attrColor(Cd.a, Cd.index(g, v0)) * B.x + attrColor(Cd.a, Cd.index(g, v1)) * B.y + attrColor(Cd.a, Cd.index(g, v2)) * B.z;
        if (Alpha.a) a = Alpha.a->getFloat(Alpha.index(g, v0)) * B.x + Alpha.a->getFloat(Alpha.index(g, v1)) * B.y + Alpha.a->getFloat(Alpha.index(g, v2)) * B.z;
        if (uv.a) tc = uv.a->getVec2(uv.index(g, v0)) * B.x + uv.a->getVec2(uv.index(g, v1)) * B.y + uv.a->getVec2(uv.index(g, v2)) * B.z;
        switch (o.shading) {
            case ShadeMode::UV: return Vec4(uvChecker(tc), a);
            case ShadeMode::Normals: {
                const Vec3 n = normal(tri, B, faceNormal(tri));
                return Vec4(n * 0.5f + Vec3(0.5f), a);
            }
            default: break;
        }
        if (o.texture && !o.texture->empty()) {
            const Vec4 t = o.texture->sample(tc.x, tc.y, WrapMode::Repeat, FilterMode::Bilinear);
            cd = cd * t.xyz();
            a *= t.w;
        }
        if (o.shading == ShadeMode::Lit) {
            Vec3 fn = faceNormal(tri);
            Vec3 n = normal(tri, B, fn);
            if (!front) n = -n;
            const float diff = std::max(0.0f, dot(n, L));
            const float amb = saturate(o.ambient);
            cd = cd * (amb + (1.0f - amb) * diff);
        }
        return Vec4(cd, a);
    }
};

// ------------------------------------------------------------------------------------------------ pixel ops

inline void blendOver(Vec4& acc, Vec3 c, float a) {
    a = saturate(a);
    acc.x = c.x * a + acc.x * (1 - a);
    acc.y = c.y * a + acc.y * (1 - a);
    acc.z = c.z * a + acc.z * (1 - a);
    acc.w = a + acc.w * (1 - a);
}
inline void blendAdd(Vec4& acc, Vec3 c, float a) {
    a = saturate(a);
    acc.x += c.x * a;
    acc.y += c.y * a;
    acc.z += c.z * a;
    acc.w = a + acc.w * (1 - a); // coverage
}

// Edge-function setup in double precision. Returns false for degenerate (zero-area) triangles.
bool setupTri(STri& t, const float* x, const float* y, int W, int H) {
    double sx[3], sy[3];
    for (int k = 0; k < 3; ++k) { sx[k] = x[k]; sy[k] = y[k]; }
    // Edge k runs from vertex k+1 to vertex k+2: E = A*px + B*py + C (exact negation when reversed).
    for (int k = 0; k < 3; ++k) {
        const int a = (k + 1) % 3, b = (k + 2) % 3;
        t.A[k] = sy[a] - sy[b];
        t.B[k] = sx[b] - sx[a];
        t.C[k] = sx[a] * sy[b] - sx[b] * sy[a];
    }
    const double area = (sx[1] - sx[0]) * (sy[2] - sy[0]) - (sx[2] - sx[0]) * (sy[1] - sy[0]);
    if (!(std::abs(area) > 1e-10) || !std::isfinite(area)) return false;
    // Screen y points down, so a counter-clockwise (front) triangle has negative area here.
    t.front = area < 0;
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

// Calls frag(index, x, y, l0, l1, l2) for every covered pixel centre of `t` inside the given rectangle.
// Shared edges are owned by exactly one triangle (consistent tie rule), so meshes have no gaps or double hits.
template <class F> inline void rasterTri(const STri& t, int x0, int y0, int x1, int y1, F&& frag) {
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
            frag(x, y, (float)(e0 * t.invArea), (float)(e1 * t.invArea), (float)(e2 * t.invArea));
        }
    }
}

// Source-triangle weights (perspective correct) from screen barycentrics.
inline Vec3 sourceWeights(const STri& t, float l0, float l1, float l2) {
    const float w0 = l0 * t.q[0], w1 = l1 * t.q[1], w2 = l2 * t.q[2];
    const float q = w0 + w1 + w2;
    const float inv = q != 0 ? 1.0f / q : 0.0f;
    Vec3 B = (t.b[0] * w0 + t.b[1] * w1 + t.b[2] * w2) * inv;
    return B;
}

// ------------------------------------------------------------------------------------------------ renderer

class GeoRenderer {
public:
    GeoRenderer(const Geometry& g, const GeoRenderOptions& o) : g_(g), o_(o) {}
    std::shared_ptr<Image> run();

private:
    void setupView();
    void setupTriangles();
    void setupLines();
    void setupSprites();
    void addWorldLine(Vec3 a, Vec3 b, Vec4 ca, Vec4 cb, float hw, bool last, LineRole role);
    void addClipLine(const Vec4& ca, const Vec4& cb, Vec4 cola, Vec4 colb, float hw, bool last, LineRole role);
    void setupGrid();
    void setupWire();
    void order();
    void bin();
    void rasterTile(int tile);
    void drawLine(const LineItem& l, int x0, int y0, int x1, int y1);
    void drawSprite(const SpriteItem& s, int x0, int y0, int x1, int y1);
    std::shared_ptr<Image> resolve();

    const Geometry& g_;
    const GeoRenderOptions& o_;
    int w_ = 1, h_ = 1, ss_ = 1;
    View v_;
    std::vector<int32_t> triV_;
    std::vector<Vec4> clipP_;
    std::vector<uint8_t> okP_;
    std::vector<STri> tris_;
    std::vector<LineItem> lines_, gridLines_, wireLines_;
    std::vector<SpriteItem> sprites_;
    std::vector<ItemRef> items_;
    int tilesX_ = 0, tilesY_ = 0;
    std::vector<std::vector<int32_t>> bins_;
    std::vector<float> depth_;
    std::vector<int32_t> visId_;
    std::vector<float> visL1_, visL2_;
    std::vector<Vec4> acc_;
    std::unique_ptr<Shader> shader_;
    Vec4 bgPremul_;
    bool opaque_ = true;
};

void GeoRenderer::setupView() {
    w_ = clampRes(o_.width);
    h_ = clampRes(o_.height);
    ss_ = clampT(o_.supersample, 1, 2);
    // Keep the internal buffer within the 8192 limit.
    while (ss_ > 1 && (w_ * ss_ > 8192 || h_ * ss_ > 8192)) --ss_;
    v_.W = w_ * ss_;
    v_.H = h_ * ss_;
    const float aspect = (float)w_ / (float)h_;
    Camera cam = o_.camera;
    if (o_.autoFrame) cam = Camera::framing(geometryRenderBounds(g_, o_.sprites), o_.camera, aspect);
    v_.ortho = cam.ortho;
    const Mat4 proj = cam.projection(aspect);
    v_.vp = proj * cam.view();
    v_.basis = cameraBasis(cam);
    v_.pxPerUnit = proj.at(1, 1) * 0.5f * (float)v_.H;
}

void GeoRenderer::setupTriangles() {
    const size_t np = g_.pointCount();
    clipP_.resize(np);
    okP_.resize(np);
    parallelFor(0, (int64_t)np, 4096, [&](int64_t b, int64_t e) {
        for (int64_t i = b; i < e; ++i) {
            const Vec3 p = g_.P((size_t)i);
            clipP_[i] = v_.vp.transform(Vec4(p, 1.0f));
            okP_[i] = finite3(p) && finite4(clipP_[i]);
        }
    });
    g_.triangleVertices(triV_);
    const int64_t nt = (int64_t)triV_.size() / 3;
    constexpr int64_t kBlock = 2048;
    const int64_t nb = (nt + kBlock - 1) / kBlock;
    std::vector<std::vector<STri>> blocks((size_t)nb);
    const bool cull = !o_.doubleSided;
    parallelFor(0, nb, 1, [&](int64_t b0, int64_t b1) {
        for (int64_t blk = b0; blk < b1; ++blk) {
            std::vector<STri>& out = blocks[(size_t)blk];
            const int64_t t0 = blk * kBlock, t1 = std::min(nt, t0 + kBlock);
            for (int64_t t = t0; t < t1; ++t) {
                const int p[3] = {g_.vertexPoint[triV_[t * 3]], g_.vertexPoint[triV_[t * 3 + 1]], g_.vertexPoint[triV_[t * 3 + 2]]};
                if (!okP_[p[0]] || !okP_[p[1]] || !okP_[p[2]]) continue; // NaN / inf vertex: skip the primitive
                ClipVert poly[16] = {{clipP_[p[0]], Vec3(1, 0, 0)}, {clipP_[p[1]], Vec3(0, 1, 0)}, {clipP_[p[2]], Vec3(0, 0, 1)}};
                int n = 3;
                bool inside = true;
                for (int k = 0; k < kPlanes && inside; ++k)
                    for (int i = 0; i < 3; ++i)
                        if (planeDist(poly[i].c, k) < 0) { inside = false; break; }
                if (!inside) {
                    bool rejected = false;
                    for (int k = 0; k < kPlanes && !rejected; ++k)
                        rejected = planeDist(poly[0].c, k) < 0 && planeDist(poly[1].c, k) < 0 && planeDist(poly[2].c, k) < 0;
                    if (rejected) continue;
                    n = clipPolygon(poly, 3);
                    if (n < 3) continue;
                }
                const float sortKey = (v_.sortKey(clipP_[p[0]]) + v_.sortKey(clipP_[p[1]]) + v_.sortKey(clipP_[p[2]])) / 3.0f;
                float sx[16], sy[16], sz[16], sq[16];
                for (int i = 0; i < n; ++i) v_.project(poly[i].c, sx[i], sy[i], sz[i], sq[i]);
                for (int i = 1; i + 1 < n; ++i) {
                    const int id[3] = {0, i, i + 1};
                    STri st;
                    float x[3], y[3];
                    for (int k = 0; k < 3; ++k) {
                        x[k] = sx[id[k]];
                        y[k] = sy[id[k]];
                        st.z[k] = sz[id[k]];
                        st.q[k] = sq[id[k]];
                        st.b[k] = poly[id[k]].b;
                    }
                    if (!setupTri(st, x, y, v_.W, v_.H)) continue;
                    if (cull && !st.front) continue;
                    st.tri = (int)t;
                    st.sort = sortKey;
                    out.push_back(st);
                }
            }
        }
    });
    size_t total = 0;
    for (auto& b : blocks) total += b.size();
    tris_.reserve(total);
    for (auto& b : blocks) tris_.insert(tris_.end(), b.begin(), b.end());
}

void GeoRenderer::addClipLine(const Vec4& ca, const Vec4& cb, Vec4 cola, Vec4 colb, float hw, bool last, LineRole role) {
    if (!finite4(ca) || !finite4(cb)) return;
    float t0, t1;
    if (!clipSegment(ca, cb, t0, t1)) return;
    const Vec4 a = lerp(ca, cb, t0), b = lerp(ca, cb, t1);
    LineItem l;
    v_.project(a, l.x0, l.y0, l.z0, l.q0);
    v_.project(b, l.x1, l.y1, l.z1, l.q1);
    l.c0 = lerp(cola, colb, t0);
    l.c1 = lerp(cola, colb, t1);
    l.hw = hw;
    l.last = last || t1 < 1.0f;
    l.role = role;
    l.sort = 0.5f * (v_.sortKey(a) + v_.sortKey(b));
    const float pad = hw + 1.0f;
    l.bx0 = (int)std::max(0.0f, std::floor(std::min(l.x0, l.x1) - pad));
    l.by0 = (int)std::max(0.0f, std::floor(std::min(l.y0, l.y1) - pad));
    l.bx1 = (int)std::min((float)v_.W - 1, std::ceil(std::max(l.x0, l.x1) + pad));
    l.by1 = (int)std::min((float)v_.H - 1, std::ceil(std::max(l.y0, l.y1) + pad));
    if (l.bx0 > l.bx1 || l.by0 > l.by1) return;
    const float dx = l.x1 - l.x0, dy = l.y1 - l.y0;
    if (dx * dx + dy * dy < 1e-8f) return;
    switch (role) {
        case LineRole::Geo: lines_.push_back(l); break;
        case LineRole::Grid: gridLines_.push_back(l); break;
        case LineRole::Wire: wireLines_.push_back(l); break;
    }
}

void GeoRenderer::addWorldLine(Vec3 a, Vec3 b, Vec4 ca, Vec4 cb, float hw, bool last, LineRole role) {
    if (!finite3(a) || !finite3(b)) return;
    addClipLine(v_.vp.transform(Vec4(a, 1)), v_.vp.transform(Vec4(b, 1)), ca, cb, hw, last, role);
}

void GeoRenderer::setupLines() {
    if (g_.polylineCount() == 0) return;
    const AttrRef Cd = findFloatAttr(g_, "Cd"), Alpha = findFloatAttr(g_, "Alpha"), width = findFloatAttr(g_, "width");
    const float baseHw = std::max(0.0f, o_.lineWidth) * 0.5f * (float)ss_;
    auto color = [&](int vtx) {
        Vec4 c(1, 1, 1, 1);
        if (Cd.a) { const Vec3 v = attrColor(Cd.a, Cd.index(g_, vtx)); c.x = v.x; c.y = v.y; c.z = v.z; }
        if (Alpha.a) c.w = Alpha.a->getFloat(Alpha.index(g_, vtx));
        if (o_.shading == ShadeMode::Normals) c = Vec4(-v_.basis.fwd * 0.5f + Vec3(0.5f), c.w);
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

void GeoRenderer::setupSprites() {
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
    sprites_.resize(loose.size());
    std::vector<uint8_t> keep(loose.size(), 0);
    parallelFor(0, (int64_t)loose.size(), 4096, [&](int64_t b, int64_t e) {
        for (int64_t k = b; k < e; ++k) {
            const int i = loose[k];
            const Vec4& c = clipP_[i];
            if (planeDist(c, 0) < 0 || planeDist(c, 1) < 0) continue; // behind the camera or beyond far
            SpriteItem s;
            float q;
            v_.project(c, s.cx, s.cy, s.z, q);
            if (o_.sprites) {
                const float ps = pscale ? pscale->getFloat(i) : kDefaultPscale;
                if (!(ps > 0)) continue;
                s.r = ps * v_.pxPerUnit * q;
                s.hard = false;
            } else {
                s.r = std::max(0.0f, o_.pointSize) * (float)ss_;
                s.hard = true;
            }
            if (!std::isfinite(s.r) || !(s.r > 0)) continue;
            Vec4 col(1, 1, 1, 1);
            if (Cd) { const Vec3 v = attrColor(Cd, i); col.x = v.x; col.y = v.y; col.z = v.z; }
            if (Alpha) col.w = Alpha->getFloat(i);
            if (o_.shading == ShadeMode::Normals) col = Vec4(-v_.basis.fwd * 0.5f + Vec3(0.5f), col.w);
            s.col = col;
            s.textured = textured;
            s.sort = v_.sortKey(c);
            const float pad = std::max(s.r, 0.75f) + 1.0f;
            if (!(std::abs(s.cx) < 1e7f && std::abs(s.cy) < 1e7f)) continue;
            s.bx0 = (int)std::max(0.0f, std::floor(s.cx - pad));
            s.by0 = (int)std::max(0.0f, std::floor(s.cy - pad));
            s.bx1 = (int)std::min((float)v_.W - 1, std::ceil(s.cx + pad));
            s.by1 = (int)std::min((float)v_.H - 1, std::ceil(s.cy + pad));
            if (s.bx0 > s.bx1 || s.by0 > s.by1) continue;
            sprites_[k] = s;
            keep[k] = 1;
        }
    });
    size_t m = 0;
    for (size_t k = 0; k < loose.size(); ++k)
        if (keep[k]) sprites_[m++] = sprites_[k];
    sprites_.resize(m);
}

void GeoRenderer::setupGrid() {
    if (!o_.showGrid) return;
    // Ground grid around the point of interest, extent scaled with the view distance.
    Vec3 centre = o_.camera.target;
    if (o_.autoFrame) {
        const BBox b = geometryRenderBounds(g_, o_.sprites);
        if (b.valid()) centre = b.center();
    }
    if (!finite3(centre)) centre = Vec3(0);
    const Vec3 eye = v_.basis.pos;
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

void GeoRenderer::setupWire() {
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

void GeoRenderer::order() {
    items_.clear();
    items_.reserve(tris_.size() + lines_.size() + sprites_.size() + gridLines_.size() + wireLines_.size());
    auto pushAll = [&](Kind k, size_t n) { for (size_t i = 0; i < n; ++i) items_.push_back({k, (int)i}); };
    // Grid lines use their own array; encode them after the geometry lines.
    const int gridBase = (int)lines_.size();
    lines_.insert(lines_.end(), gridLines_.begin(), gridLines_.end());
    const int wireBase = (int)lines_.size();
    lines_.insert(lines_.end(), wireLines_.begin(), wireLines_.end());
    const int geoLines = gridBase, nGrid = wireBase - gridBase, nWire = (int)lines_.size() - wireBase;

    // Sprite order: back to front (stable) so that soft edges blend correctly.
    std::vector<int> spriteOrder(sprites_.size());
    for (size_t i = 0; i < spriteOrder.size(); ++i) spriteOrder[i] = (int)i;
    std::stable_sort(spriteOrder.begin(), spriteOrder.end(), [&](int a, int b) { return sprites_[a].sort > sprites_[b].sort; });

    if (o_.blend == BlendMode::Opaque) {
        pushAll(Kind::Tri, tris_.size());
        for (int i = 0; i < geoLines; ++i) items_.push_back({Kind::Line, i});
        for (int i : spriteOrder) items_.push_back({Kind::Sprite, i});
        for (int i = 0; i < nGrid; ++i) items_.push_back({Kind::Line, gridBase + i});
    } else {
        for (int i = 0; i < nGrid; ++i) items_.push_back({Kind::Line, gridBase + i});
        const size_t first = items_.size();
        pushAll(Kind::Tri, tris_.size());
        for (int i = 0; i < geoLines; ++i) items_.push_back({Kind::Line, i});
        if (o_.blend == BlendMode::Alpha) {
            for (size_t i = 0; i < sprites_.size(); ++i) items_.push_back({Kind::Sprite, (int)i});
            auto key = [&](const ItemRef& r) {
                switch (r.kind) {
                    case Kind::Tri: return tris_[r.idx].sort;
                    case Kind::Line: return lines_[r.idx].sort;
                    default: return sprites_[r.idx].sort;
                }
            };
            std::stable_sort(items_.begin() + (ptrdiff_t)first, items_.end(), [&](const ItemRef& a, const ItemRef& b) { return key(a) > key(b); });
        } else {
            for (int i : spriteOrder) items_.push_back({Kind::Sprite, i});
        }
    }
    for (int i = 0; i < nWire; ++i) items_.push_back({Kind::Line, wireBase + i});
}

void GeoRenderer::bin() {
    tilesX_ = (v_.W + kTile - 1) / kTile;
    tilesY_ = (v_.H + kTile - 1) / kTile;
    bins_.assign((size_t)tilesX_ * tilesY_, {});
    for (size_t i = 0; i < items_.size(); ++i) {
        int bx0, by0, bx1, by1;
        const ItemRef& r = items_[i];
        switch (r.kind) {
            case Kind::Tri: { const STri& t = tris_[r.idx]; bx0 = t.bx0; by0 = t.by0; bx1 = t.bx1; by1 = t.by1; break; }
            case Kind::Line: { const LineItem& l = lines_[r.idx]; bx0 = l.bx0; by0 = l.by0; bx1 = l.bx1; by1 = l.by1; break; }
            default: { const SpriteItem& s = sprites_[r.idx]; bx0 = s.bx0; by0 = s.by0; bx1 = s.bx1; by1 = s.by1; break; }
        }
        for (int ty = by0 / kTile; ty <= by1 / kTile; ++ty)
            for (int tx = bx0 / kTile; tx <= bx1 / kTile; ++tx) bins_[(size_t)ty * tilesX_ + tx].push_back((int32_t)i);
    }
}

void GeoRenderer::drawLine(const LineItem& l, int x0, int y0, int x1, int y1) {
    x0 = std::max(x0, l.bx0);
    y0 = std::max(y0, l.by0);
    x1 = std::min(x1, l.bx1);
    y1 = std::min(y1, l.by1);
    const float dx = l.x1 - l.x0, dy = l.y1 - l.y0;
    const float len2 = dx * dx + dy * dy;
    const float invLen = 1.0f / std::sqrt(len2);
    const bool geo = l.role == LineRole::Geo;
    const BlendMode mode = geo ? o_.blend : BlendMode::Alpha;
    for (int y = y0; y <= y1; ++y)
        for (int x = x0; x <= x1; ++x) {
            const float px = x + 0.5f - l.x0, py = y + 0.5f - l.y0;
            const float t = (px * dx + py * dy) / len2;
            if (t < 0 || t > 1 || (t == 1 && !l.last)) continue; // butt caps: joints are not drawn twice
            const float dist = std::abs(px * dy - py * dx) * invLen;
            const float cov = saturate(l.hw + 0.5f - dist);
            if (cov <= 0) continue;
            const size_t idx = (size_t)y * v_.W + x;
            const float key = l.z0 + (l.z1 - l.z0) * t;
            float& d = depth_[idx];
            if (l.role == LineRole::Wire) {
                const float bias = v_.ortho ? 2e-3f : std::abs(d) * 4e-3f;
                if (!(key <= d + bias)) continue;
            } else if (!(key < d)) {
                continue;
            }
            // Perspective-correct colour interpolation.
            const float wq0 = (1 - t) * l.q0, wq1 = t * l.q1;
            const float tc = (wq0 + wq1) != 0 ? wq1 / (wq0 + wq1) : t;
            const Vec4 c = lerp(l.c0, l.c1, tc);
            const float a = c.w * cov;
            if (mode == BlendMode::Additive) blendAdd(acc_[idx], c.xyz(), a);
            else blendOver(acc_[idx], c.xyz(), a);
            if (geo && o_.blend == BlendMode::Opaque && a >= 0.5f) d = key;
        }
}

void GeoRenderer::drawSprite(const SpriteItem& s, int x0, int y0, int x1, int y1) {
    x0 = std::max(x0, s.bx0);
    y0 = std::max(y0, s.by0);
    x1 = std::min(x1, s.bx1);
    y1 = std::min(y1, s.by1);
    // Sub-pixel sprites keep their total coverage (area) instead of vanishing.
    float r = s.r, amul = 1.0f;
    if (r < 0.75f) {
        amul = (r * r) / (0.75f * 0.75f);
        r = 0.75f;
    }
    const float invR = 1.0f / r;
    for (int y = y0; y <= y1; ++y)
        for (int x = x0; x <= x1; ++x) {
            const float dx = x + 0.5f - s.cx, dy = y + 0.5f - s.cy;
            float f;
            Vec3 col = s.col.xyz();
            float a = s.col.w;
            if (s.textured) {
                // Camera-facing textured quad; local uv (0,0) is the top-left corner.
                const float u = dx * invR * 0.5f + 0.5f, v = dy * invR * 0.5f + 0.5f;
                if (u < 0 || u >= 1 || v < 0 || v >= 1) continue;
                const Vec4 t = o_.texture->sample(u, v, WrapMode::Clamp, FilterMode::Bilinear);
                col = col * t.xyz();
                a *= t.w;
                f = 1.0f;
            } else {
                const float d = std::sqrt(dx * dx + dy * dy);
                if (s.hard) f = saturate(r + 0.5f - d);
                else f = smoothstep(1.0f, 0.5f, d * invR); // soft disc: solid core, smooth falloff to the radius
                if (o_.shading == ShadeMode::UV) col = uvChecker(Vec2(dx * invR * 0.5f + 0.5f, dy * invR * 0.5f + 0.5f));
            }
            a *= f * amul;
            if (a <= 0) continue;
            const size_t idx = (size_t)y * v_.W + x;
            float& d = depth_[idx];
            if (!(s.z < d)) continue;
            if (o_.blend == BlendMode::Additive) blendAdd(acc_[idx], col, a);
            else blendOver(acc_[idx], col, a);
            if (o_.blend == BlendMode::Opaque && a >= 0.5f) d = s.z;
        }
}

void GeoRenderer::rasterTile(int tile) {
    const int tx = tile % tilesX_, ty = tile / tilesX_;
    const int x0 = tx * kTile, y0 = ty * kTile;
    const int x1 = std::min(v_.W, x0 + kTile) - 1, y1 = std::min(v_.H, y0 + kTile) - 1;
    const std::vector<int32_t>& list = bins_[(size_t)tile];
    const int W = v_.W;
    if (o_.blend == BlendMode::Opaque) {
        // Visibility pass.
        for (int32_t it : list) {
            const ItemRef& r = items_[it];
            if (r.kind != Kind::Tri) continue;
            const STri& t = tris_[r.idx];
            rasterTri(t, x0, y0, x1, y1, [&](int x, int y, float l0, float l1, float l2) {
                const float key = l0 * t.z[0] + l1 * t.z[1] + l2 * t.z[2];
                const size_t idx = (size_t)y * W + x;
                if (key < depth_[idx]) {
                    depth_[idx] = key;
                    visId_[idx] = r.idx;
                    visL1_[idx] = l1;
                    visL2_[idx] = l2;
                }
            });
        }
        // Shade each visible pixel once.
        for (int y = y0; y <= y1; ++y)
            for (int x = x0; x <= x1; ++x) {
                const size_t idx = (size_t)y * W + x;
                const int id = visId_[idx];
                if (id < 0) continue;
                const STri& t = tris_[id];
                const float l1 = visL1_[idx], l2 = visL2_[idx];
                const Vec4 c = shader_->shade(t.tri, sourceWeights(t, 1.0f - l1 - l2, l1, l2), t.front);
                acc_[idx] = Vec4(c.xyz(), 1.0f);
            }
    }
    for (int32_t it : list) {
        const ItemRef& r = items_[it];
        switch (r.kind) {
            case Kind::Tri: {
                if (o_.blend == BlendMode::Opaque) break;
                const STri& t = tris_[r.idx];
                rasterTri(t, x0, y0, x1, y1, [&](int x, int y, float l0, float l1, float l2) {
                    const Vec4 c = shader_->shade(t.tri, sourceWeights(t, l0, l1, l2), t.front);
                    Vec4& a = acc_[(size_t)y * W + x];
                    if (o_.blend == BlendMode::Additive) blendAdd(a, c.xyz(), c.w);
                    else blendOver(a, c.xyz(), c.w);
                });
                break;
            }
            case Kind::Line: drawLine(lines_[r.idx], x0, y0, x1, y1); break;
            case Kind::Sprite: drawSprite(sprites_[r.idx], x0, y0, x1, y1); break;
        }
    }
}

std::shared_ptr<Image> GeoRenderer::resolve() {
    auto img = std::make_shared<Image>(w_, h_);
    // Exposure is limited to +-32 stops so the gain stays finite: 2^1e6 = inf, and inf x 0 (black) is NaN.
    const float gain = std::exp2(std::isfinite(o_.exposure) ? clampT(o_.exposure, -32.0f, 32.0f) : 0.0f);
    const float inv = 1.0f / (float)(ss_ * ss_);
    const Vec3 bg = o_.background.xyz();
    parallelFor(0, h_, 16, [&](int64_t yb, int64_t ye) {
        for (int y = (int)yb; y < (int)ye; ++y)
            for (int x = 0; x < w_; ++x) {
                Vec4 s(0);
                for (int sy = 0; sy < ss_; ++sy)
                    for (int sx = 0; sx < ss_; ++sx) s += acc_[(size_t)(y * ss_ + sy) * v_.W + (x * ss_ + sx)];
                s *= inv;
                Vec4 out;
                if (s.w > 1e-6f) out = Vec4(s.xyz() / s.w * gain, std::min(s.w, 1.0f));
                else out = Vec4(bg * gain, 0.0f);
                img->set(x, y, out);
            }
    });
    return img;
}

std::shared_ptr<Image> GeoRenderer::run() {
    setupView();
    setupTriangles();
    shader_ = std::make_unique<Shader>(g_, o_, triV_);
    setupLines();
    setupSprites();
    setupGrid();
    setupWire();
    order();
    bin();
    const size_t n = (size_t)v_.W * v_.H;
    opaque_ = o_.blend == BlendMode::Opaque;
    const float bgA = saturate(o_.background.w);
    bgPremul_ = Vec4(o_.background.xyz() * bgA, bgA);
    acc_.assign(n, bgPremul_);
    depth_.assign(n, std::numeric_limits<float>::infinity());
    if (opaque_) {
        visId_.assign(n, -1);
        visL1_.assign(n, 0.0f);
        visL2_.assign(n, 0.0f);
    }
    parallelFor(0, (int64_t)bins_.size(), 1, [&](int64_t b, int64_t e) {
        for (int64_t t = b; t < e; ++t) rasterTile((int)t);
    });
    return resolve();
}

} // namespace

BBox geometryRenderBounds(const Geometry& geo, bool sprites) {
    BBox b;
    const size_t np = geo.pointCount();
    std::vector<uint8_t> used;
    const Attribute* pscale = nullptr;
    if (sprites) {
        used.assign(np, 0);
        for (int32_t p : geo.vertexPoint)
            if (p >= 0 && (size_t)p < np) used[p] = 1;
        pscale = geo.points.find("pscale");
        if (pscale && (pscale->type != AttribType::Float || pscale->f.empty())) pscale = nullptr;
    }
    for (size_t i = 0; i < np; ++i) {
        const Vec3 p = geo.P(i);
        if (!finite3(p)) continue;
        float r = 0;
        if (sprites && !used[i]) {
            r = pscale ? pscale->getFloat(i) : kDefaultPscale;
            if (!std::isfinite(r) || r < 0) r = 0;
        }
        b.expand(p - Vec3(r));
        b.expand(p + Vec3(r));
    }
    return b;
}

std::shared_ptr<Image> renderGeometryCpu(const Geometry& geo, const GeoRenderOptions& opt) {
    GeoRenderer r(geo, opt);
    return r.run();
}

} // namespace vfx

// out.vat — vertex animation textures (soft-body deformation, rigid pieces, fluid triangle soups) for UE materials.
// Spec: docs/spec/10-export-ue5.md REQ-EXPORT-013 and §6; fluid mode docs/spec/20-liquids.md §4. Own format + bundled HLSL; the uv2 lookup and
// the (x, z, y) x 100 axis mapping follow the SideFX Labs conventions (docs/research/ue5-formats.md §2).
#include "export/export_internal.h"

#include <climits>
#include <cstdio>
#include <map>
#include <sstream>
#include <unordered_map>

namespace vfx {
namespace {

using namespace exportutil;

struct Quat {
    float x = 0, y = 0, z = 0, w = 1;
};

// Eigen decomposition of a symmetric 4x4 matrix (cyclic Jacobi). Returns the eigenvector of the
// largest eigenvalue; ties resolve to the lowest index (identity for a zero matrix).
void largestEigenvector(double a[4][4], double out[4]) {
    double v[4][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}, {0, 0, 0, 1}};
    for (int sweep = 0; sweep < 64; ++sweep) {
        double off = 0;
        for (int p = 0; p < 4; ++p)
            for (int q = p + 1; q < 4; ++q) off += a[p][q] * a[p][q];
        if (off < 1e-24) break;
        for (int p = 0; p < 4; ++p)
            for (int q = p + 1; q < 4; ++q) {
                if (std::abs(a[p][q]) < 1e-300) continue;
                const double theta = (a[q][q] - a[p][p]) / (2.0 * a[p][q]);
                const double t = (theta >= 0 ? 1.0 : -1.0) / (std::abs(theta) + std::sqrt(theta * theta + 1.0));
                const double c = 1.0 / std::sqrt(t * t + 1.0), s = t * c;
                for (int k = 0; k < 4; ++k) { // A = A * J
                    const double akp = a[k][p], akq = a[k][q];
                    a[k][p] = c * akp - s * akq;
                    a[k][q] = s * akp + c * akq;
                }
                for (int k = 0; k < 4; ++k) { // A = J^T * A
                    const double apk = a[p][k], aqk = a[q][k];
                    a[p][k] = c * apk - s * aqk;
                    a[q][k] = s * apk + c * aqk;
                }
                for (int k = 0; k < 4; ++k) {
                    const double vkp = v[k][p], vkq = v[k][q];
                    v[k][p] = c * vkp - s * vkq;
                    v[k][q] = s * vkp + c * vkq;
                }
            }
    }
    int best = 0;
    for (int k = 1; k < 4; ++k)
        if (a[k][k] > a[best][best] + 1e-12) best = k;
    for (int k = 0; k < 4; ++k) out[k] = v[k][best];
}

// Least-squares rigid fit (Horn's quaternion method): rotation q with Y - Cy ~= rotate(q, X - Cx).
Quat fitRotation(const std::vector<Vec3>& X, Vec3 cx, const std::vector<Vec3>& Y, Vec3 cy) {
    double S[3][3] = {};
    for (size_t i = 0; i < X.size(); ++i) {
        const Vec3 a = X[i] - cx, b = Y[i] - cy;
        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 3; ++c) S[r][c] += (double)a[r] * (double)b[c];
    }
    const double xx = S[0][0], xy = S[0][1], xz = S[0][2], yx = S[1][0], yy = S[1][1], yz = S[1][2], zx = S[2][0], zy = S[2][1], zz = S[2][2];
    double N[4][4] = {{xx + yy + zz, yz - zy, zx - xz, xy - yx},
                      {yz - zy, xx - yy - zz, xy + yx, zx + xz},
                      {zx - xz, xy + yx, -xx + yy - zz, yz + zy},
                      {xy - yx, zx + xz, yz + zy, -xx - yy + zz}};
    double e[4];
    largestEigenvector(N, e);
    const double len = std::sqrt(e[0] * e[0] + e[1] * e[1] + e[2] * e[2] + e[3] * e[3]);
    if (len < 1e-12) return {};
    Quat q{(float)(e[1] / len), (float)(e[2] / len), (float)(e[3] / len), (float)(e[0] / len)};
    return q;
}

// Point normals for one frame (N attribute, else computed from polygons, else +Y).
std::vector<Vec3> pointNormals(const Geometry& g) {
    std::vector<Vec3> n(g.pointCount(), Vec3(0, 1, 0));
    if (const Attribute* a = g.points.find("N"); a && a->type == AttribType::Float && a->tupleSize >= 3) {
        for (size_t i = 0; i < n.size(); ++i) n[i] = normalize(a->getVec3(i));
        return n;
    }
    if (g.triangleCount() == 0) return n;
    Geometry tmp(g);
    tmp.computePointNormals();
    const Attribute* a = tmp.points.find("N");
    for (size_t i = 0; i < n.size(); ++i) n[i] = a->getVec3(i);
    return n;
}

std::string hnum(double v) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.9g", v);
    std::string s = buf;
    if (s.find_first_of(".eEn") == std::string::npos) s += ".0";
    return s;
}

std::string hlslSoft(const std::string& name, int W, int H, int R, int F, double fps, float pmin, float pmax, bool normalized, bool loop, bool normals) {
    std::ostringstream o;
    o << "// VFXTool vertex animation texture (soft body) - " << name << "\n"
      << "// Paste into a material Custom node (Output Type: CMOT Float3) and connect the result to World Position Offset.\n"
      << "// Material settings: Tangent Space Normal = off if you use the normal texture; mesh imported with full-precision UVs.\n"
      << "// Custom node inputs:\n"
      << "//   UV2      float2  TexCoord[1] (the uv2 lookup set written into SM_" << name << "_VAT)\n"
      << "//   Frame    float   animation frame, e.g. Time * FPS (" << hnum(fps) << ") ; fractions are floored\n"
      << "//   PosTex   Texture Object  T_" << name << "_VAT_Pos (sampler: nearest, clamp, no mips, sRGB off)\n"
      << "// Layout: width " << W << ", height " << H << " = frames " << F << " x rows_per_frame " << R
      << "; frame f lives in rows [f*R, f*R+R), frame 0 at the top.\n"
      << "// Texels hold the offset from the rest pose in UE space (cm): toUnreal(P_f - P_rest)"
      << (normalized ? ", normalised to 0..1 by PositionMin/Max.\n" : ", stored raw (half float).\n")
      << "// WPO is in world space: for scaled/rotated actors wrap the result in TransformVector (Local -> World).\n\n";
    o << "const float Frames = " << hnum(F) << ";\n"
      << "const float RowsPerFrame = " << hnum(R) << ";\n"
      << "const float TexHeight = " << hnum(H) << ";\n"
      << "const float PositionMin = " << hnum(pmin) << ";\n"
      << "const float PositionMax = " << hnum(pmax) << ";\n"
      << (loop ? "float f = Frames > 0 ? fmod(floor(Frame), Frames) : 0;\nif (f < 0) f += Frames;\n"
               : "float f = clamp(floor(Frame), 0, Frames - 1);\n")
      << "float2 uv = UV2 + float2(0, f * RowsPerFrame / TexHeight);\n"
      << "float3 offset = PosTex.SampleLevel(PosTexSampler, uv, 0).rgb;\n";
    if (normalized) o << "offset = PositionMin + offset * (PositionMax - PositionMin);\n";
    o << "return offset;\n";
    if (normals) {
        o << "\n// ---- Normal (second Custom node, Output Type CMOT Float3, connect to Normal with Tangent Space Normal off):\n"
          << "// inputs UV2, Frame, NrmTex (T_" << name << "_VAT_Nrm, nearest, clamp, no mips, sRGB off)\n"
          << "// float f = ... (same frame logic as above);\n"
          << "// float2 uv = UV2 + float2(0, f * RowsPerFrame / TexHeight);\n"
          << "// return normalize(NrmTex.SampleLevel(NrmTexSampler, uv, 0).rgb * 2 - 1);\n";
    }
    return o.str();
}

std::string hlslRigid(const std::string& name, int W, int H, int F, double fps, float pmin, float pmax, bool normalized, bool loop) {
    std::ostringstream o;
    o << "// VFXTool vertex animation texture (rigid pieces) - " << name << "\n"
      << "// Paste into a material Custom node (Output Type: CMOT Float3) and connect the result to World Position Offset.\n"
      << "// Custom node inputs:\n"
      << "//   UV2      float2  TexCoord[1] (uv2.x = (piece + 0.5) / " << W << ", uv2.y = frame-0 row)\n"
      << "//   LocalPos float3  Local Position (pre-skinned / object space, cm)\n"
      << "//   Frame    float   animation frame, e.g. Time * FPS (" << hnum(fps) << ")\n"
      << "//   PosTex   Texture Object  T_" << name << "_VAT_Pos (piece centroid, absolute UE cm; nearest, clamp, no mips, sRGB off)\n"
      << "//   RotTex   Texture Object  T_" << name << "_VAT_Rot (quaternion xyzw from the rest pose, UE space)\n"
      << "// Layout: one column per piece (" << W << "), one row per frame (" << H << ", frame 0 at the top).\n"
      << "// P_out = rotate(q_f, LocalPos - C_0) + C_f ; WPO = P_out - LocalPos. Rotate the vertex normal by q_f as well.\n\n";
    o << "const float Frames = " << hnum(F) << ";\n"
      << "const float PositionMin = " << hnum(pmin) << ";\n"
      << "const float PositionMax = " << hnum(pmax) << ";\n"
      << (loop ? "float f = Frames > 0 ? fmod(floor(Frame), Frames) : 0;\nif (f < 0) f += Frames;\n"
               : "float f = clamp(floor(Frame), 0, Frames - 1);\n")
      << "float2 uv0 = float2(UV2.x, 0.5 / Frames);\n"
      << "float2 uvf = float2(UV2.x, (f + 0.5) / Frames);\n"
      << "float3 c0 = PosTex.SampleLevel(PosTexSampler, uv0, 0).rgb;\n"
      << "float3 cf = PosTex.SampleLevel(PosTexSampler, uvf, 0).rgb;\n";
    if (normalized) o << "c0 = PositionMin + c0 * (PositionMax - PositionMin);\ncf = PositionMin + cf * (PositionMax - PositionMin);\n";
    o << "float4 q = RotTex.SampleLevel(RotTexSampler, uvf, 0);\n"
      << "float3 v = LocalPos - c0;\n"
      << "float3 t = 2 * cross(q.xyz, v);\n"
      << "float3 p = v + q.w * t + cross(q.xyz, t) + cf;\n"
      << "return p - LocalPos;\n";
    return o.str();
}

// ---------------------------------------------------------------- fluid mode (changing topology)
// Spec: docs/spec/20-liquids.md §4 (REQ-LIQUID-030). Triangle soup with a fixed budget of T triangles
// (3T vertices); every frame stores absolute positions per vertex, unused slots collapse to a point.

struct SoupFrame {
    std::vector<Vec3> p, n; // 3 per triangle
    std::vector<Vec4> c;    // 3 per triangle when colours are baked
    BBox box;
    size_t tris() const { return p.size() / 3; }
};

SoupFrame soupOf(const Geometry& g, bool colors) {
    SoupFrame s;
    std::vector<int32_t> tv;
    g.triangleVertices(tv);
    const Attribute* vN = g.vertices.find("N");
    if (vN && (vN->type != AttribType::Float || vN->tupleSize < 3)) vN = nullptr;
    std::vector<Vec3> pn;
    if (!vN) pn = pointNormals(g);
    AttribOwner cdOwner = AttribOwner::Point, aOwner = AttribOwner::Point;
    const Attribute* cd = colors ? g.findPointOrVertex("Cd", &cdOwner) : nullptr;
    const Attribute* al = colors ? g.findPointOrVertex("Alpha", &aOwner) : nullptr;
    if (cd && cd->type != AttribType::Float) cd = nullptr;
    if (al && al->type != AttribType::Float) al = nullptr;
    s.p.reserve(tv.size());
    s.n.reserve(tv.size());
    for (size_t k = 0; k + 2 < tv.size(); k += 3) {
        bool ok = true;
        for (int j = 0; j < 3; ++j) {
            const Vec3 q = g.P((size_t)g.vertexPoint[(size_t)tv[k + j]]);
            ok = ok && std::isfinite(q.x) && std::isfinite(q.y) && std::isfinite(q.z);
        }
        if (!ok) continue;
        for (int j = 0; j < 3; ++j) {
            const size_t v = (size_t)tv[k + j], pt = (size_t)g.vertexPoint[v];
            const Vec3 q = g.P(pt);
            s.p.push_back(q);
            s.box.expand(q);
            s.n.push_back(vN ? normalize(vN->getVec3(v)) : pn[pt]);
            if (colors) {
                Vec4 c(1, 1, 1, 1);
                if (cd) {
                    const Vec3 rgb = cd->getVec3(cdOwner == AttribOwner::Vertex ? v : pt);
                    c = Vec4(rgb, 1.0f);
                }
                if (al) c.w = al->getFloat(aOwner == AttribOwner::Vertex ? v : pt);
                s.c.push_back(c);
            }
        }
    }
    return s;
}

// Vertex clustering: snap vertices to a grid of `cell` metres (cluster = mean position), drop
// triangles that collapse. Clusters are numbered in first-use order (deterministic).
SoupFrame clusterSoup(const SoupFrame& in, float cell) {
    struct Cl {
        Vec3 p, n;
        Vec4 c;
        int count = 0;
    };
    std::unordered_map<uint64_t, int> index;
    std::vector<Cl> cl;
    std::vector<int> of(in.p.size());
    const Vec3 o = in.box.min;
    for (size_t i = 0; i < in.p.size(); ++i) {
        const Vec3 q = (in.p[i] - o) / cell;
        const uint64_t key = ((uint64_t)(uint32_t)(int)std::floor(q.x) & 0x1fffff) | (((uint64_t)(uint32_t)(int)std::floor(q.y) & 0x1fffff) << 21) |
                             (((uint64_t)(uint32_t)(int)std::floor(q.z) & 0x1fffff) << 42);
        auto [it, fresh] = index.emplace(key, (int)cl.size());
        if (fresh) cl.push_back({});
        Cl& c = cl[(size_t)it->second];
        c.p += in.p[i];
        c.n += in.n[i];
        if (!in.c.empty()) c.c += in.c[i];
        ++c.count;
        of[i] = it->second;
    }
    SoupFrame out;
    for (size_t t = 0; t < in.tris(); ++t) {
        const int a = of[3 * t], b = of[3 * t + 1], c = of[3 * t + 2];
        if (a == b || b == c || a == c) continue;
        for (int k : {a, b, c}) {
            const Cl& q = cl[(size_t)k];
            const Vec3 p = q.p / (float)q.count;
            out.p.push_back(p);
            out.n.push_back(normalize(q.n));
            if (!in.c.empty()) out.c.push_back(q.c / (float)q.count);
            out.box.expand(p);
        }
    }
    return out;
}

std::string hlslFluid(const std::string& name, int W, int H, int R, int F, int V, double fps, float pmin, float pmax, Vec3 offset, bool normalized,
                      bool loop, bool normals, bool colors) {
    std::ostringstream o;
    o << "// VFXTool vertex animation texture (fluid: changing topology) - " << name << "\n"
      << "// Paste into a material Custom node (Output Type: CMOT Float3) and connect the result to World Position Offset.\n"
      << "// Material settings: Tangent Space Normal = off if you use the normal texture; mesh imported with full-precision UVs,\n"
      << "// degenerate triangles kept and bounds extended to the whole animation (see the mesh entry of the manifest).\n"
      << "// Custom node inputs:\n"
      << "//   UV2      float2  TexCoord[1] (the uv2 lookup set written into SM_" << name << "_VAT)\n"
      << "//   LocalPos float3  Local Position (object space, cm)\n"
      << "//   Frame    float   animation frame, e.g. Time * FPS (" << hnum(fps) << ") ; fractions are floored\n"
      << "//   PosTex   Texture Object  T_" << name << "_VAT_Pos (sampler: nearest, clamp, no mips, sRGB off)\n"
      << "// Layout: " << V << " vertices (" << V / 3 << " triangle slots), width " << W << ", height " << H << " = frames " << F
      << " x rows_per_frame " << R << "; frame f lives in rows [f*R, f*R+R), frame 0 at the top.\n"
      << "// Texels hold the vertex position in UE space (cm) relative to PositionOffset (the centre of the animation bounds;\n"
      << "// absolute position = texel + PositionOffset)"
      << (normalized ? ", normalised to 0..1 by PositionMin/Max.\n" : ", stored as half floats.\n")
      << "// Unused triangle slots of a frame are collapsed to one point (zero area, not drawn).\n"
      << "// WPO is in world space: for scaled/rotated actors transform the decoded position (Local -> World) before subtracting.\n\n";
    o << "const float Frames = " << hnum(F) << ";\n"
      << "const float RowsPerFrame = " << hnum(R) << ";\n"
      << "const float TexHeight = " << hnum(H) << ";\n"
      << "const float PositionMin = " << hnum(pmin) << ";\n"
      << "const float PositionMax = " << hnum(pmax) << ";\n"
      << "const float3 PositionOffset = float3(" << hnum(offset.x) << ", " << hnum(offset.y) << ", " << hnum(offset.z) << ");\n"
      << (loop ? "float f = Frames > 0 ? fmod(floor(Frame), Frames) : 0;\nif (f < 0) f += Frames;\n"
               : "float f = clamp(floor(Frame), 0, Frames - 1);\n")
      << "float2 uv = UV2 + float2(0, f * RowsPerFrame / TexHeight);\n"
      << "float3 p = PosTex.SampleLevel(PosTexSampler, uv, 0).rgb;\n";
    if (normalized) o << "p = PositionMin + p * (PositionMax - PositionMin);\n";
    o << "p += PositionOffset;\n";
    o << "return p - LocalPos;\n";
    if (normals)
        o << "\n// ---- Normal (second Custom node, Output Type CMOT Float3, connect to Normal with Tangent Space Normal off):\n"
          << "// inputs UV2, Frame, NrmTex (T_" << name << "_VAT_Nrm, nearest, clamp, no mips, sRGB off)\n"
          << "// float f = ... (same frame logic as above);\n"
          << "// float2 uv = UV2 + float2(0, f * RowsPerFrame / TexHeight);\n"
          << "// return normalize(NrmTex.SampleLevel(NrmTexSampler, uv, 0).rgb * 2 - 1);\n";
    if (colors)
        o << "\n// ---- Colour (third Custom node, Output Type CMOT Float4; RGB = Cd (linear), A = Alpha):\n"
          << "// inputs UV2, Frame, ColTex (T_" << name << "_VAT_Col, nearest, clamp, no mips, sRGB off)\n"
          << "// float2 uv = UV2 + float2(0, f * RowsPerFrame / TexHeight);\n"
          << "// return ColTex.SampleLevel(ColTexSampler, uv, 0);\n";
    return o.str();
}

void exportVatFluid(CookContext& ctx, ExportSink& sink) {
    const std::string base = baseName(ctx);
    const std::string& node = ctx.node().name;
    const bool exr = ctx.menuIs("position_format", "exr16");
    const bool writeNormals = ctx.b("normals");
    const bool writeColors = ctx.b("colors");
    const bool loop = ctx.b("loop");
    const int maxWidth = clampT(ctx.i("max_width"), 3, 8192);
    const double step = ctx.params().d("frame_step");
    const std::vector<double> frames = frameRange(ctx, ctx.params().d("start_frame"), ctx.params().d("end_frame"), step);
    const int F = (int)frames.size();
    if (F > 8192) ctx.fail("fluid VAT: " + std::to_string(F) + " frames do not fit in an 8192-texel texture; raise frame_step or shorten the range");

    // Triangle budget: the parameter (0 = the largest frame), then the 8192-row texture limit. The cap is
    // known before any frame is read, so every frame above it is decimated as soon as it is read: peak
    // memory is bounded by budget x frames, not by input triangles x frames.
    const size_t rowsMax = (size_t)(8192 / std::max(1, F));
    const size_t texCap = rowsMax * (size_t)maxWidth / 3;
    if (texCap == 0) ctx.fail("fluid VAT: no triangle fits the texture limits; raise max_width or frame_step");
    const size_t requested = ctx.i("max_triangles") > 0 ? (size_t)ctx.i("max_triangles") : 0;
    const size_t cap = requested > 0 ? std::min(requested, texCap) : texCap;
    std::vector<SoupFrame> soup((size_t)F);
    std::vector<size_t> before((size_t)F, 0);
    size_t Tmax = 0;
    auto decimate = [&](SoupFrame& s, size_t T) {
        double edge = 0;
        for (size_t t = 0; t < s.tris(); ++t) edge += length(s.p[3 * t + 1] - s.p[3 * t]);
        float cell = (float)(edge / (double)s.tris()) * std::sqrt((float)s.tris() / (float)T);
        SoupFrame d = clusterSoup(s, std::max(cell, 1e-6f));
        for (int it = 0; it < 80 && d.tris() > T; ++it) {
            if (ctx.cancelled()) ctx.fail("cancelled");
            cell *= 1.25f;
            d = clusterSoup(s, cell);
        }
        s = std::move(d);
    };
    for (int k = 0; k < F; ++k) {
        if (ctx.cancelled()) ctx.fail("cancelled");
        reportProgress(sink, 0.6f * (float)k / (float)F, "VAT " + base + ": frame " + std::to_string(frames[(size_t)k]));
        GeometryPtr g = ctx.geoAt(0, frames[(size_t)k]);
        if (!g) ctx.fail("input geometry missing at frame " + std::to_string(frames[(size_t)k]));
        SoupFrame& s = soup[(size_t)k];
        s = soupOf(*g, writeColors);
        g.reset();
        before[(size_t)k] = s.tris();
        Tmax = std::max(Tmax, s.tris());
        if (s.tris() > cap) decimate(s, cap);
    }
    if (Tmax == 0) ctx.fail("fluid VAT: the input has no triangles in the frame range (mesh the liquid first, e.g. geo.particlesurface)");

    size_t T = requested > 0 ? requested : Tmax;
    if (T > texCap) {
        ctx.warn("fluid VAT: " + std::to_string(T) + " triangles x " + std::to_string(F) + " frames do not fit in an 8192-row texture of width " +
                 std::to_string(maxWidth) + "; the budget is lowered to " + std::to_string(texCap) +
                 " triangles (raise max_width or frame_step, shorten the range, or mesh coarser)");
        T = texCap;
    }
    std::vector<double> decimated;
    std::string decimatedText;
    for (int k = 0; k < F; ++k) {
        if (before[(size_t)k] <= T) continue;
        decimated.push_back(frames[(size_t)k]);
        if (decimated.size() <= 8)
            decimatedText += (decimatedText.empty() ? "" : ", ") + std::to_string((int)std::lround(frames[(size_t)k])) + " (" + std::to_string(before[(size_t)k]) + " -> " +
                             std::to_string(soup[(size_t)k].tris()) + ")";
    }
    if (!decimated.empty())
        ctx.warn("fluid VAT: " + std::to_string(decimated.size()) + " frame(s) exceed the budget of " + std::to_string(T) +
                 " triangles and were decimated by vertex clustering: frames " + decimatedText + (decimated.size() > 8 ? ", ..." : "") +
                 ". Raise max_triangles or mesh the liquid coarser (voxel_size) to avoid it.");

    const size_t V = 3 * T;
    const int W = (int)std::min<size_t>(V, (size_t)maxWidth);
    const int R = (int)((V + (size_t)W - 1) / (size_t)W);
    const int H = F * R;
    Image pos(W, H, Vec4(0, 0, 0, 1));
    Image nrm, col;
    if (writeNormals) nrm = Image(W, H, Vec4(0.5f, 0.5f, 1.0f, 1.0f));
    if (writeColors) col = Image(W, H, Vec4(1, 1, 1, 1));
    float pmin = 1e30f, pmax = -1e30f;
    BBox animBox;
    json perFrame = json::array();
    Vec3 lastCentre(0);
    for (int f = 0; f < F; ++f) {
        const SoupFrame& s = soup[(size_t)f];
        perFrame.push_back(s.tris());
        if (s.box.valid()) lastCentre = s.box.center();
        const Vec3 centre = toUnrealPosition(lastCentre);
        for (size_t i = 0; i < V; ++i) {
            const int c = (int)(i % (size_t)W), row = f * R + (int)(i / (size_t)W);
            const bool used = i < s.p.size();
            const Vec3 q = used ? toUnrealPosition(s.p[i]) : centre;
            if (used) animBox.expand(q);
            pos.set(c, row, Vec4(q, 1.0f));
            if (writeNormals) nrm.set(c, row, Vec4(Vec3(0.5f) + toUnrealDirection(used ? s.n[i] : Vec3(0, 1, 0)) * 0.5f, 1.0f));
            if (writeColors && used) {
                const Vec4 cc = s.c[i];
                col.set(c, row, Vec4(saturate(cc.x), saturate(cc.y), saturate(cc.z), saturate(cc.w)));
            }
        }
    }
    // Positions are stored relative to the centre of the animation bounds (position_offset), so the precision
    // depends on the size of the liquid, not on how far it is from the origin: absolute half floats (exr16)
    // lost cm at 100 m and saturated at 655 m. Half floats keep 11 significant bits (about |q| / 2048 cm),
    // png16 1/65535 of the range. Padding texels after the last vertex of a frame are 0 (= the centre).
    const bool normalized = !exr;
    const Vec3 offset = animBox.valid() ? animBox.center() : Vec3(0);
    for (int f = 0; f < F; ++f)
        for (int r = 0; r < R; ++r)
            for (int x = 0; x < W; ++x) {
                float* px = pos.px(x, f * R + r);
                const bool texel = (size_t)r * (size_t)W + (size_t)x < V;
                for (int c = 0; c < 3; ++c) {
                    px[c] = texel ? px[c] - offset[c] : 0.0f;
                    pmin = std::min(pmin, px[c]);
                    pmax = std::max(pmax, px[c]);
                }
            }
    if (pmin > pmax) pmin = pmax = 0;
    const float maxRel = std::max(std::abs(pmin), std::abs(pmax));
    if (exr && maxRel > 65000.0f)
        ctx.fail("fluid VAT: the liquid spans " + std::to_string((long long)std::lround(2 * maxRel)) +
                 " cm, too large for half-float positions (exr16 saturates at 65504 cm from the centre); use position_format png16");
    if (exr && maxRel > 2048.0f)
        ctx.warn("fluid VAT: the liquid spans " + std::to_string((long long)std::lround(2 * maxRel)) + " cm; half-float positions (exr16) keep only about " +
                 std::to_string((long long)std::lround(maxRel / 2048.0f)) + " cm near its edges. Use position_format png16 for finer positions");
    if (normalized) {
        float range = pmax - pmin;
        if (range < 1e-6f) { pmax = pmin + 1.0f; range = 1.0f; }
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x) {
                float* px = pos.px(x, y);
                for (int c = 0; c < 3; ++c) px[c] = saturate((px[c] - pmin) / range);
                px[3] = 1.0f;
            }
    }
    if (ctx.cancelled()) ctx.fail("cancelled");
    reportProgress(sink, 0.8f, "VAT " + base + ": writing textures");

    const std::string posName = "T_" + base + "_VAT_Pos", nrmName = "T_" + base + "_VAT_Nrm", colName = "T_" + base + "_VAT_Col";
    const std::string meshName = "SM_" + base + "_VAT", vatName = base + "_VAT";
    const std::string posFile = posName + (exr ? ".exr" : ".png"), nrmFile = nrmName + ".png", colFile = colName + ".png";
    const std::string meshFile = meshName + ".glb", jsonFile = vatName + ".json", hlslFile = vatName + ".ush";
    auto dataTexMeta = [&](const std::string& assetName, const Image& img, const std::string& format, const std::string& compression,
                           const std::string& role, const std::string& lodGroup) {
        json m = textureMeta(assetName, node, img, format, 4, false, compression, "clamp", false, role);
        m["filter"] = "nearest";
        m["lod_group"] = lodGroup;
        m["vat"] = true;
        return m;
    };
    {
        ImageWriteOptions wo;
        wo.format = exr ? ImageFileFormat::EXR16 : ImageFileFormat::PNG16;
        wo.channels = 4;
        const std::string path = joinPath(sink.directory, posFile);
        writeImageOrFail(ctx, path, pos, wo);
        sink.add(path, "texture", dataTexMeta(posName, pos, exr ? "exr16" : "png16", "hdr", "vat_position", "16bit_data"));
    }
    if (writeNormals) {
        ImageWriteOptions wo;
        wo.format = ImageFileFormat::PNG8;
        wo.channels = 4;
        const std::string path = joinPath(sink.directory, nrmFile);
        writeImageOrFail(ctx, path, nrm, wo);
        sink.add(path, "texture", dataTexMeta(nrmName, nrm, "png8", "vector_displacement", "vat_normal", "8bit_data"));
    }
    if (writeColors) {
        ImageWriteOptions wo;
        wo.format = ImageFileFormat::PNG8;
        wo.channels = 4;
        const std::string path = joinPath(sink.directory, colFile);
        writeImageOrFail(ctx, path, col, wo);
        sink.add(path, "texture", dataTexMeta(colName, col, "png8", "vector_displacement", "vat_color", "8bit_data"));
    }

    // Rest mesh: T independent triangles. Slots used at frame 0 sit at their frame-0 position, the
    // others are 1 cm triangles at the centre (never degenerate, so importers keep them).
    auto mesh = std::make_shared<Geometry>();
    mesh->addPoints(V);
    Attribute& N = mesh->points.addFloat("N", 3);
    Attribute& uv = mesh->points.addFloat("uv", 2);
    Attribute& uv2 = mesh->points.addFloat("uv2", 2);
    const SoupFrame& s0 = soup[0];
    const Vec3 c0 = s0.box.valid() ? s0.box.center() : (animBox.valid() ? Vec3(animBox.center().x, animBox.center().z, animBox.center().y) * 0.01f : Vec3(0));
    for (size_t i = 0; i < V; ++i) {
        const bool used = i < s0.p.size();
        const int k = (int)(i % 3);
        const Vec3 p = used ? s0.p[i] : c0 + (k == 1 ? Vec3(0.01f, 0, 0) : k == 2 ? Vec3(0, 0, 0.01f) : Vec3(0));
        mesh->setP(i, p);
        N.setVec3(i, used ? s0.n[i] : Vec3(0, 1, 0));
        uv.setVec2(i, Vec2(0, 0));
        uv2.setVec2(i, Vec2(((float)(i % (size_t)W) + 0.5f) / (float)W, ((float)(i / (size_t)W) + 0.5f) / (float)H));
    }
    for (size_t t = 0; t < T; ++t) mesh->addTriangle((int)(3 * t), (int)(3 * t + 1), (int)(3 * t + 2));
    if (!animBox.valid()) animBox.expand(Vec3(0));
    {
        MeshWriteOptions mo;
        mo.name = meshName;
        const std::vector<uint8_t> bytes = encodeGlb(*mesh, mo);
        const std::string path = joinPath(sink.directory, meshFile);
        writeBytesOrFail(ctx, path, bytes.data(), bytes.size());
        json m = json::object();
        m["name"] = meshName;
        m["node"] = node;
        m["format"] = "glb";
        m["vertices"] = V;
        m["triangles"] = T;
        m["has_vertex_colors"] = false;
        m["uv_sets"] = 2;
        const BBox b = mesh->bounds();
        m["bounds_min"] = vec3Json(toUnrealPosition(b.min));
        m["bounds_max"] = vec3Json(toUnrealPosition(b.max));
        m["vat"] = true;
        m["vat_uv_channel"] = 1;
        m["vat_mode"] = "fluid";
        m["vat_bounds_min"] = vec3Json(animBox.min);
        m["vat_bounds_max"] = vec3Json(animBox.max);
        sink.add(path, "mesh", m);
    }

    const double fps = ctx.fps() / step;
    json vat = json::object();
    vat["mode"] = "fluid";
    vat["frames"] = F;
    vat["fps"] = fps;
    vat["width"] = W;
    vat["height"] = H;
    vat["rows_per_frame"] = R;
    vat["vertices"] = V;
    vat["triangles"] = T;
    vat["triangles_per_frame"] = perFrame;
    vat["position_texture"] = posFile;
    vat["normal_texture"] = writeNormals ? json(nrmFile) : json(nullptr);
    vat["color_texture"] = writeColors ? json(colFile) : json(nullptr);
    vat["mesh"] = meshFile;
    vat["positions"] = "absolute";
    vat["position_min"] = pmin;
    vat["position_max"] = pmax;
    vat["position_offset"] = vec3Json(offset);
    vat["normalized"] = normalized;
    vat["loop"] = loop;
    vat["frame_start"] = frames.front();
    vat["frame_step"] = step;
    vat["units"] = "cm";
    vat["space"] = "unreal";
    vat["bounds_min"] = vec3Json(animBox.min);
    vat["bounds_max"] = vec3Json(animBox.max);
    vat["decimated_frames"] = decimated;
    vat["hlsl"] = hlslFile;
    const std::string jtext = vat.dump(2) + "\n";
    const std::string jpath = joinPath(sink.directory, jsonFile);
    writeBytesOrFail(ctx, jpath, jtext.data(), jtext.size());

    const std::string hlsl = hlslFluid(base, W, H, R, F, (int)V, fps, pmin, pmax, offset, normalized, loop, writeNormals, writeColors);
    const std::string hpath = joinPath(sink.directory, hlslFile);
    writeBytesOrFail(ctx, hpath, hlsl.data(), hlsl.size());
    json hm = json::object();
    hm["name"] = vatName + "_HLSL";
    hm["node"] = node;
    hm["role"] = "vat_hlsl";
    sink.add(hpath, "data", hm);

    json meta = vat;
    meta["name"] = vatName;
    meta["node"] = node;
    json files = json::object();
    files["position_texture"] = posFile;
    if (writeNormals) files["normal_texture"] = nrmFile;
    if (writeColors) files["color_texture"] = colFile;
    files["mesh"] = meshFile;
    files["meta"] = jsonFile;
    files["hlsl"] = hlslFile;
    meta["files"] = files;
    sink.add(jpath, "vat", meta);
    reportProgress(sink, 1.0f, "VAT " + base + " written");
}

void exportVat(CookContext& ctx, ExportSink& sink) {
    if (ctx.menuIs("mode", "fluid")) {
        exportVatFluid(ctx, sink);
        return;
    }
    const std::string base = baseName(ctx);
    const std::string& node = ctx.node().name;
    const bool soft = ctx.menuIs("mode", "soft");
    const bool exr = ctx.menuIs("position_format", "exr16");
    const bool writeNormals = ctx.b("normals");
    const bool loop = ctx.b("loop");
    const int maxWidth = clampT(ctx.i("max_width"), 1, 8192);
    const double step = ctx.params().d("frame_step");
    const std::vector<double> frames = frameRange(ctx, ctx.params().d("start_frame"), ctx.params().d("end_frame"), step);
    const int F = (int)frames.size();

    std::vector<GeometryPtr> geos;
    for (int k = 0; k < F; ++k) {
        if (ctx.cancelled()) ctx.fail("cancelled");
        reportProgress(sink, 0.7f * (float)k / (float)F, "VAT " + base + ": frame " + std::to_string(frames[(size_t)k]));
        GeometryPtr g = ctx.geoAt(0, frames[(size_t)k]);
        if (!g) ctx.fail("input geometry missing at frame " + std::to_string(frames[(size_t)k]));
        geos.push_back(std::move(g));
    }
    const Geometry& rest = *geos[0];
    const size_t N = rest.pointCount();
    if (N == 0) ctx.fail("input geometry is empty at the start frame");
    for (int k = 1; k < F; ++k)
        if (geos[(size_t)k]->pointCount() != N)
            ctx.fail("point count changes over time (" + std::to_string(N) + " at frame " + std::to_string(frames[0]) + ", " +
                     std::to_string(geos[(size_t)k]->pointCount()) + " at frame " + std::to_string(frames[(size_t)k]) +
                     "): VAT needs a fixed topology; use out.pointcache for changing point counts");

    int W = 0, R = 1, H = 0;
    std::vector<int> pieceOfPoint; // rigid: column (piece index) per point
    int numPieces = 0;
    if (soft) {
        W = (int)std::min<size_t>(N, (size_t)maxWidth);
        R = (int)((N + (size_t)W - 1) / (size_t)W);
        H = F * R;
    } else {
        // Piece per point: point attribute, else the first primitive that uses the point.
        std::vector<int> piece(N, INT32_MIN);
        if (const Attribute* a = rest.points.find("piece")) {
            for (size_t i = 0; i < N; ++i) piece[i] = a->type == AttribType::Int ? a->i[i] : (int)std::lround(a->type == AttribType::Float ? a->f[i * a->tupleSize] : 0.0f);
        } else if (const Attribute* pa = rest.prims.find("piece")) {
            for (size_t r = rest.primCount(); r-- > 0;) { // reverse so the first primitive wins
                const int pv = pa->type == AttribType::Int ? pa->i[r] : (int)std::lround(pa->type == AttribType::Float ? pa->f[r * pa->tupleSize] : 0.0f);
                for (int c = 0; c < rest.primVertexCount(r); ++c) piece[(size_t)rest.primPoint(r, c)] = pv;
            }
        } else {
            ctx.fail("rigid mode needs a 'piece' attribute (point or primitive integer) identifying the fragments");
        }
        std::map<int, int> index;
        for (int p : piece) index.emplace(p, 0);
        for (auto& [p, idx] : index) idx = numPieces++;
        pieceOfPoint.resize(N);
        for (size_t i = 0; i < N; ++i) pieceOfPoint[i] = index[piece[i]];
        if (numPieces > maxWidth) ctx.fail(std::to_string(numPieces) + " pieces exceed max_width " + std::to_string(maxWidth) + " (one column per piece)");
        W = numPieces;
        R = 1;
        H = F;
    }
    if (H > 8192) ctx.fail("VAT texture height " + std::to_string(H) + " exceeds 8192: increase max_width, frame_step or shorten the frame range");

    Image pos(W, H, Vec4(0, 0, 0, 1));
    Image nrm, rot;
    float pmin = 1e30f, pmax = -1e30f;
    auto track = [&](Vec3 v) { for (int c = 0; c < 3; ++c) { pmin = std::min(pmin, v[c]); pmax = std::max(pmax, v[c]); } };

    if (soft) {
        if (writeNormals) nrm = Image(W, H, Vec4(0.5f, 0.5f, 0.5f, 1.0f));
        for (int f = 0; f < F; ++f) {
            const Geometry& g = *geos[(size_t)f];
            std::vector<Vec3> normals;
            if (writeNormals) normals = pointNormals(g);
            for (size_t i = 0; i < N; ++i) {
                const int col = (int)(i % (size_t)W), row = f * R + (int)(i / (size_t)W);
                const Vec3 d = toUnrealPosition(g.P(i) - rest.P(i));
                track(d);
                pos.set(col, row, Vec4(d, 1.0f));
                if (writeNormals) nrm.set(col, row, Vec4(Vec3(0.5f) + toUnrealDirection(normals[i]) * 0.5f, 1.0f));
            }
        }
    } else {
        rot = Image(W, H, Vec4(0, 0, 0, 1));
        std::vector<std::vector<size_t>> members((size_t)numPieces);
        for (size_t i = 0; i < N; ++i) members[(size_t)pieceOfPoint[i]].push_back(i);
        std::vector<Quat> prev((size_t)numPieces);
        for (int f = 0; f < F; ++f) {
            const Geometry& g = *geos[(size_t)f];
            for (int p = 0; p < numPieces; ++p) {
                // Fit in UE space so the quaternion and centroid are directly usable by the material.
                std::vector<Vec3> X, Y;
                Vec3 cx(0), cy(0);
                for (size_t i : members[(size_t)p]) {
                    X.push_back(toUnrealPosition(rest.P(i)));
                    Y.push_back(toUnrealPosition(g.P(i)));
                    cx += X.back();
                    cy += Y.back();
                }
                cx /= (float)X.size();
                cy /= (float)Y.size();
                Quat q = fitRotation(X, cx, Y, cy);
                // Keep the quaternion sign continuous over time (w >= 0 on the first frame).
                const Quat& pq = prev[(size_t)p];
                const float d = f == 0 ? q.w : q.x * pq.x + q.y * pq.y + q.z * pq.z + q.w * pq.w;
                if (d < 0) q = {-q.x, -q.y, -q.z, -q.w};
                prev[(size_t)p] = q;
                track(cy);
                pos.set(p, f, Vec4(cy, 1.0f));
                rot.set(p, f, Vec4(q.x, q.y, q.z, q.w));
            }
        }
    }
    if (pmin > pmax) pmin = pmax = 0;
    const bool normalized = !exr;
    float range = pmax - pmin;
    if (normalized) {
        if (range < 1e-6f) { pmax = pmin + 1.0f; range = 1.0f; }
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x) {
                float* px = pos.px(x, y);
                for (int c = 0; c < 3; ++c) px[c] = saturate((px[c] - pmin) / range);
                px[3] = 1.0f;
            }
    }
    if (ctx.cancelled()) ctx.fail("cancelled");
    reportProgress(sink, 0.8f, "VAT " + base + ": writing textures");

    // ---- files
    const std::string posName = "T_" + base + "_VAT_Pos", nrmName = "T_" + base + "_VAT_Nrm", rotName = "T_" + base + "_VAT_Rot";
    const std::string meshName = "SM_" + base + "_VAT", vatName = base + "_VAT";
    const std::string posFile = posName + (exr ? ".exr" : ".png"), nrmFile = nrmName + ".png", rotFile = rotName + ".exr";
    const std::string meshFile = meshName + ".glb", jsonFile = vatName + ".json", hlslFile = vatName + ".ush";

    auto dataTexMeta = [&](const std::string& assetName, const Image& img, const std::string& format, const std::string& compression,
                           const std::string& role, const std::string& lodGroup) {
        json m = textureMeta(assetName, node, img, format, 4, false, compression, "clamp", false, role);
        m["filter"] = "nearest";
        m["lod_group"] = lodGroup;
        m["vat"] = true;
        return m;
    };
    {
        ImageWriteOptions wo;
        wo.format = exr ? ImageFileFormat::EXR16 : ImageFileFormat::PNG16;
        wo.channels = 4; // RGB + A = 1 (never alpha 0)
        const std::string path = joinPath(sink.directory, posFile);
        writeImageOrFail(ctx, path, pos, wo);
        sink.add(path, "texture", dataTexMeta(posName, pos, exr ? "exr16" : "png16", "hdr", "vat_position", "16bit_data"));
    }
    if (soft && writeNormals) {
        ImageWriteOptions wo;
        wo.format = ImageFileFormat::PNG8;
        wo.channels = 4;
        const std::string path = joinPath(sink.directory, nrmFile);
        writeImageOrFail(ctx, path, nrm, wo);
        sink.add(path, "texture", dataTexMeta(nrmName, nrm, "png8", "vector_displacement", "vat_normal", "8bit_data"));
    }
    if (!soft) {
        ImageWriteOptions wo;
        wo.format = ImageFileFormat::EXR16;
        wo.channels = 4;
        const std::string path = joinPath(sink.directory, rotFile);
        writeImageOrFail(ctx, path, rot, wo);
        sink.add(path, "texture", dataTexMeta(rotName, rot, "exr16", "hdr", "vat_rotation", "16bit_data"));
    }

    // Rest mesh with the uv2 lookup (texel centre of the frame-0 row).
    auto mesh = std::make_shared<Geometry>(rest);
    mesh->vertices.remove("uv2");
    // uv2 must land in UV channel 1 (TEXCOORD_1): give meshes without UVs a placeholder first set.
    if (!mesh->findPointOrVertex("uv")) mesh->points.addFloat("uv", 2);
    Attribute& uv2 = mesh->points.addFloat("uv2", 2);
    for (size_t i = 0; i < N; ++i) {
        if (soft) uv2.setVec2(i, Vec2(((float)(i % (size_t)W) + 0.5f) / (float)W, ((float)(i / (size_t)W) + 0.5f) / (float)H));
        else uv2.setVec2(i, Vec2(((float)pieceOfPoint[i] + 0.5f) / (float)W, 0.5f / (float)H));
    }
    {
        MeshWriteOptions mo;
        mo.name = meshName;
        const std::vector<uint8_t> bytes = encodeGlb(*mesh, mo);
        const std::string path = joinPath(sink.directory, meshFile);
        writeBytesOrFail(ctx, path, bytes.data(), bytes.size());
        json m = json::object();
        m["name"] = meshName;
        m["node"] = node;
        m["format"] = "glb";
        m["vertices"] = N;
        m["triangles"] = mesh->triangleCount();
        m["has_vertex_colors"] = (bool)(mesh->findPointOrVertex("Cd") || mesh->findPointOrVertex("Alpha"));
        m["uv_sets"] = 2;
        const BBox b = mesh->bounds();
        m["bounds_min"] = vec3Json(toUnrealPosition(b.min));
        m["bounds_max"] = vec3Json(toUnrealPosition(b.max));
        m["vat"] = true;
        m["vat_uv_channel"] = 1;
        sink.add(path, "mesh", m);
    }

    const double fps = ctx.fps() / step;
    json vat = json::object();
    vat["mode"] = soft ? "soft" : "rigid";
    vat["frames"] = F;
    vat["fps"] = fps;
    vat["width"] = W;
    vat["height"] = H;
    vat["rows_per_frame"] = R;
    if (soft) vat["points"] = N;
    else vat["pieces"] = numPieces;
    vat["position_texture"] = posFile;
    if (soft) vat["normal_texture"] = writeNormals ? json(nrmFile) : json(nullptr);
    else vat["rotation_texture"] = rotFile;
    vat["mesh"] = meshFile;
    vat["position_min"] = pmin;
    vat["position_max"] = pmax;
    vat["normalized"] = normalized;
    vat["loop"] = loop;
    vat["frame_start"] = frames.front();
    vat["frame_step"] = step;
    vat["units"] = "cm";
    vat["space"] = "unreal";
    vat["hlsl"] = hlslFile;
    const std::string jtext = vat.dump(2) + "\n";
    const std::string jpath = joinPath(sink.directory, jsonFile);
    writeBytesOrFail(ctx, jpath, jtext.data(), jtext.size());

    const std::string hlsl = soft ? hlslSoft(base, W, H, R, F, fps, pmin, pmax, normalized, loop, writeNormals)
                                  : hlslRigid(base, W, H, F, fps, pmin, pmax, normalized, loop);
    const std::string hpath = joinPath(sink.directory, hlslFile);
    writeBytesOrFail(ctx, hpath, hlsl.data(), hlsl.size());
    json hm = json::object();
    hm["name"] = vatName + "_HLSL";
    hm["node"] = node;
    hm["role"] = "vat_hlsl";
    sink.add(hpath, "data", hm);

    // The kind=vat entry points at the meta JSON and carries every file plus the decode parameters.
    json meta = vat;
    meta["name"] = vatName;
    meta["node"] = node;
    json files = json::object();
    files["position_texture"] = posFile;
    if (soft && writeNormals) files["normal_texture"] = nrmFile;
    if (!soft) files["rotation_texture"] = rotFile;
    files["mesh"] = meshFile;
    files["meta"] = jsonFile;
    files["hlsl"] = hlslFile;
    meta["files"] = files;
    sink.add(jpath, "vat", meta);
    reportProgress(sink, 1.0f, "VAT " + base + " written");
}

NodeTypeDef makeOutVat() {
    NodeTypeDef d;
    d.name = "out.vat";
    d.label = "Vertex Animation Texture Output";
    d.category = "Output";
    d.description =
        "Bakes animated geometry into vertex animation textures for UE: position (and normal or rotation) textures, a rest "
        "StaticMesh SM_<name>_VAT.glb with a uv2 lookup set, a <name>_VAT.json description and an HLSL snippet for a material "
        "Custom node that drives World Position Offset. soft = fixed-topology deformation, rigid = pieces (piece attribute), "
        "fluid = meshes whose triangle count changes per frame (liquid surfaces), baked as a fixed-size triangle soup.";
    d.inputs = {geoIn()};
    d.outputs = {geoOut()};
    d.params = {
        P::String("name", "").tip("Base name (T_<name>_VAT_Pos, SM_<name>_VAT, <name>_VAT.json). Empty = node name."),
        P::Menu("mode", {"soft", "rigid", "fluid"}, 0)
            .tip("soft = per-point offsets (constant point count); rigid = per-piece centroid + rotation (needs 'piece'); fluid = triangle soup whose triangle count may change every frame (liquids)."),
        P::Float("start_frame", 0).range(0, 240).expr("$FSTART").tip("First baked frame; also the rest pose."),
        P::Float("end_frame", 63).range(0, 240).expr("$FEND").tip("Last baked frame (inclusive)."),
        P::Float("frame_step", 1).range(0.25, 8).tip("Frames between baked samples."),
        P::Menu("position_format", {"exr16", "png16"}, 0).tip("exr16 = raw half-float centimetres (fluid mode: both formats store positions relative to the centre of the animation bounds, position_offset); png16 = 16-bit normalised by position_min/max."),
        P::Bool("normals", true).tip("soft mode: also bake a normal texture (png8, 0.5 + 0.5 * N in UE space)."),
        P::Int("max_width", 4096).hardRange(1, 8192).tip("Maximum texture width; more points wrap onto extra rows per frame."),
        P::Bool("loop", false).tip("Recorded in the meta / HLSL: wrap the frame index instead of clamping at the last frame."),
        P::Int("max_triangles", 0).hardRange(0, 2000000).tip("fluid mode: triangle budget (0 = the largest frame). Frames above it are decimated by vertex clustering (warning)."),
        P::Bool("colors", false).tip("fluid mode: also bake Cd / Alpha into a colour texture T_<name>_VAT_Col."),
    };
    d.cook = [](CookContext& ctx) { ctx.setOutput(ctx.input(0)); };
    d.exportFn = exportVat;
    return d;
}
VFX_REGISTER_NODE(makeOutVat);

} // namespace
} // namespace vfx

// geo.extrude — push polygons along their normal and build side walls. Spec: docs/spec/06-nodes-geometry.md
#include "nodes/geomod/geomod_util.h"

#include <map>
#include <unordered_map>

namespace vfx {
namespace {

void cookExtrude(CookContext& ctx) {
    GeometryPtr in = ctx.geo(0);
    const float dist = ctx.f("distance"), inset = ctx.f("inset");
    const bool individual = ctx.b("individual"), base = ctx.b("output_base");
    const bool flip = dist < 0; // the solid lies below the original faces: flip all new faces
    const size_t nprim = in->primCount();

    std::vector<Vec3> fn(nprim, Vec3(0));
    std::vector<uint8_t> ext(nprim, 0);
    for (size_t r = 0; r < nprim; ++r)
        if (geomod::isPolygon(*in, r)) {
            fn[r] = normalize(geomod::polyNormalRaw(*in, r));
            ext[r] = length2(fn[r]) > 0;
        }

    // Region of a corner: the whole connected selection (shared) or the prim itself (individual).
    auto region = [&](size_t r) { return individual ? (int)r : -1; };
    auto regionKey = [](int reg, int p) { return ((uint64_t)(uint32_t)(reg + 1) << 32) | (uint32_t)p; };

    // Edge use counts among extruded faces: boundary edges get side walls (every edge when individual).
    std::unordered_map<uint64_t, int> edgeUse;
    if (!individual)
        for (size_t r = 0; r < nprim; ++r)
            if (ext[r]) {
                const int c = in->primVertexCount(r);
                for (int k = 0; k < c; ++k) edgeUse[geomod::edgeKey(in->primPoint(r, k), in->primPoint(r, (k + 1) % c))]++;
            }
    auto boundary = [&](int a, int b) { return individual || edgeUse[geomod::edgeKey(a, b)] == 1; };

    // Per cap point: offset direction (normal average with miter correction) and inset direction.
    struct CapInfo { Vec3 nsum{0}; float minDot = 1; Vec3 inSum{0}; std::vector<Vec3> inDirs; int point = -1; };
    std::map<uint64_t, CapInfo> caps;
    for (size_t r = 0; r < nprim; ++r)
        if (ext[r]) {
            const int c = in->primVertexCount(r);
            for (int k = 0; k < c; ++k) caps[regionKey(region(r), in->primPoint(r, k))].nsum += fn[r];
            for (int k = 0; k < c; ++k) {
                const int a = in->primPoint(r, k), b = in->primPoint(r, (k + 1) % c);
                if (!boundary(a, b)) continue;
                const Vec3 inward = normalize(cross(fn[r], in->P((size_t)b) - in->P((size_t)a))); // CCW: left of the edge is inside
                for (int p : {a, b}) { CapInfo& ci = caps[regionKey(region(r), p)]; ci.inSum += inward; ci.inDirs.push_back(inward); }
            }
        }
    for (size_t r = 0; r < nprim; ++r)
        if (ext[r])
            for (int k = 0; k < in->primVertexCount(r); ++k) {
                CapInfo& ci = caps[regionKey(region(r), in->primPoint(r, k))];
                ci.minDot = std::min(ci.minDot, dot(normalize(ci.nsum), fn[r]));
            }

    geomod::GeoBuilder bld(*in, true);
    Geometry& out = *bld.out;
    for (auto& [key, ci] : caps) {
        const int p = (int)(key & 0xffffffffu);
        ci.point = bld.addPoint(p);
        Vec3 off = normalize(ci.nsum) * (dist / std::max(ci.minDot, 0.25f));
        if (inset != 0 && !ci.inDirs.empty()) {
            const Vec3 dir = normalize(ci.inSum);
            float md = 1;
            for (const Vec3& e : ci.inDirs) md = std::min(md, dot(dir, e));
            off += dir * (inset / std::max(md, 0.2f));
        }
        out.setP((size_t)ci.point, in->P((size_t)p) + off);
    }

    std::vector<int> pts;
    auto addFace = [&](std::vector<int> ps, std::vector<int> srcV, int srcPrim, bool reverse) {
        if (reverse) { std::reverse(ps.begin() + 1, ps.end()); std::reverse(srcV.begin() + 1, srcV.end()); }
        const int v0 = bld.addPrim(ps, true, srcPrim);
        for (size_t k = 0; k < srcV.size(); ++k) bld.setVertex(v0 + (int)k, srcV[k]);
    };
    for (size_t r = 0; r < nprim; ++r) {
        const int s = in->primVertexStart(r), c = in->primVertexCount(r);
        std::vector<int> srcV(c), orig(c), cap(c);
        for (int k = 0; k < c; ++k) {
            srcV[(size_t)k] = s + k;
            orig[(size_t)k] = in->vertexPoint[s + k];
        }
        if (!ext[r]) { // polylines and degenerate polygons pass through
            const int v0 = bld.addPrim(orig, in->primClosed[r], (int)r);
            for (int k = 0; k < c; ++k) bld.setVertex(v0 + k, s + k);
            continue;
        }
        for (int k = 0; k < c; ++k) cap[(size_t)k] = caps[regionKey(region(r), orig[(size_t)k])].point;
        addFace(cap, srcV, (int)r, flip);
        for (int k = 0; k < c; ++k) {
            const int k1 = (k + 1) % c;
            if (!boundary(orig[(size_t)k], orig[(size_t)k1])) continue;
            // Side wall a, b, b', a' faces outward for a CCW cap (edge x normal points out of the polygon).
            addFace({orig[(size_t)k], orig[(size_t)k1], cap[(size_t)k1], cap[(size_t)k]}, {s + k, s + k1, s + k1, s + k}, (int)r, flip);
        }
        if (base) addFace(orig, srcV, (int)r, !flip);
    }
    if (out.points.has("N") && out.primCount() > 0) out.computePointNormals();
    if (out.vertices.has("N")) out.vertices.remove("N");
    if (nprim > 0) out.removeUnusedPoints();
    ctx.setOutput(bld.out);
}

NodeTypeDef makeExtrude() {
    NodeTypeDef d;
    d.name = "geo.extrude";
    d.label = "Extrude";
    d.category = "Geometry/Topology";
    d.description = "Extrude polygons along their normals and build side walls. Connected faces move together (only boundary "
                    "edges get walls) unless `individual` is on; `inset` shrinks the cap; output_base keeps the original face.";
    d.inputs = {geoIn()};
    d.outputs = {geoOut()};
    d.params = {
        P::Float("distance", 0.1).range(-1, 1).tip("Extrusion distance along the face normal in metres."),
        P::Float("inset", 0).range(-0.5, 0.5).tip("Move the cap's boundary edges inward by this distance (metres)."),
        P::Bool("individual", false).tip("Extrude every polygon separately instead of keeping shared edges connected."),
        P::Bool("output_base", false).tip("Keep the original faces (reversed) so the result is a closed solid."),
    };
    d.cook = cookExtrude;
    return d;
}
VFX_REGISTER_NODE(makeExtrude);

} // namespace
} // namespace vfx

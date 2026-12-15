// Conversion of the format-neutral ImportedMesh to Geometry: welding by position, point/vertex
// attribute ownership, object filter, pieces, axis and scale. Spec: docs/spec/15-mesh-import.md §1.1
#include "nodes/io/mesh_import.h"

#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <unordered_map>

namespace vfx::meshio {

size_t MeshObject::memoryUsage() const {
    return name.size() + P.capacity() * 12 + vN.capacity() * 12 + vUv.capacity() * 8 + vUv2.capacity() * 8 + vCd.capacity() * 16 +
           primStart.capacity() * 4 + primClosed.capacity() + primMaterial.capacity() * 4 + corner.capacity() * 4 + cN.capacity() * 12 +
           cUv.capacity() * 8 + cUv2.capacity() * 8 + cCd.capacity() * 16 + materials.size() * 32 + sizeof(*this);
}

size_t ImportedMesh::memoryUsage() const {
    size_t n = sizeof(*this);
    for (const MeshObject& o : objects) n += o.memoryUsage();
    return n;
}

std::shared_ptr<const MeshLayout> ParsedFile::layout(bool weld) const {
    std::lock_guard<std::mutex> lock(layoutMutex_);
    auto& slot = layouts_[weld ? 1 : 0];
    if (!slot) slot = std::make_shared<const MeshLayout>(computeLayout(rest, weld));
    return slot;
}

// ---------------------------------------------------------------- number parsing

namespace {
const double kPow10[] = {1e0,  1e1,  1e2,  1e3,  1e4,  1e5,  1e6,  1e7,  1e8,  1e9,  1e10, 1e11,
                         1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22};
inline bool isDigit(char c) { return c >= '0' && c <= '9'; }
} // namespace

bool parseFloat(const char*& p, const char* end, float& out) {
    const char* s = p;
    bool neg = false;
    if (s < end && (*s == '-' || *s == '+')) { neg = *s == '-'; ++s; }
    uint64_t mant = 0;
    int digits = 0, exp10 = 0;
    bool any = false;
    while (s < end && isDigit(*s)) {
        if (digits < 19) { mant = mant * 10 + (uint64_t)(*s - '0'); if (mant) ++digits; }
        else ++exp10;
        ++s;
        any = true;
    }
    if (s < end && *s == '.') {
        ++s;
        while (s < end && isDigit(*s)) {
            if (digits < 19) { mant = mant * 10 + (uint64_t)(*s - '0'); if (mant) ++digits; --exp10; }
            ++s;
            any = true;
        }
    }
    if (!any) {
        // inf / nan (accepted, then rejected by callers that need finite values)
        auto word = [&](const char* w) {
            size_t n = std::strlen(w);
            if ((size_t)(end - s) < n) return false;
            for (size_t k = 0; k < n; ++k)
                if ((s[k] | 0x20) != w[k]) return false;
            return true;
        };
        if (word("inf")) { s += 3; if (word("inity")) s += 5; out = neg ? -std::numeric_limits<float>::infinity() : std::numeric_limits<float>::infinity(); p = s; return true; }
        if (word("nan")) { s += 3; out = std::numeric_limits<float>::quiet_NaN(); p = s; return true; }
        return false;
    }
    if (s < end && (*s == 'e' || *s == 'E')) {
        const char* e = s + 1;
        bool eneg = false;
        if (e < end && (*e == '-' || *e == '+')) { eneg = *e == '-'; ++e; }
        if (e < end && isDigit(*e)) {
            int ev = 0;
            while (e < end && isDigit(*e)) { if (ev < 100000) ev = ev * 10 + (*e - '0'); ++e; }
            exp10 += eneg ? -ev : ev;
            s = e;
        }
    }
    double v = (double)mant;
    if (mant != 0) {
        if (exp10 >= -22 && exp10 <= 22) v = exp10 < 0 ? v / kPow10[-exp10] : v * kPow10[exp10];
        else {
            // Rare: fall back to the C library on a bounded copy.
            char buf[64];
            size_t n = std::min<size_t>((size_t)(s - p), sizeof(buf) - 1);
            std::memcpy(buf, p, n);
            buf[n] = 0;
            v = std::strtod(buf, nullptr);
            if (neg) v = -v; // strtod saw the sign already; undo the negation below
        }
    }
    out = (float)(neg ? -v : v);
    p = s;
    return true;
}

bool parseInt(const char*& p, const char* end, int64_t& out) {
    const char* s = p;
    bool neg = false;
    if (s < end && (*s == '-' || *s == '+')) { neg = *s == '-'; ++s; }
    if (s >= end || !isDigit(*s)) return false;
    int64_t v = 0;
    while (s < end && isDigit(*s)) {
        if (v < (int64_t)1e15) v = v * 10 + (*s - '0');
        ++s;
    }
    out = neg ? -v : v;
    p = s;
    return true;
}

// ---------------------------------------------------------------- object name patterns

namespace {
bool globMatch(const char* pat, const char* str) {
    // Iterative wildcard match with backtracking on the last '*'.
    const char *star = nullptr, *ss = nullptr;
    while (*str) {
        if (*pat == '?' || *pat == *str) { ++pat; ++str; continue; }
        if (*pat == '*') { star = pat++; ss = str; continue; }
        if (star) { pat = star + 1; str = ++ss; continue; }
        return false;
    }
    while (*pat == '*') ++pat;
    return *pat == 0;
}
} // namespace

bool matchObjectPattern(const std::string& patterns, const std::string& name) {
    bool anyInclude = false, included = false;
    size_t i = 0;
    while (i < patterns.size()) {
        while (i < patterns.size() && std::isspace((unsigned char)patterns[i])) ++i;
        size_t j = i;
        while (j < patterns.size() && !std::isspace((unsigned char)patterns[j])) ++j;
        if (j > i) {
            std::string tok = patterns.substr(i, j - i);
            if (tok[0] == '^') {
                if (tok.size() > 1 && globMatch(tok.c_str() + 1, name.c_str())) return false;
            } else {
                anyInclude = true;
                if (globMatch(tok.c_str(), name.c_str())) included = true;
            }
        }
        i = j;
    }
    return anyInclude ? included : true;
}

// ---------------------------------------------------------------- layout

namespace {
struct PosKey {
    uint32_t x, y, z;
    bool operator==(const PosKey& o) const { return x == o.x && y == o.y && z == o.z; }
};
struct PosHash {
    size_t operator()(const PosKey& k) const {
        uint64_t h = (uint64_t)k.x * 0x9E3779B97F4A7C15ull;
        h ^= (uint64_t)k.y * 0xC2B2AE3D27D4EB4Full + (h >> 29);
        h ^= (uint64_t)k.z * 0x165667B19E3779F9ull + (h >> 32);
        return (size_t)(h ^ (h >> 31));
    }
};
uint32_t floatBits(float f) {
    if (f == 0.0f) f = 0.0f; // -0 == +0
    uint32_t b;
    std::memcpy(&b, &f, 4);
    return b;
}

template <class T> bool sameBits(const T& a, const T& b) { return std::memcmp(&a, &b, sizeof(T)) == 0; }

// True when every corner of each point carries the same value. `get(c)` returns the corner value.
template <class T, class Get> bool pointConsistent(const MeshObject& o, const std::vector<int32_t>& srcToPoint, int nPoints, Get get) {
    std::vector<int32_t> first((size_t)nPoints, -1);
    for (size_t c = 0; c < o.corner.size(); ++c) {
        const int32_t pt = srcToPoint[(size_t)o.corner[c]];
        if (first[(size_t)pt] < 0) { first[(size_t)pt] = (int32_t)c; continue; }
        const T a = get((size_t)first[(size_t)pt]), b = get(c);
        if (!sameBits(a, b)) return false;
    }
    return true;
}
} // namespace

// Every reader must hand over per-vertex arrays sized like P and per-corner arrays sized like corner;
// a mismatch (from a malformed file) would otherwise be read out of bounds below (REQ-MESHIO-015).
static void checkSizes(const MeshObject& o) {
    auto vOk = [&](size_t n) { return n == 0 || n == o.P.size(); };
    auto cOk = [&](size_t n) { return n == 0 || n == o.corner.size(); };
    if (!vOk(o.vN.size()) || !vOk(o.vUv.size()) || !vOk(o.vUv2.size()) || !vOk(o.vCd.size()) || !cOk(o.cN.size()) || !cOk(o.cUv.size()) ||
        !cOk(o.cUv2.size()) || !cOk(o.cCd.size()) || o.primStart.size() != o.primClosed.size() + 1)
        throw ImportError("the mesh '" + o.name + "' has attribute arrays whose sizes do not match its vertex or corner count: the file is corrupt");
    for (int32_t c : o.corner)
        if (c < 0 || (size_t)c >= o.P.size()) throw ImportError("the mesh '" + o.name + "' references a vertex that does not exist: the file is corrupt");
}

MeshLayout computeLayout(const ImportedMesh& rest, bool weld) {
    MeshLayout L;
    for (const MeshObject& o : rest.objects) {
        checkSizes(o);
        std::vector<int32_t> map(o.P.size());
        int n = 0;
        if (weld) {
            std::unordered_map<PosKey, int32_t, PosHash> seen;
            seen.reserve(o.P.size());
            for (size_t i = 0; i < o.P.size(); ++i) {
                PosKey k{floatBits(o.P[i].x), floatBits(o.P[i].y), floatBits(o.P[i].z)};
                auto [it, inserted] = seen.emplace(k, n);
                if (inserted) ++n;
                map[i] = it->second;
            }
        } else {
            for (size_t i = 0; i < o.P.size(); ++i) map[i] = n++;
        }
        auto cornerN = [&](size_t c) { return !o.cN.empty() ? o.cN[c] : o.vN[(size_t)o.corner[c]]; };
        auto cornerUv = [&](size_t c) { return !o.cUv.empty() ? o.cUv[c] : o.vUv[(size_t)o.corner[c]]; };
        auto cornerUv2 = [&](size_t c) { return !o.cUv2.empty() ? o.cUv2[c] : o.vUv2[(size_t)o.corner[c]]; };
        auto cornerCd = [&](size_t c) { return !o.cCd.empty() ? o.cCd[c] : o.vCd[(size_t)o.corner[c]]; };
        // Per-source-vertex attributes are consistent unless welding joins vertices that differ.
        const bool needN = !o.cN.empty() || (weld && !o.vN.empty());
        const bool needUv = !o.cUv.empty() || (weld && !o.vUv.empty());
        const bool needUv2 = !o.cUv2.empty() || (weld && !o.vUv2.empty());
        const bool needCd = !o.cCd.empty() || (weld && !o.vCd.empty());
        if (needN && !L.vertexN && !pointConsistent<Vec3>(o, map, n, cornerN)) L.vertexN = true;
        if (needUv && !L.vertexUv && !pointConsistent<Vec2>(o, map, n, cornerUv)) L.vertexUv = true;
        if (needUv2 && !L.vertexUv2 && !pointConsistent<Vec2>(o, map, n, cornerUv2)) L.vertexUv2 = true;
        if (needCd && !L.vertexCd && !pointConsistent<Vec4>(o, map, n, cornerCd)) L.vertexCd = true;
        L.srcToPoint.push_back(std::move(map));
        L.pointCount.push_back(n);
    }
    return L;
}

// ---------------------------------------------------------------- geometry

std::shared_ptr<Geometry> buildGeometry(const ImportedMesh& mesh, const MeshLayout& L, const BuildOptions& opt, int* matched) {
    std::vector<size_t> keep;
    for (size_t k = 0; k < mesh.objects.size(); ++k)
        if (opt.objects.empty() || matchObjectPattern(opt.objects, mesh.objects[k].name)) keep.push_back(k);
    if (matched) *matched = (int)keep.size();
    if (L.srcToPoint.size() != mesh.objects.size()) throw ImportError("internal: mesh layout does not match the mesh");

    uint64_t nPts = 0, nCorners = 0, nPrims = 0;
    bool hasN = false, hasUv = false, hasUv2 = false, hasCd = false, hasAlpha = false, hasMat = false;
    for (size_t k : keep) {
        const MeshObject& o = mesh.objects[k];
        if (L.srcToPoint[k].size() != o.P.size()) throw ImportError("internal: animated topology changed between frames");
        checkSizes(o);
        nPts += (uint64_t)L.pointCount[k];
        if (!opt.pointsOnly) { nCorners += o.corner.size(); nPrims += o.primCount(); }
        hasN |= !o.vN.empty() || !o.cN.empty();
        hasUv |= !o.vUv.empty() || !o.cUv.empty();
        hasUv2 |= !o.vUv2.empty() || !o.cUv2.empty();
        hasCd |= !o.vCd.empty() || !o.cCd.empty();
        hasAlpha |= o.hasAlpha;
        hasMat |= !o.materials.empty();
    }
    if (nPts > kMaxPoints || nCorners > kMaxCorners || nPrims > kMaxCorners)
        throw ImportError("the mesh has " + std::to_string(nPts) + " points and " + std::to_string(nCorners) +
                          " polygon corners, above the import limit of 50,000,000 points / 200,000,000 corners; split or decimate it first");

    auto g = std::make_shared<Geometry>();
    g->addPoints((size_t)nPts);
    const bool vN = L.vertexN && !opt.pointsOnly, vUv = L.vertexUv && !opt.pointsOnly, vUv2 = L.vertexUv2 && !opt.pointsOnly,
               vCd = L.vertexCd && !opt.pointsOnly;
    if (!opt.pointsOnly) {
        g->vertexPoint.resize((size_t)nCorners);
        g->primStart.reserve((size_t)nPrims + 1);
        g->primClosed.reserve((size_t)nPrims);
    }
    // Create attributes before sizing the element sets (new attributes take the set's size).
    auto mk = [&](bool vertex, const char* name, int tuple, float def) -> Attribute* {
        return &(vertex ? g->vertices : g->points).addFloat(name, tuple, def);
    };
    Attribute* aN = hasN ? mk(vN, "N", 3, 0.0f) : nullptr;
    Attribute* aUv = hasUv ? mk(vUv, "uv", 2, 0.0f) : nullptr;
    Attribute* aUv2 = hasUv2 ? mk(vUv2, "uv2", 2, 0.0f) : nullptr;
    Attribute* aCd = hasCd ? mk(vCd, "Cd", 3, 1.0f) : nullptr;
    Attribute* aAlpha = hasCd && hasAlpha ? mk(vCd, "Alpha", 1, 1.0f) : nullptr;
    Attribute& aPiecePt = g->points.addInt("piece", 0);
    Attribute* aName = nullptr;
    Attribute* aMat = nullptr;
    Attribute* aPiecePrim = nullptr;
    if (!opt.pointsOnly) {
        g->vertices.resize((size_t)nCorners);
        aName = &g->prims.addString("name");
        aMat = &g->prims.addString("material");
        aPiecePrim = &g->prims.addInt("piece", 0);
    }
    (void)hasMat;

    const auto xf = [&](Vec3 p) {
        if (opt.zUp) p = Vec3(p.x, p.z, -p.y);
        return p * opt.scale;
    };
    const auto xfN = [&](Vec3 n) { return opt.zUp ? Vec3(n.x, n.z, -n.y) : n; };

    size_t ptBase = 0, cBase = 0;
    int piece = 0;
    std::vector<std::string> primNames, primMats;
    std::vector<int32_t> primPieces;
    for (size_t k : keep) {
        const MeshObject& o = mesh.objects[k];
        const std::vector<int32_t>& map = L.srcToPoint[k];
        const int np = L.pointCount[k];
        const int pc = opt.singlePiece ? 0 : piece;
        // Representative source vertex and first corner of each point.
        std::vector<int32_t> rep((size_t)np, -1), firstCorner((size_t)np, -1);
        for (size_t i = 0; i < map.size(); ++i)
            if (rep[(size_t)map[i]] < 0) rep[(size_t)map[i]] = (int32_t)i;
        for (size_t c = 0; c < o.corner.size(); ++c) {
            int32_t& fc = firstCorner[(size_t)map[(size_t)o.corner[c]]];
            if (fc < 0) fc = (int32_t)c;
        }
        float* P = g->Pattr().f.data();
        for (int p = 0; p < np; ++p) {
            const Vec3 v = xf(o.P[(size_t)rep[(size_t)p]]);
            P[(ptBase + p) * 3] = v.x;
            P[(ptBase + p) * 3 + 1] = v.y;
            P[(ptBase + p) * 3 + 2] = v.z;
            aPiecePt.i[ptBase + p] = pc;
        }
        // Value of an attribute for corner c (corner array, else source vertex array).
        auto fillPoint = [&](Attribute* a, auto const& vArr, auto const& cArr, auto put) {
            if (!a || (vArr.empty() && cArr.empty())) return;
            for (int p = 0; p < np; ++p) {
                if (!vArr.empty()) put(ptBase + p, vArr[(size_t)rep[(size_t)p]]);
                else if (firstCorner[(size_t)p] >= 0) put(ptBase + p, cArr[(size_t)firstCorner[(size_t)p]]);
            }
        };
        auto fillVertex = [&](Attribute* a, auto const& vArr, auto const& cArr, auto put) {
            if (!a || (vArr.empty() && cArr.empty()) || opt.pointsOnly) return;
            for (size_t c = 0; c < o.corner.size(); ++c) put(cBase + c, !cArr.empty() ? cArr[c] : vArr[(size_t)o.corner[c]]);
        };
        auto fill = [&](Attribute* a, bool vertex, auto const& vArr, auto const& cArr, auto put) {
            if (vertex) fillVertex(a, vArr, cArr, put);
            else fillPoint(a, vArr, cArr, put);
        };
        fill(aN, vN, o.vN, o.cN, [&](size_t i, Vec3 n) { aN->setVec3(i, xfN(n)); });
        fill(aUv, vUv, o.vUv, o.cUv, [&](size_t i, Vec2 t) { aUv->setVec2(i, t); });
        fill(aUv2, vUv2, o.vUv2, o.cUv2, [&](size_t i, Vec2 t) { aUv2->setVec2(i, t); });
        fill(aCd, vCd, o.vCd, o.cCd, [&](size_t i, Vec4 c) {
            aCd->setVec3(i, c.xyz());
            if (aAlpha) aAlpha->setFloat(i, o.hasAlpha ? c.w : 1.0f);
        });

        if (!opt.pointsOnly) {
            for (size_t c = 0; c < o.corner.size(); ++c) g->vertexPoint[cBase + c] = (int32_t)(ptBase + (size_t)map[(size_t)o.corner[c]]);
            for (size_t r = 0; r < o.primCount(); ++r) {
                g->primStart.push_back((int32_t)(cBase + (size_t)o.primStart[r + 1]));
                g->primClosed.push_back(o.primClosed[r]);
                const int m = o.material(r);
                primNames.push_back(o.name);
                primMats.push_back(m >= 0 && m < (int)o.materials.size() ? o.materials[(size_t)m] : std::string());
                primPieces.push_back(pc);
            }
            cBase += o.corner.size();
        }
        ptBase += (size_t)np;
        ++piece;
    }
    if (!opt.pointsOnly) {
        g->prims.resize(g->primClosed.size());
        aName->s = std::move(primNames);
        aMat->s = std::move(primMats);
        aPiecePrim->i = std::move(primPieces);
        if (opt.triangulate) g->triangulate();
    }
    return g;
}

} // namespace vfx::meshio

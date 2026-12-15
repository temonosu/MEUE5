// Wavefront OBJ reader. Spec: docs/spec/15-mesh-import.md REQ-MESHIO-001
// Robust to messy files: negative indices, n-gons, missing vt/vn, CRLF/CR line ends, comments,
// line continuations, vertex colours ("v x y z r g b"), forward references.
#include "nodes/io/mesh_import.h"

#include <cmath>
#include <string_view>
#include <unordered_map>

namespace vfx::meshio {
namespace {

struct Corner {
    int64_t v, t, n; // resolved 0-based indices, -1 = absent; validated after parsing
};
struct Face {
    uint32_t firstCorner, cornerCount;
    int32_t oGroup, gGroup, material;
    uint8_t kind; // 0 polygon, 1 polyline, 2 points
    uint32_t line;
};

inline bool isSpace(char c) { return c == ' ' || c == '\t' || c == '\f' || c == '\v'; }

struct LineReader {
    const char* p;
    const char* end;
    uint32_t lineNo = 0;
    std::string joined; // used for continuation lines only
    // Returns the next logical line [b, e) without the line ending; false at end of file.
    bool next(const char*& b, const char*& e) {
        if (p >= end) return false;
        ++lineNo;
        const char* s = p;
        const char* q = s;
        while (q < end && *q != '\n' && *q != '\r') ++q;
        if ((size_t)(q - s) > kMaxLineBytes) throw ImportError("line " + std::to_string(lineNo) + " is longer than 16 MiB: the file is not a text OBJ file");
        const char* le = q;
        if (q < end && *q == '\r') ++q;
        if (q < end && *q == '\n' && (q == le || q[-1] == '\r' || q == le)) ++q;
        p = q;
        // Line continuation: a backslash as the last non-blank character.
        const char* t = le;
        while (t > s && isSpace(t[-1])) --t;
        if (t > s && t[-1] == '\\') {
            joined.assign(s, t - 1);
            while (p < end) {
                const char* s2 = p;
                const char* q2 = s2;
                while (q2 < end && *q2 != '\n' && *q2 != '\r') ++q2;
                const char* le2 = q2;
                if (q2 < end && *q2 == '\r') ++q2;
                if (q2 < end && *q2 == '\n') ++q2;
                p = q2;
                ++lineNo;
                const char* t2 = le2;
                while (t2 > s2 && isSpace(t2[-1])) --t2;
                const bool more = t2 > s2 && t2[-1] == '\\';
                joined.push_back(' ');
                joined.append(s2, more ? t2 - 1 : le2);
                if (joined.size() > kMaxLineBytes) throw ImportError("continued line " + std::to_string(lineNo) + " is longer than 16 MiB");
                if (!more) break;
            }
            b = joined.data();
            e = joined.data() + joined.size();
            return true;
        }
        b = s;
        e = le;
        return true;
    }
};

inline void skipSpace(const char*& p, const char* e) {
    while (p < e && isSpace(*p)) ++p;
}

std::string restOfLine(const char* p, const char* e) {
    skipSpace(p, e);
    while (e > p && isSpace(e[-1])) --e;
    // strip trailing comment
    for (const char* q = p; q < e; ++q)
        if (*q == '#') { e = q; break; }
    while (e > p && isSpace(e[-1])) --e;
    return std::string(p, e);
}

class ObjParser {
public:
    ObjParser(const char* data, size_t size, std::string defaultName) : reader_{data, data + size}, defaultName_(std::move(defaultName)) {}

    std::shared_ptr<ParsedFile> run() {
        const char* b;
        const char* e;
        while (reader_.next(b, e)) parseLine(b, e);
        return build();
    }

private:
    LineReader reader_;
    std::string defaultName_;
    std::vector<Vec3> v_;
    std::vector<Vec3> vc_;     // vertex colours (parallel to v_ once any colour is seen)
    bool anyColor_ = false;
    std::vector<Vec2> vt_;
    std::vector<Vec3> vn_;
    std::vector<Corner> corners_;
    std::vector<Face> faces_;
    std::vector<std::string> oNames_, gNames_, materials_;
    std::unordered_map<std::string, int32_t> materialIndex_;
    int32_t curO_ = -1, curG_ = -1, curMat_ = -1;
    bool sawO_ = false, sawG_ = false;

    [[noreturn]] void fail(const std::string& what) const { throw ImportError("line " + std::to_string(reader_.lineNo) + ": " + what); }

    float num(const char*& p, const char* e, const char* what) {
        skipSpace(p, e);
        float f;
        if (!parseFloat(p, e, f)) fail(std::string("expected a number for ") + what);
        if (!std::isfinite(f)) fail(std::string("non-finite number for ") + what);
        return f;
    }

    // Resolves a 1-based (or negative, relative) OBJ index against the current count.
    int64_t resolve(int64_t idx, size_t count, const char* what) {
        if (idx > 0) return idx - 1;
        if (idx < 0) {
            const int64_t r = (int64_t)count + idx;
            if (r < 0) fail(std::string("relative ") + what + " index " + std::to_string(idx) + " points before the first element (only " +
                            std::to_string(count) + " defined so far)");
            return r;
        }
        fail(std::string(what) + " index 0 is invalid (OBJ indices start at 1)");
    }

    void parseLine(const char* p, const char* e) {
        skipSpace(p, e);
        if (p >= e || *p == '#') return;
        const char* kw = p;
        while (p < e && !isSpace(*p)) ++p;
        const std::string_view k(kw, (size_t)(p - kw));
        if (k == "v") {
            Vec3 pos;
            pos.x = num(p, e, "v.x");
            pos.y = num(p, e, "v.y");
            pos.z = num(p, e, "v.z");
            v_.push_back(pos);
            if (v_.size() > kMaxPoints) fail("more than 50,000,000 vertices");
            // optional "w" or "r g b"
            float extra[4];
            int n = 0;
            skipSpace(p, e);
            while (n < 4 && p < e && *p != '#') {
                float f;
                if (!parseFloat(p, e, f)) break;
                extra[n++] = f;
                skipSpace(p, e);
            }
            if (n >= 3) {
                if (!anyColor_) { vc_.assign(v_.size() - 1, Vec3(1, 1, 1)); anyColor_ = true; }
                vc_.push_back(Vec3(extra[0], extra[1], extra[2]));
            } else if (anyColor_) vc_.push_back(Vec3(1, 1, 1));
        } else if (k == "vt") {
            Vec2 t;
            t.x = num(p, e, "vt.u");
            skipSpace(p, e);
            float f;
            t.y = parseFloat(p, e, f) && std::isfinite(f) ? f : 0.0f;
            vt_.push_back(Vec2(t.x, 1.0f - t.y)); // OBJ origin is bottom-left
            if (vt_.size() > kMaxCorners) fail("more than 200,000,000 texture coordinates");
        } else if (k == "vn") {
            Vec3 n;
            n.x = num(p, e, "vn.x");
            n.y = num(p, e, "vn.y");
            n.z = num(p, e, "vn.z");
            vn_.push_back(n);
            if (vn_.size() > kMaxCorners) fail("more than 200,000,000 normals");
        } else if (k == "f" || k == "fo" || k == "l" || k == "p") {
            parseElement(p, e, k == "l" ? 1 : k == "p" ? 2 : 0);
        } else if (k == "o") {
            oNames_.push_back(restOfLine(p, e));
            curO_ = (int32_t)oNames_.size() - 1;
            sawO_ = true;
        } else if (k == "g") {
            gNames_.push_back(restOfLine(p, e));
            curG_ = (int32_t)gNames_.size() - 1;
            sawG_ = true;
        } else if (k == "usemtl") {
            std::string m = restOfLine(p, e);
            auto it = materialIndex_.find(m);
            if (it == materialIndex_.end()) {
                it = materialIndex_.emplace(m, (int32_t)materials_.size()).first;
                materials_.push_back(m);
            }
            curMat_ = it->second;
        }
        // mtllib, s, vp, cstype, curv, surf, ... are ignored.
    }

    void parseElement(const char* p, const char* e, uint8_t kind) {
        Face f{};
        f.firstCorner = (uint32_t)std::min<size_t>(corners_.size(), UINT32_MAX);
        f.oGroup = curO_;
        f.gGroup = curG_;
        f.material = curMat_;
        f.kind = kind;
        f.line = reader_.lineNo;
        uint32_t count = 0;
        for (;;) {
            skipSpace(p, e);
            if (p >= e || *p == '#') break;
            Corner c{-1, -1, -1};
            int64_t idx;
            if (!parseInt(p, e, idx)) fail("malformed face element: expected a vertex index");
            c.v = resolve(idx, v_.size(), "vertex");
            if (p < e && *p == '/') {
                ++p;
                if (p < e && *p != '/' && !isSpace(*p)) {
                    if (!parseInt(p, e, idx)) fail("malformed texture index");
                    c.t = resolve(idx, vt_.size(), "texture");
                }
                if (p < e && *p == '/') {
                    ++p;
                    if (p < e && !isSpace(*p)) {
                        if (!parseInt(p, e, idx)) fail("malformed normal index");
                        c.n = resolve(idx, vn_.size(), "normal");
                    }
                }
            }
            if (p < e && !isSpace(*p) && *p != '#') fail("unexpected character '" + std::string(1, *p) + "' in face element");
            corners_.push_back(c);
            if (corners_.size() > kMaxCorners) fail("more than 200,000,000 face corners");
            ++count;
            if (kind == 0 && count > (uint32_t)kMaxPolygonCorners) fail("polygon with more than 65,536 corners");
        }
        f.cornerCount = count;
        if (count == 0) return;
        if (kind == 0 && count < 3) { corners_.resize(corners_.size() - count); return; } // degenerate face: skip
        if (kind == 1 && count < 2) { corners_.resize(corners_.size() - count); return; }
        faces_.push_back(f);
    }

    std::shared_ptr<ParsedFile> build() {
        auto out = std::make_shared<ParsedFile>();
        out->format = "obj";
        // Validate forward references now that every element is known.
        for (const Face& f : faces_)
            for (uint32_t k = 0; k < f.cornerCount; ++k) {
                const Corner& c = corners_[f.firstCorner + k];
                if (c.v < 0 || (size_t)c.v >= v_.size())
                    throw ImportError("line " + std::to_string(f.line) + ": vertex index " + std::to_string(c.v + 1) + " is out of range (the file has " +
                                      std::to_string(v_.size()) + " vertices)");
                if (c.t >= 0 && (size_t)c.t >= vt_.size())
                    throw ImportError("line " + std::to_string(f.line) + ": texture index " + std::to_string(c.t + 1) + " is out of range (the file has " +
                                      std::to_string(vt_.size()) + ")");
                if (c.n >= 0 && (size_t)c.n >= vn_.size())
                    throw ImportError("line " + std::to_string(f.line) + ": normal index " + std::to_string(c.n + 1) + " is out of range (the file has " +
                                      std::to_string(vn_.size()) + ")");
            }
        if (faces_.empty()) {
            // A point cloud: every vertex.
            if (!v_.empty()) {
                MeshObject o;
                o.name = sawO_ && !oNames_.empty() ? oNames_[0] : defaultName_;
                o.P = v_;
                if (anyColor_) o.vCd.assign(vc_.size(), Vec4());
                for (size_t i = 0; anyColor_ && i < vc_.size(); ++i) o.vCd[i] = Vec4(vc_[i].x, vc_[i].y, vc_[i].z, 1);
                out->rest.objects.push_back(std::move(o));
            }
            return out;
        }
        // Objects by "o" when the file has any, else by "g".
        const bool byO = sawO_;
        const bool byG = !sawO_ && sawG_;
        std::vector<std::string>& names = byO ? oNames_ : gNames_;
        // Group faces per object key, keeping first-appearance order (consecutive runs of a key
        // usually; non-consecutive faces of the same key still join the same object).
        std::unordered_map<int32_t, size_t> keyToObj;
        std::vector<std::vector<uint32_t>> objFaces;
        std::vector<int32_t> objKey;
        for (uint32_t fi = 0; fi < faces_.size(); ++fi) {
            const int32_t key = byO ? faces_[fi].oGroup : byG ? faces_[fi].gGroup : -1;
            auto it = keyToObj.find(key);
            if (it == keyToObj.end()) {
                it = keyToObj.emplace(key, objFaces.size()).first;
                objFaces.emplace_back();
                objKey.push_back(key);
            }
            objFaces[it->second].push_back(fi);
        }
        std::vector<int32_t> localV(v_.size(), -1);
        std::vector<int32_t> touched;
        for (size_t oi = 0; oi < objFaces.size(); ++oi) {
            MeshObject o;
            const int32_t key = objKey[oi];
            o.name = key >= 0 && key < (int32_t)names.size() && !names[(size_t)key].empty() ? names[(size_t)key] : defaultName_;
            o.materials = materials_;
            bool anyT = false, anyN = false;
            for (uint32_t fi : objFaces[oi]) {
                const Face& f = faces_[fi];
                for (uint32_t k = 0; k < f.cornerCount; ++k) {
                    const Corner& c = corners_[f.firstCorner + k];
                    anyT |= c.t >= 0;
                    anyN |= c.n >= 0;
                }
            }
            touched.clear();
            auto local = [&](int64_t gv) {
                int32_t& l = localV[(size_t)gv];
                if (l < 0) {
                    l = (int32_t)o.P.size();
                    o.P.push_back(v_[(size_t)gv]);
                    if (anyColor_) o.vCd.push_back(Vec4(vc_[(size_t)gv].x, vc_[(size_t)gv].y, vc_[(size_t)gv].z, 1));
                    touched.push_back((int32_t)gv);
                }
                return l;
            };
            for (uint32_t fi : objFaces[oi]) {
                const Face& f = faces_[fi];
                if (f.kind == 2) { // points: loose vertices
                    for (uint32_t k = 0; k < f.cornerCount; ++k) local(corners_[f.firstCorner + k].v);
                    continue;
                }
                for (uint32_t k = 0; k < f.cornerCount; ++k) {
                    const Corner& c = corners_[f.firstCorner + k];
                    o.corner.push_back(local(c.v));
                    if (anyT && f.kind == 0) o.cUv.push_back(c.t >= 0 ? vt_[(size_t)c.t] : Vec2(0, 0));
                    if (anyN && f.kind == 0) o.cN.push_back(c.n >= 0 ? vn_[(size_t)c.n] : Vec3(0, 0, 0));
                    if (anyT && f.kind == 1) o.cUv.push_back(c.t >= 0 ? vt_[(size_t)c.t] : Vec2(0, 0));
                    if (anyN && f.kind == 1) o.cN.push_back(Vec3(0, 0, 0));
                }
                o.addPrim(f.kind == 0, f.material);
            }
            for (int32_t gv : touched) localV[(size_t)gv] = -1;
            if (o.materials.empty()) o.primMaterial.clear();
            out->rest.objects.push_back(std::move(o));
        }
        return out;
    }
};

} // namespace

std::shared_ptr<ParsedFile> readObj(const char* data, size_t size, const std::string& defaultName) {
    ObjParser parser(data, size, defaultName);
    auto f = parser.run();
    f->bytes = f->rest.memoryUsage();
    return f;
}

} // namespace vfx::meshio

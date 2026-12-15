// PLY reader (ASCII, binary little / big endian; meshes and point clouds).
// Spec: docs/spec/15-mesh-import.md REQ-MESHIO-004
#include "nodes/io/mesh_import.h"

#include <cmath>
#include <cstring>
#include <string_view>

namespace vfx::meshio {
namespace {

enum class Scalar : uint8_t { I8, U8, I16, U16, I32, U32, F32, F64 };

bool parseScalar(std::string_view s, Scalar& out) {
    struct E { const char* n; Scalar t; };
    static const E table[] = {{"char", Scalar::I8},   {"int8", Scalar::I8},     {"uchar", Scalar::U8},   {"uint8", Scalar::U8},
                              {"short", Scalar::I16}, {"int16", Scalar::I16},   {"ushort", Scalar::U16}, {"uint16", Scalar::U16},
                              {"int", Scalar::I32},   {"int32", Scalar::I32},   {"uint", Scalar::U32},   {"uint32", Scalar::U32},
                              {"float", Scalar::F32}, {"float32", Scalar::F32}, {"double", Scalar::F64}, {"float64", Scalar::F64}};
    for (const E& e : table)
        if (s == e.n) { out = e.t; return true; }
    return false;
}
int scalarSize(Scalar t) {
    switch (t) {
        case Scalar::I8: case Scalar::U8: return 1;
        case Scalar::I16: case Scalar::U16: return 2;
        case Scalar::I32: case Scalar::U32: case Scalar::F32: return 4;
        case Scalar::F64: return 8;
    }
    return 1;
}
// Scale that maps the integer range to 0..1 (colours).
double scalarNorm(Scalar t) {
    switch (t) {
        case Scalar::U8: return 255.0;
        case Scalar::I8: return 127.0;
        case Scalar::U16: return 65535.0;
        case Scalar::I16: return 32767.0;
        case Scalar::U32: return 4294967295.0;
        case Scalar::I32: return 2147483647.0;
        default: return 1.0;
    }
}
bool isFloatType(Scalar t) { return t == Scalar::F32 || t == Scalar::F64; }

struct Property {
    std::string name;
    bool list = false;
    Scalar countType = Scalar::U8, type = Scalar::F32;
};
struct Element {
    std::string name;
    uint64_t count = 0;
    std::vector<Property> props;
};

enum class Encoding { Ascii, BinaryLE, BinaryBE };

class PlyParser {
public:
    PlyParser(const char* data, size_t size, std::string name) : data_(data), size_(size), name_(std::move(name)) {}

    std::shared_ptr<ParsedFile> run() {
        parseHeader();
        auto out = std::make_shared<ParsedFile>();
        out->format = "ply";
        MeshObject o;
        o.name = name_;
        for (const Element& el : elements_) {
            if (el.name == "vertex") readVertices(el, o);
            else if (el.name == "face") readFaces(el, o);
            else skipElement(el);
        }
        for (int32_t c : o.corner)
            if (c < 0 || (size_t)c >= o.P.size())
                throw ImportError("face references vertex " + std::to_string(c) + " but the file has " + std::to_string(o.P.size()) + " vertices");
        if (!o.P.empty()) out->rest.objects.push_back(std::move(o));
        return out;
    }

private:
    const char* data_;
    size_t size_;
    std::string name_;
    size_t pos_ = 0;
    Encoding enc_ = Encoding::Ascii;
    std::vector<Element> elements_;

    // ---- header
    std::string_view headerLine() {
        size_t s = pos_;
        while (pos_ < size_ && data_[pos_] != '\n' && data_[pos_] != '\r') {
            if (pos_ - s > 65536) throw ImportError("PLY header line longer than 64 KiB: the header is corrupt");
            ++pos_;
        }
        if (pos_ >= size_) throw ImportError("PLY header is truncated (no end_header line)");
        std::string_view line(data_ + s, pos_ - s);
        if (data_[pos_] == '\r') ++pos_;
        if (pos_ < size_ && data_[pos_] == '\n') ++pos_;
        return line;
    }
    static std::vector<std::string_view> words(std::string_view l) {
        std::vector<std::string_view> w;
        size_t i = 0;
        while (i < l.size()) {
            while (i < l.size() && (l[i] == ' ' || l[i] == '\t')) ++i;
            size_t j = i;
            while (j < l.size() && l[j] != ' ' && l[j] != '\t') ++j;
            if (j > i) w.push_back(l.substr(i, j - i));
            i = j;
        }
        return w;
    }

    void parseHeader() {
        if (size_ < 4 || std::memcmp(data_, "ply", 3) != 0) throw ImportError("not a PLY file (missing 'ply' magic)");
        headerLine();
        bool sawFormat = false;
        for (int lines = 0;; ++lines) {
            if (lines > 100000) throw ImportError("PLY header has more than 100,000 lines");
            auto w = words(headerLine());
            if (w.empty()) continue;
            if (w[0] == "end_header") break;
            if (w[0] == "comment" || w[0] == "obj_info") continue;
            if (w[0] == "format") {
                if (w.size() < 2) throw ImportError("PLY 'format' line is incomplete");
                if (w[1] == "ascii") enc_ = Encoding::Ascii;
                else if (w[1] == "binary_little_endian") enc_ = Encoding::BinaryLE;
                else if (w[1] == "binary_big_endian") enc_ = Encoding::BinaryBE;
                else throw ImportError("unknown PLY format '" + std::string(w[1]) + "' (expected ascii, binary_little_endian or binary_big_endian)");
                sawFormat = true;
            } else if (w[0] == "element") {
                if (w.size() < 3) throw ImportError("PLY 'element' line is incomplete");
                Element el;
                el.name = std::string(w[1]);
                const char* p = w[2].data();
                int64_t n;
                if (!parseInt(p, w[2].data() + w[2].size(), n) || n < 0) throw ImportError("PLY element '" + el.name + "' has an invalid count");
                el.count = (uint64_t)n;
                if (el.count > kMaxCorners) throw ImportError("PLY element '" + el.name + "' declares " + std::to_string(el.count) + " entries, above the limit");
                elements_.push_back(std::move(el));
            } else if (w[0] == "property") {
                if (elements_.empty()) throw ImportError("PLY 'property' before any 'element'");
                Property pr;
                if (w.size() >= 5 && w[1] == "list") {
                    pr.list = true;
                    if (!parseScalar(w[2], pr.countType) || !parseScalar(w[3], pr.type)) throw ImportError("PLY list property has an unknown type");
                    if (isFloatType(pr.countType)) throw ImportError("PLY list count type must be an integer type");
                    pr.name = std::string(w[4]);
                } else if (w.size() >= 3) {
                    if (!parseScalar(w[1], pr.type)) throw ImportError("PLY property '" + std::string(w[2]) + "' has unknown type '" + std::string(w[1]) + "'");
                    pr.name = std::string(w[2]);
                } else throw ImportError("PLY 'property' line is incomplete");
                elements_.back().props.push_back(std::move(pr));
            }
        }
        if (!sawFormat) throw ImportError("PLY header has no 'format' line");
        // One mesh per file: a second 'vertex' or 'face' element would leave the per-vertex arrays sized
        // for the first one (REQ-MESHIO-015).
        bool sawVertex = false, sawFace = false;
        for (const Element& el : elements_) {
            if (el.name == "vertex") {
                if (sawVertex) throw ImportError("PLY header declares more than one 'vertex' element, which is not supported");
                sawVertex = true;
                bool x = false, y = false, z = false;
                for (const Property& p : el.props)
                    if (!p.list) { x |= p.name == "x"; y |= p.name == "y"; z |= p.name == "z"; }
                if (el.count > 0 && !(x && y && z)) throw ImportError("PLY 'vertex' element has no x, y and z properties");
            } else if (el.name == "face") {
                if (sawFace) throw ImportError("PLY header declares more than one 'face' element, which is not supported");
                sawFace = true;
            }
        }
        // Bound declared counts by the bytes left (prevents huge allocations from a forged header).
        const uint64_t left = size_ - pos_;
        uint64_t minBytes = 0;
        for (const Element& el : elements_) {
            uint64_t rec = 0;
            for (const Property& p : el.props) rec += enc_ == Encoding::Ascii ? 1 : (uint64_t)scalarSize(p.list ? p.countType : p.type);
            if (rec == 0) rec = 1; // a property-less element still may not declare more entries than there are bytes
            minBytes += el.count * rec;
            if (minBytes > left)
                throw ImportError("PLY header declares " + std::to_string(el.count) + " '" + el.name + "' entries but the file has only " +
                                  std::to_string(left) + " bytes of data: the file is truncated or the header is corrupt");
        }
    }

    // ---- values
    double readValue(Scalar t) {
        if (enc_ == Encoding::Ascii) {
            const char* p = data_ + pos_;
            const char* end = data_ + size_;
            while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) ++p;
            float f;
            if (p >= end) throw ImportError("PLY data is truncated");
            if (isFloatType(t)) {
                if (!parseFloat(p, end, f)) throw ImportError("PLY data has an invalid number near byte " + std::to_string(pos_));
                pos_ = (size_t)(p - data_);
                return f;
            }
            int64_t i;
            if (!parseInt(p, end, i)) {
                if (!parseFloat(p, end, f)) throw ImportError("PLY data has an invalid number near byte " + std::to_string(pos_));
                pos_ = (size_t)(p - data_);
                return f;
            }
            if (p < end && (*p == '.' || *p == 'e' || *p == 'E')) { // integer property written as float
                while (p < end && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') ++p;
            }
            pos_ = (size_t)(p - data_);
            return (double)i;
        }
        const int n = scalarSize(t);
        if (pos_ + (size_t)n > size_) throw ImportError("PLY binary data is truncated");
        uint8_t b[8];
        std::memcpy(b, data_ + pos_, (size_t)n);
        pos_ += (size_t)n;
        if (enc_ == Encoding::BinaryBE)
            for (int k = 0; k < n / 2; ++k) std::swap(b[k], b[n - 1 - k]);
        switch (t) {
            case Scalar::I8: return (double)(int8_t)b[0];
            case Scalar::U8: return (double)b[0];
            case Scalar::I16: { int16_t v; std::memcpy(&v, b, 2); return v; }
            case Scalar::U16: { uint16_t v; std::memcpy(&v, b, 2); return v; }
            case Scalar::I32: { int32_t v; std::memcpy(&v, b, 4); return v; }
            case Scalar::U32: { uint32_t v; std::memcpy(&v, b, 4); return v; }
            case Scalar::F32: { float v; std::memcpy(&v, b, 4); return v; }
            case Scalar::F64: { double v; std::memcpy(&v, b, 8); return v; }
        }
        return 0;
    }
    uint64_t readCount(Scalar t) {
        const double c = readValue(t);
        if (!(c >= 0) || c > (double)kMaxPolygonCorners) throw ImportError("PLY list has an invalid length " + std::to_string((long long)c) + " (limit 65,536)");
        return (uint64_t)c;
    }

    void skipElement(const Element& el) {
        for (uint64_t r = 0; r < el.count; ++r)
            for (const Property& p : el.props) {
                if (p.list) {
                    const uint64_t n = readCount(p.countType);
                    for (uint64_t k = 0; k < n; ++k) readValue(p.type);
                } else readValue(p.type);
            }
    }

    void readVertices(const Element& el, MeshObject& o) {
        enum Role { None, X, Y, Z, NX, NY, NZ, U, V, R, G, B, A };
        std::vector<Role> roles;
        bool hasN = false, hasUv = false, hasCol = false, hasA = false;
        for (const Property& p : el.props) {
            Role r = None;
            const std::string& n = p.name;
            if (n == "x") r = X; else if (n == "y") r = Y; else if (n == "z") r = Z;
            else if (n == "nx") r = NX; else if (n == "ny") r = NY; else if (n == "nz") r = NZ;
            else if (n == "s" || n == "u" || n == "texture_u" || n == "texture_s") r = U;
            else if (n == "t" || n == "v" || n == "texture_v" || n == "texture_t") r = V;
            else if (n == "red" || n == "r" || n == "diffuse_red") r = R;
            else if (n == "green" || n == "g" || n == "diffuse_green") r = G;
            else if (n == "blue" || n == "b" || n == "diffuse_blue") r = B;
            else if (n == "alpha" || n == "a" || n == "diffuse_alpha") r = A;
            if (p.list) r = None;
            roles.push_back(r);
            hasN |= r == NX;
            hasUv |= r == U;
            hasCol |= r == R;
            hasA |= r == A;
        }
        if (el.count > kMaxPoints) throw ImportError("PLY declares " + std::to_string(el.count) + " vertices, above the limit of 50,000,000");
        o.P.resize(el.count);
        if (hasN) o.vN.resize(el.count);
        if (hasUv) o.vUv.resize(el.count);
        if (hasCol || hasA) o.vCd.assign(el.count, Vec4(1, 1, 1, 1));
        o.hasAlpha = hasA;
        for (uint64_t i = 0; i < el.count; ++i) {
            Vec3 p(0), n(0);
            Vec2 t(0, 0);
            Vec4 c(1, 1, 1, 1);
            for (size_t k = 0; k < el.props.size(); ++k) {
                const Property& pr = el.props[k];
                if (pr.list) {
                    const uint64_t cnt = readCount(pr.countType);
                    for (uint64_t j = 0; j < cnt; ++j) readValue(pr.type);
                    continue;
                }
                const double v = readValue(pr.type);
                const float cv = (float)(v / scalarNorm(pr.type));
                switch (roles[k]) {
                    case X: p.x = (float)v; break;
                    case Y: p.y = (float)v; break;
                    case Z: p.z = (float)v; break;
                    case NX: n.x = (float)v; break;
                    case NY: n.y = (float)v; break;
                    case NZ: n.z = (float)v; break;
                    case U: t.x = (float)v; break;
                    case V: t.y = 1.0f - (float)v; break; // PLY origin is bottom-left
                    case R: c.x = cv; break;
                    case G: c.y = cv; break;
                    case B: c.z = cv; break;
                    case A: c.w = cv; break;
                    default: break;
                }
            }
            if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z)) throw ImportError("PLY vertex " + std::to_string(i) + " has a non-finite position");
            o.P[i] = p;
            if (hasN) o.vN[i] = n;
            if (hasUv) o.vUv[i] = t;
            if (hasCol || hasA) o.vCd[i] = c;
        }
    }

    void readFaces(const Element& el, MeshObject& o) {
        int listProp = -1;
        for (size_t k = 0; k < el.props.size(); ++k)
            if (el.props[k].list && (el.props[k].name == "vertex_indices" || el.props[k].name == "vertex_index")) listProp = (int)k;
        if (listProp < 0) { skipElement(el); return; }
        o.corner.reserve(std::min<uint64_t>(el.count * 3, kMaxCorners));
        for (uint64_t r = 0; r < el.count; ++r) {
            for (size_t k = 0; k < el.props.size(); ++k) {
                const Property& pr = el.props[k];
                if (!pr.list) { readValue(pr.type); continue; }
                const uint64_t n = readCount(pr.countType);
                if ((int)k != listProp) {
                    for (uint64_t j = 0; j < n; ++j) readValue(pr.type);
                    continue;
                }
                const size_t before = o.corner.size();
                for (uint64_t j = 0; j < n; ++j) {
                    const double v = readValue(pr.type);
                    if (!(v >= 0) || v >= 2147483647.0) throw ImportError("PLY face " + std::to_string(r) + " has an invalid vertex index");
                    o.corner.push_back((int32_t)v);
                }
                if (o.corner.size() > kMaxCorners) throw ImportError("PLY file has more than 200,000,000 face corners");
                if (n >= 3) o.addPrim(true);
                else if (n == 2) o.addPrim(false);
                else o.corner.resize(before);
            }
        }
    }
};

} // namespace

std::shared_ptr<ParsedFile> readPly(const char* data, size_t size, const std::string& defaultName) {
    PlyParser p(data, size, defaultName);
    auto f = p.run();
    f->bytes = f->rest.memoryUsage();
    return f;
}

} // namespace vfx::meshio

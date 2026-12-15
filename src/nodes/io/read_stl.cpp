// STL reader (ASCII and binary). Spec: docs/spec/15-mesh-import.md REQ-MESHIO-005
// Every facet has its own three vertices; the builder welds them by position. Facet normals become
// corner normals (and are dropped when the file stores zero normals).
#include "nodes/io/mesh_import.h"

#include <cmath>
#include <cstring>
#include <string_view>

namespace vfx::meshio {
namespace {

float rdF32(const char* p) {
    float v;
    std::memcpy(&v, p, 4);
    return v; // STL binary is little endian; all supported hosts are little endian
}

void finish(MeshObject& o, bool anyNormal) {
    if (!anyNormal) o.cN.clear();
}

std::shared_ptr<ParsedFile> readBinary(const char* data, size_t size, const std::string& name) {
    uint32_t n;
    std::memcpy(&n, data + 80, 4);
    const uint64_t need = 84ull + 50ull * n;
    if (need != size)
        throw ImportError("binary STL declares " + std::to_string(n) + " triangles (" + std::to_string(need) + " bytes) but the file has " +
                          std::to_string(size) + " bytes: the file is truncated or corrupt");
    if ((uint64_t)n * 3 > kMaxPoints) throw ImportError("binary STL has " + std::to_string(n) + " triangles, above the import limit");
    auto out = std::make_shared<ParsedFile>();
    out->format = "stl";
    out->zUpDefault = true;
    MeshObject o;
    o.name = name;
    o.P.resize((size_t)n * 3);
    o.corner.resize((size_t)n * 3);
    o.cN.resize((size_t)n * 3);
    o.primStart.reserve((size_t)n + 1);
    o.primClosed.reserve(n);
    bool anyNormal = false;
    for (uint32_t t = 0; t < n; ++t) {
        const char* r = data + 84 + (size_t)t * 50;
        Vec3 nrm(rdF32(r), rdF32(r + 4), rdF32(r + 8));
        if (!std::isfinite(nrm.x) || !std::isfinite(nrm.y) || !std::isfinite(nrm.z)) nrm = Vec3(0);
        anyNormal |= length2(nrm) > 0;
        for (int k = 0; k < 3; ++k) {
            const char* v = r + 12 + k * 12;
            Vec3 p(rdF32(v), rdF32(v + 4), rdF32(v + 8));
            if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z))
                throw ImportError("binary STL triangle " + std::to_string(t) + " has a non-finite vertex: the file is corrupt");
            const size_t c = (size_t)t * 3 + (size_t)k;
            o.P[c] = p;
            o.corner[c] = (int32_t)c;
            o.cN[c] = normalize(nrm);
        }
        o.primStart.push_back((int32_t)((t + 1) * 3));
        o.primClosed.push_back(1);
    }
    finish(o, anyNormal);
    if (n > 0) out->rest.objects.push_back(std::move(o));
    return out;
}

inline bool isWs(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v'; }

std::shared_ptr<ParsedFile> readAscii(const char* data, size_t size, const std::string& defaultName) {
    auto out = std::make_shared<ParsedFile>();
    out->format = "stl";
    out->zUpDefault = true;
    const char* p = data;
    const char* end = data + size;
    auto word = [&]() -> std::string_view {
        while (p < end && isWs(*p)) ++p;
        const char* s = p;
        while (p < end && !isWs(*p)) ++p;
        if ((size_t)(p - s) > kMaxLineBytes) throw ImportError("ASCII STL has a word longer than 16 MiB: the file is corrupt");
        return std::string_view(s, (size_t)(p - s));
    };
    auto restOfLine = [&]() {
        while (p < end && (*p == ' ' || *p == '\t')) ++p;
        const char* s = p;
        while (p < end && *p != '\n' && *p != '\r') ++p;
        const char* e = p;
        while (e > s && isWs(e[-1])) --e;
        return std::string(s, (size_t)std::min<ptrdiff_t>(e - s, 1024));
    };
    auto number = [&](const char* what) {
        while (p < end && isWs(*p)) ++p;
        float f;
        if (!parseFloat(p, end, f) || !std::isfinite(f)) throw ImportError(std::string("ASCII STL: expected a number for ") + what + " near byte " + std::to_string(p - data));
        return f;
    };
    auto expect = [&](std::string_view w, std::string_view want) {
        if (w != want) throw ImportError("ASCII STL: expected '" + std::string(want) + "' but found '" + std::string(w.substr(0, 40)) + "' near byte " + std::to_string(p - data));
    };
    std::string_view w = word();
    while (!w.empty()) {
        expect(w, "solid");
        MeshObject o;
        o.name = restOfLine();
        if (o.name.empty()) o.name = defaultName;
        bool anyNormal = false;
        for (;;) {
            w = word();
            if (w.empty()) throw ImportError("ASCII STL is truncated: missing 'endsolid'");
            if (w == "endsolid") { restOfLine(); break; }
            expect(w, "facet");
            expect(word(), "normal");
            Vec3 n;
            n.x = number("normal");
            n.y = number("normal");
            n.z = number("normal");
            anyNormal |= length2(n) > 0;
            expect(word(), "outer");
            expect(word(), "loop");
            int count = 0;
            for (;;) {
                w = word();
                if (w == "endloop") break;
                expect(w, "vertex");
                Vec3 v;
                v.x = number("vertex");
                v.y = number("vertex");
                v.z = number("vertex");
                o.corner.push_back((int32_t)o.P.size());
                o.P.push_back(v);
                o.cN.push_back(normalize(n));
                if (++count > kMaxPolygonCorners) throw ImportError("ASCII STL facet with more than 65,536 vertices");
                if (o.P.size() > kMaxPoints) throw ImportError("ASCII STL has more than 50,000,000 vertices");
            }
            expect(word(), "endfacet");
            if (count >= 3) o.addPrim(true);
            else { o.P.resize(o.P.size() - (size_t)count); o.corner.resize(o.corner.size() - (size_t)count); o.cN.resize(o.cN.size() - (size_t)count); }
        }
        finish(o, anyNormal);
        if (!o.P.empty()) out->rest.objects.push_back(std::move(o));
        w = word();
    }
    return out;
}

} // namespace

std::shared_ptr<ParsedFile> readStl(const char* data, size_t size, const std::string& defaultName) {
    // "solid" files are ASCII unless their size matches the binary layout exactly (many binary
    // exporters start the 80-byte header with "solid").
    bool binary = true;
    if (size >= 5 && std::memcmp(data, "solid", 5) == 0) {
        binary = false;
        if (size >= 84) {
            uint32_t n;
            std::memcpy(&n, data + 80, 4);
            if (84ull + 50ull * n == size) binary = true;
        }
    }
    std::shared_ptr<ParsedFile> f;
    if (binary) {
        if (size < 84) throw ImportError("binary STL is shorter than its 84-byte header: the file is truncated");
        f = readBinary(data, size, defaultName);
    } else {
        f = readAscii(data, size, defaultName);
    }
    f->bytes = f->rest.memoryUsage();
    return f;
}

} // namespace vfx::meshio

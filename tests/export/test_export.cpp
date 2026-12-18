// Tests for the UE5 export module (src/export): file writers, the export package and the out.* nodes.
// Requirement IDs refer to docs/spec/10-export-ue5.md.
#include "test_util.h"

#include "core/image_io.h"
#include "export/export.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>

using namespace vfxtest;
namespace fs = std::filesystem;

namespace {

// ---------------------------------------------------------------- test-only node types

// test.vfield: vector (or scalar) volume whose voxel (x, y, z) holds (x + 0.25, 10 + y, 100 + z).
// test.rigid: two quads (piece 0 / 1) moving rigidly with the frame (piece 1 also rotates).
struct RegisterExportTestNodes {
    RegisterExportTestNodes() {
        NodeRegistry& r = NodeRegistry::instance();
        {
            NodeTypeDef d;
            d.name = "test.vfield";
            d.outputs = {volumeOut()};
            d.params = {P::Int("nx", 3), P::Int("ny", 2), P::Int("nz", 4), P::Bool("vector", true)};
            d.cook = [](CookContext& ctx) {
                const int nx = ctx.i("nx"), ny = ctx.i("ny"), nz = ctx.i("nz");
                auto v = std::make_shared<Volume>(nx, ny, nz, ctx.b("vector") ? 3 : 1, Vec3(-1, 0, -2), Vec3(2, 1, 2));
                for (int z = 0; z < nz; ++z)
                    for (int y = 0; y < ny; ++y)
                        for (int x = 0; x < nx; ++x) v->setVector(x, y, z, Vec3(x + 0.25f, 10.0f + y, 100.0f + z));
                ctx.setOutput(v);
            };
            r.add(d);
        }
        {
            NodeTypeDef d;
            d.name = "test.rigid";
            d.outputs = {geoOut()};
            d.time = TimeBehavior::Dependent;
            d.cook = [](CookContext& ctx) {
                const float f = (float)ctx.frame();
                auto g = std::make_shared<Geometry>();
                Attribute& piece = g->prims.addInt("piece");
                const Mat4 rot = Mat4::rotateAxis(normalize(Vec3(0.3f, 1, 0.2f)), 20.0f * kDegToRad * f);
                for (int p = 0; p < 2; ++p) {
                    const Vec3 c(p * 0.5f, 0, 0);
                    int idx[4];
                    const Vec3 corners[4] = {{-0.1f, 0, -0.1f}, {-0.1f, 0, 0.1f}, {0.1f, 0.05f, 0.1f}, {0.1f, 0, -0.1f}};
                    for (int k = 0; k < 4; ++k) {
                        Vec3 local = corners[k];
                        Vec3 pos = p == 0 ? c + local + Vec3(0, 0.2f * f, 0) : c + rot.transformDir(local) + Vec3(0.1f * f, 0.05f * f, 0);
                        idx[k] = g->addPoint(pos);
                    }
                    g->addQuad(idx[0], idx[1], idx[2], idx[3]);
                    piece.resize(g->primCount());
                    piece.i[(size_t)p] = p;
                }
                ctx.setOutput(g);
            };
            r.add(d);
        }
    }
} registerExportTestNodes;

// ---------------------------------------------------------------- helpers

std::string freshDir(const std::string& name) {
    const fs::path p = fs::temp_directory_path() / "vfxtool_export_tests" / name;
    fs::remove_all(p);
    fs::create_directories(p);
    return p.string();
}

ExportSink runExport(TestGraph& t, const Node& n, const std::string& dir, double frame = 0) {
    ExportSink s;
    s.directory = dir;
    t.eval.runExport(n.id, frame, s);
    return s;
}

std::string exportError(TestGraph& t, const Node& n, const std::string& dir) {
    try {
        runExport(t, n, dir);
    } catch (const CookError& e) {
        return e.what();
    }
    return {};
}

std::vector<uint8_t> readBytes(const std::string& path) {
    std::vector<uint8_t> b;
    REQUIRE_MESSAGE(readFileBytes(path, b), "cannot read " << path);
    return b;
}
std::string readText(const std::string& path) {
    std::vector<uint8_t> b = readBytes(path);
    return std::string(b.begin(), b.end());
}
std::string at(const std::string& dir, const std::string& file) { return (fs::path(dir) / file).string(); }

uint32_t rdU32(const uint8_t* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
float rdF32(const uint8_t* p) { uint32_t u = rdU32(p); float f; std::memcpy(&f, &u, 4); return f; }

// ---- GLB
struct Glb {
    uint32_t magic = 0, version = 0, length = 0, jsonLen = 0;
    json j;
    std::vector<uint8_t> bin;
};
Glb parseGlb(const std::vector<uint8_t>& b) {
    Glb g;
    REQUIRE(b.size() >= 20);
    g.magic = rdU32(&b[0]);
    g.version = rdU32(&b[4]);
    g.length = rdU32(&b[8]);
    g.jsonLen = rdU32(&b[12]);
    REQUIRE(rdU32(&b[16]) == 0x4E4F534Au);
    REQUIRE(20 + g.jsonLen <= b.size());
    g.j = json::parse(std::string(b.begin() + 20, b.begin() + 20 + g.jsonLen));
    size_t off = 20 + g.jsonLen;
    if (off < b.size()) {
        const uint32_t binLen = rdU32(&b[off]);
        REQUIRE(rdU32(&b[off + 4]) == 0x004E4942u);
        g.bin.assign(b.begin() + (long)off + 8, b.begin() + (long)off + 8 + binLen);
    }
    return g;
}
std::vector<float> glbFloats(const Glb& g, int accessor, int comps) {
    const json& a = g.j["accessors"][(size_t)accessor];
    const json& v = g.j["bufferViews"][a["bufferView"].get<size_t>()];
    REQUIRE(a["componentType"] == 5126);
    const size_t count = a["count"].get<size_t>(), off = v["byteOffset"].get<size_t>();
    std::vector<float> out(count * (size_t)comps);
    for (size_t i = 0; i < out.size(); ++i) out[i] = rdF32(&g.bin[off + i * 4]);
    return out;
}
std::vector<uint32_t> glbIndices(const Glb& g) {
    const json& a = g.j["accessors"][g.j["meshes"][0]["primitives"][0]["indices"].get<size_t>()];
    const json& v = g.j["bufferViews"][a["bufferView"].get<size_t>()];
    REQUIRE(a["componentType"] == 5125);
    std::vector<uint32_t> out(a["count"].get<size_t>());
    for (size_t i = 0; i < out.size(); ++i) out[i] = rdU32(&g.bin[v["byteOffset"].get<size_t>() + i * 4]);
    return out;
}
const json& glbAttributes(const Glb& g) { return g.j["meshes"][0]["primitives"][0]["attributes"]; }

// ---- FBX: numbers of `<key>: *N { a: ... }` (the first occurrence after `from`).
std::vector<double> fbxArray(const std::string& fbx, const std::string& key, size_t from = 0, size_t* declaredCount = nullptr) {
    size_t k = fbx.find(key + ": *", from);
    REQUIRE_MESSAGE(k != std::string::npos, "no " << key);
    if (declaredCount) *declaredCount = std::stoul(fbx.substr(k + key.size() + 3));
    size_t a = fbx.find("a:", k);
    size_t e = fbx.find('}', a);
    std::string body = fbx.substr(a + 2, e - a - 2);
    for (char& c : body)
        if (c == ',' || c == '\n' || c == '\t') c = ' ';
    std::istringstream is(body);
    std::vector<double> out;
    double v;
    while (is >> v) out.push_back(v);
    return out;
}

std::vector<std::string> splitLines(const std::string& s) {
    std::vector<std::string> out;
    std::istringstream is(s);
    std::string line;
    while (std::getline(is, line)) out.push_back(line);
    return out;
}
std::vector<std::string> splitBy(const std::string& s, char sep) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : s) {
        if (c == sep) { out.push_back(cur); cur.clear(); }
        else cur += c;
    }
    out.push_back(cur);
    return out;
}

bool closeV(Vec3 a, Vec3 b, float tol) { return std::abs(a.x - b.x) <= tol && std::abs(a.y - b.y) <= tol && std::abs(a.z - b.z) <= tol; }

std::shared_ptr<Image> loadImage(const std::string& path, bool srgbToLinear = false) {
    std::string err;
    auto img = loadImageFile(path, srgbToLinear, &err);
    REQUIRE_MESSAGE(img != nullptr, "cannot load " << path << ": " << err);
    return img;
}

// ---- hbjson sequential reader
struct HbReader {
    const std::vector<uint8_t>& b;
    size_t pos = 0;
    uint8_t byte() { REQUIRE(pos < b.size()); return b[pos++]; }
    void expectChar(char c) { CHECK_MESSAGE(byte() == (uint8_t)c, "expected '" << c << "' at " << pos - 1); }
    std::string str() {
        const uint8_t m = byte();
        size_t len = 0;
        if (m == 'B') len = byte();
        else if (m == 'H') { len = byte(); len |= (size_t)byte() << 8; }
        else if (m == 'L') { len = rdU32(&b[pos]); pos += 4; }
        else FAIL("bad string marker " << (int)m);
        REQUIRE(pos + len <= b.size());
        std::string s(b.begin() + (long)pos, b.begin() + (long)(pos + len));
        pos += len;
        return s;
    }
    void key(const std::string& k) { CHECK(str() == k); }
    uint32_t u32() { REQUIRE(pos + 4 <= b.size()); uint32_t v = rdU32(&b[pos]); pos += 4; return v; }
    uint16_t u16() { uint16_t v = (uint16_t)(b[pos] | (b[pos + 1] << 8)); pos += 2; return v; }
    float f32() { REQUIRE(pos + 4 <= b.size()); float v = rdF32(&b[pos]); pos += 4; return v; }
};

std::vector<GeometryPtr> pointFrames() {
    std::vector<GeometryPtr> frames;
    for (int f = 0; f < 2; ++f) {
        auto g = std::make_shared<Geometry>();
        Attribute& v = g->points.addFloat("v", 3);
        Attribute& id = g->points.addInt("id");
        Attribute& cd = g->points.addFloat("Cd", 3, 1.0f);
        Attribute& temp = g->points.addFloat("temperature", 1);
        g->points.addFloat("ignored", 1);
        for (int i = 0; i < 3; ++i) {
            const int p = g->addPoint(Vec3((float)i, (float)f, 0.5f * (float)i));
            v.setVec3((size_t)p, Vec3(0, 1, 0));
            id.i[(size_t)p] = 10 + i;
            cd.setVec3((size_t)p, Vec3(0.1f * i, 0.5f, 1));
            temp.setFloat((size_t)p, 100.0f * f + i);
        }
        frames.push_back(g);
    }
    return frames;
}

bool havePython() { return std::system("python3 --version > /dev/null 2>&1") == 0; }

} // namespace

// ================================================================= writers

TEST_CASE("REQ-EXPORT-001: encodeGlb writes a valid glTF 2.0 binary") {
    TestGraph t;
    Node& grid = t.add("geo.grid", {{"rows", 1}, {"columns", 2}, {"size", json::array({2, 1})}, {"center", json::array({0.5, 0.25, -1})}});
    auto src = cloneGeo(t.geo(grid));
    src->points.remove("N"); // normals are computed
    const std::vector<uint8_t> bytes = encodeGlb(*src);
    const Glb g = parseGlb(bytes);
    CHECK(g.magic == 0x46546C67u);
    CHECK(g.version == 2);
    CHECK(g.length == bytes.size());
    CHECK(g.jsonLen % 4 == 0);
    CHECK(g.bin.size() % 4 == 0);
    CHECK(g.j["asset"]["version"] == "2.0");
    const json& attrs = glbAttributes(g);
    CHECK(attrs.contains("POSITION"));
    CHECK(attrs.contains("NORMAL"));
    CHECK(attrs.contains("TEXCOORD_0"));
    CHECK(!attrs.contains("TEXCOORD_1"));
    CHECK(!attrs.contains("COLOR_0"));
    // Index accessor: uint32, count = triangles x 3.
    const std::vector<uint32_t> idx = glbIndices(g);
    CHECK(idx.size() == src->triangleCount() * 3);
    // POSITION min/max = bounds; positions read back match the source triangles; normals are unit and CCW (+Y).
    const int posAcc = attrs["POSITION"].get<int>();
    const json& pa = g.j["accessors"][(size_t)posAcc];
    const BBox b = src->bounds();
    for (int c = 0; c < 3; ++c) {
        CHECK(pa["min"][(size_t)c].get<float>() == doctest::Approx(b.min[c]));
        CHECK(pa["max"][(size_t)c].get<float>() == doctest::Approx(b.max[c]));
    }
    const std::vector<float> pos = glbFloats(g, posAcc, 3), nrm = glbFloats(g, attrs["NORMAL"].get<int>(), 3);
    std::vector<int32_t> tv;
    src->triangleVertices(tv);
    REQUIRE(tv.size() == idx.size());
    for (size_t k = 0; k < idx.size(); ++k) {
        const Vec3 p(pos[idx[k] * 3], pos[idx[k] * 3 + 1], pos[idx[k] * 3 + 2]);
        CHECK(closeV(p, src->P((size_t)src->vertexPoint[(size_t)tv[k]]), 1e-6f));
    }
    for (size_t k = 0; k + 2 < idx.size(); k += 3) {
        auto P = [&](uint32_t i) { return Vec3(pos[i * 3], pos[i * 3 + 1], pos[i * 3 + 2]); };
        const Vec3 n = cross(P(idx[k + 1]) - P(idx[k]), P(idx[k + 2]) - P(idx[k]));
        CHECK(n.y > 0); // counter-clockwise seen from +Y (the grid's normal side)
    }
    for (size_t i = 0; i < nrm.size() / 3; ++i) {
        CHECK(length(Vec3(nrm[i * 3], nrm[i * 3 + 1], nrm[i * 3 + 2])) == doctest::Approx(1).epsilon(1e-5));
        CHECK(nrm[i * 3 + 1] == doctest::Approx(1));
    }

    // Optional attributes appear only when present.
    auto withExtras = cloneGeo(src);
    Attribute& cd = withExtras->points.addFloat("Cd", 3);
    Attribute& uv2 = withExtras->points.addFloat("uv2", 2);
    for (size_t i = 0; i < withExtras->pointCount(); ++i) { cd.setVec3(i, Vec3(0.25f, 0.5f, (float)i / 8)); uv2.setVec2(i, Vec2(0.5f, (float)i)); }
    const Glb g2 = parseGlb(encodeGlb(*withExtras));
    CHECK(glbAttributes(g2).contains("COLOR_0"));
    CHECK(glbAttributes(g2).contains("TEXCOORD_1"));
    CHECK(g2.j["accessors"][glbAttributes(g2)["COLOR_0"].get<size_t>()]["type"] == "VEC4");
    MeshWriteOptions noColor;
    noColor.vertexColors = false;
    CHECK(!glbAttributes(parseGlb(encodeGlb(*withExtras, noColor))).contains("COLOR_0"));

    // Vertex-class uv: points are split per distinct corner value.
    auto split = cloneGeo(src);
    Attribute& vuv = split->vertices.addFloat("uv", 2);
    for (size_t v = 0; v < split->vertexCount(); ++v) vuv.setVec2(v, Vec2((float)v, 0.5f));
    const Glb g3 = parseGlb(encodeGlb(*split));
    const json& a3 = glbAttributes(g3);
    const std::vector<float> t3 = glbFloats(g3, a3["TEXCOORD_0"].get<int>(), 2);
    CHECK(t3.size() / 2 == split->vertexCount()); // every corner has its own uv
    const std::vector<uint32_t> idx3 = glbIndices(g3);
    split->triangleVertices(tv);
    for (size_t k = 0; k < idx3.size(); ++k) CHECK(t3[idx3[k] * 2] == doctest::Approx((float)tv[k]));
}

TEST_CASE("REQ-EXPORT-002: encodeFbxAscii writes ASCII FBX 7.4 in UE's Z-up centimetre convention") {
    Geometry g;
    const int a = g.addPoint(Vec3(1, 2, 3)), b = g.addPoint(Vec3(2, 2, 3)), c = g.addPoint(Vec3(1, 2, 2));
    g.addTriangle(a, b, c); // normal +Y (CCW seen from above)
    Attribute& uv = g.points.addFloat("uv", 2);
    uv.setVec2(0, Vec2(0.25f, 0.1f));
    uv.setVec2(1, Vec2(0.75f, 0.2f));
    uv.setVec2(2, Vec2(0.5f, 0.9f));
    const std::string fbx = encodeFbxAscii(g);
    CHECK(fbx.rfind("; FBX 7.4.0 project file", 0) == 0);
    for (const char* section : {"FBXHeaderExtension:", "FBXVersion: 7400", "GlobalSettings:", "Definitions:", "Objects:", "Geometry: ", "Model: ", "Connections:"})
        CHECK_MESSAGE(fbx.find(section) != std::string::npos, section);
    CHECK(fbx.find("\"UpAxis\", \"int\", \"Integer\", \"\",2") != std::string::npos);
    CHECK(fbx.find("\"UnitScaleFactor\", \"double\", \"Number\", \"\",1") != std::string::npos);
    CHECK(fbx.find("C: \"OO\",1000000,2000000") != std::string::npos);
    // UE's FBX importer warns about (and its commandlet crashes on) meshes without smoothing info.
    CHECK(fbx.find("LayerElementSmoothing: 0 {") != std::string::npos);
    CHECK(fbx.find("Type: \"LayerElementSmoothing\"") != std::string::npos);
    CHECK(fbxArray(fbx, "Smoothing", 0, nullptr) == std::vector<double>{1.0});

    size_t declared = 0;
    const std::vector<double> v = fbxArray(fbx, "Vertices", 0, &declared);
    REQUIRE(v.size() == 9);
    CHECK(declared == 9);
    // FBX = (U.x, -U.y, U.z), U = toUnrealPosition(P): (1,2,3) m -> (100, -300, 200).
    CHECK(v[0] == doctest::Approx(100));
    CHECK(v[1] == doctest::Approx(-300));
    CHECK(v[2] == doctest::Approx(200));
    CHECK(v[6] == doctest::Approx(100));
    CHECK(v[7] == doctest::Approx(-200));
    CHECK(v[8] == doctest::Approx(200));
    const std::vector<double> pvi = fbxArray(fbx, "PolygonVertexIndex");
    REQUIRE(pvi.size() == 3);
    CHECK(pvi[0] == 0);
    CHECK(pvi[1] == 1);
    CHECK(pvi[2] == -3); // last corner of a polygon is -(i + 1)
    // Normals: internal +Y -> UE +Z -> FBX +Z, by polygon vertex.
    CHECK(fbx.find("MappingInformationType: \"ByPolygonVertex\"") != std::string::npos);
    CHECK(fbx.find("ReferenceInformationType: \"Direct\"") != std::string::npos);
    const std::vector<double> n = fbxArray(fbx, "Normals");
    REQUIRE(n.size() == 9);
    CHECK(n[0] == doctest::Approx(0));
    CHECK(n[1] == doctest::Approx(0));
    CHECK(n[2] == doctest::Approx(1));
    // The winding is still counter-clockwise around the FBX normal.
    const Vec3 p0((float)v[0], (float)v[1], (float)v[2]), p1((float)v[3], (float)v[4], (float)v[5]), p2((float)v[6], (float)v[7], (float)v[8]);
    CHECK(dot(cross(p1 - p0, p2 - p0), Vec3((float)n[0], (float)n[1], (float)n[2])) > 0);
    // UV: V flipped.
    const std::vector<double> t = fbxArray(fbx, "UV");
    REQUIRE(t.size() == 6);
    CHECK(t[0] == doctest::Approx(0.25));
    CHECK(t[1] == doctest::Approx(0.9));
    CHECK(t[5] == doctest::Approx(0.1));
    CHECK(fbx.find("LayerElementColor") == std::string::npos);

    // A quad + a triangle: 7 indices with negative ends at 3 and 6; colours when Cd exists.
    Geometry q;
    for (int i = 0; i < 5; ++i) q.addPoint(Vec3((float)i, 0, (float)(i % 2)));
    q.addQuad(0, 1, 2, 3);
    q.addTriangle(2, 3, 4);
    q.points.addFloat("Cd", 3, 0.5f);
    const std::string fq = encodeFbxAscii(q);
    const std::vector<double> qi = fbxArray(fq, "PolygonVertexIndex", 0, &declared);
    REQUIRE(qi.size() == 7);
    CHECK(declared == 7);
    CHECK(qi[3] == -4);
    CHECK(qi[6] == -5);
    int negatives = 0;
    for (double x : qi) negatives += x < 0;
    CHECK(negatives == 2);
    const std::vector<double> col = fbxArray(fq, "Colors");
    CHECK(col.size() == 7 * 4);
    CHECK((int)(col[0] * 255) == 128); // UE truncation of the written bin centre gives round(0.5 * 255)
}

TEST_CASE("REQ-EXPORT-003: encodeObj writes v/vt/vn/f/l with 1-based indices and flipped V") {
    Geometry g;
    for (int i = 0; i < 4; ++i) g.addPoint(Vec3((float)(i % 2), 0, (float)(i / 2)));
    g.addQuad(0, 2, 3, 1);
    const int a = g.addPoint(Vec3(0, 1, 0)), b = g.addPoint(Vec3(1, 1, 0));
    int line[2] = {a, b};
    g.addPrim(line, false);
    Attribute& uv = g.points.addFloat("uv", 2);
    for (size_t i = 0; i < g.pointCount(); ++i) uv.setVec2(i, Vec2(0.1f * i, 0.2f));
    const std::string obj = encodeObj(g);
    std::map<std::string, int> counts;
    std::vector<std::string> faces, lines, vts;
    for (const std::string& l : splitLines(obj)) {
        const std::string tag = l.substr(0, l.find(' '));
        ++counts[tag];
        if (tag == "f") faces.push_back(l);
        if (tag == "l") lines.push_back(l);
        if (tag == "vt") vts.push_back(l);
    }
    CHECK(counts["v"] == 6);
    CHECK(counts["vt"] == 6);
    CHECK(counts["vn"] == 6);
    CHECK(counts["f"] == 1);
    CHECK(counts["l"] == 1);
    REQUIRE(faces.size() == 1);
    CHECK(faces[0] == "f 1/1/1 3/3/3 4/4/4 2/2/2");
    CHECK(lines[0] == "l 5 6");
    double u = 0, v = 0;
    REQUIRE(std::sscanf(vts[1].c_str(), "vt %lf %lf", &u, &v) == 2);
    CHECK(u == doctest::Approx(0.1));
    CHECK(v == doctest::Approx(0.8)); // V flipped: 1 - 0.2
}

TEST_CASE("REQ-EXPORT-004: encodeFga writes UE vector fields in UE axis order") {
    TestGraph t;
    Node& vf = t.add("test.vfield");
    auto vol = t.volume(vf); // nx 3, ny 2, nz 4, bounds (-1,0,-2)..(2,1,2)
    const std::string fga = encodeFga(*vol);
    CHECK(fga.back() == ',');
    const std::vector<std::string> tok = splitBy(fga, ',');
    REQUIRE(tok.size() == 3 + 6 + 3 * 2 * 4 * 3 + 1); // + the empty remainder after the final comma
    CHECK(tok.back().empty());
    auto num = [&](size_t i) { return std::stod(tok[i]); };
    // Resolution in UE order (x, z, y).
    CHECK(num(0) == 3);
    CHECK(num(1) == 4);
    CHECK(num(2) == 2);
    // Bounds in UE cm: min (-100, -200, 0), max (200, 200, 100).
    CHECK(num(3) == doctest::Approx(-100));
    CHECK(num(4) == doctest::Approx(-200));
    CHECK(num(5) == doctest::Approx(0));
    CHECK(num(6) == doctest::Approx(200));
    CHECK(num(7) == doctest::Approx(200));
    CHECK(num(8) == doctest::Approx(100));
    // Voxel k = ux + 3 * (uy + 4 * uz) holds internal voxel (ux, uz, uy) with components (vx, vz, vy).
    for (int uz = 0; uz < 2; ++uz)
        for (int uy = 0; uy < 4; ++uy)
            for (int ux = 0; ux < 3; ++ux) {
                const size_t k = 9 + 3 * (size_t)(ux + 3 * (uy + 4 * uz));
                CAPTURE(k);
                CHECK(num(k) == doctest::Approx(ux + 0.25));  // x component
                CHECK(num(k + 1) == doctest::Approx(100 + uy)); // internal z component (internal z index = uy)
                CHECK(num(k + 2) == doctest::Approx(10 + uz));  // internal y component (internal y index = uz)
            }
    // Scalar volumes are rejected.
    t.set(vf, "vector", false);
    CHECK_THROWS_AS(encodeFga(*t.volume(vf)), std::runtime_error);
    // Grids above 128 cells are resampled to 128.
    t.set(vf, "vector", true);
    t.set(vf, "nx", 200);
    t.set(vf, "nz", 1);
    const std::string big = encodeFga(*t.volume(vf));
    const std::vector<std::string> bt = splitBy(big, ',');
    CHECK(std::stoi(bt[0]) == 128);
    CHECK(bt.size() == 3 + 6 + 128 * 1 * 2 * 3 + 1);
}

TEST_CASE("REQ-EXPORT-005: encodePointCache writes hjson, hbjson and hcsv Niagara caches") {
    const std::vector<GeometryPtr> frames = pointFrames();
    PointCacheOptions opt;
    opt.fps = 30;
    opt.attributes = {"temperature"};
    PointCacheFormat fmt;
    CHECK(parsePointCacheFormat("hbjson", fmt));
    CHECK(fmt == PointCacheFormat::HBJSON);
    CHECK(parsePointCacheFormat("hcsv", fmt));
    CHECK(fmt == PointCacheFormat::HCSV);
    CHECK(!parsePointCacheFormat("csv", fmt));

    // ---- hjson
    opt.format = PointCacheFormat::HJSON;
    const std::vector<uint8_t> hj = encodePointCache(frames, opt);
    const json j = json::parse(std::string(hj.begin(), hj.end()));
    const json& h = j["header"];
    CHECK(h["version"] == "1.0");
    CHECK(h["num_attrib"] == 5); // id, P, v, Cd, temperature
    CHECK(h["attrib_name"] == json::array({"id", "P", "v", "Cd", "temperature"}));
    CHECK(h["attrib_size"] == json::array({1, 3, 3, 3, 1}));
    CHECK(h["attrib_data_type"].size() == 11);
    CHECK(h["attrib_data_type"][0] == "l");
    CHECK(h["attrib_data_type"][1] == "f");
    CHECK(h["num_frames"] == 2);
    CHECK(h["num_points"] == 3);  // unique ids
    CHECK(h["num_samples"] == 6); // rows
    CHECK(h["data_type"] == "linear");
    const json& fr = j["cache_data"]["frames"];
    REQUIRE(fr.size() == 2);
    CHECK(fr[1]["time"].get<double>() == doctest::Approx(1.0 / 30));
    CHECK(fr[1]["num_points"] == 3);
    const json& row = fr[1]["frame_data"][2];
    REQUIRE(row.size() == 11);
    CHECK(row[0] == 12);                                   // id
    CHECK(row[1].get<float>() == doctest::Approx(2));     // P.x (Houdini space, metres)
    CHECK(row[2].get<float>() == doctest::Approx(1));     // P.y
    CHECK(row[3].get<float>() == doctest::Approx(1));     // P.z
    CHECK(row[10].get<float>() == doctest::Approx(102));  // temperature

    // ---- hbjson: read the whole stream back against the documented layout.
    opt.format = PointCacheFormat::HBJSON;
    const std::vector<uint8_t> hb = encodePointCache(frames, opt);
    // Header bytes: '{' 'B' 6 "header" '{' 'B' 7 "version" 'B' 3 "1.0" ...
    const std::string prefix = std::string("{B\x06header{B\x07versionB\x03" "1.0B\x0bnum_samples", 34);
    REQUIRE(hb.size() > prefix.size());
    CHECK(std::string(hb.begin(), hb.begin() + (long)prefix.size()) == prefix);
    HbReader r{hb};
    r.expectChar('{');
    r.key("header");
    r.expectChar('{');
    r.key("version");
    CHECK(r.str() == "1.0");
    r.key("num_samples");
    CHECK(r.u32() == 6);
    r.key("num_frames");
    CHECK(r.u32() == 2);
    r.key("num_points");
    CHECK(r.u32() == 3);
    r.key("num_attrib");
    CHECK(r.u16() == 5);
    r.key("attrib_name");
    r.expectChar('[');
    for (const char* n : {"id", "P", "v", "Cd", "temperature"}) CHECK(r.str() == n);
    r.expectChar(']');
    r.key("attrib_size");
    r.expectChar('[');
    for (int s : {1, 3, 3, 3, 1}) CHECK(r.byte() == s);
    r.expectChar(']');
    r.key("attrib_data_type");
    r.expectChar('[');
    CHECK(r.byte() == 'l');
    for (int k = 0; k < 10; ++k) CHECK(r.byte() == 'f');
    r.expectChar(']');
    r.key("data_type");
    CHECK(r.str() == "linear");
    r.expectChar('}');
    const size_t headerSize = r.pos;
    r.key("cache_data");
    r.expectChar('{');
    r.key("frames");
    r.expectChar('[');
    for (int f = 0; f < 2; ++f) {
        r.expectChar('{');
        r.key("number");
        CHECK(r.u32() == (uint32_t)f);
        r.key("time");
        CHECK(r.f32() == doctest::Approx(f / 30.0));
        r.key("num_points");
        CHECK(r.u32() == 3);
        r.key("frame_data");
        r.expectChar('[');
        for (int i = 0; i < 3; ++i) {
            r.expectChar('[');
            CHECK((int32_t)r.u32() == 10 + i);
            const Vec3 p(r.f32(), r.f32(), r.f32());
            CHECK(closeV(p, frames[(size_t)f]->P((size_t)i), 1e-6f)); // first-frame (and every) P read back
            for (int k = 0; k < 7; ++k) r.f32();
            r.expectChar(']');
        }
        r.expectChar(']');
        r.expectChar('}');
    }
    r.expectChar(']');
    r.expectChar('}');
    r.expectChar('}');
    CHECK(r.pos == hb.size());
    // Size computed from the layout: header + per frame (keys + 3 u32/f32 + rows of 4 + 11*4 + 2 bytes).
    const size_t frameBytes = 1 + (2 + 6) + 4 + (2 + 4) + 4 + (2 + 10) + 4 + (2 + 10) + 1 + 3 * (2 + 11 * 4) + 1 + 1;
    CHECK(hb.size() == headerSize + (2 + 10) + 1 + (2 + 6) + 1 + 2 * frameBytes + 1 + 1 + 1);

    // ---- hcsv
    opt.format = PointCacheFormat::HCSV;
    const std::vector<uint8_t> hc = encodePointCache(frames, opt);
    const std::vector<std::string> lines = splitLines(std::string(hc.begin(), hc.end()));
    REQUIRE(lines.size() == 1 + 6);
    CHECK(lines[0] == "P.x,P.y,P.z,v.x,v.y,v.z,time,id,Cd.r,Cd.g,Cd.b,temperature");
    for (const std::string& l : lines) CHECK(splitBy(l, ',').size() == 12);
    const std::vector<std::string> last = splitBy(lines[6], ',');
    CHECK(std::stod(last[6]) == doctest::Approx(1.0 / 30)); // time column
    CHECK(std::stod(last[7]) == 12);                         // id
}

TEST_CASE("REQ-EXPORT-006: the export manifest is relative, sorted and deterministic") {
    const std::string dir = freshDir("manifest");
    ProjectSettings s;
    s.name = "Fire";
    s.fps = 24;
    s.frameStart = 1;
    s.frameEnd = 48;
    s.ueContentPath = "/Game/FX/Fire";
    json m1 = json::object();
    m1["name"] = "T_B";
    m1["node"] = "out1";
    std::vector<ExportedFile> files = {
        {at(dir, "b.png"), "texture", m1},
        {at(dir, "sub/a.glb"), "mesh", json{{"name", "SM_A"}, {"node", "out2"}}},
        {at(dir, "a.png"), "texture", json{{"name", "T_A"}, {"node", "out3"}}},
        {at(dir, "x.fga"), "vector_field", json{{"name", "VF_X"}, {"node", "out4"}}},
    };
    const json m = buildExportManifest(dir, s, files);
    CHECK(m["vfxtool"] == "export_manifest");
    CHECK(m["version"] == 1);
    CHECK(m["project"] == "Fire");
    CHECK(m["fps"].get<double>() == 24.0);
    CHECK(m["frame_range"] == json::array({1, 48}));
    CHECK(m["ue_content_path"] == "/Game/FX/Fire");
    REQUIRE(m["files"].size() == 4);
    const std::vector<std::string> expect = {"sub/a.glb", "a.png", "b.png", "x.fga"}; // kind, then path
    for (size_t i = 0; i < 4; ++i) {
        CHECK(m["files"][i]["path"] == expect[i]);
        CHECK(m["files"][i]["meta"].contains("name"));
        CHECK(m["files"][i]["meta"].contains("node"));
    }
    CHECK(m["files"][0]["kind"] == "mesh");
    CHECK(m["files"][3]["kind"] == "vector_field");
    // Same input (in any order) -> identical bytes.
    std::vector<ExportedFile> shuffled = {files[3], files[1], files[0], files[2]};
    CHECK(buildExportManifest(dir, s, shuffled).dump() == m.dump());
    CHECK(m.dump().find(dir) == std::string::npos); // no absolute paths
    // writeExportPackage writes both files and returns the same manifest.
    const json w = writeExportPackage(dir, s, files);
    CHECK(w.dump() == m.dump());
    CHECK(json::parse(readText(at(dir, "export_manifest.json"))).dump() == m.dump());
    CHECK(readText(at(dir, "import_to_unreal.py")) == buildUnrealImportScript(m));
    CHECK(readText(at(dir, "export_manifest.json")) == (writeExportPackage(dir, s, shuffled), readText(at(dir, "export_manifest.json"))));
}

TEST_CASE("REQ-EXPORT-007: the UE import script is valid Python and references every file") {
    const std::string dir = freshDir("script");
    ProjectSettings s;
    s.name = "Smoke \"quoted\" \\ name";
    std::vector<ExportedFile> files = {
        {at(dir, "T_Smoke_SubUV8x8.png"), "flipbook", json{{"name", "T_Smoke_SubUV8x8"}, {"node", "fb"}, {"srgb", true}, {"compression", "default"}}},
        {at(dir, "T_Smoke_MV.png"), "texture", json{{"name", "T_Smoke_MV"}, {"node", "fb"}, {"srgb", false}, {"mipmaps", false}}},
        {at(dir, "SM_Rock.fbx"), "mesh", json{{"name", "SM_Rock"}, {"node", "m"}}},
        {at(dir, "VF_Wind.fga"), "vector_field", json{{"name", "VF_Wind"}, {"node", "v"}}},
        {at(dir, "PC_Sparks.hbjson"), "point_cache", json{{"name", "PC_Sparks"}, {"node", "p"}}},
        {at(dir, "Blob_VAT.json"), "vat", json{{"name", "Blob_VAT"}, {"node", "vat"}}},
        {at(dir, "Blob_VAT.ush"), "data", json{{"name", "Blob_VAT_HLSL"}, {"node", "vat"}}},
    };
    const json m = writeExportPackage(dir, s, files);
    const std::string py = buildUnrealImportScript(m);
    for (const json& f : m["files"]) CHECK_MESSAGE(py.find(f["path"].get<std::string>()) != std::string::npos, f["path"]);
    for (const char* needle : {"import unreal", "AssetImportTask", "VFXTOOL_UE_PATH", "export_manifest.json", "TEXTUREGROUP_EFFECTS",
                               "TMGS_NO_MIPMAPS", "use_full_precision_u_vs", "VectorFieldStaticFactory", "HoudiniPointCacheFactory",
                               "MaterialEditingLibrary", "hasattr", "except Exception", "unreal.log", "-run=pythonscript", "import_result.json",
                               "wants_sprite_material", "recompile_material"})
        CHECK_MESSAGE(py.find(needle) != std::string::npos, needle);
    if (havePython()) {
        const std::string path = at(dir, "import_to_unreal.py");
        CHECK(std::system(("python3 -m py_compile \"" + path + "\"").c_str()) == 0);
        // Outside UE the script exits with a clear message and a non-zero status.
        CHECK(std::system(("python3 \"" + path + "\" > \"" + at(dir, "out.txt") + "\" 2>&1").c_str()) != 0);
        CHECK(readText(at(dir, "out.txt")).find("must run inside the Unreal Editor") != std::string::npos);
        // The embedded fallback manifest equals the real one.
        const std::string check = "python3 -c \"import ast,json,sys; src=open(sys.argv[1]).read(); tree=ast.parse(src); "
                                  "v=[n.value.value for n in tree.body if isinstance(n, ast.Assign) and n.targets[0].id=='MANIFEST_FALLBACK'][0]; "
                                  "sys.exit(0 if json.loads(v)==json.load(open(sys.argv[2])) else 1)\" \"" +
                                  path + "\" \"" + at(dir, "export_manifest.json") + "\"";
        CHECK(std::system(check.c_str()) == 0);
    } else {
        MESSAGE("python3 not found: skipping py_compile");
    }
}

// A minimal stand-in for the editor's `unreal` module: enough API for import_to_unreal.py to run its
// whole flow outside UE. Imports "succeed" for every file; recompile_material fails like UE 5.9 -nullrhi.
static const char* const kFakeUnreal = R"PY(
import os
_assets = {}
def log(m): print("LOG " + m)
def log_warning(m): print("WARN " + m)
def log_error(m): print("ERROR " + m)
class _Obj:
    def __init__(self, name="obj", path=""):
        self._name, self._path, self.props = name, path, {}
    def set_editor_property(self, k, v): self.props[k] = v
    def get_editor_property(self, k): return self.props.get(k)
    def get_name(self): return self._name
    def get_path_name(self): return self._path + "." + self._name
class StaticMesh(_Obj): pass
class Material(_Obj): pass
class AssetImportTask(_Obj):
    def get_objects(self): return self.props.get("_objects", [])
class TextureFactory(_Obj): pass
class VectorFieldStaticFactory(_Obj): pass
class MaterialFactoryNew(_Obj): pass
class MaterialExpressionParticleSubUV(_Obj): pass
class MaterialExpressionParticleColor(_Obj): pass
class MaterialExpressionMultiply(_Obj): pass
class _Tools:
    def import_asset_tasks(self, tasks):
        for t in tasks:
            name = os.path.splitext(os.path.basename(t.props["filename"]))[0]
            path = t.props["destination_path"] + "/" + name
            cls = StaticMesh if name.startswith("SM_") else _Obj
            _assets[path] = cls(name, path)
            t.props["_objects"] = [_assets[path]]
    def create_asset(self, name, dest, cls, factory):
        _assets[dest + "/" + name] = cls(name, dest + "/" + name)
        return _assets[dest + "/" + name]
class AssetToolsHelpers:
    @staticmethod
    def get_asset_tools(): return _Tools()
class EditorAssetLibrary:
    @staticmethod
    def save_loaded_asset(obj, only_if_dirty): return True
    @staticmethod
    def does_asset_exist(path): return path in _assets
def load_asset(path): return _assets.get(path)
class MaterialEditingLibrary:
    @staticmethod
    def delete_all_material_expressions(mat): pass
    @staticmethod
    def create_material_expression(mat, cls, x, y): return cls()
    @staticmethod
    def connect_material_expressions(a, ao, b, bi): return True
    @staticmethod
    def connect_material_property(a, ao, prop): return True
    @staticmethod
    def recompile_material(mat): raise RuntimeError("Failed to compile: this editor has no renderer")
class SystemLibrary:
    @staticmethod
    def get_engine_version(): return "5.9.0-fake"
)PY";

// A Dynamic Parameter's outputs are named Param1..Param4 from UE 5.9 on; up to 5.8 they have no name and are found
// by their channel. The plan says Param1 and the script falls back to the channel, for that node class only.
TEST_CASE("REQ-FX-032: the import script links a Dynamic Parameter on UE 5.8 and on 5.9") {
    if (!havePython()) {
        MESSAGE("python3 not found: skipping the import script run");
        return;
    }
    const std::string dir = freshDir("dynparam_link");
    ProjectSettings s;
    s.name = "Dyn";
    s.ueContentPath = "/Game/VFX/Test";
    writeExportPackage(dir, s, {});
    const auto node = [](const char* id, const char* cls) { return json{{"id", id}, {"class", cls}, {"props", json::object()}}; };
    const auto link = [](const char* from, const char* out, const char* to, const char* in) {
        return json{{"from", from}, {"out", out}, {"to", to}, {"in", in}};
    };
    const json plan = {{"name", "M_Dyn"},
                       {"blend_mode", "BLEND_ADDITIVE"},
                       {"shading_model", "MSM_UNLIT"},
                       {"nodes", json::array({node("n1", "MaterialExpressionDynamicParameter"), node("n2", "MaterialExpressionAdd"),
                                              node("n3", "MaterialExpressionConstant")})},
                       {"links", json::array({link("n1", "Param1", "n2", "A"), link("n3", "Param1", "n2", "B")})},
                       {"outputs", json::array()}};
    std::ofstream(at(dir, "plan.json")) << plan.dump();
    std::ofstream(at(dir, "driver.py")) << R"PY(
import sys, types, json
unreal = types.ModuleType("unreal")
class Meta(type):
    def __getattr__(cls, n):
        if n.startswith("__"): raise AttributeError(n)
        return cls.__name__ + "." + n
def module_getattr(n):
    if n.startswith("__"): raise AttributeError(n)
    return Meta(n, (), {})
unreal.__getattr__ = module_getattr
class Obj:
    def __init__(self, cls=None): self.props = {}; self.cls = cls
    def set_editor_property(self, k, v): self.props[k] = v
    def get_name(self): return "obj"
mat, tried = Obj(), []
NAMES = {"names": {"Param1", "Param2", "Param3", "Param4"}, "channels": {"R", "G", "B", "A"}}[sys.argv[3]]
class Lib:
    @staticmethod
    def delete_all_material_expressions(m): pass
    @staticmethod
    def create_material_expression(m, cls, x, y): return Obj(cls)
    @staticmethod
    def connect_material_expressions(a, ao, b, bi):
        tried.append(a.cls.__name__ + "." + ao)
        return ao in NAMES if a.cls.__name__ == "MaterialExpressionDynamicParameter" else ao == ""
    @staticmethod
    def connect_material_property(a, ao, p): return True
    @staticmethod
    def layout_material_expressions(m): pass
    @staticmethod
    def recompile_material(m): pass
class Tools:
    def create_asset(self, name, dest, cls, factory): return mat
unreal.MaterialEditingLibrary = Lib
unreal.MaterialFactoryNew = lambda: None
unreal.Material = object
unreal.AssetToolsHelpers = types.SimpleNamespace(get_asset_tools=lambda: Tools())
unreal.EditorAssetLibrary = types.SimpleNamespace(does_asset_exist=lambda p: False, save_loaded_asset=lambda o, f: True)
unreal.log = unreal.log_warning = unreal.log_error = lambda m: None
sys.modules["unreal"] = unreal
g = {"__name__": "vfx_import", "__file__": sys.argv[1]}
exec(compile(open(sys.argv[1]).read(), sys.argv[1], "exec"), g)
m, problems = g["create_effect_material"](json.load(open(sys.argv[2])), "/Game/Test", {})
print(json.dumps({"problems": problems, "tried": tried}))
)PY";
    for (const char* engine : {"names", "channels"}) { // UE 5.9, UE 5.8
        CAPTURE(engine);
        const std::string out = at(dir, std::string("out_") + engine + ".json");
        REQUIRE(std::system(("python3 -I \"" + at(dir, "driver.py") + "\" \"" + at(dir, "import_to_unreal.py") + "\" \"" + at(dir, "plan.json") + "\" " +
                             engine + " > \"" + out + "\"")
                                .c_str()) == 0);
        const json r = json::parse(readText(out));
        // The Dynamic Parameter is linked either way; another node's unknown output stays a reported problem.
        CHECK_MESSAGE(r["problems"] == json::array({"link n3.Param1 -> n2.B refused"}), r.dump());
        const json dyn = std::string(engine) == "names" ? json::array({"MaterialExpressionDynamicParameter.Param1", "MaterialExpressionConstant.Param1"})
                                                        : json::array({"MaterialExpressionDynamicParameter.Param1", "MaterialExpressionDynamicParameter.R",
                                                                       "MaterialExpressionConstant.Param1"});
        CHECK_MESSAGE(r["tried"] == dyn, r.dump());
    }
}

TEST_CASE("REQ-EXPORT-007: the import script writes import_result.json and makes one material per colour flipbook") {
    if (!havePython()) {
        MESSAGE("python3 not found: skipping the import script run");
        return;
    }
    const std::string dir = freshDir("script_run");
    const std::string stub = freshDir("script_run_stub");
    {
        std::ofstream f(at(stub, "unreal.py"));
        f << kFakeUnreal;
    }
    ProjectSettings s;
    s.name = "Run";
    s.ueContentPath = "/Game/VFX/Test";
    auto flipbook = [&](const char* name, bool srgb) {
        return ExportedFile{at(dir, std::string(name) + ".png"), "flipbook",
                            json{{"name", name}, {"node", "fb"}, {"srgb", srgb}, {"compression", srgb ? "default" : "bc7"}, {"role", "color"}}};
    };
    std::vector<ExportedFile> files = {
        flipbook("T_Smoke_SubUV8x8", true),
        flipbook("T_Smoke_SubUV4x4", true),             // same stem as the first one: the materials must not collide
        flipbook("T_Smoke_SixWay_01_SubUV8x8", false),  // linear six-way lightmap atlas: no sprite material
        {at(dir, "T_Smoke_MV.png"), "texture", json{{"name", "T_Smoke_MV"}, {"node", "fb"}, {"srgb", false}}},
        {at(dir, "SM_Rock.glb"), "mesh", json{{"name", "SM_Rock"}, {"node", "m"}}},
        {at(dir, "SM_Missing.glb"), "mesh", json{{"name", "SM_Missing"}, {"node", "m2"}}},
        {at(dir, "PC_Sparks.hbjson"), "point_cache", json{{"name", "PC_Sparks"}, {"node", "p"}}},
        {at(dir, "Blob_VAT.json"), "vat", json{{"name", "Blob_VAT"}, {"node", "vat"}}},
        {at(dir, "Blob_VAT.ush"), "data", json{{"name", "Blob_VAT_HLSL"}, {"node", "vat"}}},
    };
    for (const ExportedFile& f : files)
        if (f.path.find("Missing") == std::string::npos) std::ofstream(f.path) << "x";
    writeExportPackage(dir, s, files);
    std::ofstream(at(dir, "import_result.json")) << "{\"status\": \"stale\"}"; // a result of an earlier run is replaced
    const std::string run = "PYTHONPATH=\"" + stub + "\" PYTHONDONTWRITEBYTECODE=1 python3 \"" + at(dir, "import_to_unreal.py") + "\" > \"" +
                            at(dir, "out.txt") + "\" 2>&1";
    std::system(run.c_str());
    const std::string out = readText(at(dir, "out.txt"));
    CAPTURE(out);
    REQUIRE(fs::exists(at(dir, "import_result.json")));
    const json r = json::parse(readText(at(dir, "import_result.json")));
    CHECK(r["vfxtool"] == "import_result");
    CHECK(r["version"] == 1);
    CHECK(r["status"] == "done");
    CHECK(r["ok"] == false); // one file failed: this is how a headless run reports it
    CHECK(r["destination"] == "/Game/VFX/Test");
    CHECK(r["imported"] == 5);
    CHECK(r["skipped"] == 3);
    CHECK(r["failed"] == 1);
    REQUIRE(r["files"].size() == files.size());
    std::map<std::string, json> byPath;
    for (const json& f : r["files"]) byPath[f["path"].get<std::string>()] = f;
    // One material per colour flipbook, named after the whole texture name.
    CHECK(byPath["T_Smoke_SubUV8x8.png"]["status"] == "imported");
    CHECK(byPath["T_Smoke_SubUV8x8.png"]["asset"] == "/Game/VFX/Test/T_Smoke_SubUV8x8");
    CHECK(byPath["T_Smoke_SubUV8x8.png"]["material"] == "/Game/VFX/Test/M_Smoke_SubUV8x8");
    CHECK(byPath["T_Smoke_SubUV4x4.png"]["material"] == "/Game/VFX/Test/M_Smoke_SubUV4x4");
    // The six-way atlas is imported as a texture but gets no sprite material; the log says so.
    CHECK(byPath["T_Smoke_SixWay_01_SubUV8x8.png"]["status"] == "imported");
    CHECK(byPath["T_Smoke_SixWay_01_SubUV8x8.png"]["material"] == "");
    CHECK(byPath["T_Smoke_SixWay_01_SubUV8x8.png"]["message"].get<std::string>().find("not a colour") != std::string::npos);
    CHECK(out.find("no material created for T_Smoke_SixWay_01_SubUV8x8.png") != std::string::npos);
    CHECK(out.find("M_Smoke_SixWay") == std::string::npos);
    CHECK(!byPath["T_Smoke_MV.png"].contains("material"));
    // recompile_material failing (UE 5.9 -nullrhi) does not lose the material.
    CHECK(out.find("M_Smoke_SubUV8x8 saved uncompiled") != std::string::npos);
    // Failures and skips carry a message.
    CHECK(byPath["SM_Rock.glb"]["status"] == "imported");
    CHECK(byPath["SM_Missing.glb"]["status"] == "failed");
    CHECK(byPath["SM_Missing.glb"]["message"].get<std::string>().find("file not found") != std::string::npos);
    CHECK(byPath["PC_Sparks.hbjson"]["status"] == "skipped");
    CHECK(byPath["PC_Sparks.hbjson"]["message"].get<std::string>().find("Houdini Niagara") != std::string::npos);
    CHECK(byPath["Blob_VAT.json"]["status"] == "skipped");
    CHECK(byPath["Blob_VAT.ush"]["status"] == "skipped");
    CHECK(out.find("done: 5 imported, 3 skipped, 1 failed") != std::string::npos);
    // Without the missing file everything succeeds: ok = true.
    std::ofstream(at(dir, "SM_Missing.glb")) << "x";
    std::system(run.c_str());
    const json r2 = json::parse(readText(at(dir, "import_result.json")));
    CHECK(r2["ok"] == true);
    CHECK(r2["failed"] == 0);
    CHECK(r2["imported"] == 6);
    // An unreadable manifest is reported as well (status = error) instead of leaving a stale result.
    std::ofstream(at(dir, "export_manifest.json")) << "{ not json";
    std::system(run.c_str());
    const json r3 = json::parse(readText(at(dir, "import_result.json")));
    CHECK(r3["status"] == "error");
    CHECK(r3["ok"] == false);
    CHECK(!r3["error"].get<std::string>().empty());
}

// Extra stub API for REQ-EXPORT-008: enums, ScalarParameter, and a dump of every material and material
// expression (with the properties the script set) to $VFX_STUB_STATE when the script ends.
static const char* const kFakeUnrealQuality = R"PY(
import atexit, json as _json
_exprs = []
class BlendMode:
    BLEND_TRANSLUCENT = "BLEND_TRANSLUCENT"
    BLEND_ALPHA_COMPOSITE = "BLEND_ALPHA_COMPOSITE"
    BLEND_ADDITIVE = "BLEND_ADDITIVE"
    BLEND_MASKED = "BLEND_MASKED"
class MaterialExpressionScalarParameter(_Obj): pass
def _create(mat, cls, x, y):
    e = cls(cls.__name__)
    e.props["_material"] = mat.get_name()
    _exprs.append(e)
    return e
MaterialEditingLibrary.create_material_expression = staticmethod(_create)
def _dump():
    mats = {p: a.props for p, a in _assets.items() if isinstance(a, Material)}
    with open(os.environ["VFX_STUB_STATE"], "w") as f:
        _json.dump({"materials": mats, "expressions": [dict(e.props, _class=e.get_name()) for e in _exprs]}, f, default=str)
atexit.register(_dump)
)PY";

TEST_CASE("REQ-EXPORT-008: the import script records and applies the out.flipbook quality keys") {
    if (!havePython()) {
        MESSAGE("python3 not found: skipping the import script run");
        return;
    }
    const std::string dir = freshDir("script_quality");
    const std::string stub = freshDir("script_quality_stub");
    {
        std::ofstream f(at(stub, "unreal.py"));
        f << kFakeUnreal << kFakeUnrealQuality;
    }
    ProjectSettings s;
    s.name = "Quality";
    s.ueContentPath = "/Game/VFX/Q";
    auto flipbook = [&](const char* name, json subUv, json extra = json::object()) {
        json meta{{"name", name}, {"node", std::string("out_") + name}, {"srgb", true}, {"compression", "default"}, {"role", "color"}, {"sub_uv", subUv}};
        meta.update(extra);
        return ExportedFile{at(dir, std::string(name) + ".png"), "flipbook", meta};
    };
    const json plainUv{{"columns", 8}, {"rows", 8}, {"frames", 64}, {"fps", 30.0}, {"loop", false}};
    json premulUv = plainUv;
    premulUv["premultiplied"] = true;
    premulUv["supersample"] = 2;
    json fitUv = plainUv;
    fitUv["content_offset"] = json::array({0.1, 0.2});
    fitUv["content_scale"] = json::array({0.6, 0.6});
    fitUv["edge_padding"] = true;
    fitUv["timing"] = "adaptive";
    fitUv["frame_times"] = json::array({0, 1, 2, 4, 8, 16, 32, 63});
    // An effect whose sprite layer samples the emissive-scaled flipbook.
    const json effectMeta{{"name", "FX_Burst"}, {"effect", "Burst"}, {"node", "fx_out"},
                          {"layers", json::array({json{{"name", "glow"}, {"type", "sprite"}, {"kind", "sprites"},
                                                       {"material", {{"name", "M_FX_Burst_glow"}, {"blend", "alpha"}, {"emissive", 2.0}}},
                                                       {"textures", {{"color", {{"asset", "T_Hot_SubUV8x8"}, {"out_node", "out_T_Hot_SubUV8x8"}, {"role", "color"}, {"exported", true}}}}}}})}};
    std::vector<ExportedFile> files = {
        flipbook("T_Plain_SubUV8x8", plainUv),
        flipbook("T_Premul_SubUV8x8", premulUv),
        flipbook("T_Hot_SubUV8x8", plainUv, json{{"emissive_scale", 4.0}}),
        flipbook("T_Fit_SubUV8x8", fitUv),
        {at(dir, "FX_Burst.json"), "effect", effectMeta},
    };
    for (const ExportedFile& f : files) std::ofstream(f.path) << "x";
    writeExportPackage(dir, s, files);
    const std::string state = at(dir, "stub_state.json");
    const std::string run = "VFX_STUB_STATE=\"" + state + "\" PYTHONPATH=\"" + stub + "\" PYTHONDONTWRITEBYTECODE=1 python3 \"" + at(dir, "import_to_unreal.py") +
                            "\" > \"" + at(dir, "out.txt") + "\" 2>&1";
    std::system(run.c_str());
    const std::string out = readText(at(dir, "out.txt"));
    CAPTURE(out);
    REQUIRE(fs::exists(at(dir, "import_result.json")));
    REQUIRE(fs::exists(state));
    const json r = json::parse(readText(at(dir, "import_result.json")));
    const json st = json::parse(readText(state));
    CHECK(r["ok"] == true);
    std::map<std::string, json> byPath;
    for (const json& f : r["files"]) byPath[f["path"].get<std::string>()] = f;
    auto material = [&](const std::string& name) { return st["materials"].value("/Game/VFX/Q/" + name, json::object()); };
    auto params = [&](const std::string& mat, const std::string& param) {
        json found = json::array();
        for (const json& e : st["expressions"])
            if (e.value("_material", "") == mat && e.value("parameter_name", "") == param) found.push_back(e);
        return found;
    };

    // No quality options: unchanged behaviour, no new keys.
    const json plain = byPath["T_Plain_SubUV8x8.png"];
    CHECK(!plain.contains("flipbook_quality"));
    CHECK(!plain.contains("notes"));
    CHECK(material("M_Plain_SubUV8x8")["blend_mode"] == "BLEND_TRANSLUCENT");
    CHECK(params("M_Plain_SubUV8x8", "EmissiveScale").empty());

    // Premultiplied: alpha-composite blending, recorded with the supersample value.
    const json pre = byPath["T_Premul_SubUV8x8.png"];
    CHECK(pre["flipbook_quality"]["premultiplied"] == true);
    CHECK(pre["flipbook_quality"]["supersample"] == 2);
    CHECK(pre["material_settings"]["blend_mode"] == "BLEND_ALPHA_COMPOSITE");
    CHECK(material("M_Premul_SubUV8x8")["blend_mode"] == "BLEND_ALPHA_COMPOSITE");

    // emissive_scale: an EmissiveScale parameter with that default.
    const json hot = byPath["T_Hot_SubUV8x8.png"];
    CHECK(hot["flipbook_quality"]["emissive_scale"] == 4.0);
    CHECK(hot["material_settings"]["emissive_scale"] == 4.0);
    const json es = params("M_Hot_SubUV8x8", "EmissiveScale");
    REQUIRE(es.size() == 1);
    CHECK(es[0]["default_value"] == 4.0);
    CHECK(material("M_Hot_SubUV8x8")["blend_mode"] == "BLEND_TRANSLUCENT");

    // Crop and adaptive timing cannot be applied by the import: recorded and explained.
    const json fit = byPath["T_Fit_SubUV8x8.png"];
    CHECK(fit["flipbook_quality"]["content_scale"] == fitUv["content_scale"]);
    CHECK(fit["flipbook_quality"]["content_offset"] == fitUv["content_offset"]);
    CHECK(fit["flipbook_quality"]["frame_times"] == fitUv["frame_times"]);
    CHECK(fit["flipbook_quality"]["timing"] == "adaptive");
    CHECK(fit["flipbook_quality"]["edge_padding"] == true);
    std::string notes;
    for (const json& n : fit["notes"]) notes += n.get<std::string>() + "\n";
    CHECK(notes.find("content_scale") != std::string::npos);
    CHECK(notes.find("frame_times") != std::string::npos);
    CHECK(notes.find("edge padded") != std::string::npos);
    CHECK(out.find("T_Fit_SubUV8x8.png: adaptive timing") != std::string::npos);

    // The effect layer material samples the emissive-scaled flipbook: its Emissive default (1: the layer's
    // emissive 2 travels in the Niagara particle colour) is scaled by the flipbook's emissive_scale.
    const json emissive = params("M_FX_Burst_glow", "Emissive");
    REQUIRE(emissive.size() == 1);
    CHECK(emissive[0]["default_value"].get<double>() == doctest::Approx(4.0));
    const json fx = byPath["FX_Burst.json"];
    REQUIRE(fx["materials"].size() == 1);
    std::string fxNotes;
    for (const json& n : fx["materials"][0]["notes"]) fxNotes += n.get<std::string>() + "\n";
    CHECK(fxNotes.find("emissive_scale 4") != std::string::npos);
}

TEST_CASE("REQ-EXPORT-007: effect MotionVectorStrength defaults to the strength the MV atlas was encoded with") {
    const std::string dir = freshDir("effect_mv_strength");
    ProjectSettings s;
    // out.flipbook with mv_auto_strength wrote T_Boom_MV with 0.099; the sprite layer kept mv_strength 0.05.
    const json subUv{{"columns", 4}, {"rows", 4}, {"frames", 16}, {"fps", 30.0}, {"loop", false}};
    const json atlasMeta{{"name", "T_Boom_SubUV4x4"}, {"node", "boom_out"}, {"role", "color"}, {"sub_uv", subUv},
                         {"motion_vector_texture", "T_Boom_MV.png"}, {"motion_vector_strength", 0.099}};
    const json mvMeta{{"name", "T_Boom_MV"}, {"node", "boom_out"}, {"role", "motion_vector"}, {"sub_uv", subUv}, {"motion_vector_strength", 0.099}};
    auto layer = [&](const char* name, const char* mvAsset) {
        return json{{"name", name}, {"type", "sprite"}, {"kind", "sprites"},
                    {"material", {{"name", std::string("M_FX_Boom_") + name}, {"blend", "additive"}, {"motion_vectors", true}, {"mv_strength", 0.05},
                                  {"subuv", {{"columns", 4}, {"rows", 4}, {"frame_blend", true}}}}},
                    {"textures", {{"color", {{"asset", "T_Boom_SubUV4x4"}, {"out_node", "boom_out"}, {"role", "color"}, {"exported", true}}},
                                  {"motion_vectors", {{"asset", mvAsset}, {"out_node", "boom_out"}, {"role", "motion_vector"}, {"exported", true}}}}}};
    };
    const json effectMeta{{"name", "FX_Boom"}, {"effect", "Boom"}, {"node", "fx_out"},
                          {"layers", json::array({layer("fireball", "T_Boom_MV"), layer("other", "T_Elsewhere_MV")})}};
    const std::vector<ExportedFile> files = {
        {at(dir, "T_Boom_SubUV4x4.png"), "flipbook", atlasMeta},
        {at(dir, "T_Boom_MV.png"), "texture", mvMeta},
        {at(dir, "FX_Boom.json"), "effect", effectMeta},
    };
    const json m = buildExportManifest(dir, s, files);
    const json* fx = nullptr;
    for (const json& e : m["files"])
        if (e["kind"] == "effect") fx = &e;
    REQUIRE(fx != nullptr);
    auto strength = [&](const json& plan) {
        for (const json& n : plan["nodes"])
            if (n["props"].value("parameter_name", std::string()) == "MotionVectorStrength") return n["props"]["default_value"].get<double>();
        return -1.0;
    };
    const json& plans = (*fx)["meta"]["materials"];
    REQUIRE(plans.size() == 2);
    CHECK(strength(plans[0]) == doctest::Approx(0.099));
    std::string notes;
    for (const json& n : plans[0]["notes"]) notes += n.get<std::string>() + "\n";
    CHECK(notes.find("motion_vector_strength 0.099") != std::string::npos);
    // An MV texture the manifest does not hold: the layer's own mv_strength stays, no note.
    CHECK(strength(plans[1]) == doctest::Approx(0.05));
    for (const json& n : plans[1]["notes"]) CHECK(n.get<std::string>().find("motion_vector_strength") == std::string::npos);
}

// ================================================================= nodes

TEST_CASE("REQ-EXPORT-010: out.texture writes textures with importer metadata") {
    const std::string dir = freshDir("texture");
    TestGraph t;
    Node& img = t.add("img.wrangle", {{"width", 8}, {"height", 4}, {"code", "@C = set(@uv.x, @uv.y, 0.25, 1);"}});
    Node& out = t.add("out.texture", {{"name", "grad"}}, "out_tex");
    t.link(img, out);
    // cook passes the input through.
    CHECK(t.image(out)->at(7, 3).x == doctest::Approx(t.image(img)->at(7, 3).x));
    auto src = t.image(img);

    ExportSink s = runExport(t, out, dir);
    REQUIRE(s.files.size() == 1);
    CHECK(s.files[0].kind == "texture");
    CHECK(s.files[0].path == at(dir, "T_grad.png"));
    const json& meta = s.files[0].meta;
    CHECK(meta["name"] == "T_grad");
    CHECK(meta["node"] == "out_tex");
    CHECK(meta["srgb"] == true);
    CHECK(meta["compression"] == "default");
    CHECK(meta["width"] == 8);
    CHECK(meta["channels"] == 4);
    CHECK(meta["address"] == "wrap");
    CHECK(meta["mipmaps"] == true);
    auto back = loadImage(s.files[0].path, true);
    REQUIRE(back->width == 8);
    for (int y = 0; y < 4; ++y)
        for (int x = 0; x < 8; ++x)
            for (int c = 0; c < 4; ++c) CHECK(std::abs(back->at(x, y)[c] - src->at(x, y)[c]) < 0.01f);

    // grey -> one-channel PNG.
    t.set(out, "channels", "grey");
    s = runExport(t, out, dir);
    const std::vector<uint8_t> png = readBytes(s.files[0].path);
    CHECK(png[24] == 8); // bit depth
    CHECK(png[25] == 0); // colour type 0 = greyscale
    CHECK(s.files[0].meta["channels"] == 1);

    // exr16: linear half floats; srgb is always false.
    t.set(out, "channels", "rgba");
    t.set(out, "format", "exr16");
    s = runExport(t, out, dir);
    CHECK(s.files[0].path == at(dir, "T_grad.exr"));
    CHECK(s.files[0].meta["srgb"] == false);
    back = loadImage(s.files[0].path);
    for (int x = 0; x < 8; ++x) CHECK(back->at(x, 2).x == doctest::Approx(src->at(x, 2).x).epsilon(1e-3));

    // png16 linear.
    t.set(out, "format", "png16");
    t.set(out, "srgb", false);
    s = runExport(t, out, dir);
    back = loadImage(s.files[0].path);
    for (int x = 0; x < 8; ++x) CHECK(std::abs(back->at(x, 1).y - src->at(x, 1).y) < 1e-4f);

    // role=normal forces normalmap compression and linear data.
    t.set(out, "format", "png8");
    t.set(out, "srgb", true);
    t.set(out, "role", "normal");
    t.set(out, "compression", "bc7");
    s = runExport(t, out, dir);
    CHECK(s.files[0].meta["compression"] == "normalmap");
    CHECK(s.files[0].meta["srgb"] == false);
    CHECK(s.files[0].meta["role"] == "normal");

    // Data textures never contain alpha 0.
    Node& clear = t.add("img.constant", {{"width", 4}, {"height", 4}, {"color", json::array({0.5, 0.25, 0.75, 0})}});
    Node& mask = t.add("out.texture", {{"name", "mask"}, {"role", "mask"}});
    t.link(clear, mask);
    s = runExport(t, mask, dir);
    back = loadImage(s.files[0].path);
    CHECK(back->at(0, 0).w > 0.0f);
    CHECK(back->at(0, 0).x == doctest::Approx(0.5).epsilon(0.01));

    // sub_uv metadata.
    t.set(out, "sub_uv", json::array({4, 2}));
    s = runExport(t, out, dir);
    CHECK(s.files[0].meta["sub_uv"]["columns"] == 4);
    CHECK(s.files[0].meta["sub_uv"]["rows"] == 2);

    // sequence: one file per project frame.
    t.graph.settings.frameStart = 0;
    t.graph.settings.frameEnd = 3;
    t.graph.touch();
    Node& anim = t.add("img.wrangle", {{"width", 2}, {"height", 2}, {"code", "@C = set($F * 0.2, 0, 0, 1);"}});
    Node& seq = t.add("out.texture", {{"name", "seq"}, {"sequence", true}, {"srgb", false}});
    t.link(anim, seq);
    const std::string seqDir = freshDir("texture_seq");
    s = runExport(t, seq, seqDir);
    REQUIRE(s.files.size() == 4);
    for (int f = 0; f < 4; ++f) {
        char name[32];
        std::snprintf(name, sizeof(name), "T_seq.%04d.png", f);
        CHECK(s.files[(size_t)f].path == at(seqDir, name));
        CHECK(loadImage(at(seqDir, name))->at(1, 1).x == doctest::Approx(f * 0.2).epsilon(0.01));
    }
    int count = 0;
    for (const auto& e : fs::directory_iterator(seqDir)) count += e.path().extension() == ".png";
    CHECK(count == 4);
}

TEST_CASE("REQ-EXPORT-011: out.flipbook builds a row-major SubUV atlas and motion vectors") {
    const std::string dir = freshDir("flipbook");
    TestGraph t;
    t.graph.settings.frameStart = 0;
    t.graph.settings.frameEnd = 15;
    Node& anim = t.add("img.wrangle", {{"width", 4}, {"height", 3}, {"code", "@C = set($F * 0.05, @uv.x, 0, 1);"}});
    Node& fb = t.add("out.flipbook", {{"name", "fire"}, {"columns", 3}, {"rows", 2}, {"frame_step", 2}, {"srgb", false}}, "out_fire");
    t.link(anim, fb);
    ExportSink s = runExport(t, fb, dir);
    REQUIRE(s.files.size() == 1);
    CHECK(s.files[0].kind == "flipbook");
    CHECK(s.files[0].path == at(dir, "T_fire_SubUV3x2.png"));
    const json& meta = s.files[0].meta;
    CHECK(meta["name"] == "T_fire_SubUV3x2");
    CHECK(meta["node"] == "out_fire");
    CHECK(meta["width"] == 12);
    CHECK(meta["height"] == 6);
    CHECK(meta["sub_uv"]["columns"] == 3);
    CHECK(meta["sub_uv"]["rows"] == 2);
    CHECK(meta["sub_uv"]["frames"] == 6);
    CHECK(meta["sub_uv"]["fps"].get<double>() == doctest::Approx(15)); // 30 fps / frame_step 2
    CHECK(meta["sub_uv"]["loop"] == false);
    CHECK(!meta.contains("motion_vector_texture"));
    auto atlas = loadImage(s.files[0].path);
    REQUIRE(atlas->width == 12);
    REQUIRE(atlas->height == 6);
    for (int i = 0; i < 6; ++i) {
        const int cx = (i % 3) * 4, cy = (i / 3) * 3; // row-major from the top-left
        CAPTURE(i);
        CHECK(atlas->at(cx + 1, cy + 1).x == doctest::Approx(i * 2 * 0.05).epsilon(0.005));
        CHECK(atlas->at(cx + 3, cy + 2).y == doctest::Approx(3.5 / 4).epsilon(0.005));
    }

    // Cell size override and loop blending (last cell blends towards the frame before start).
    t.set(fb, "cell_width", 8);
    t.set(fb, "cell_height", 6);
    t.set(fb, "loop_blend", 1);
    t.set(fb, "start_frame", 4);
    s = runExport(t, fb, dir);
    atlas = loadImage(s.files[0].path);
    CHECK(atlas->width == 24);
    CHECK(atlas->height == 12);
    CHECK(s.files[0].meta["sub_uv"]["loop"] == true);
    // cell 5 = lerp(frame 14, frame 2, 0.5) = 0.4
    CHECK(atlas->at(2 * 8 + 3, 6 + 3).x == doctest::Approx(0.4).epsilon(0.01));

    // Motion vectors: a static input gives 0.5 everywhere.
    Node& still = t.add("img.wrangle", {{"width", 16}, {"height", 16}, {"code", "@C = set(@uv.x, @uv.y * @uv.x, 0.5, 1);"}});
    Node& fb2 = t.add("out.flipbook", {{"name", "still"}, {"columns", 2}, {"rows", 2}, {"motion_vectors", true}, {"mv_max_displacement", 0.1}});
    t.link(still, fb2);
    s = runExport(t, fb2, dir);
    REQUIRE(s.files.size() == 2);
    const ExportedFile* book = nullptr;
    const ExportedFile* mvFile = nullptr;
    for (const ExportedFile& f : s.files) (f.kind == "flipbook" ? book : mvFile) = &f;
    REQUIRE(book != nullptr);
    REQUIRE(mvFile != nullptr);
    CHECK(book->meta["motion_vector_texture"] == "T_still_MV.png");
    CHECK(book->meta["motion_vector_strength"].get<double>() == doctest::Approx(0.1));
    CHECK(mvFile->kind == "texture");
    CHECK(mvFile->meta["role"] == "motion_vector");
    CHECK(mvFile->meta["srgb"] == false);
    CHECK(fs::exists(at(dir, "T_still_MV.png")));
    auto mv = loadImage(at(dir, "T_still_MV.png"));
    CHECK(mv->width == 32);
    float worst = 0;
    for (size_t i = 0; i < mv->pixelCount(); ++i) worst = std::max({worst, std::abs(mv->data[i * 4] - 0.5f), std::abs(mv->data[i * 4 + 1] - 0.5f)});
    CHECK(worst < 0.003f);

    // A blob moving right by 1.5 px per frame: mean R > 0.5 where the blob is, G ~ 0.5.
    Node& moving = t.add("img.wrangle", {{"width", 32}, {"height", 32},
                                          {"code", "float dx = @x - (10 + 1.5 * $F); float dy = @y - 16; float v = exp(-(dx*dx + dy*dy) / 18); @C = set(v, v, v, 1);"}});
    Node& fb3 = t.add("out.flipbook", {{"name", "move"}, {"columns", 2}, {"rows", 1}, {"motion_vectors", true}, {"mv_max_displacement", 0.1}});
    t.link(moving, fb3);
    s = runExport(t, fb3, dir);
    mv = loadImage(at(dir, "T_move_MV.png"));
    double sumR = 0, sumG = 0;
    int n = 0;
    for (int y = 10; y < 22; ++y)
        for (int x = 6; x < 16; ++x) { sumR += mv->at(x, y).x - 0.5; sumG += mv->at(x, y).y - 0.5; ++n; }
    // Expected displacement 1.5 px of a 32 px cell = 0.047 UV -> R = 0.5 + 0.047 / 0.2 = 0.73.
    CHECK(sumR / n > 0.08);
    CHECK(std::abs(sumG / n) < 0.05);
}

TEST_CASE("REQ-EXPORT-011: out.flipbook and img.flipbook build identical cells for every loop_blend") {
    const std::string dir = freshDir("flipbook_same");
    TestGraph t;
    t.graph.settings.frameStart = 0;
    t.graph.settings.frameEnd = 31;
    Node& anim = t.add("img.wrangle", {{"width", 8}, {"height", 8}, {"code", "@C = set($F / 100, @uv.x * $F / 50, @uv.y, 1);"}});
    Node& img = t.add("img.flipbook", {{"columns", 4}, {"rows", 2}, {"start_frame", 10}});
    Node& out = t.add("out.flipbook", {{"name", "same"}, {"columns", 4}, {"rows", 2}, {"start_frame", 10}, {"format", "exr32"}, {"srgb", false}});
    t.link(anim, img);
    t.link(anim, out);
    for (int blend : {0, 1, 2, 3, 7, 8, 100}) {
        CAPTURE(blend);
        t.set(img, "loop_blend", blend);
        t.set(out, "loop_blend", blend);
        ImagePtr a = t.image(img);
        ExportSink s = runExport(t, out, dir);
        REQUIRE(s.files.size() == 1);
        auto b = loadImage(s.files[0].path);
        REQUIRE(a->width == 32);
        REQUIRE(b->width == 32);
        REQUIRE(b->height == 16);
        float worst = 0;
        for (size_t i = 0; i < a->data.size(); ++i) worst = std::max(worst, std::abs(a->data[i] - b->data[i]));
        CHECK(worst == 0.0f);
        // The shared rule: tail cell j of N blended cells holds (j+1)/(N+1) of the frame one loop earlier.
        const int n = std::min(blend, 7);
        for (int i = 0; i < 8; ++i) {
            CAPTURE(i);
            const int j = i - (8 - n);
            const float frame = j < 0 ? 10.0f + i : (10.0f + i) + ((10.0f + i - 8) - (10.0f + i)) * (j + 1) / (float)(n + 1);
            CHECK(a->at((i % 4) * 8 + 4, (i / 4) * 8 + 4).x == doctest::Approx(frame / 100).epsilon(1e-4));
        }
        if (n > 0) CHECK(a->at(3 * 8 + 4, 8 + 4).x > 0.09f + 1e-4f); // the last cell is not a plain copy of frame 9
        CHECK(s.files[0].meta["sub_uv"]["loop"] == (blend > 0));
    }
}

TEST_CASE("REQ-EXPORT-011: out.flipbook loop marks a naturally looping source and wraps the last motion vector") {
    const std::string dir = freshDir("flipbook_loop");
    TestGraph t;
    t.graph.settings.frameStart = 0;
    t.graph.settings.frameEnd = 3;
    // A blob that moves right by 2 px per frame and wraps around every 4 frames (period 32 px): the source loops.
    Node& moving = t.add("img.wrangle", {{"width", 32}, {"height", 32},
                                          {"code", "float dx = abs(@x - 8 * ($F - 4 * floor($F / 4)) - 4); dx = min(dx, 32 - dx); float dy = @y - 16; "
                                                   "float v = exp(-(dx*dx + dy*dy) / 18); @C = set(v, v, v, 1);"}});
    Node& fb = t.add("out.flipbook", {{"name", "wrap"}, {"columns", 4}, {"rows", 1}, {"motion_vectors", true}, {"mv_max_displacement", 0.5}});
    t.link(moving, fb);
    auto lastCellMotion = [&](const ExportSink& s) {
        auto mv = loadImage(at(dir, "T_wrap_MV.png"));
        float worst = 0;
        for (int y = 0; y < 32; ++y)
            for (int x = 96; x < 128; ++x) worst = std::max({worst, std::abs(mv->at(x, y).x - 0.5f), std::abs(mv->at(x, y).y - 0.5f)});
        return worst;
    };
    ExportSink s = runExport(t, fb, dir);
    const ExportedFile* book = nullptr;
    for (const ExportedFile& f : s.files)
        if (f.kind == "flipbook") book = &f;
    REQUIRE(book != nullptr);
    CHECK(book->meta["sub_uv"]["loop"] == false); // default: not a loop
    CHECK(lastCellMotion(s) < 0.003f);            // the last cell has no successor: zero motion
    t.set(fb, "loop", true);
    s = runExport(t, fb, dir);
    book = nullptr;
    for (const ExportedFile& f : s.files) {
        CHECK(f.meta["sub_uv"]["loop"] == true); // atlas and motion-vector entry
        if (f.kind == "flipbook") book = &f;
    }
    REQUIRE(book != nullptr);
    CHECK(lastCellMotion(s) > 0.02f); // last cell -> first cell
    // loop does not change the atlas itself.
    auto withLoop = loadImage(book->path);
    t.set(fb, "loop", false);
    s = runExport(t, fb, dir);
    auto without = loadImage(at(dir, "T_wrap_SubUV4x1.png"));
    CHECK(withLoop->data == without->data);
    // loop_blend alone still marks the flipbook as looping.
    t.set(fb, "loop_blend", 1);
    s = runExport(t, fb, dir);
    for (const ExportedFile& f : s.files) CHECK(f.meta["sub_uv"]["loop"] == true);
}

TEST_CASE("REQ-EXPORT-012: out.mesh writes GLB / FBX / OBJ static meshes") {
    const std::string dir = freshDir("mesh");
    TestGraph t;
    Node& grid = t.add("geo.grid", {{"rows", 2}, {"columns", 2}});
    Node& out = t.add("out.mesh", {{"name", "plane"}}, "out_plane");
    t.link(grid, out);
    CHECK(t.geo(out)->pointCount() == 9); // pass-through
    for (const char* fmt : {"glb", "fbx", "obj"}) {
        CAPTURE(fmt);
        t.set(out, "format", fmt);
        ExportSink s = runExport(t, out, dir);
        REQUIRE(s.files.size() == 1);
        CHECK(s.files[0].kind == "mesh");
        CHECK(s.files[0].path == at(dir, std::string("SM_plane.") + fmt));
        CHECK(fs::exists(s.files[0].path));
        const json& m = s.files[0].meta;
        CHECK(m["name"] == "SM_plane");
        CHECK(m["node"] == "out_plane");
        CHECK(m["format"] == fmt);
        CHECK(m["vertices"] == 9);
        CHECK(m["triangles"] == 8);
        CHECK(m["has_vertex_colors"] == false);
        CHECK(m["uv_sets"] == 1);
        CHECK(m["bounds_min"] == json::array({-100.0f, -100.0f, 0.0f}));
        CHECK(m["bounds_max"] == json::array({100.0f, 100.0f, 0.0f}));
    }
    // File contents agree with the counts.
    CHECK(glbIndices(parseGlb(readBytes(at(dir, "SM_plane.glb")))).size() == 24);
    CHECK(fbxArray(readText(at(dir, "SM_plane.fbx")), "PolygonVertexIndex").size() == 16);
    int faces = 0;
    for (const std::string& l : splitLines(readText(at(dir, "SM_plane.obj")))) faces += l.rfind("f ", 0) == 0;
    CHECK(faces == 4);

    // Vertex colours.
    Node& colored = t.add("geo.wrangle", {{"code", "@Cd = set(@uv.x, 0, 1);"}});
    t.link(grid, colored);
    t.link(colored, out);
    t.set(out, "format", "glb");
    ExportSink s = runExport(t, out, dir);
    CHECK(s.files[0].meta["has_vertex_colors"] == true);
    CHECK(glbAttributes(parseGlb(readBytes(s.files[0].path))).contains("COLOR_0"));
    t.set(out, "vertex_colors", false);
    s = runExport(t, out, dir);
    CHECK(s.files[0].meta["has_vertex_colors"] == false);

    // Empty geometry fails.
    Node& empty = t.add("geo.merge");
    t.link(empty, out);
    CHECK(exportError(t, out, dir).find("empty") != std::string::npos);
}

TEST_CASE("REQ-EXPORT-013: out.vat bakes soft-body vertex animation textures") {
    const std::string dir = freshDir("vat_soft");
    TestGraph t;
    Node& grid = t.add("geo.grid", {{"rows", 2}, {"columns", 2}});
    Node& anim = t.add("geo.wrangle", {{"code", "@P.y += @P.x * $F * 0.1; @P.z += $F * 0.05;"}});
    t.link(grid, anim);
    Node& vat = t.add("out.vat", {{"name", "wave"}, {"start_frame", 0}, {"end_frame", 3}, {"max_width", 4}}, "out_vat");
    t.link(anim, vat);
    ExportSink s = runExport(t, vat, dir);
    std::map<std::string, const ExportedFile*> byName;
    for (const ExportedFile& f : s.files) byName[fs::path(f.path).filename().string()] = &f;
    for (const char* f : {"T_wave_VAT_Pos.exr", "T_wave_VAT_Nrm.png", "SM_wave_VAT.glb", "wave_VAT.json", "wave_VAT.ush"}) {
        CHECK_MESSAGE(byName.count(f) == 1, f);
        CHECK_MESSAGE(fs::exists(at(dir, f)), f);
    }
    REQUIRE(byName.count("wave_VAT.json"));
    CHECK(byName["wave_VAT.json"]->kind == "vat");
    CHECK(byName["T_wave_VAT_Pos.exr"]->meta["compression"] == "hdr");
    CHECK(byName["T_wave_VAT_Pos.exr"]->meta["srgb"] == false);
    CHECK(byName["T_wave_VAT_Pos.exr"]->meta["mipmaps"] == false);
    CHECK(byName["T_wave_VAT_Pos.exr"]->meta["address"] == "clamp");
    CHECK(byName["T_wave_VAT_Pos.exr"]->meta["filter"] == "nearest");
    CHECK(byName["T_wave_VAT_Nrm.png"]->meta["compression"] == "vector_displacement");
    CHECK(byName["SM_wave_VAT.glb"]->meta["vat"] == true);
    const json& vm = byName["wave_VAT.json"]->meta;
    CHECK(vm["name"] == "wave_VAT");
    CHECK(vm["node"] == "out_vat");
    CHECK(vm["files"]["mesh"] == "SM_wave_VAT.glb");

    // Meta JSON on disk.
    const json meta = json::parse(readText(at(dir, "wave_VAT.json")));
    for (const char* k : {"mode", "frames", "fps", "width", "height", "rows_per_frame", "points", "position_texture", "normal_texture", "mesh",
                          "position_min", "position_max", "normalized", "loop"})
        CHECK_MESSAGE(meta.contains(k), k);
    CHECK(meta["mode"] == "soft");
    CHECK(meta["frames"] == 4);
    CHECK(meta["points"] == 9);
    // W = min(9, 4) = 4, R = ceil(9 / 4) = 3, H = 4 * 3 = 12.
    CHECK(meta["width"] == 4);
    CHECK(meta["rows_per_frame"] == 3);
    CHECK(meta["height"] == 12);
    CHECK(meta["normalized"] == false);

    // Texel (point i, frame f) decodes to toUnrealPosition(P_f - P_rest).
    auto pos = loadImage(at(dir, "T_wave_VAT_Pos.exr"));
    REQUIRE(pos->width == 4);
    REQUIRE(pos->height == 12);
    auto rest = t.geo(anim, 0);
    for (int f = 0; f < 4; ++f) {
        auto g = t.geo(anim, f);
        for (size_t i = 0; i < 9; ++i) {
            const Vec3 expect = toUnrealPosition(g->P(i) - rest->P(i));
            const Vec4 tex = pos->at((int)(i % 4), f * 3 + (int)(i / 4));
            CAPTURE(f);
            CAPTURE(i);
            CHECK(closeV(tex.xyz(), expect, 1e-3f * 40 + 1e-3f)); // half precision
            CHECK(tex.w == 1.0f);
        }
    }
    // Normal texture: alpha = 1, frame 0 of a flat grid = UE +Z -> (0.5, 0.5, 1).
    auto nrm = loadImage(at(dir, "T_wave_VAT_Nrm.png"));
    for (size_t i = 0; i < nrm->pixelCount(); ++i) CHECK(nrm->data[i * 4 + 3] == 1.0f);
    CHECK(nrm->at(0, 0).x == doctest::Approx(0.5).epsilon(0.01));
    CHECK(nrm->at(0, 0).z == doctest::Approx(1).epsilon(0.01));
    // Rest mesh: uv2 (TEXCOORD_1) = texel centre of the frame-0 row.
    const Glb glb = parseGlb(readBytes(at(dir, "SM_wave_VAT.glb")));
    const json& ga = glbAttributes(glb);
    REQUIRE(ga.contains("TEXCOORD_1"));
    const std::vector<float> gp = glbFloats(glb, ga["POSITION"].get<int>(), 3), uv2 = glbFloats(glb, ga["TEXCOORD_1"].get<int>(), 2);
    int matched = 0;
    for (size_t v = 0; v < gp.size() / 3; ++v)
        for (size_t i = 0; i < 9; ++i)
            if (closeV(Vec3(gp[v * 3], gp[v * 3 + 1], gp[v * 3 + 2]), rest->P(i), 1e-6f)) {
                CHECK(uv2[v * 2] == doctest::Approx(((float)(i % 4) + 0.5f) / 4));
                CHECK(uv2[v * 2 + 1] == doctest::Approx(((float)(i / 4) + 0.5f) / 12));
                ++matched;
            }
    CHECK(matched == 9);
    CHECK(readText(at(dir, "wave_VAT.ush")).find("World Position Offset") != std::string::npos);

    // png16: normalised by position_min/max, within one 16-bit step.
    t.set(vat, "position_format", "png16");
    t.set(vat, "normals", false);
    const std::string dir16 = freshDir("vat_png16");
    s = runExport(t, vat, dir16);
    const json m16 = json::parse(readText(at(dir16, "wave_VAT.json")));
    CHECK(m16["normalized"] == true);
    CHECK(m16["normal_texture"].is_null());
    CHECK(!fs::exists(at(dir16, "T_wave_VAT_Nrm.png")));
    const float pmin = m16["position_min"].get<float>(), pmax = m16["position_max"].get<float>();
    CHECK(pmax > pmin);
    pos = loadImage(at(dir16, "T_wave_VAT_Pos.png"));
    for (int f = 0; f < 4; ++f) {
        auto g = t.geo(anim, f);
        for (size_t i = 0; i < 9; ++i) {
            const Vec3 expect = toUnrealPosition(g->P(i) - rest->P(i));
            const Vec3 enc = pos->at((int)(i % 4), f * 3 + (int)(i / 4)).xyz();
            const Vec3 dec = Vec3(pmin) + enc * (pmax - pmin);
            CHECK(closeV(dec, expect, (pmax - pmin) / 65535.0f * 1.01f + 1e-4f));
        }
    }
    for (size_t i = 0; i < pos->pixelCount(); ++i) CHECK(pos->data[i * 4 + 3] == 1.0f);

    // A changing point count fails in soft mode.
    Node& small = t.add("geo.grid", {{"rows", 1}, {"columns", 1}});
    Node& sw = t.add("geo.switch", {{"index", "=$F"}});
    t.link(grid, sw);
    t.link(small, sw);
    t.link(sw, vat);
    CHECK(exportError(t, vat, dir16).find("point count") != std::string::npos);
}

TEST_CASE("REQ-EXPORT-013: out.vat rigid mode stores piece centroids and rotations") {
    const std::string dir = freshDir("vat_rigid");
    TestGraph t;
    Node& src = t.add("test.rigid");
    Node& vat = t.add("out.vat", {{"name", "debris"}, {"mode", "rigid"}, {"start_frame", 0}, {"end_frame", 4}});
    t.link(src, vat);
    ExportSink s = runExport(t, vat, dir);
    const json meta = json::parse(readText(at(dir, "debris_VAT.json")));
    CHECK(meta["mode"] == "rigid");
    CHECK(meta["pieces"] == 2);
    CHECK(meta["width"] == 2);
    CHECK(meta["height"] == 5);
    CHECK(meta["rotation_texture"] == "T_debris_VAT_Rot.exr");
    auto pos = loadImage(at(dir, "T_debris_VAT_Pos.exr"));
    auto rot = loadImage(at(dir, "T_debris_VAT_Rot.exr"));
    REQUIRE(pos->width == 2);
    REQUIRE(rot->height == 5);
    auto rest = t.geo(src, 0);
    for (int f = 0; f < 5; ++f) {
        auto g = t.geo(src, f);
        for (size_t i = 0; i < g->pointCount(); ++i) {
            const int piece = (int)(i / 4);
            const Vec3 c0 = pos->at(piece, 0).xyz(), cf = pos->at(piece, f).xyz();
            const Vec4 q = rot->at(piece, f);
            // P_out = rotate(q_f, P_rest - C_0) + C_f (UE space).
            const Vec3 v = toUnrealPosition(rest->P(i)) - c0;
            const Vec3 u(q.x, q.y, q.z);
            const Vec3 tt = cross(u, v) * 2.0f;
            const Vec3 out = v + tt * q.w + cross(u, tt) + cf;
            CAPTURE(f);
            CAPTURE(i);
            CHECK(closeV(out, toUnrealPosition(g->P(i)), 0.3f));
        }
    }
    // uv2.x = (piece + 0.5) / W on the rest mesh.
    const Glb glb = parseGlb(readBytes(at(dir, "SM_debris_VAT.glb")));
    const std::vector<float> uv2 = glbFloats(glb, glbAttributes(glb)["TEXCOORD_1"].get<int>(), 2);
    std::set<float> us(uv2.begin(), uv2.end());
    CHECK(us.count(0.25f) == 1);
    CHECK(us.count(0.75f) == 1);
    CHECK(us.count(0.1f) == 1); // v = 0.5 / H
    // Without pieces, rigid mode fails.
    Node& grid = t.add("geo.grid");
    t.link(grid, vat);
    CHECK(exportError(t, vat, dir).find("piece") != std::string::npos);
}

TEST_CASE("REQ-EXPORT-014: out.vectorfield writes VF_<name>.fga") {
    const std::string dir = freshDir("vectorfield");
    TestGraph t;
    Node& vf = t.add("test.vfield");
    Node& out = t.add("out.vectorfield", {{"name", "wind"}}, "out_wind");
    t.link(vf, out);
    ExportSink s = runExport(t, out, dir);
    REQUIRE(s.files.size() == 1);
    CHECK(s.files[0].kind == "vector_field");
    CHECK(s.files[0].path == at(dir, "VF_wind.fga"));
    CHECK(readText(s.files[0].path) == encodeFga(*t.volume(vf)));
    const json& m = s.files[0].meta;
    CHECK(m["name"] == "VF_wind");
    CHECK(m["node"] == "out_wind");
    CHECK(m["resolution"] == json::array({3, 4, 2}));
    CHECK(m["bounds_min"] == json::array({-100.0f, -200.0f, 0.0f}));
    CHECK(m["bounds_max"] == json::array({200.0f, 200.0f, 100.0f}));
    CHECK(t.volume(out)->components == 3); // pass-through
    t.set(vf, "vector", false);
    CHECK(exportError(t, out, dir).find("scalar") != std::string::npos);
}

TEST_CASE("REQ-EXPORT-015: out.pointcache writes animated points as a Niagara cache") {
    const std::string dir = freshDir("pointcache");
    TestGraph t;
    Node& grid = t.add("geo.grid", {{"rows", 1}, {"columns", 1}});
    Node& anim = t.add("geo.wrangle", {{"code", "@P.y += $F * 0.1; @v = set(0, 3, 0); i@id = @ptnum; f@temperature = $F;"}});
    t.link(grid, anim);
    Node& pc = t.add("out.pointcache", {{"name", "sparks"}, {"format", "hjson"}, {"start_frame", 0}, {"end_frame", 4}, {"frame_step", 2}, {"attributes", "temperature"}}, "out_pc");
    t.link(anim, pc);
    ExportSink s = runExport(t, pc, dir);
    REQUIRE(s.files.size() == 1);
    CHECK(s.files[0].kind == "point_cache");
    CHECK(s.files[0].path == at(dir, "PC_sparks.hjson"));
    const json& m = s.files[0].meta;
    CHECK(m["name"] == "PC_sparks");
    CHECK(m["node"] == "out_pc");
    CHECK(m["format"] == "hjson");
    CHECK(m["frames"] == 3);
    CHECK(m["fps"].get<double>() == 30.0);
    CHECK(m["max_points"] == 4);
    CHECK(m["attributes"] == json::array({"id", "P", "v", "temperature"}));
    const json j = json::parse(readText(s.files[0].path));
    CHECK(j["header"]["num_frames"] == 3);
    CHECK(j["header"]["num_points"] == 4);
    const json& f1 = j["cache_data"]["frames"][1];
    CHECK(f1["number"] == 2);
    CHECK(f1["time"].get<double>() == doctest::Approx(2.0 / 30)); // time = frame / fps
    CHECK(f1["frame_data"][0][2].get<float>() == doctest::Approx(0.2)); // P.y at frame 2
    CHECK(f1["frame_data"][0][7].get<float>() == doctest::Approx(2));   // temperature
    // Default format hbjson.
    t.set(pc, "format", "hbjson");
    s = runExport(t, pc, dir);
    CHECK(s.files[0].path == at(dir, "PC_sparks.hbjson"));
    const std::vector<uint8_t> hb = readBytes(s.files[0].path);
    CHECK(std::string(hb.begin(), hb.begin() + 9) == std::string("{B\x06header", 9));
    t.set(pc, "format", "hcsv");
    s = runExport(t, pc, dir);
    CHECK(splitLines(readText(s.files[0].path)).size() == 1 + 3 * 4);
    CHECK(t.geo(pc, 2)->pointCount() == 4); // pass-through
}

TEST_CASE("REQ-EXPORT-006: project export through the nodes produces a deterministic package") {
    TestGraph t;
    t.graph.settings.name = "Demo";
    t.graph.settings.frameEnd = 3;
    Node& img = t.add("img.noise", {{"width", 16}, {"height", 16}});
    Node& tex = t.add("out.texture", {{"name", "noise"}});
    t.link(img, tex);
    Node& grid = t.add("geo.grid", {{"rows", 1}, {"columns", 1}});
    Node& mesh = t.add("out.mesh", {{"name", "quad"}, {"format", "fbx"}});
    t.link(grid, mesh);
    std::string first;
    for (int run = 0; run < 2; ++run) {
        const std::string dir = freshDir("package" + std::to_string(run));
        ExportSink s;
        s.directory = dir;
        t.eval.runExport(mesh.id, 0, s);
        t.eval.runExport(tex.id, 0, s);
        const json m = writeExportPackage(dir, t.graph.settings, s.files);
        REQUIRE(m["files"].size() == 2);
        CHECK(m["files"][0]["path"] == "SM_quad.fbx");
        CHECK(m["files"][1]["path"] == "T_noise.png");
        const std::string text = readText(at(dir, "export_manifest.json")) + readText(at(dir, "import_to_unreal.py")) +
                                 readText(at(dir, "SM_quad.fbx"));
        if (run == 0) first = text;
        else CHECK(text == first);
    }
}

TEST_CASE("REQ-EXPORT-010..015: export node parameters match the spec") {
    auto params = [](const char* type) {
        std::vector<std::string> names;
        const NodeTypeDef* d = NodeRegistry::instance().find(type);
        REQUIRE(d != nullptr);
        CHECK(d->category == "Output");
        CHECK(bool(d->exportFn));
        for (const ParamDef& p : d->params) names.push_back(p.name);
        return names;
    };
    auto has = [](const std::vector<std::string>& v, std::initializer_list<const char*> want) {
        for (const char* w : want) CHECK_MESSAGE(std::find(v.begin(), v.end(), w) != v.end(), w);
    };
    has(params("out.texture"), {"name", "format", "channels", "srgb", "compression", "address", "mipmaps", "role", "sub_uv", "sequence"});
    has(params("out.flipbook"), {"name", "columns", "rows", "start_frame", "frame_step", "loop_blend", "loop", "format", "channels", "srgb", "compression",
                                 "motion_vectors", "mv_max_displacement", "cell_width", "cell_height"});
    has(params("out.mesh"), {"name", "format", "vertex_colors", "compute_normals"});
    has(params("out.vat"), {"name", "mode", "start_frame", "end_frame", "frame_step", "position_format", "normals", "max_width"});
    has(params("out.vectorfield"), {"name"});
    has(params("out.pointcache"), {"name", "format", "start_frame", "end_frame", "frame_step", "attributes"});
    const NodeTypeDef* tex = NodeRegistry::instance().find("out.texture");
    CHECK(tex->findParam("compression")->menu ==
          std::vector<std::string>{"default", "masks", "grayscale", "normalmap", "hdr", "alpha", "vector_displacement", "bc7", "user_interface"});
    CHECK(tex->findParam("format")->menu == std::vector<std::string>{"png8", "png16", "tga", "exr16", "exr32", "hdr"});
    CHECK(tex->findParam("role")->menu == std::vector<std::string>{"color", "mask", "normal", "flow", "threshold", "data"});
    CHECK(NodeRegistry::instance().find("out.vat")->findParam("start_frame")->defExpr == "$FSTART");
    CHECK(NodeRegistry::instance().find("out.vat")->findParam("end_frame")->defExpr == "$FEND");
    CHECK(NodeRegistry::instance().find("out.flipbook")->findParam("start_frame")->defExpr == "$FSTART");
    CHECK(NodeRegistry::instance().find("out.pointcache")->findParam("format")->defString == "hbjson");
    // Every parameter has a tip.
    for (const NodeTypeDef* d : NodeRegistry::instance().all())
        if (d->name.rfind("out.", 0) == 0)
            for (const ParamDef& p : d->params) CHECK_MESSAGE(!p.help.empty(), d->name << "." << p.name);
}

TEST_CASE("REQ-NFR-004: out.* node metadata") { checkNodeMetadata("out."); }

// Any MaterialExpression* class the plans name (the plan executor looks classes up with getattr).
static const char* const kFakeUnrealAnyExpression = R"PY(
def __getattr__(name):
    if name.startswith("MaterialExpression"):
        cls = type(name, (_Obj,), {})
        globals()[name] = cls
        return cls
    raise AttributeError(name)
)PY";

TEST_CASE("REQ-FX-037: out.flipbook material_target adds a particle-free material plan that the import script builds") {
    // The node writes material_target only when it is not the default.
    {
        const std::string dir = freshDir("flipbook_target");
        TestGraph t;
        t.graph.settings.frameStart = 0;
        t.graph.settings.frameEnd = 3;
        Node& anim = t.add("img.wrangle", {{"width", 4}, {"height", 4}, {"code", "@C = set($F * 0.2, @uv.x, 0, 1);"}});
        Node& def = t.add("out.flipbook", {{"name", "a"}, {"columns", 2}, {"rows", 2}}, "out_a");
        Node& sa = t.add("out.flipbook", {{"name", "b"}, {"columns", 2}, {"rows", 2}, {"material_target", "standalone"}}, "out_b");
        t.link(anim, def);
        t.link(anim, sa);
        CHECK(!runExport(t, def, dir).files[0].meta.contains("material_target"));
        CHECK(runExport(t, sa, dir).files[0].meta["material_target"] == "standalone");
    }

    const std::string dir = freshDir("flipbook_standalone");
    ProjectSettings s;
    s.name = "Standalone";
    s.ueContentPath = "/Game/VFX/S";
    const json uv{{"columns", 4}, {"rows", 4}, {"frames", 14}, {"fps", 20.0}, {"loop", false}};
    auto flipbook = [&](const char* name, const char* target, json extra = json::object()) {
        json meta{{"name", name}, {"node", std::string("out_") + name}, {"srgb", true}, {"compression", "default"}, {"role", "color"}, {"sub_uv", uv}};
        if (target) meta["material_target"] = target;
        meta.update(extra);
        return ExportedFile{at(dir, std::string(name) + ".png"), "flipbook", meta};
    };
    std::vector<ExportedFile> files = {
        flipbook("T_Default_SubUV4x4", nullptr),
        flipbook("T_Only_SubUV4x4", "standalone", json{{"motion_vector_texture", "T_Only_MV.png"}, {"motion_vector_strength", 0.08}}),
        flipbook("T_Both_SubUV4x4", "both", json{{"emissive_scale", 3.0}}),
        flipbook("T_Lin_SubUV4x4", "standalone", json{{"srgb", false}}), // linear data: no material at all
        {at(dir, "T_Only_MV.png"), "texture", json{{"name", "T_Only_MV"}, {"node", "out_T_Only_SubUV4x4"}, {"srgb", false}, {"role", "motion_vector"}}},
    };
    for (const ExportedFile& f : files) std::ofstream(f.path) << "x";
    const json m = writeExportPackage(dir, s, files);
    std::map<std::string, json> metaByName;
    for (const json& e : m["files"]) metaByName[e["meta"].value("name", std::string())] = e["meta"];
    // particles (default): the manifest entry is unchanged.
    CHECK(!metaByName["T_Default_SubUV4x4"].contains("standalone_material"));
    CHECK(!metaByName["T_Default_SubUV4x4"].contains("material_target"));
    CHECK(!metaByName["T_Lin_SubUV4x4"].contains("standalone_material"));
    const json only = metaByName["T_Only_SubUV4x4"]["standalone_material"];
    REQUIRE(only.is_object());
    CHECK(only["name"] == "M_Only_SubUV4x4_Standalone");
    CHECK(only["target"] == "standalone");
    for (const json& n : only["nodes"]) {
        const std::string c = n["class"].get<std::string>();
        CHECK(c.find("Particle") == std::string::npos);
        CHECK(c != "MaterialExpressionDynamicParameter");
    }
    std::set<std::string> params;
    for (const json& n : only["nodes"]) params.insert(n["props"].value("parameter_name", std::string()));
    for (const char* prm : {"StartTime", "Loop", "EffectTime", "BaseTex", "MotionVectorTex", "MotionVectorStrength"}) CHECK_MESSAGE(params.count(prm), prm);
    CHECK(!params.count("CurvesTex"));
    for (const json& n : only["nodes"]) {
        if (n["props"].value("parameter_name", std::string()) == "EffectDuration") CHECK(n["props"]["default_value"].get<double>() == doctest::Approx(14.0 / 20.0));
        if (n["props"].value("parameter_name", std::string()) == "MotionVectorStrength") CHECK(n["props"]["default_value"].get<double>() == doctest::Approx(0.08));
        if (n["props"].value("parameter_name", std::string()) == "MotionVectorTex") CHECK(n["texture"]["asset"] == "T_Only_MV");
        // Frames wrap at the 14 filled cells, not at the 16 of the grid.
        if (n["class"] == "MaterialExpressionMultiply" && n["props"].contains("const_b") && n["props"]["const_b"] == 14.0) params.insert("#frames");
    }
    CHECK(params.count("#frames"));

    if (!havePython()) {
        MESSAGE("python3 not found: skipping the import script run");
        return;
    }
    const std::string stub = freshDir("flipbook_standalone_stub");
    {
        std::ofstream f(at(stub, "unreal.py"));
        f << kFakeUnreal << kFakeUnrealQuality << kFakeUnrealAnyExpression;
    }
    const std::string state = at(dir, "stub_state.json");
    const std::string run = "VFX_STUB_STATE=\"" + state + "\" PYTHONPATH=\"" + stub + "\" PYTHONDONTWRITEBYTECODE=1 python3 \"" + at(dir, "import_to_unreal.py") +
                            "\" > \"" + at(dir, "out.txt") + "\" 2>&1";
    std::system(run.c_str());
    const std::string out = readText(at(dir, "out.txt"));
    CAPTURE(out);
    REQUIRE(fs::exists(state));
    const json r = json::parse(readText(at(dir, "import_result.json")));
    const json st = json::parse(readText(state));
    std::map<std::string, json> byPath;
    for (const json& f : r["files"]) byPath[f["path"].get<std::string>()] = f;
    auto hasMaterial = [&](const std::string& name) { return st["materials"].contains("/Game/VFX/S/" + name); };
    CHECK(hasMaterial("M_Default_SubUV4x4"));
    CHECK(!hasMaterial("M_Default_SubUV4x4_Standalone"));
    CHECK(!hasMaterial("M_Only_SubUV4x4"));
    CHECK(hasMaterial("M_Only_SubUV4x4_Standalone"));
    CHECK(hasMaterial("M_Both_SubUV4x4"));
    CHECK(hasMaterial("M_Both_SubUV4x4_Standalone"));
    CHECK(!hasMaterial("M_Lin_SubUV4x4_Standalone"));
    CHECK(byPath["T_Only_SubUV4x4.png"]["standalone_material"] == "/Game/VFX/S/M_Only_SubUV4x4_Standalone");
    CHECK(!byPath["T_Only_SubUV4x4.png"]["standalone_notes"].empty());
    CHECK(byPath["T_Both_SubUV4x4.png"]["material"] == "/Game/VFX/S/M_Both_SubUV4x4");
    CHECK(byPath["T_Both_SubUV4x4.png"]["standalone_material"] == "/Game/VFX/S/M_Both_SubUV4x4_Standalone");
    int standaloneExprs = 0;
    for (const json& e : st["expressions"]) {
        const std::string mat = e.value("_material", "");
        if (mat.find("_Standalone") == std::string::npos) continue;
        ++standaloneExprs;
        const std::string cls = e.value("_class", "");
        CHECK_MESSAGE(cls.find("Particle") == std::string::npos, mat << ": " << cls);
        // The emissive-scaled atlas: Emissive defaults to its emissive_scale.
        if (mat == "M_Both_SubUV4x4_Standalone" && e.value("parameter_name", "") == "Emissive") CHECK(e["default_value"].get<double>() == doctest::Approx(3.0));
    }
    CHECK(standaloneExprs > 50);
    CHECK(out.find("standalone material M_Only_SubUV4x4_Standalone") != std::string::npos);
}

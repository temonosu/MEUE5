// Tests for external mesh import (geo.load) and geo.matchsize. Spec: docs/spec/15-mesh-import.md
// Fixtures: tests/io/data (Blender-made ones come from tests/io/make_fixtures_blender.py).
#include "test_util.h"

#include "export/export.h"
#include "nodes/io/mesh_import.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <cstring>
#include <fstream>
#include <set>
#include <sstream>
#include <thread>

using namespace vfxtest;
namespace fs = std::filesystem;

namespace {

std::string dataPath(const std::string& n) { return std::string(VFX_SOURCE_DIR) + "/tests/io/data/" + n; }

fs::path tmpDir() {
    fs::path d = fs::temp_directory_path() / "vfxtool_io_tests";
    fs::create_directories(d);
    return d;
}
std::string writeTmp(const std::string& name, const std::string& content) {
    const fs::path p = tmpDir() / name;
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary).write(content.data(), (std::streamsize)content.size());
    return p.string();
}
std::string writeTmp(const std::string& name, const std::vector<uint8_t>& content) {
    return writeTmp(name, std::string(content.begin(), content.end()));
}
std::string readBytes(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream o;
    o << in.rdbuf();
    return o.str();
}

Node& loader(TestGraph& t, const std::string& file, std::initializer_list<std::pair<std::string, json>> extra = {}) {
    Node& n = t.add("geo.load", {{"file", file}});
    for (const auto& [k, v] : extra) t.set(n, k, v);
    return n;
}
GeometryPtr load(const std::string& file, std::initializer_list<std::pair<std::string, json>> extra = {}, double frame = 0) {
    TestGraph t;
    Node& n = loader(t, file, extra);
    return t.geo(n, frame);
}

std::vector<Vec3> positions(const Geometry& g) {
    std::vector<Vec3> v;
    for (size_t i = 0; i < g.pointCount(); ++i) v.push_back(g.P(i));
    return v;
}
// Largest distance from any point of `a` to its nearest point in `b`.
float maxNearest(const std::vector<Vec3>& a, const std::vector<Vec3>& b) {
    float worst = 0;
    for (const Vec3& p : a) {
        float best = 1e30f;
        for (const Vec3& q : b) best = std::min(best, distance(p, q));
        worst = std::max(worst, best);
    }
    return worst;
}
// Symmetric set distance between point sets.
float setDistance(const std::vector<Vec3>& a, const std::vector<Vec3>& b) { return std::max(maxNearest(a, b), maxNearest(b, a)); }

std::vector<Vec3> jsonPoints(const json& j) {
    std::vector<Vec3> v;
    for (const auto& p : j) v.push_back(Vec3(p[0].get<float>(), p[1].get<float>(), p[2].get<float>()));
    return v;
}
json expected() {
    static json j = json::parse(readBytes(dataPath("blender_expected.json")));
    return j;
}

void checkBounds(const BBox& b, Vec3 mn, Vec3 mx, float tol = 1e-4f) {
    CHECK(std::abs(b.min.x - mn.x) < tol);
    CHECK(std::abs(b.min.y - mn.y) < tol);
    CHECK(std::abs(b.min.z - mn.z) < tol);
    CHECK(std::abs(b.max.x - mx.x) < tol);
    CHECK(std::abs(b.max.y - mx.y) < tol);
    CHECK(std::abs(b.max.z - mx.z) < tol);
}

const Attribute* primString(const Geometry& g, const char* n) {
    const Attribute* a = g.prims.find(n);
    REQUIRE(a);
    REQUIRE(a->type == AttribType::String);
    return a;
}
std::set<std::string> distinctStrings(const Attribute& a) { return std::set<std::string>(a.s.begin(), a.s.end()); }

// Corner records (position, uv) sorted, to compare meshes independently of point / prim order.
struct CornerRec {
    float v[5];
    bool operator<(const CornerRec& o) const { return std::lexicographical_compare(v, v + 5, o.v, o.v + 5); }
};
std::vector<CornerRec> cornerRecords(const Geometry& g, bool withUv) {
    AttribOwner o = AttribOwner::Point;
    const Attribute* uv = withUv ? g.findPointOrVertex("uv", &o) : nullptr;
    std::vector<int32_t> tv;
    g.triangleVertices(tv);
    std::vector<CornerRec> r;
    for (int32_t vtx : tv) {
        const int pt = g.vertexPoint[(size_t)vtx];
        const Vec3 p = g.P((size_t)pt);
        Vec2 t(0, 0);
        if (uv) t = uv->getVec2(o == AttribOwner::Vertex ? (size_t)vtx : (size_t)pt);
        auto q = [](float x) { return std::round(x * 1e4f) / 1e4f; };
        r.push_back({{q(p.x), q(p.y), q(p.z), q(t.x), q(t.y)}});
    }
    std::sort(r.begin(), r.end());
    return r;
}
float recordsDiff(const std::vector<CornerRec>& a, const std::vector<CornerRec>& b) {
    if (a.size() != b.size()) return 1e30f;
    float d = 0;
    for (size_t i = 0; i < a.size(); ++i)
        for (int k = 0; k < 5; ++k) d = std::max(d, std::abs(a[i].v[k] - b[i].v[k]));
    return d;
}

const char* kCubeObj =
    "# cube\n"
    "o Cube\n"
    "v -1 -1 -1\nv 1 -1 -1\nv 1 1 -1\nv -1 1 -1\nv -1 -1 1\nv 1 -1 1\nv 1 1 1\nv -1 1 1\n"
    "f 1 4 3 2\nf 5 6 7 8\nf 1 2 6 5\nf 4 8 7 3\nf 1 5 8 4\nf 2 3 7 6\n";

double area(const Geometry& g) {
    std::vector<int32_t> tv;
    g.triangleVertices(tv);
    double a = 0;
    for (size_t i = 0; i + 2 < tv.size(); i += 3) {
        Vec3 p0 = g.P((size_t)g.vertexPoint[(size_t)tv[i]]), p1 = g.P((size_t)g.vertexPoint[(size_t)tv[i + 1]]), p2 = g.P((size_t)g.vertexPoint[(size_t)tv[i + 2]]);
        a += 0.5 * length(cross(p1 - p0, p2 - p0));
    }
    return a;
}

// Outward check: every polygon normal (Newell) points away from the bounds centre.
bool outward(const Geometry& g) {
    const Vec3 c = g.bounds().center();
    for (size_t r = 0; r < g.primCount(); ++r) {
        if (!g.primClosed[r]) continue;
        Vec3 n(0), ctr(0);
        const int k = g.primVertexCount(r);
        for (int i = 0; i < k; ++i) {
            Vec3 a = g.P((size_t)g.primPoint(r, i)), b = g.P((size_t)g.primPoint(r, (i + 1) % k));
            n += cross(a, b);
            ctr += a;
        }
        ctr /= (float)k;
        if (dot(n, ctr - c) <= 0) return false;
    }
    return true;
}

} // namespace

// ============================================================================ OBJ

TEST_CASE("REQ-MESHIO-001: OBJ indices, n-gons, line endings, objects, materials and colours") {
    const auto a = load(writeTmp("cube_pos.obj", kCubeObj));
    CHECK(a->pointCount() == 8);
    CHECK(a->primCount() == 6);
    CHECK(outward(*a));
    checkBounds(a->bounds(), Vec3(-1), Vec3(1));

    // Negative indices give the same mesh.
    std::string neg = "o Cube\nv -1 -1 -1\nv 1 -1 -1\nv 1 1 -1\nv -1 1 -1\nv -1 -1 1\nv 1 -1 1\nv 1 1 1\nv -1 1 1\n"
                      "f -8 -5 -6 -7\nf -4 -3 -2 -1\nf -8 -7 -3 -4\nf -5 -1 -2 -6\nf -8 -4 -1 -5\nf -7 -6 -2 -3\n";
    const auto b = load(writeTmp("cube_neg.obj", neg));
    REQUIRE(b->pointCount() == 8);
    CHECK(b->vertexPoint == a->vertexPoint);
    CHECK(positions(*b).size() == 8);
    CHECK(setDistance(positions(*a), positions(*b)) == 0);

    // CRLF, comments, tabs, continuation lines and unknown statements: same result.
    std::string messy = "# header\r\nmtllib x.mtl\r\no Cube\r\nv\t-1 -1 -1\r\nv 1 -1 -1 # c\r\nv 1 1 -1\r\nv -1 1 -1\r\nv -1 -1 1\r\nv 1 -1 1\r\nv 1 1 1\r\nv -1 1 1\r\n"
                        "s 1\r\nf 1 4 \\\r\n 3 2\r\nf 5 6 7 8\r\nf 1 2 6 5\r\nf 4 8 7 3\r\nf 1 5 8 4\r\nf 2 3 7 6";
    const auto c = load(writeTmp("cube_messy.obj", messy));
    CHECK(c->vertexPoint == a->vertexPoint);
    CHECK(c->primCount() == 6);

    // A pentagon stays one primitive; vt/vn missing means no uv / N.
    const auto pent = load(writeTmp("pent.obj", "v 0 0 0\nv 1 0 0\nv 1.3 1 0\nv 0.5 1.6 0\nv -0.3 1 0\nf 1 2 3 4 5\n"));
    REQUIRE(pent->primCount() == 1);
    CHECK(pent->primVertexCount(0) == 5);
    CHECK(!pent->findPointOrVertex("uv"));
    CHECK(!pent->findPointOrVertex("N"));

    // Texture / normal indices, two objects, materials and vertex colours.
    std::string two = "v 0 0 0 1 0 0\nv 1 0 0 0 1 0\nv 0 1 0 0 0 1\nv 5 0 0\nv 6 0 0\nv 5 1 0\nvt 0 0\nvt 1 0\nvt 0 1\nvn 0 0 1\n"
                      "o First\nusemtl Red\nf 1/1/1 2/2/1 3/3/1\no Second\nusemtl Blue\nf 4/1 5/2 6/3\n";
    const auto t2 = load(writeTmp("two.obj", two));
    REQUIRE(t2->primCount() == 2);
    REQUIRE(t2->pointCount() == 6);
    CHECK(primString(*t2, "name")->s == std::vector<std::string>{"First", "Second"});
    CHECK(primString(*t2, "material")->s == std::vector<std::string>{"Red", "Blue"});
    const Attribute* piece = t2->prims.find("piece");
    REQUIRE(piece);
    CHECK(piece->i == std::vector<int32_t>{0, 1});
    const Attribute* cd = t2->points.find("Cd");
    REQUIRE(cd);
    CHECK(cd->getVec3(0).x == doctest::Approx(1));
    CHECK(cd->getVec3(1).y == doctest::Approx(1));
    CHECK(cd->getVec3(3).x == doctest::Approx(1)); // no colour on the line -> white
    // OBJ v is bottom-up: vt (0,1) becomes uv (0,0).
    AttribOwner own;
    const Attribute* uv = t2->findPointOrVertex("uv", &own);
    REQUIRE(uv);
    const size_t corner2 = own == AttribOwner::Vertex ? 2 : (size_t)t2->vertexPoint[2];
    CHECK(uv->getVec2(corner2).y == doctest::Approx(0));

    // Out-of-range index: error names the line.
    TestGraph t;
    Node& bad = loader(t, writeTmp("bad_index.obj", "v 0 0 0\nv 1 0 0\nv 0 1 0\n\n\n\nf 1 2 9\n"));
    const std::string err = t.cookError(bad);
    CHECK(err.find("line 7") != std::string::npos);
    CHECK(err.find("out of range") != std::string::npos);
}

// ============================================================================ glTF

TEST_CASE("REQ-MESHIO-002: glTF .gltf + .bin, data URI and .glb with node transforms, uvs and materials") {
    const auto glb = load(dataPath("static_scene.glb"));
    const auto sep = load(dataPath("static_scene.gltf"));
    const auto emb = load(dataPath("static_scene_embedded.gltf"));
    const json e = expected()["static"];
    const int pts = e["cube_points"].get<int>() + e["sphere_points"].get<int>();
    for (const auto& g : {glb, sep, emb}) {
        CHECK(g->pointCount() == (size_t)pts); // welded back to Blender's vertex count
        CHECK(g->primCount() >= (size_t)e["cube_faces"].get<int>());
        checkBounds(g->bounds(), Vec3(e["bounds"][0][0], e["bounds"][0][1], e["bounds"][0][2]), Vec3(e["bounds"][1][0], e["bounds"][1][1], e["bounds"][1][2]));
    }
    CHECK(glb->vertexPoint == sep->vertexPoint);
    CHECK(glb->vertexPoint == emb->vertexPoint);
    // Node translation: the cube object sits where Blender put it.
    const Attribute* name = primString(*glb, "name");
    CHECK(distinctStrings(*name) == std::set<std::string>{"CubeA", "SphereB"});
    BBox cube;
    for (size_t r = 0; r < glb->primCount(); ++r)
        if (name->s[r] == "CubeA")
            for (int k = 0; k < glb->primVertexCount(r); ++k) cube.expand(glb->P((size_t)glb->primPoint(r, k)));
    checkBounds(cube, Vec3(e["cube_bounds"][0][0], e["cube_bounds"][0][1], e["cube_bounds"][0][2]),
                Vec3(e["cube_bounds"][1][0], e["cube_bounds"][1][1], e["cube_bounds"][1][2]));
    const std::set<std::string> mats = distinctStrings(*primString(*glb, "material"));
    CHECK(mats.count("Red"));
    CHECK(mats.count("Blue"));
    // glTF uv is not flipped: the same scene written as OBJ by Blender (V up) has identical corner uvs.
    const auto obj = load(dataPath("static_scene.obj"));
    CHECK(recordsDiff(cornerRecords(*glb, true), cornerRecords(*obj, true)) < 2e-4f);
    CHECK(glb->findPointOrVertex("N"));

    // Required extensions that are not supported fail with advice; '..' URIs are rejected.
    std::string js = readBytes(dataPath("static_scene.gltf"));
    json j = json::parse(js);
    j["extensionsRequired"] = json::array({"KHR_draco_mesh_compression"});
    j["extensionsUsed"] = json::array({"KHR_draco_mesh_compression"});
    {
        TestGraph t;
        Node& n = loader(t, writeTmp("draco.gltf", j.dump()));
        const std::string err = t.cookError(n);
        CHECK(err.find("KHR_draco_mesh_compression") != std::string::npos);
        CHECK(err.find("re-export") != std::string::npos);
    }
    j = json::parse(js);
    j["buffers"][0]["uri"] = "../static_scene.bin";
    {
        TestGraph t;
        Node& n = loader(t, writeTmp("sub/escape.gltf", j.dump()));
        CHECK(t.cookError(n).find("..") != std::string::npos);
    }
}

// ============================================================================ FBX

TEST_CASE("REQ-MESHIO-003: FBX binary from Blender and ASCII from the tool's writer") {
    const json e = expected()["static"];
    const auto fbx = load(dataPath("static_scene.fbx"));
    CHECK(fbx->pointCount() == (size_t)(e["cube_points"].get<int>() + e["sphere_points"].get<int>()));
    checkBounds(fbx->bounds(), Vec3(e["bounds"][0][0], e["bounds"][0][1], e["bounds"][0][2]), Vec3(e["bounds"][1][0], e["bounds"][1][1], e["bounds"][1][2]), 2e-4f);
    CHECK(fbx->detail.find("source_format")->s[0] == "fbx");
    const std::set<std::string> mats = distinctStrings(*primString(*fbx, "material"));
    CHECK(mats.count("Red"));
    CHECK(mats.count("Blue"));
    // UVs (FBX is V-up) and positions agree with the OBJ Blender wrote from the same scene.
    const auto obj = load(dataPath("static_scene.obj"));
    CHECK(recordsDiff(cornerRecords(*fbx, true), cornerRecords(*obj, true)) < 2e-4f);
    AttribOwner o;
    const Attribute* n = fbx->findPointOrVertex("N", &o);
    REQUIRE(n);

    // The tool's own ASCII FBX (Z-up, centimetres) comes back in internal metres.
    TestGraph t;
    Node& box = t.add("geo.box", {{"size", json::array({1, 2, 3})}, {"center", json::array({0.5, 1, -2})}});
    const auto src = t.geo(box);
    const std::string path = writeTmp("box_ascii.fbx", encodeFbxAscii(*src));
    const auto back = load(path);
    checkBounds(back->bounds(), src->bounds().min, src->bounds().max, 1e-4f);
    CHECK(back->pointCount() == 8);
    CHECK(outward(*back));
}

// ============================================================================ PLY

TEST_CASE("REQ-MESHIO-004: PLY ASCII / binary / big endian, point clouds and colours") {
    const auto a = load(dataPath("cube_ascii.ply"), {{"up_axis", "z"}});
    const auto b = load(dataPath("cube_binary.ply"), {{"up_axis", "z"}});
    CHECK(a->pointCount() == 8);
    CHECK(a->primCount() == 6);
    CHECK(a->vertexPoint == b->vertexPoint);
    CHECK(setDistance(positions(*a), positions(*b)) == 0);
    const json e = expected()["static"];
    checkBounds(a->bounds(), Vec3(e["cube_bounds"][0][0], e["cube_bounds"][0][1], e["cube_bounds"][0][2]),
                Vec3(e["cube_bounds"][1][0], e["cube_bounds"][1][1], e["cube_bounds"][1][2]));
    CHECK(a->findPointOrVertex("uv"));
    CHECK(a->findPointOrVertex("Cd"));
    CHECK(outward(*a));

    // Hand-written: ASCII with an unknown property and uchar colours; the same data big endian.
    std::string asc = "ply\nformat ascii 1.0\ncomment x\nelement vertex 3\nproperty float x\nproperty float y\nproperty float z\n"
                      "property float confidence\nproperty uchar red\nproperty uchar green\nproperty uchar blue\n"
                      "element face 1\nproperty list uchar int vertex_indices\nend_header\n"
                      "0 0 0 0.5 255 0 0\n1 0 0 0.5 0 51 0\n0 1 0 0.5 0 0 102\n3 0 1 2\n";
    const auto h = load(writeTmp("hand.ply", asc));
    REQUIRE(h->pointCount() == 3);
    REQUIRE(h->primCount() == 1);
    const Attribute* cd = h->points.find("Cd");
    REQUIRE(cd);
    CHECK(cd->getVec3(0).x == doctest::Approx(1));
    CHECK(cd->getVec3(1).y == doctest::Approx(0.2));
    CHECK(cd->getVec3(2).z == doctest::Approx(0.4));

    std::string be = "ply\nformat binary_big_endian 1.0\nelement vertex 3\nproperty float x\nproperty float y\nproperty float z\n"
                     "property float confidence\nproperty uchar red\nproperty uchar green\nproperty uchar blue\n"
                     "element face 1\nproperty list uchar int vertex_indices\nend_header\n";
    auto putF = [&](float f) { uint32_t u; std::memcpy(&u, &f, 4); for (int k = 3; k >= 0; --k) be.push_back((char)((u >> (8 * k)) & 0xff)); };
    auto putI = [&](int32_t v) { for (int k = 3; k >= 0; --k) be.push_back((char)(((uint32_t)v >> (8 * k)) & 0xff)); };
    const float P[3][3] = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}};
    const uint8_t C[3][3] = {{255, 0, 0}, {0, 51, 0}, {0, 0, 102}};
    for (int i = 0; i < 3; ++i) {
        for (int k = 0; k < 3; ++k) putF(P[i][k]);
        putF(0.5f);
        for (int k = 0; k < 3; ++k) be.push_back((char)C[i][k]);
    }
    be.push_back(3);
    putI(0); putI(1); putI(2);
    const auto hb = load(writeTmp("hand_be.ply", be));
    CHECK(hb->vertexPoint == h->vertexPoint);
    CHECK(setDistance(positions(*hb), positions(*h)) == 0);
    CHECK(hb->points.find("Cd")->f == cd->f);

    // A point cloud (no face element).
    const auto pc = load(writeTmp("cloud.ply", "ply\nformat ascii 1.0\nelement vertex 4\nproperty double x\nproperty double y\nproperty double z\nend_header\n"
                                               "0 0 0\n1 0 0\n0 1 0\n0 0 1\n"));
    CHECK(pc->pointCount() == 4);
    CHECK(pc->primCount() == 0);
}

// ============================================================================ STL

TEST_CASE("REQ-MESHIO-005: STL binary and ASCII, welded, with face normals") {
    const auto b = load(dataPath("cube_binary.stl"));
    CHECK(b->pointCount() == 8);
    CHECK(b->primCount() == 12);
    AttribOwner o;
    const Attribute* n = b->findPointOrVertex("N", &o);
    REQUIRE(n);
    CHECK(o == AttribOwner::Vertex);
    CHECK(outward(*b));
    // Face normals: each corner normal equals its triangle's geometric normal.
    for (size_t r = 0; r < b->primCount(); ++r) {
        const Vec3 p0 = b->P((size_t)b->primPoint(r, 0)), p1 = b->P((size_t)b->primPoint(r, 1)), p2 = b->P((size_t)b->primPoint(r, 2));
        const Vec3 gn = normalize(cross(p1 - p0, p2 - p0));
        CHECK(dot(gn, n->getVec3((size_t)b->primVertexStart(r))) > 0.999f);
    }

    // ASCII: two facets of a square, plus a binary file whose header starts with "solid".
    std::string asc = "solid square\n facet normal 0 0 1\n  outer loop\n   vertex 0 0 0\n   vertex 1 0 0\n   vertex 1 1 0\n  endloop\n endfacet\n"
                      " facet normal 0 0 1\n  outer loop\n   vertex 0 0 0\n   vertex 1 1 0\n   vertex 0 1 0\n  endloop\n endfacet\nendsolid square\n";
    const auto a = load(writeTmp("square.stl", asc), {{"up_axis", "y"}});
    CHECK(a->pointCount() == 4);
    CHECK(a->primCount() == 2);
    CHECK(primString(*a, "name")->s[0] == "square");

    std::string bin = readBytes(dataPath("cube_binary.stl"));
    std::memcpy(bin.data(), "solid fake header", 17);
    const auto sb = load(writeTmp("solid_binary.stl", bin));
    CHECK(sb->pointCount() == 8);
    CHECK(sb->vertexPoint == b->vertexPoint);
}

// ============================================================================ conventions

TEST_CASE("REQ-MESHIO-006: welding and attribute ownership make imported meshes behave like native ones") {
    TestGraph t;
    Node& box = t.add("geo.box", {{"size", json::array({1, 2, 3})}});
    const auto src = t.geo(box);
    REQUIRE(src->pointCount() == 24);
    for (const char* fmt : {"obj", "glb", "stl"}) {
        CAPTURE(std::string(fmt));
        std::string path;
        if (std::string(fmt) == "obj") path = writeTmp("box.obj", encodeObj(*src));
        else if (std::string(fmt) == "glb") path = writeTmp("box.glb", encodeGlb(*src));
        else {
            // STL from the triangles of the box.
            std::string s = "solid box\n";
            std::vector<int32_t> tv;
            src->triangleVertices(tv);
            for (size_t i = 0; i < tv.size(); i += 3) {
                s += "facet normal 0 0 0\nouter loop\n";
                for (int k = 0; k < 3; ++k) {
                    Vec3 p = src->P((size_t)src->vertexPoint[(size_t)tv[i + (size_t)k]]);
                    s += "vertex " + std::to_string(p.x) + " " + std::to_string(p.y) + " " + std::to_string(p.z) + "\n";
                }
                s += "endloop\nendfacet\n";
            }
            path = writeTmp("box.stl", s + "endsolid box\n");
        }
        TestGraph g;
        Node& ld = loader(g, path, {{"up_axis", "y"}});
        const auto in = g.geo(ld);
        CHECK(in->pointCount() == 8);
        checkBounds(in->bounds(), src->bounds().min, src->bounds().max);
        CHECK(outward(*in));
        AttribOwner o;
        if (std::string(fmt) != "stl") {
            REQUIRE(in->findPointOrVertex("uv", &o));
            CHECK(o == AttribOwner::Vertex); // uv seams per face
            REQUIRE(in->findPointOrVertex("N", &o));
            CHECK(o == AttribOwner::Vertex); // flat normals
        }
        CHECK(in->detail.find("source_format"));
        // Catmull-Clark rounds the imported box like the native one.
        Node& sub = g.add("geo.subdivide", {{"iterations", 2}});
        g.link(ld, sub);
        const auto s = g.geo(sub);
        // GLB and STL store triangles: compare with the triangulated native box.
        const bool quads = std::string(fmt) == "obj";
        Node& tri = t.add("geo.triangulate");
        t.link(box, tri);
        Node& sub2 = t.add("geo.subdivide", {{"iterations", 2}});
        t.link(quads ? box : tri, sub2);
        const auto ref = t.geo(sub2);
        checkBounds(s->bounds(), ref->bounds().min, ref->bounds().max, 1e-3f);
        if (quads) CHECK(std::abs(s->bounds().max.x - 0.439f) < 0.01f);
        CHECK(s->bounds().max.x < 0.49f); // rounded, not flat patches (0.5)
        // Smoothing connects across faces: points move.
        Node& sm = g.add("geo.smooth", {{"iterations", 3}});
        g.link(ld, sm);
        CHECK(g.geo(sm)->bounds().max.x < in->bounds().max.x - 1e-3f);
    }
    // weld = false keeps the file's vertices.
    const std::string glb = writeTmp("box_nw.glb", encodeGlb(*src));
    CHECK(load(glb, {{"weld", false}})->pointCount() == 24);
    // Attributes that agree per point become point attributes.
    TestGraph g;
    Node& grid = g.add("geo.grid", {{"rows", 2}, {"columns", 2}});
    const auto gr = g.geo(grid);
    const auto in = load(writeTmp("grid.glb", encodeGlb(*gr)));
    CHECK(in->points.find("uv"));
    CHECK(in->points.find("N"));
    CHECK(in->pointCount() == 9);
    CHECK(in->prims.find("piece"));
    CHECK(in->points.find("piece"));
}

TEST_CASE("REQ-MESHIO-007: up axis, scale and FBX units") {
    // A box from z = 0 to 2 in a Z-up file: the top (z = 2) becomes y = 2, -y becomes +z.
    std::string zup = "v 0 0 0\nv 1 0 0\nv 1 1 0\nv 0 1 0\nv 0 0 2\nv 1 0 2\nv 1 1 2\nv 0 1 2\n"
                      "vn 0 0 1\nf 1 4 3 2\nf 5//1 6//1 7//1 8//1\nf 1 2 6 5\nf 4 8 7 3\nf 1 5 8 4\nf 2 3 7 6\n";
    const std::string path = writeTmp("zup.obj", zup);
    const auto y = load(path);
    checkBounds(y->bounds(), Vec3(0, 0, 0), Vec3(1, 1, 2));
    const auto z = load(path, {{"up_axis", "z"}});
    checkBounds(z->bounds(), Vec3(0, 0, -1), Vec3(1, 2, 0));
    CHECK(outward(*z)); // rotation keeps the winding
    AttribOwner o;
    const Attribute* n = z->findPointOrVertex("N", &o);
    REQUIRE(n);
    // The top face's normal (+Z in the file) is +Y now.
    bool foundUp = false;
    for (size_t i = 0; i < n->size(); ++i)
        if (n->getVec3(i).y > 0.999f) foundUp = true;
    CHECK(foundUp);
    const auto s = load(path, {{"scale", 0.01}});
    checkBounds(s->bounds(), Vec3(0), Vec3(0.01f, 0.01f, 0.02f), 1e-6f);
    // STL auto = Z-up: Blender's STL (raw Z-up data) lands at the Y-up position Blender shows.
    const json e = expected()["static"];
    checkBounds(load(dataPath("cube_binary.stl"))->bounds(), Vec3(e["cube_bounds"][0][0], e["cube_bounds"][0][1], e["cube_bounds"][0][2]),
                Vec3(e["cube_bounds"][1][0], e["cube_bounds"][1][1], e["cube_bounds"][1][2]));
    // FBX: units come from the file; up_axis is ignored with a warning.
    TestGraph t;
    Node& ld = loader(t, dataPath("static_scene.fbx"), {{"up_axis", "z"}});
    t.geo(ld);
    const NodeStatus* st = t.eval.status(ld.id);
    REQUIRE(st);
    bool warned = false;
    for (const auto& w : st->warnings) warned |= w.find("up_axis is ignored") != std::string::npos;
    CHECK(warned);
}

// ============================================================================ animation

namespace {
void checkFrames(const std::string& file, const json& frames, float tol, std::initializer_list<std::pair<std::string, json>> extra = {}) {
    TestGraph t;
    Node& ld = loader(t, file, extra);
    t.set(ld, "frame", "=$F");
    size_t pts = 0, verts = 0;
    for (auto it = frames.begin(); it != frames.end(); ++it) {
        const double f = std::stod(it.key());
        CAPTURE(f);
        const auto g = t.geo(ld, f);
        if (!pts) { pts = g->pointCount(); verts = g->vertexCount(); }
        CHECK(g->pointCount() == pts);
        CHECK(g->vertexCount() == verts);
        const std::vector<Vec3> want = jsonPoints(it.value());
        CHECK(setDistance(want, positions(*g)) < tol);
    }
}
} // namespace

TEST_CASE("REQ-MESHIO-008: glTF skinning, morph targets and node animation match Blender") {
    checkFrames(dataPath("skin_bar.glb"), expected()["skin"], 1e-3f);
    checkFrames(dataPath("morph_plane.glb"), expected()["morph"], 1e-3f);
    // Node animation: LINEAR translation, STEP rotation, CUBICSPLINE scale (fps 30).
    TestGraph t;
    Node& ld = loader(t, dataPath("node_anim.gltf"));
    t.set(ld, "frame", "=$F");
    auto vertexX = [&](double frame) {
        const auto g = t.geo(ld, frame);
        REQUIRE(g->pointCount() == 3);
        return g->P(1);
    };
    const Vec3 a = vertexX(7.5); // t = 0.25: T = 0.5, R = identity (step), S = hermite 1.3125
    CHECK(a.x == doctest::Approx(1.8125).epsilon(1e-4));
    CHECK(std::abs(a.z) < 1e-5f);
    const Vec3 b = vertexX(15); // t = 0.5: T = 1, R = 90 deg about Y, S = 2
    CHECK(b.x == doctest::Approx(1.0).epsilon(1e-4));
    CHECK(b.z == doctest::Approx(-2.0).epsilon(1e-4));
    // Second clip by name.
    t.set(ld, "clip", "Other");
    CHECK(t.geo(ld, 3)->P(0).y == doctest::Approx(5));
    t.set(ld, "clip", "Nope");
    const std::string err = t.cookError(ld, 3);
    CHECK(err.find("'Move'") != std::string::npos);
    CHECK(err.find("'Other'") != std::string::npos);
}

TEST_CASE("REQ-MESHIO-008/009: an imported skinned animation bakes to a soft-body VAT") {
    for (const char* file : {"skin_bar.glb", "skin_bar.fbx"}) {
        CAPTURE(std::string(file));
        TestGraph t;
        Node& ld = loader(t, dataPath(file));
        t.set(ld, "frame", "=$F");
        Node& vat = t.add("out.vat", {{"name", "bar"}, {"start_frame", 0}, {"end_frame", 10}});
        t.link(ld, vat);
        const fs::path dir = tmpDir() / (std::string("vat_") + file);
        fs::remove_all(dir);
        fs::create_directories(dir);
        ExportSink sink;
        sink.directory = dir.string();
        t.eval.runExport(vat.id, 0, sink);
        std::ifstream in(dir / "bar_VAT.json");
        REQUIRE(in);
        const json meta = json::parse(in);
        CHECK(meta["frames"] == 11);
        CHECK(meta["points"] == t.geo(ld, 0)->pointCount());
        // The bend moves the top of the bar by about a metre (UE centimetres in the VAT).
        CHECK(meta["position_max"].get<float>() - meta["position_min"].get<float>() > 50.0f);
    }
}

TEST_CASE("REQ-MESHIO-009: FBX skinning and blend shapes match Blender") {
    checkFrames(dataPath("skin_bar.fbx"), expected()["skin"], 1e-3f);
    checkFrames(dataPath("morph_plane.fbx"), expected()["morph"], 1e-3f);
}

TEST_CASE("REQ-MESHIO-010: time mapping and time dependence") {
    {
        // Static files never become time dependent through follow_frame, so they cook once.
        TestGraph t;
        Node& ld = loader(t, dataPath("static_scene.glb"));
        CHECK(ld.def->findParam("follow_frame"));
        CHECK(!t.eval.isTimeDependent(ld.id));
        Node& down = t.add("geo.transform");
        t.link(ld, down);
        t.geo(down, 0);
        const uint64_t cooks = t.eval.cookCount();
        for (double f : {1.0, 2.0, 30.0}) t.geo(down, f);
        CHECK(t.eval.cookCount() == cooks);
        t.set(ld, "frame", "=$F");
        CHECK(t.eval.isTimeDependent(ld.id));
    }
    TestGraph t;
    Node& ld = loader(t, dataPath("node_anim.gltf"));
    // Default (follow_frame on, constant frame): an animated file plays at the project frame.
    CHECK(t.eval.isTimeDependent(ld.id));
    CHECK(t.geo(ld, 15)->P(0).x == doctest::Approx(1.0));
    CHECK(t.geo(ld, 0)->P(0).x == doctest::Approx(0.0));
    CHECK(t.eval.status(ld.id)->warnings.empty());
    // follow_frame off + constant frame: frozen (not time dependent) with a warning.
    t.set(ld, "follow_frame", false);
    CHECK(!t.eval.isTimeDependent(ld.id));
    CHECK(t.geo(ld, 15)->P(0).x == doctest::Approx(0.0));
    bool warned = false;
    for (const auto& w : t.eval.status(ld.id)->warnings) warned |= w.find("$F") != std::string::npos && w.find("follow_frame") != std::string::npos;
    CHECK(warned);
    CHECK(t.geo(ld, 0)->detail.find("anim_length")->f[0] == doctest::Approx(1.0));
    // An expression in frame decides the time whatever follow_frame says.
    t.set(ld, "frame", "=7.5");
    CHECK(!t.eval.isTimeDependent(ld.id));
    t.set(ld, "follow_frame", true);
    CHECK(!t.eval.isTimeDependent(ld.id));
    CHECK(t.geo(ld, 0)->P(0).x == doctest::Approx(0.5));
    t.set(ld, "frame", "=$F");
    auto tx = [&](double frame) { return t.geo(ld, frame)->P(0).x; }; // vertex 0 = translation only
    CHECK(tx(15) == doctest::Approx(1.0));
    t.set(ld, "speed", 2);
    CHECK(tx(7.5) == doctest::Approx(1.0));
    t.set(ld, "speed", 1);
    t.set(ld, "start_frame", 15);
    CHECK(tx(15) == doctest::Approx(0.0));
    t.set(ld, "start_frame", 0);
    t.set(ld, "offset", 15);
    CHECK(tx(0) == doctest::Approx(1.0));
    t.set(ld, "offset", 0);
    CHECK(tx(45) == doctest::Approx(2.0)); // clamp
    t.set(ld, "loop", "loop");
    CHECK(tx(45) == doctest::Approx(1.0)); // 1.5 s wraps to 0.5 s
    t.set(ld, "loop", "pingpong");
    CHECK(tx(45) == doctest::Approx(1.0)); // 1.5 s folds to 0.5 s
    CHECK(tx(36) == doctest::Approx(1.6).epsilon(1e-3)); // 1.2 s folds to 0.8 s
}

TEST_CASE("REQ-MESHIO-011: file sequences with $F4 and #### tokens") {
    const fs::path dir = tmpDir() / "seq";
    fs::remove_all(dir);
    fs::create_directories(dir);
    for (int i = 1; i <= 3; ++i) {
        char name[32];
        std::snprintf(name, sizeof(name), "mesh.%04d.obj", i);
        std::ofstream((dir / name).string()) << "v " << i << " 0 0\nv " << i + 1 << " 0 0\nv " << i << " 1 0\nf 1 2 3\n";
    }
    for (const char* pattern : {"mesh.$F4.obj", "mesh.####.obj"}) {
        CAPTURE(pattern);
        TestGraph t;
        Node& ld = loader(t, (dir / pattern).string());
        CHECK(t.eval.isTimeDependent(ld.id)); // default: follows the project frame
        CHECK(t.geo(ld, 1)->P(0).x == doctest::Approx(2));
        t.set(ld, "follow_frame", false);
        CHECK(!t.eval.isTimeDependent(ld.id));
        CHECK(t.geo(ld, 2)->P(0).x == doctest::Approx(1)); // constant frame 0 -> first file
        t.set(ld, "frame", "=$F");
        CHECK(t.eval.isTimeDependent(ld.id));
        CHECK(t.geo(ld, 0)->P(0).x == doctest::Approx(1));
        CHECK(t.geo(ld, 1)->P(0).x == doctest::Approx(2));
        CHECK(t.geo(ld, 2)->detail.find("sequence_frame")->i[0] == 3);
        CHECK(t.geo(ld, 7)->P(0).x == doctest::Approx(3)); // clamp
        t.set(ld, "loop", "loop");
        CHECK(t.geo(ld, 3)->P(0).x == doctest::Approx(1));
        CHECK(t.geo(ld, -1)->P(0).x == doctest::Approx(3));
    }
    // A gap in the numbering fails and names the missing file.
    std::ofstream((dir / "mesh.0005.obj").string()) << "v 0 0 0\n";
    TestGraph t;
    Node& ld = loader(t, (dir / "mesh.$F4.obj").string());
    t.set(ld, "frame", "=$F");
    const std::string err = t.cookError(ld, 3);
    CHECK(err.find("mesh.0004.obj") != std::string::npos);
    CHECK(err.find("missing") != std::string::npos);
}

TEST_CASE("REQ-MESHIO-012: object filter, pieces, triangulate and points only") {
    const std::string f = dataPath("static_scene.glb");
    const json e = expected()["static"];
    const auto cube = load(f, {{"objects", "Cube*"}});
    CHECK(cube->pointCount() == (size_t)e["cube_points"].get<int>());
    CHECK(distinctStrings(*primString(*cube, "name")) == std::set<std::string>{"CubeA"});
    const auto noCube = load(f, {{"objects", "^Cube*"}});
    CHECK(distinctStrings(*primString(*noCube, "name")) == std::set<std::string>{"SphereB"});
    {
        TestGraph t;
        Node& ld = loader(t, f, {{"objects", "Nothing"}});
        CHECK(t.geo(ld)->pointCount() == 0);
        bool warned = false;
        for (const auto& w : t.eval.status(ld.id)->warnings) warned |= w.find("CubeA") != std::string::npos;
        CHECK(warned);
    }
    const auto all = load(f);
    const Attribute* piece = all->prims.find("piece");
    CHECK(std::set<int32_t>(piece->i.begin(), piece->i.end()) == std::set<int32_t>{0, 1});
    const auto single = load(f, {{"pieces", "single"}});
    const Attribute* p1 = single->prims.find("piece");
    CHECK(std::set<int32_t>(p1->i.begin(), p1->i.end()) == std::set<int32_t>{0});
    const auto tri = load(f, {{"triangulate", true}});
    for (size_t r = 0; r < tri->primCount(); ++r) CHECK(tri->primVertexCount(r) == 3);
    CHECK(area(*tri) == doctest::Approx(area(*all)).epsilon(1e-5));
    const auto pts = load(f, {{"points_only", true}});
    CHECK(pts->primCount() == 0);
    CHECK(pts->pointCount() == all->pointCount());
    CHECK(pts->points.find("uv"));
}

TEST_CASE("REQ-MESHIO-013: parsed files are cached by path, time and size") {
    meshio::clearMeshImportCache();
    const std::string path = writeTmp("cache.obj", kCubeObj);
    const uint64_t c0 = meshio::meshImportParseCount();
    {
        TestGraph t;
        Node& a = loader(t, path);
        Node& b = loader(t, path, {{"triangulate", true}});
        t.geo(a);
        t.geo(b);
    }
    load(path, {{"scale", 2}});
    CHECK(meshio::meshImportParseCount() - c0 == 1);
    // Changing the file (size and time) reparses.
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    writeTmp("cache.obj", std::string(kCubeObj) + "v 9 9 9\n");
    CHECK(load(path)->pointCount() == 8);
    CHECK(meshio::meshImportParseCount() - c0 == 2);
    meshio::clearMeshImportCache();
    load(path);
    CHECK(meshio::meshImportParseCount() - c0 == 3);
}

TEST_CASE("REQ-MESHIO-014: path resolution and file errors") {
    auto err = [](const std::string& file) {
        TestGraph t;
        Node& n = t.add("geo.load", {{"file", file}});
        return t.cookError(n);
    };
    CHECK(err("").find("no file set") != std::string::npos);
    const std::string missing = (tmpDir() / "does_not_exist.obj").string();
    CHECK(err(missing).find("does not exist") != std::string::npos);
    CHECK(err(missing).find(missing) != std::string::npos);
    CHECK(err(tmpDir().string()).find("directory") != std::string::npos);
    const std::string e = err(writeTmp("thing.xyz", "hello world"));
    CHECK(e.find(".obj") != std::string::npos);
    CHECK(e.find(".stl") != std::string::npos);
    CHECK(err(writeTmp("empty.obj", "")).find("empty") != std::string::npos);
    // Relative paths resolve against the current directory (like img.load).
    writeTmp("rel/cube_rel.obj", kCubeObj);
    const fs::path old = fs::current_path();
    fs::current_path(tmpDir() / "rel");
    GeometryPtr g;
    try {
        g = load("cube_rel.obj");
    } catch (...) {
        fs::current_path(old);
        throw;
    }
    fs::current_path(old);
    CHECK(g->pointCount() == 8);
    CHECK(g->detail.find("source_file")->s[0].find("rel") != std::string::npos);
}

TEST_CASE("REQ-MESHIO-015: truncated, corrupted and hostile files fail cleanly") {
    TestGraph tb;
    Node& box = tb.add("geo.box");
    const auto src = tb.geo(box);
    struct Case { std::string name, bytes; };
    std::vector<Case> cases = {
        {"obj", readBytes(dataPath("static_scene.obj"))},
        {"glb", readBytes(dataPath("skin_bar.glb"))},
        {"gltf", readBytes(dataPath("node_anim.gltf"))},
        {"fbx", readBytes(dataPath("skin_bar.fbx"))},
        {"fbx", encodeFbxAscii(*src)},
        {"ply", readBytes(dataPath("cube_ascii.ply"))},
        {"ply", readBytes(dataPath("cube_binary.ply"))},
        {"stl", readBytes(dataPath("cube_binary.stl"))},
        {"stl", "solid s\nfacet normal 0 0 1\nouter loop\nvertex 0 0 0\nvertex 1 0 0\nvertex 0 1 0\nendloop\nendfacet\nendsolid s\n"},
    };
    int n = 0, failures = 0;
    auto attempt = [&](const std::string& ext, const std::string& bytes) {
        const std::string path = writeTmp("fuzz/f" + std::to_string(n++) + "." + ext, bytes);
        TestGraph t;
        Node& ld = loader(t, path);
        try {
            const auto g = t.eval.cook(ld.id, 0, 0);
            CHECK(std::static_pointer_cast<const Geometry>(g)->validate().empty());
        } catch (const CookError& e) {
            ++failures;
            CHECK(std::string(e.what()).find("cannot") != std::string::npos);
        }
        // Any other exception type escapes and fails the test.
    };
    for (const Case& c : cases) {
        CAPTURE(c.name);
        REQUIRE(c.bytes.size() > 20);
        for (int k = 0; k < 20; ++k) attempt(c.name, c.bytes.substr(0, c.bytes.size() * (size_t)k / 20));
        attempt(c.name, c.bytes.substr(0, c.bytes.size() - 1));
        for (int k = 0; k < 24; ++k) { // corrupt bytes at deterministic positions
            std::string b = c.bytes;
            const size_t pos = (size_t)((uint64_t)(k + 1) * 2654435761u % b.size());
            b[pos] = (char)(b[pos] ^ (0x5A + k));
            b[(pos * 7 + 3) % b.size()] = (char)0xFF;
            attempt(c.name, b);
        }
    }
    CHECK(failures > 50);
    // Huge declared counts fail at once.
    auto quick = [&](const std::string& name, const std::string& bytes, const char* needle) {
        TestGraph t;
        Node& ld = loader(t, writeTmp(name, bytes));
        const auto t0 = std::chrono::steady_clock::now();
        const std::string e = t.cookError(ld);
        CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(2));
        CAPTURE(e);
        CHECK(e.find(needle) != std::string::npos);
    };
    quick("huge.ply", "ply\nformat binary_little_endian 1.0\nelement vertex 4000000000\nproperty float x\nend_header\n", "PLY");
    quick("huge2.ply", "ply\nformat binary_little_endian 1.0\nelement vertex 100000000\nproperty float x\nproperty float y\nproperty float z\nend_header\nabcd", "truncated");
    std::string stl(84, '\0');
    const uint32_t big = 0x80000000u;
    std::memcpy(stl.data() + 80, &big, 4);
    quick("huge.stl", stl, "truncated");
    quick("huge.obj", "v 0 0 0\nf 1 2 99999999999\n", "out of range");
    quick("long.obj", std::string(17u << 20, 'x'), "16 MiB");
    json g = json::parse(readBytes(dataPath("node_anim.gltf")));
    g["accessors"][0].erase("bufferView");
    g["accessors"][0]["count"] = 150000000;
    quick("huge.gltf", g.dump(), "cannot");
}

// ---------------------------------------------------------------- review regressions (hostile files)
namespace {
std::string floatBytes(std::initializer_list<float> v) {
    std::string s(v.size() * 4, '\0');
    size_t i = 0;
    for (float f : v) std::memcpy(s.data() + 4 * i++, &f, 4);
    return s;
}
// A glTF with one buffer (`uri`), one VEC3 float accessor of `count` points and a POINTS mesh on node 0.
json pointsGltf(const std::string& uri, int count) {
    json j;
    j["asset"] = {{"version", "2.0"}};
    j["buffers"] = json::array({{{"uri", uri}, {"byteLength", 12 * count}}});
    j["bufferViews"] = json::array({{{"buffer", 0}, {"byteLength", 12 * count}}});
    j["accessors"] = json::array({{{"bufferView", 0}, {"componentType", 5126}, {"count", count}, {"type", "VEC3"}}});
    j["meshes"] = json::array({{{"primitives", json::array({{{"attributes", {{"POSITION", 0}}}, {"mode", 0}}})}}});
    j["nodes"] = json::array({{{"mesh", 0}}});
    j["scenes"] = json::array({{{"nodes", json::array({0})}}});
    j["scene"] = 0;
    return j;
}
std::string quickError(const std::string& path, std::chrono::milliseconds limit = std::chrono::milliseconds(2000)) {
    TestGraph t;
    Node& ld = loader(t, path);
    const auto t0 = std::chrono::steady_clock::now();
    const std::string e = t.cookError(ld);
    CHECK(std::chrono::steady_clock::now() - t0 < limit);
    return e;
}
} // namespace

TEST_CASE("REQ-MESHIO-002: percent-encoded '..' in a glTF buffer URI cannot leave the glTF directory") {
    const fs::path root = tmpDir() / "uri_enc";
    fs::remove_all(root);
    writeTmp("uri_enc/secret/secret.bin", floatBytes({1, 2, 3, 4, 5, 6, 7, 8, 9}));
    writeTmp("uri_enc/a/sub/ok data.bin", floatBytes({1, 2, 3, 4, 5, 6, 7, 8, 9}));
    int n = 0;
    for (const char* uri : {".%2E/.%2E/secret/secret.bin", "%2E./%2e./secret/secret.bin", "%2e%2E/%2E%2e/secret/secret.bin",
                            "x/..%2F..%2F..%2Fsecret/secret.bin", "..%5C..%5Csecret%5Csecret.bin", "%2Fetc%2Fhosts"}) {
        CAPTURE(uri);
        const std::string path = writeTmp("uri_enc/a/sub/enc" + std::to_string(n++) + ".gltf", pointsGltf(uri, 3).dump());
        const std::string e = quickError(path);
        CHECK(e.find("glTF buffer URI") != std::string::npos);
    }
    // A legitimate percent-encoded name next to the file still loads.
    const auto g = load(writeTmp("uri_enc/a/sub/okname.gltf", pointsGltf("ok%20data.bin", 3).dump()));
    REQUIRE(g->pointCount() == 3);
}

TEST_CASE("REQ-MESHIO-015: PLY with two vertex elements or a property-less vertex element fails cleanly") {
    const std::string two = "ply\nformat ascii 1.0\nelement vertex 1\nproperty float x\nproperty float y\nproperty float z\n"
                            "property float nx\nproperty float ny\nproperty float nz\nelement vertex 3\nproperty float x\nproperty float y\n"
                            "property float z\nend_header\n0 0 0 0 0 1\n0 0 0\n1 0 0\n0 1 0\n";
    for (bool weld : {false, true}) {
        TestGraph t;
        Node& ld = loader(t, writeTmp(std::string("twovert_") + (weld ? "w" : "n") + ".ply", two), {{"weld", weld}});
        const std::string e = t.cookError(ld);
        CAPTURE(e);
        CHECK(e.find("more than one 'vertex'") != std::string::npos);
    }
    // 56 bytes declaring 50M vertices without properties: rejected before any allocation.
    std::string e = quickError(writeTmp("empty_vertex.ply", "ply\nformat ascii 1.0\nelement vertex 50000000\nend_header\n"));
    CHECK(e.find("x, y and z") != std::string::npos);
    // Any other property-less element still may not declare more entries than there are bytes.
    e = quickError(writeTmp("empty_other.ply", "ply\nformat binary_little_endian 1.0\nelement junk 150000000\nend_header\n"));
    CHECK(e.find("truncated") != std::string::npos);
}

TEST_CASE("REQ-MESHIO-015: glTF declared sizes without data and shared accessors are bounded") {
    // A buffer without a URI loads no data, so its byteLength does not raise the bound for accessors without
    // a buffer view.
    json j;
    j["asset"] = {{"version", "2.0"}};
    j["buffers"] = json::array({{{"byteLength", 2000000000}}});
    j["accessors"] = json::array({{{"componentType", 5126}, {"count", 50000000}, {"type", "VEC3"}}});
    j["meshes"] = json::array({{{"primitives", json::array({{{"attributes", {{"POSITION", 0}}}, {"mode", 0}}})}}});
    j["nodes"] = json::array({{{"mesh", 0}}});
    j["scenes"] = json::array({{{"nodes", json::array({0})}}});
    CHECK(quickError(writeTmp("ampbig.gltf", j.dump())).find("buffer view") != std::string::npos);
    // A mesh that no node instantiates is not decoded at all.
    j["nodes"] = json::array({json::object()});
    {
        TestGraph t;
        Node& ld = loader(t, writeTmp("ampbig_unused.gltf", j.dump()));
        const auto t0 = std::chrono::steady_clock::now();
        const auto g = t.geo(ld);
        CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(2));
        CHECK(g->pointCount() == 0);
    }
    // 40 primitives sharing one 1M-element implicit accessor: the bound is a total over the file.
    j["buffers"] = json::array();
    j["accessors"][0]["count"] = 1000000;
    json prims = json::array();
    for (int k = 0; k < 40; ++k) prims.push_back({{"attributes", {{"POSITION", 0}}}, {"mode", 0}});
    j["meshes"][0]["primitives"] = prims;
    j["nodes"] = json::array({{{"mesh", 0}}});
    CHECK(quickError(writeTmp("amp40.gltf", j.dump())).find("buffer view") != std::string::npos);
}

TEST_CASE("REQ-MESHIO-015: hostile glTF hierarchies load or fail in linear time") {
    writeTmp("hier/p.bin", floatBytes({0, 0, 0}));
    auto base = [] {
        json j = pointsGltf("p.bin", 1);
        j["nodes"] = json::array();
        return j;
    };
    // A scene listing the same root 2000 times, the root having 2000 children with a 1-point mesh:
    // each node is instantiated once (2000 points, not 4,000,000).
    json j = base();
    json kids = json::array();
    for (int i = 1; i <= 2000; ++i) kids.push_back(i);
    j["nodes"].push_back({{"children", kids}});
    for (int i = 1; i <= 2000; ++i) j["nodes"].push_back({{"mesh", 0}, {"translation", {(float)i, 0, 0}}});
    j["scenes"][0]["nodes"] = json::array();
    for (int i = 0; i < 2000; ++i) j["scenes"][0]["nodes"].push_back(0);
    {
        TestGraph t;
        Node& ld = loader(t, writeTmp("hier/wm2000.gltf", j.dump()), {{"weld", false}});
        const auto t0 = std::chrono::steady_clock::now();
        const auto g = t.geo(ld);
        CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(3));
        CHECK(g->pointCount() == 2000);
    }
    // An 80,000-node parent chain fails at once with the depth limit.
    j = base();
    for (int i = 0; i < 80000; ++i) j["nodes"].push_back(i + 1 < 80000 ? json{{"children", json::array({i + 1})}} : json{{"mesh", 0}});
    j["scenes"][0]["nodes"] = json::array({0});
    CHECK(quickError(writeTmp("hier/chain80000.gltf", j.dump()), std::chrono::milliseconds(5000)).find("deeper than 1000") != std::string::npos);
    // A cycle fails cleanly.
    j = base();
    j["nodes"] = json::array({{{"children", json::array({1})}}, {{"children", json::array({0})}, {"mesh", 0}}});
    j["scenes"][0]["nodes"] = json::array();
    CHECK(quickError(writeTmp("hier/cycle.gltf", j.dump())).find("cannot") != std::string::npos);
}

TEST_CASE("REQ-MESHIO-011: sequence files padded differently from the token are found and read") {
    const fs::path dir = tmpDir() / "seqpad";
    fs::remove_all(dir);
    auto tri = [](float x) {
        std::ostringstream s;
        s << "v " << x << " 0 0\nv " << x + 1 << " 0 0\nv " << x << " 1 0\nf 1 2 3\n";
        return s.str();
    };
    for (int i = 1; i <= 3; ++i) {
        writeTmp("seqpad/a/s." + std::string(i < 10 ? "000" : "") + std::to_string(i) + ".obj", tri((float)i));
        writeTmp("seqpad/b/s." + std::to_string(i) + ".obj", tri((float)i));
    }
    for (const char* pattern : {"a/s.$F.obj", "b/s.####.obj", "b/s.$F4.obj"}) {
        CAPTURE(pattern);
        TestGraph t;
        Node& ld = loader(t, (dir / pattern).string(), {{"frame", "=$F"}});
        CHECK(t.geo(ld, 0)->P(0).x == doctest::Approx(1));
        CHECK(t.geo(ld, 2)->P(0).x == doctest::Approx(3));
    }
    // Mixed padding for the same number: the name padded like the token wins, so the scan and the
    // file read agree.
    writeTmp("seqpad/a/s.2.obj", tri(20));
    {
        TestGraph t;
        Node& ld = loader(t, (dir / "a/s.$F4.obj").string(), {{"frame", "=$F"}});
        CHECK(t.geo(ld, 1)->P(0).x == doctest::Approx(2));
        Node& l1 = loader(t, (dir / "a/s.$F.obj").string(), {{"frame", "=$F"}});
        CHECK(t.geo(l1, 1)->P(0).x == doctest::Approx(20));
        CHECK(t.geo(l1, 2)->P(0).x == doctest::Approx(3));
    }
}

TEST_CASE("REQ-MESHIO-016: round trips through the tool's OBJ, GLB and FBX writers") {
    TestGraph t;
    Node& sph = t.add("geo.sphere", {{"rows", 8}, {"columns", 12}});
    Node& grid = t.add("geo.grid", {{"rows", 3}, {"columns", 4}});
    Node& col = t.add("geo.wrangle", {{"code", "@Cd = set(@P.x * 0.5 + 0.5, @P.z * 0.5 + 0.5, 0.25);"}});
    t.link(grid, col);
    for (Node* src : {&sph, &col}) {
        const auto g = t.geo(*src);
        const auto gn = cloneGeo(g);
        for (const char* fmt : {"obj", "glb", "fbx"}) {
            CAPTURE(fmt);
            CAPTURE(src->def->name);
            const std::string f(fmt);
            std::string path;
            if (f == "obj") path = writeTmp("rt.obj", encodeObj(*g));
            else if (f == "glb") path = writeTmp("rt.glb", encodeGlb(*g));
            else path = writeTmp("rt.fbx", encodeFbxAscii(*g));
            const auto back = load(path);
            checkBounds(back->bounds(), g->bounds().min, g->bounds().max, 1e-4f);
            CHECK(back->triangleCount() == g->triangleCount());
            CHECK(recordsDiff(cornerRecords(*back, true), cornerRecords(*g, true)) < 1e-4f);
            // Normals per corner agree.
            AttribOwner o1, o2;
            const Attribute* n1 = g->findPointOrVertex("N", &o1);
            const Attribute* n2 = back->findPointOrVertex("N", &o2);
            REQUIRE(n1);
            REQUIRE(n2);
            // Compare by position: for every source point, some imported corner at that position has the same normal.
            std::vector<int32_t> tv;
            back->triangleVertices(tv);
            float worst = 1;
            for (size_t p = 0; p < g->pointCount(); ++p) {
                const Vec3 want = normalize(n1->getVec3(o1 == AttribOwner::Vertex ? 0 : p));
                float best = -1;
                for (int32_t v : tv) {
                    const int pt = back->vertexPoint[(size_t)v];
                    if (distance(back->P((size_t)pt), g->P(p)) > 1e-4f) continue;
                    best = std::max(best, dot(want, normalize(n2->getVec3(o2 == AttribOwner::Vertex ? (size_t)v : (size_t)pt))));
                }
                worst = std::min(worst, best);
            }
            CHECK(worst > 0.999f);
            if (src == &col && f != "obj") {
                const Attribute* cd = back->findPointOrVertex("Cd");
                REQUIRE(cd);
                const Attribute* cs = g->points.find("Cd");
                float err = 0;
                for (size_t p = 0; p < back->pointCount(); ++p) {
                    // nearest source point
                    size_t best = 0;
                    float bd = 1e30f;
                    for (size_t q = 0; q < g->pointCount(); ++q)
                        if (distance(g->P(q), back->P(p)) < bd) { bd = distance(g->P(q), back->P(p)); best = q; }
                    AttribOwner oc;
                    back->findPointOrVertex("Cd", &oc);
                    if (oc != AttribOwner::Point) continue;
                    err = std::max(err, length(cd->getVec3(p) - cs->getVec3(best)));
                }
                CHECK(err < 1.5f / 255.0f * 1.8f);
            }
        }
    }
}

TEST_CASE("REQ-MESHIO-017: geo.matchsize fits and aligns bounds") {
    TestGraph t;
    Node& box = t.add("geo.box", {{"size", json::array({2, 4, 1})}, {"center", json::array({5, 5, 5})}});
    Node& m = t.add("geo.matchsize");
    t.link(box, m);
    auto b = t.geo(m)->bounds();
    checkBounds(b, Vec3(-1, 0, -0.5f), Vec3(1, 4, 0.5f)); // centred in XZ, on the ground
    t.set(m, "fit", "uniform");
    t.set(m, "size", json::array({1, 2, 0.5}));
    b = t.geo(m)->bounds();
    CHECK(b.max.y - b.min.y == doctest::Approx(2));
    CHECK(b.max.x - b.min.x == doctest::Approx(1));
    t.set(m, "fit", "stretch");
    b = t.geo(m)->bounds();
    CHECK(b.max.x - b.min.x == doctest::Approx(1));
    CHECK(b.max.y - b.min.y == doctest::Approx(2));
    CHECK(b.max.z - b.min.z == doctest::Approx(0.5));
    t.set(m, "fit", "none");
    t.set(m, "target", json::array({0, 1, 0}));
    t.set(m, "justify_y", "max");
    t.set(m, "justify_x", "none");
    t.set(m, "justify_z", "min");
    b = t.geo(m)->bounds();
    CHECK(b.max.y == doctest::Approx(1));
    CHECK(b.min.x == doctest::Approx(4));
    CHECK(b.min.z == doctest::Approx(0));
    CHECK(b.max.x - b.min.x == doctest::Approx(2));
    // Normals stay unit and outward after a non-uniform stretch.
    t.set(m, "fit", "stretch");
    const auto g = t.geo(m);
    CHECK(outward(*g));
    // Empty input passes through.
    Node& empty = t.add("geo.merge");
    Node& m2 = t.add("geo.matchsize", {{"fit", "uniform"}});
    t.link(empty, m2);
    CHECK(t.geo(m2)->pointCount() == 0);
}

TEST_CASE("REQ-MESHIO-018: node metadata and parameter help") {
    checkNodeMetadata("geo.load");
    checkNodeMetadata("geo.matchsize");
    for (const char* n : {"geo.load", "geo.matchsize"}) {
        const NodeTypeDef* d = NodeRegistry::instance().find(n);
        REQUIRE(d);
        for (const ParamDef& p : d->params) {
            CAPTURE(p.name);
            CHECK(p.help.size() >= 10);
        }
    }
}

TEST_CASE("REQ-MESHIO-020: geo.load parameters and static default") {
    const NodeTypeDef* d = NodeRegistry::instance().find("geo.load");
    REQUIRE(d);
    for (const char* p : {"file", "objects", "pieces", "weld", "triangulate", "points_only", "up_axis", "scale", "frame", "start_frame", "offset", "speed", "loop", "clip"})
        CHECK(d->findParam(p));
    CHECK(d->time == TimeBehavior::Independent);
    CHECK(d->findParam("follow_frame"));
    {
        TestGraph t;
        Node& st = loader(t, dataPath("static_scene.glb"));
        CHECK(!t.eval.isTimeDependent(st.id));
    }
    TestGraph t;
    Node& ld = loader(t, dataPath("skin_bar.glb"));
    CHECK(t.eval.isTimeDependent(ld.id)); // animated: follows the project frame by default
    const auto g = t.geo(ld);
    CHECK(g->detail.find("anim_length")->f[0] > 0.3f);
    CHECK(g->detail.find("sequence_frame")->i[0] == -1);
}

TEST_CASE("REQ-MESHIO-021: geo.matchsize parameters") {
    const NodeTypeDef* d = NodeRegistry::instance().find("geo.matchsize");
    REQUIRE(d);
    for (const char* p : {"target", "justify_x", "justify_y", "justify_z", "fit", "size"}) CHECK(d->findParam(p));
    TestGraph t;
    Node& grid = t.add("geo.grid");
    Node& m = t.add("geo.matchsize", {{"fit", "uniform"}});
    t.link(grid, m);
    const auto g = t.geo(m);
    CHECK(g->pointCount() == 121);
    CHECK(g->bounds().max.x - g->bounds().min.x == doctest::Approx(1));
}

// Manual performance check (skipped by default):
//   VFX_IO_PERF_FILE=big.obj test_io -tc="perf*" --no-skip
TEST_CASE("perf: geo.load parse and build time of a large file" * doctest::skip()) {
    const char* file = std::getenv("VFX_IO_PERF_FILE");
    if (!file) return;
    meshio::clearMeshImportCache();
    TestGraph t;
    Node& ld = loader(t, file);
    const auto t0 = std::chrono::steady_clock::now();
    const auto g = t.geo(ld);
    const auto t1 = std::chrono::steady_clock::now();
    Node& ld2 = loader(t, file, {{"triangulate", true}}); // cached parse, new build
    t.geo(ld2);
    const auto t2 = std::chrono::steady_clock::now();
    MESSAGE("points " << g->pointCount() << " prims " << g->primCount() << " triangles " << g->triangleCount() << ": first cook "
                      << std::chrono::duration<double>(t1 - t0).count() << " s, cached-parse cook " << std::chrono::duration<double>(t2 - t1).count()
                      << " s, geometry " << (g->memoryUsage() >> 20) << " MiB");
}

// Extended mutation fuzzing of the readers (skipped by default; run under ASan/UBSan):
//   VFX_IO_FUZZ_ITERS=3000 test_io -tc="fuzz*" --no-skip
TEST_CASE("fuzz: readers survive random mutations" * doctest::skip()) {
    const char* itersEnv = std::getenv("VFX_IO_FUZZ_ITERS");
    const int iters = itersEnv ? std::atoi(itersEnv) : 200;
    const std::vector<std::pair<std::string, std::string>> files = {
        {"obj", "static_scene.obj"}, {"gltf", "skin_bar.glb"}, {"gltf", "node_anim.gltf"}, {"fbx", "skin_bar.fbx"},
        {"fbx", "morph_plane.fbx"}, {"ply", "cube_ascii.ply"}, {"ply", "cube_binary.ply"}, {"stl", "cube_binary.stl"}};
    uint64_t rng = 0x9E3779B97F4A7C15ull;
    auto next = [&]() { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; };
    int ok = 0, rejected = 0;
    for (const auto& [fmt, name] : files) {
        const std::string base = readBytes(dataPath(name));
        for (int it = 0; it < iters; ++it) {
            std::string b = base;
            const int edits = 1 + (int)(next() % 8);
            for (int e = 0; e < edits; ++e) {
                const size_t pos = (size_t)(next() % b.size());
                switch (next() % 4) {
                    case 0: b[pos] = (char)next(); break;
                    case 1: b[pos] = "0123456789-.e \n/"[next() % 16]; break;
                    case 2: b.erase(pos, (size_t)(next() % 16)); break;
                    default: b.insert(pos, std::string((size_t)(next() % 8), (char)next())); break;
                }
                if (b.empty()) b = "x";
            }
            if (next() % 4 == 0) b.resize((size_t)(next() % b.size()) + 1);
            try {
                auto f = meshio::parseMemory(fmt, b.data(), b.size(), dataPath(name));
                auto layout = f->layout(true);
                meshio::BuildOptions opt;
                auto g = meshio::buildGeometry(f->rest, *layout, opt);
                REQUIRE(g->validate().empty());
                for (size_t c = 0; c < f->clips.size(); ++c) {
                    auto m = f->evaluate(c, (f->clips[c].start + f->clips[c].end) * 0.5);
                    meshio::buildGeometry(m, *layout, opt);
                }
                ++ok;
            } catch (const meshio::ImportError&) {
                ++rejected;
            }
        }
    }
    MESSAGE("fuzz: " << ok << " parsed, " << rejected << " rejected");
}

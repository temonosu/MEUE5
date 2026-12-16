// Toon dissolve in the preview (docs/spec/25-toon.md REQ-TOON-040): erosion edge_mode "hard" adds exactly
// edge_color x mask inside the band (e - th < edge_width) and nothing outside; "soft" keeps the fading band.
// The same holds for decals (their own erosion code), and the parameter reaches the material and out.effect.
// Front orthographic camera (yaw 0, pitch 0, height 2 m) on a 64 x 64 image: world x maps to pixel 32 + 32 x.
#include "test_util.h"
#include "core/parallel.h"
#include "core/scene.h"
#include "export/export.h"
#include "render/render.h"

#include <cmath>
#include <filesystem>
#include <fstream>
#include <sstream>

using namespace vfxtest;
namespace fs = std::filesystem;

namespace {

GeometryPtr quadZ(Vec3 c, float half) {
    auto g = std::make_shared<Geometry>();
    const int base = g->addPoints(4);
    const Vec3 p[4] = {c + Vec3(-half, -half, 0), c + Vec3(half, -half, 0), c + Vec3(half, half, 0), c + Vec3(-half, half, 0)};
    const Vec2 uvs[4] = {{0, 1}, {1, 1}, {1, 0}, {0, 0}};
    Attribute& uv = g->points.addFloat("uv", 2);
    for (int i = 0; i < 4; ++i) {
        g->setP(base + i, p[i]);
        uv.setVec2((size_t)(base + i), uvs[i]);
    }
    g->addQuad(base, base + 1, base + 2, base + 3);
    return g;
}

SceneRenderOptions opts() {
    SceneRenderOptions o;
    o.width = o.height = 64;
    o.camera.yaw = 0;
    o.camera.pitch = 0;
    o.camera.distance = 5;
    o.camera.ortho = true;
    o.camera.orthoHeight = 2;
    o.autoFrame = false;
    o.applyPost = false;
    o.overrideBackground = true;
    o.background = Vec4(0, 0, 0, 1);
    return o;
}

std::shared_ptr<Image> render(const Scene& s) { return renderSceneCpu(s, opts()); }

void checkRgbImpl(Vec4 got, Vec3 want, float eps = 4e-3f) {
    CAPTURE(got.x);
    CAPTURE(got.y);
    CAPTURE(got.z);
    CAPTURE(want.x);
    CAPTURE(want.y);
    CAPTURE(want.z);
    CHECK(std::abs(got.x - want.x) <= eps);
    CHECK(std::abs(got.y - want.y) <= eps);
    CHECK(std::abs(got.z - want.z) <= eps);
}
#define checkRgb(...)              \
    do {                           \
        INFO("line " << __LINE__); \
        checkRgbImpl(__VA_ARGS__); \
    } while (0)

bool bitEqual(const Image& a, const Image& b) { return a.width == b.width && a.height == b.height && a.data == b.data; }

// Additive white quad over x in [-0.5, 0.5]; erosion texture 4 x 1 with e = 0.55 on the left half, 0.8 on
// the right half (u = 0.3 -> pixel 25 samples 0.55, u = 0.7 -> pixel 38 samples 0.8).
Scene erodedQuad() {
    auto ero = std::make_shared<Image>(4, 1);
    const float vals[4] = {0.55f, 0.55f, 0.8f, 0.8f};
    for (int x = 0; x < 4; ++x) ero->set(x, 0, Vec4(vals[x], 0, 0, 1));
    Scene s;
    SceneItem it;
    it.name = "q";
    it.kind = SceneItemKind::Mesh;
    it.geometry = quadZ(Vec3(0), 0.5f);
    it.material.blend = SceneBlend::Additive;
    it.material.tint = Vec4(1);
    it.material.erosionTexture = ero;
    it.material.erosionThreshold = 0.5f;
    it.material.erosionSoftness = 0.0f;
    it.material.edgeColor = Vec4(1, 0, 0, 1);
    it.material.edgeWidth = 0.1f;
    s.items.push_back(it);
    return s;
}

std::string freshDir(const std::string& name) {
    const fs::path p = fs::temp_directory_path() / "vfxtool_toon_erosion_tests" / name;
    fs::remove_all(p);
    fs::create_directories(p);
    return p.string();
}

std::string readText(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

} // namespace

TEST_CASE("REQ-TOON-040: hard erosion edge band in the preview") {
    SUBCASE("mesh layer: solid band inside edge_width, nothing outside") {
        Scene s = erodedQuad();
        SceneMaterial& m = s.items[0].material;
        // soft: e - th = 0.05 -> 1 - 0.05 / 0.1 = 0.5 of the edge colour; 0.3 -> 0
        auto soft = render(s);
        checkRgb(soft->at(25, 32), {1.5f, 1, 1});
        checkRgb(soft->at(38, 32), {1, 1, 1});
        m.edgeHard = true; // hard: 0.05 < 0.1 -> the full edge colour; 0.3 -> none
        auto hard = render(s);
        checkRgb(hard->at(25, 32), {2, 1, 1});
        checkRgb(hard->at(38, 32), {1, 1, 1});
        m.edgeWidth = 0.4f; // both halves inside the band
        auto wide = render(s);
        checkRgb(wide->at(25, 32), {2, 1, 1});
        checkRgb(wide->at(38, 32), {2, 1, 1});
        m.edgeWidth = 0.0f; // no band at all, hard or not
        checkRgb(render(s)->at(25, 32), {1, 1, 1});
        m.edgeWidth = 0.1f;
        m.erosionThreshold = 0.0f; // erosion disabled: no band either
        checkRgb(render(s)->at(25, 32), {1, 1, 1});
    }
    SUBCASE("the band is multiplied by the (soft) mask") {
        Scene s = erodedQuad();
        SceneMaterial& m = s.items[0].material;
        m.erosionSoftness = 0.1f; // smoothstep(0.5, 0.6, 0.55) = 0.5
        m.edgeHard = true;
        // additive: rgb = (tint + edge x band x mask) x alpha = (1 + 1 x 1 x 0.5, 1, 1) x 0.5
        checkRgb(render(s)->at(25, 32), {0.75f, 0.5f, 0.5f});
    }
    SUBCASE("soft is the default and unchanged") {
        CHECK_FALSE(SceneMaterial().edgeHard);
        Scene a = erodedQuad();
        Scene b = erodedQuad();
        b.items[0].material.edgeHard = false;
        CHECK(bitEqual(*render(a), *render(b)));
    }
}

TEST_CASE("REQ-TOON-040: hard erosion edge band on decals") {
    // Unlit black receiver facing +Z, a decal facing +Z projecting along -Z, glow 0, erosion 0.35 everywhere.
    Scene s;
    s.environment.ground = false;
    s.environment.ambient = Vec3(0.5f);
    SceneItem recv;
    recv.name = "recv";
    recv.kind = SceneItemKind::Mesh;
    recv.geometry = quadZ(Vec3(0), 0.9f);
    recv.material.blend = SceneBlend::Opaque;
    recv.material.lit = false;
    recv.material.tint = Vec4(0, 0, 0, 1);
    s.items.push_back(recv);
    SceneItem d;
    d.name = "d";
    d.layerType = "decal";
    d.kind = SceneItemKind::Decal;
    Mat4 basis;
    basis.m[0] = 1; basis.m[1] = 0; basis.m[2] = 0;   // u = +X
    basis.m[4] = 0; basis.m[5] = 0; basis.m[6] = 1;   // normal = +Z
    basis.m[8] = 0; basis.m[9] = -1; basis.m[10] = 0; // v = -Y
    d.transform = basis;
    d.material.blend = SceneBlend::Alpha;
    d.material.lit = true;
    d.material.emissive = 0;
    d.material.erosionTexture = std::make_shared<Image>(4, 4, Vec4(0.35f, 0.35f, 0.35f, 1));
    d.material.erosionThreshold = 0.3f;
    d.material.erosionSoftness = 0;
    d.material.edgeWidth = 0.2f;
    d.material.edgeColor = Vec4(0, 4, 0, 1);
    s.items.push_back(d);
    checkRgb(render(s)->at(32, 32), {0, 3, 0}); // soft: 1 - 0.05 / 0.2 = 0.75
    s.items[1].material.edgeHard = true;
    checkRgb(render(s)->at(32, 32), {0, 4, 0}); // hard: the full edge colour
    s.items[1].material.edgeWidth = 0.04f;      // 0.05 is outside the band
    checkRgb(render(s)->at(32, 32), {0, 0, 0});
}

TEST_CASE("REQ-TOON-040: edge_mode reaches the material and out.effect writes it only when hard") {
    TestGraph t;
    Node& ero = t.add("img.noise", {{"width", 16}, {"height", 16}}, "ero_tex");
    Node& eroOut = t.add("out.texture", {{"name", "Ero"}, {"role", "mask"}, {"srgb", false}}, "ero_out");
    t.link(ero, eroOut, 0);
    const json rampHalf = {{"interp", "linear"}, {"keys", json::array({{{"pos", 0}, {"value", 0.5}}, {{"pos", 1}, {"value", 0.5}}})}};
    Node& hard = t.add("fx.sprite", {{"duration", 10}, {"erosion_over_life", rampHalf}, {"edge_width", 0.1}, {"edge_mode", "hard"}}, "hard");
    Node& soft = t.add("fx.sprite", {{"duration", 10}, {"erosion_over_life", rampHalf}, {"edge_width", 0.1}}, "soft");
    Node& decal = t.add("fx.decal", {{"duration", 10}, {"erosion_over_life", rampHalf}, {"edge_width", 0.1}, {"edge_mode", "hard"}}, "decal");
    for (Node* n : {&hard, &soft, &decal}) t.link(ero, "image", *n, "erosion");
    Node& merge = t.add("fx.merge", {}, "all");
    for (Node* n : {&hard, &soft, &decal}) t.link(*n, merge, 0);

    DataPtr data = t.eval.cook(merge.id, 0, 2);
    REQUIRE(data->type() == DataType::Scene);
    const Scene& sc = *std::static_pointer_cast<const Scene>(data);
    int seen = 0;
    for (const SceneItem& it : sc.items) {
        CAPTURE(it.name);
        if (it.name.find("soft") != std::string::npos) {
            CHECK_FALSE(it.material.edgeHard);
            ++seen;
        } else if (it.name.find("hard") != std::string::npos || it.name.find("decal") != std::string::npos) {
            CHECK(it.material.edgeHard);
            ++seen;
        }
    }
    CHECK(seen == 3);

    Node& out = t.add("out.effect", {{"name", "Toon"}, {"end_frame", 10}}, "fx_out");
    t.link(merge, out, 0);
    ExportSink sink;
    sink.directory = freshDir("edge_mode");
    for (Node* n : {&eroOut, &out}) t.eval.runExport(n->id, 0, sink);
    json fx;
    for (const ExportedFile& f : sink.files)
        if (f.kind == "effect") fx = json::parse(readText(f.path));
    REQUIRE(fx.is_object());
    int layers = 0;
    for (const json& L : fx["layers"]) {
        CAPTURE(L["name"].get<std::string>());
        REQUIRE(L["material"].contains("erosion"));
        const json& e = L["material"]["erosion"];
        if (L["name"] == "soft") CHECK_FALSE(e.contains("edge_mode"));
        else CHECK(e.value("edge_mode", std::string()) == "hard");
        ++layers;
    }
    CHECK(layers == 3);
}

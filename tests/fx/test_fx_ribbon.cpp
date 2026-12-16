// fx.ribbon / fx.beam, ribbon rendering and the ribbon export (docs/spec/23-ribbons.md).
#include "test_util.h"
#include "core/parallel.h"
#include "core/ribbon.h"
#include "core/scene.h"
#include "export/export.h"
#include "render/render.h"

#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>

using namespace vfxtest;
namespace fs = std::filesystem;

namespace {

// test.rbmover: point id 7 moves along +x at 3 m/s (x = 3 * frame / 30); point id 9 exists from frame 10 on
// (x = 0, y = 1, moving +y at 3 m/s).
// test.rbcurves: two polylines (4 and 3 points) with Cd; a third "line" when `extra` > 0.
// test.rbparticles: Niagara-style ribbon particles: ribbon_id 0 / 1, float age, int order.
struct RegisterRibbonTestNodes {
    RegisterRibbonTestNodes() {
        {
            NodeTypeDef d;
            d.name = "test.rbmover";
            d.outputs = {geoOut()};
            d.time = TimeBehavior::Dependent;
            d.cook = [](CookContext& ctx) {
                auto g = std::make_shared<Geometry>();
                Attribute& id = g->points.addInt("id");
                const float t = (float)ctx.frame() / 30.0f;
                int p = g->addPoint(Vec3(3.0f * t, 0, 0));
                id.i[(size_t)p] = 7;
                if (ctx.frame() >= 10) {
                    p = g->addPoint(Vec3(0, 1.0f + 3.0f * (t - 10.0f / 30.0f), 0));
                    id.i[(size_t)p] = 9;
                }
                ctx.setOutput(g);
            };
            NodeRegistry::instance().add(d);
        }
        {
            NodeTypeDef d;
            d.name = "test.rbcurves";
            d.outputs = {geoOut()};
            d.cook = [](CookContext& ctx) {
                auto g = std::make_shared<Geometry>();
                Attribute& cd = g->points.addFloat("Cd", 3, 1.0f);
                std::vector<int> a, b;
                for (int i = 0; i < 4; ++i) {
                    const int p = g->addPoint(Vec3((float)i, 0, 0));
                    cd.setVec3((size_t)p, Vec3(0.5f, 0.25f, 1.0f));
                    a.push_back(p);
                }
                for (int i = 0; i < 3; ++i) b.push_back(g->addPoint(Vec3((float)i, 1, 0)));
                g->addPrim(a, false);
                g->addPrim(b, false);
                ctx.setOutput(g);
            };
            NodeRegistry::instance().add(d);
        }
        {
            NodeTypeDef d;
            d.name = "test.rbparticles";
            d.outputs = {geoOut()};
            d.cook = [](CookContext& ctx) {
                auto g = std::make_shared<Geometry>();
                Attribute& rid = g->points.addInt("ribbon_id");
                Attribute& age = g->points.addFloat("age");
                Attribute& ord = g->points.addInt("order");
                // Points of both ribbons interleaved and out of order: x = the link order.
                const float xs[] = {2, 0, 3, 1};
                for (int r = 0; r < 2; ++r)
                    for (float x : xs) {
                        const int p = g->addPoint(Vec3(x, (float)r, 0));
                        rid.i[(size_t)p] = r;
                        age.setFloat((size_t)p, x * 0.1f);
                        ord.i[(size_t)p] = (int)x;
                    }
                ctx.setOutput(g);
            };
            NodeRegistry::instance().add(d);
        }
    }
} registerRibbonTestNodes;

ScenePtr sceneOf(TestGraph& t, const Node& n, double frame = 0) {
    DataPtr d = t.eval.cook(n.id, 0, frame);
    REQUIRE(d->type() == DataType::Scene);
    return std::static_pointer_cast<const Scene>(d);
}
const SceneItem& onlyItem(const ScenePtr& s) {
    REQUIRE(s->items.size() == 1);
    return s->items[0];
}

json rampKeys(std::initializer_list<std::pair<float, float>> keys) {
    json k = json::array();
    for (auto [p, v] : keys) k.push_back({{"pos", p}, {"value", v}});
    return {{"interp", "linear"}, {"keys", k}};
}

const Attribute& pattr(const Geometry& g, const char* name) {
    const Attribute* a = g.points.find(name);
    REQUIRE_MESSAGE(a != nullptr, "missing point attribute " << name);
    return *a;
}

std::vector<Vec3> primPoints(const Geometry& g, size_t prim) {
    std::vector<Vec3> r;
    for (int v = 0; v < g.primVertexCount(prim); ++v) r.push_back(g.P((size_t)g.primPoint(prim, v)));
    return r;
}
float polyLength(const std::vector<Vec3>& p) {
    float L = 0;
    for (size_t i = 1; i < p.size(); ++i) L += length(p[i] - p[i - 1]);
    return L;
}

std::string freshDir(const std::string& name) {
    const fs::path p = fs::temp_directory_path() / "vfxtool_fx_tests" / name;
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
bool havePython() { return std::system("python3 --version > /dev/null 2>&1") == 0; }

std::set<std::string> classes(const json& plan) {
    std::set<std::string> s;
    for (const json& n : plan["nodes"]) s.insert(n["class"].get<std::string>());
    return s;
}
bool hasFeature(const json& plan, const char* f) {
    for (const json& x : plan["features"])
        if (x == f) return true;
    return false;
}
bool contains(const json& arr, const std::string& s) {
    for (const json& x : arr)
        if (x.is_string() && x.get<std::string>() == s) return true;
    return false;
}
bool anyContains(const json& arr, const std::string& needle) {
    for (const json& x : arr)
        if (x.is_string() && x.get<std::string>().find(needle) != std::string::npos) return true;
    return false;
}

struct Exported {
    json fx, meta, manifest;
    std::vector<std::string> warnings;
    std::string dir;
};
Exported exportAll(TestGraph& t, Node& out, std::initializer_list<Node*> others, const std::string& dirName) {
    Exported r;
    r.dir = freshDir(dirName);
    ExportSink sink;
    sink.directory = r.dir;
    for (Node* n : others) t.eval.runExport(n->id, 0, sink);
    t.eval.runExport(out.id, 0, sink);
    for (const ExportedFile& f : sink.files)
        if (f.kind == "effect") r.fx = json::parse(readText(f.path));
    r.manifest = buildExportManifest(r.dir, t.graph.settings, sink.files);
    for (const json& e : r.manifest["files"])
        if (e["kind"] == "effect") r.meta = e["meta"];
    if (const NodeStatus* st = t.eval.status(out.id)) r.warnings = st->warnings;
    return r;
}
const json& layerNamed(const json& fx, const std::string& name) {
    for (const json& L : fx["layers"])
        if (L["name"] == name) return L;
    FAIL("no layer " << name);
    return fx;
}
const json& planNamed(const json& meta, const std::string& name) {
    for (const json& P : meta["materials"])
        if (P["name"] == name) return P;
    FAIL("no plan " << name);
    return meta;
}

// ---- direct render helpers (REQ-RIB-003)
GeometryPtr straightRibbon(float x0, float x1, int n, float width, float y = 0, float u1 = 1) {
    auto g = std::make_shared<Geometry>();
    Attribute& w = g->points.addFloat("width", 1, 0.1f);
    Attribute& u = g->points.addFloat("ribbonu");
    std::vector<int> ids;
    for (int i = 0; i < n; ++i) {
        const float t = (float)i / (float)(n - 1);
        const int p = g->addPoint(Vec3(x0 + (x1 - x0) * t, y, 0));
        w.setFloat((size_t)p, width);
        u.setFloat((size_t)p, u1 * t);
        ids.push_back(p);
    }
    g->addPrim(ids, false);
    return g;
}
SceneItem ribbonItem(GeometryPtr g, SceneBlend blend, RibbonFacing f = RibbonFacing::Camera) {
    SceneItem it;
    it.name = "rb";
    it.kind = SceneItemKind::Ribbons;
    it.geometry = std::move(g);
    it.ribbonFacing = f;
    it.material.blend = blend;
    return it;
}
SceneRenderOptions frontOrtho(int w, int h, float orthoHeight = 2) {
    SceneRenderOptions o;
    o.width = w;
    o.height = h;
    o.autoFrame = false;
    o.useSceneCamera = false;
    o.applyPost = false;
    o.overrideBackground = true;
    o.background = Vec4(0, 0, 0, 0);
    o.camera.target = Vec3(0);
    o.camera.yaw = 0;
    o.camera.pitch = 0;
    o.camera.ortho = true;
    o.camera.orthoHeight = orthoHeight;
    o.camera.distance = 5;
    return o;
}
ImagePtr solid(int w, int h, Vec4 c) {
    auto img = std::make_shared<Image>(w, h);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) img->set(x, y, c);
    return img;
}

} // namespace

// ------------------------------------------------------------------ data model and render
TEST_CASE("REQ-RIB-001: ribbon kind name and the session description") {
    CHECK(std::string(sceneItemKindName(SceneItemKind::Sprites)) == "sprites");
    CHECK(std::string(sceneItemKindName(SceneItemKind::Mesh)) == "mesh");
    CHECK(std::string(sceneItemKindName(SceneItemKind::Ribbons)) == "ribbons");
    SceneItem it;
    CHECK(it.ribbonFacing == RibbonFacing::Camera);
    CHECK(it.ribbon.source.empty());
}

TEST_CASE("REQ-RIB-003: CPU rendering of ribbons") {
    const int W = 200, H = 200; // 100 px per metre (ortho height 2)
    SUBCASE("covered rows match the width") {
        Scene s;
        SceneItem it = ribbonItem(straightRibbon(-0.8f, 0.8f, 5, 0.5f), SceneBlend::Opaque);
        it.material.texture = solid(2, 2, Vec4(1));
        s.items.push_back(it);
        const auto img = renderSceneCpu(s, frontOrtho(W, H));
        int rows = 0;
        for (int y = 0; y < H; ++y) rows += img->at(W / 2, y).w > 0.5f ? 1 : 0;
        CHECK(std::abs(rows - 50) <= 1);
        // sceneRenderBounds grows by w / 2.
        const BBox b = sceneRenderBounds(s);
        CHECK(b.min.y == doctest::Approx(-0.25f));
        CHECK(b.max.y == doctest::Approx(0.25f));
        CHECK(b.min.x == doctest::Approx(-1.05f)); // conservative: w / 2 in every direction
    }
    SUBCASE("tile: the texture repeats u times along the ribbon") {
        Scene s;
        SceneItem it = ribbonItem(straightRibbon(-0.8f, 0.8f, 17, 0.5f, 0, 1.6f / 0.2f), SceneBlend::Opaque);
        auto tex = std::make_shared<Image>(8, 2);
        for (int y = 0; y < 2; ++y)
            for (int x = 0; x < 8; ++x) tex->set(x, y, x < 4 ? Vec4(0, 0, 0, 1) : Vec4(1, 1, 1, 1));
        it.material.texture = tex;
        s.items.push_back(it);
        const auto img = renderSceneCpu(s, frontOrtho(W, H));
        int rising = 0;
        for (int x = 1; x < W; ++x) rising += (img->at(x - 1, H / 2).x < 0.5f && img->at(x, H / 2).x >= 0.5f) ? 1 : 0;
        CHECK(rising == 8); // 1.6 m / tile_length 0.2 m
    }
    SUBCASE("soft band without a texture") {
        Scene s;
        s.items.push_back(ribbonItem(straightRibbon(-0.8f, 0.8f, 5, 0.5f), SceneBlend::Alpha));
        const auto img = renderSceneCpu(s, frontOrtho(W, H));
        CHECK(img->at(W / 2, H / 2).w > 0.95f);
        CHECK(img->at(W / 2, H / 2 - 24).w < 0.1f); // |2v - 1| ~ 0.94
        CHECK(img->at(W / 2, H / 2 - 24).w > 0.0f);
    }
    SUBCASE("additive ribbon and sprite: the priority does not change the image") {
        Scene s;
        SceneItem r = ribbonItem(straightRibbon(-0.8f, 0.8f, 5, 0.5f), SceneBlend::Additive);
        auto g = std::make_shared<Geometry>();
        g->addPoint(Vec3(0, 0, 0.2f));
        g->points.addFloat("pscale", 1, 0.4f);
        SceneItem sp;
        sp.kind = SceneItemKind::Sprites;
        sp.geometry = g;
        sp.material.blend = SceneBlend::Additive;
        s.items = {r, sp};
        const auto a = renderSceneCpu(s, frontOrtho(64, 64));
        s.items[0].sortPriority = 3;
        const auto b = renderSceneCpu(s, frontOrtho(64, 64));
        double d = 0;
        for (size_t i = 0; i < a->data.size(); ++i) d = std::max(d, (double)std::abs(a->data[i] - b->data[i]));
        CHECK(d < 1e-5);
    }
    SUBCASE("lit normal-facing ribbon is brighter facing the light") {
        auto lit = [&](Vec3 dir) {
            Scene s;
            s.hasEnvironment = true;
            s.environment.ambient = Vec3(0.1f);
            SceneLight L;
            L.direction = dir;
            s.lights.push_back(L);
            auto g = straightRibbon(-0.8f, 0.8f, 5, 0.5f);
            Attribute& n = const_cast<Geometry&>(*g).points.addFloat("N", 3);
            for (size_t i = 0; i < g->pointCount(); ++i) n.setVec3(i, Vec3(0, 0, 1));
            SceneItem it = ribbonItem(g, SceneBlend::Opaque, RibbonFacing::Normal);
            it.material.lit = true;
            it.material.texture = solid(2, 2, Vec4(1));
            s.items.push_back(it);
            return renderSceneCpu(s, frontOrtho(64, 64))->at(32, 32).x;
        };
        CHECK(lit(Vec3(0, 0, -1)) > lit(Vec3(0, 0, 1)) + 0.3f);
    }
    SUBCASE("refraction: distortion texture shifts the background, a camera ribbon without one does not") {
        auto render = [&](float refraction, bool distTex) {
            Scene s;
            auto bg = std::make_shared<Geometry>();
            const int base = bg->addPoints(4);
            const Vec3 p[4] = {{-2, -2, -1}, {2, -2, -1}, {2, 2, -1}, {-2, 2, -1}};
            Attribute& uv = bg->points.addFloat("uv", 2);
            const Vec2 uvs[4] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
            for (int i = 0; i < 4; ++i) {
                bg->setP(base + i, p[i]);
                uv.setVec2((size_t)(base + i), uvs[i]);
            }
            bg->addQuad(base, base + 1, base + 2, base + 3);
            SceneItem wall;
            wall.kind = SceneItemKind::Mesh;
            wall.geometry = bg;
            wall.material.blend = SceneBlend::Opaque;
            auto stripes = std::make_shared<Image>(32, 2);
            for (int y = 0; y < 2; ++y)
                for (int x = 0; x < 32; ++x) stripes->set(x, y, (x / 2) % 2 ? Vec4(1, 1, 1, 1) : Vec4(0, 0, 0, 1));
            wall.material.texture = stripes;
            s.items.push_back(wall);
            SceneItem r = ribbonItem(straightRibbon(-0.8f, 0.8f, 5, 0.8f), SceneBlend::Additive);
            r.material.tint = Vec4(0, 0, 0, 1); // adds no colour, full refraction weight
            r.material.refraction = refraction;
            if (distTex) {
                r.material.distortionTexture = solid(4, 4, Vec4(0.9f, 0.5f, 0.5f, 1));
                r.material.distortionStrength = 0.0f;
            }
            s.items.push_back(r);
            return renderSceneCpu(s, frontOrtho(64, 64));
        };
        auto maxDiff = [](const Image& a, const Image& b) {
            double d = 0;
            for (size_t i = 0; i < a.data.size(); ++i) d = std::max(d, (double)std::abs(a.data[i] - b.data[i]));
            return d;
        };
        CHECK(maxDiff(*render(0.1f, true), *render(0.0f, true)) > 0.05);
        CHECK(maxDiff(*render(0.1f, false), *render(0.0f, false)) < 1e-6);
    }
    SUBCASE("one thread and all threads give the same image") {
        Scene s;
        auto g = std::make_shared<Geometry>();
        Attribute& w = g->points.addFloat("width", 1, 0.1f);
        for (int r = 0; r < 40; ++r) {
            std::vector<int> ids;
            for (int i = 0; i < 40; ++i) {
                const int p = g->addPoint(Vec3(-1 + 0.05f * (float)i, -0.9f + 0.045f * (float)r, 0.1f * std::sin((float)(i + r))));
                w.setFloat((size_t)p, 0.06f);
                ids.push_back(p);
            }
            g->addPrim(ids, false);
        }
        s.items.push_back(ribbonItem(g, SceneBlend::Alpha));
        const auto a = renderSceneCpu(s, frontOrtho(96, 96));
        setParallelThreadLimit(1);
        const auto b = renderSceneCpu(s, frontOrtho(96, 96));
        setParallelThreadLimit(0);
        REQUIRE(a->data.size() == b->data.size());
        CHECK(std::memcmp(a->data.data(), b->data.data(), a->data.size() * sizeof(float)) == 0);
    }
}

TEST_CASE("REQ-RIB-005: ribbon rendering performance") {
    Scene s;
    auto g = std::make_shared<Geometry>();
    Attribute& w = g->points.addFloat("width", 1, 0.1f);
    for (int r = 0; r < 200; ++r) {
        std::vector<int> ids;
        for (int i = 0; i < 64; ++i) {
            const float t = (float)i / 63.0f;
            const int p = g->addPoint(Vec3(-1 + 2 * t, -1 + 0.01f * (float)r, 0.3f * std::sin(t * 6 + (float)r)));
            w.setFloat((size_t)p, 0.02f);
            ids.push_back(p);
        }
        g->addPrim(ids, false);
    }
    s.items.push_back(ribbonItem(g, SceneBlend::Alpha));
    SceneRenderStats stats;
    SceneRenderOptions o = frontOrtho(512, 512, 2.5f);
    o.stats = &stats;
    const auto t0 = std::chrono::steady_clock::now();
    renderSceneCpu(s, o);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    MESSAGE("200 ribbons x 64 points at 512^2: " << ms << " ms, " << stats.primitives << " triangles");
    CHECK(stats.primitives == 2 * 200 * 63);
    CHECK(ms < 5000.0);
}

// ------------------------------------------------------------------ nodes
TEST_CASE("REQ-RIB-010: fx.ribbon from curves") {
    TestGraph t;
    Node& src = t.add("test.rbcurves");
    Node& rb = t.add("fx.ribbon", {{"source", "curves"}, {"duration", 30}, {"start_frame", 5}, {"uv_scroll", json::array({1.0, 0.0})}});
    t.link(src, rb, 0);
    const ScenePtr s = sceneOf(t, rb, 20);
    const SceneItem& it = onlyItem(s);
    CHECK(it.kind == SceneItemKind::Ribbons);
    CHECK(it.layerType == "ribbon");
    REQUIRE(it.geometry->primCount() == 2);
    // Point colour times the colour ramp (white by default).
    CHECK(pattr(*it.geometry, "Cd").getVec3((size_t)it.geometry->primPoint(0, 0)).x == doctest::Approx(0.5f));
    // uvOffset = uv_offset + scroll * seconds since the start.
    CHECK(it.material.uvOffset.x == doctest::Approx(15.0f / 30.0f));
    // Empty outside the life.
    CHECK(sceneOf(t, rb, 2)->items.empty());
    CHECK(t.geo(rb, 2, 1)->pointCount() == 0);
    // uv modes.
    const Attribute& u = pattr(*it.geometry, "ribbonu");
    CHECK(u.getFloat((size_t)it.geometry->primPoint(0, 3)) == doctest::Approx(1.0f));
    t.set(rb, "uv_mode", "tile");
    t.set(rb, "tile_length", 0.5);
    {
        const ScenePtr s2 = sceneOf(t, rb, 20);
        const Geometry& g = *s2->items[0].geometry;
        CHECK(pattr(g, "ribbonu").getFloat((size_t)g.primPoint(0, 3)) == doctest::Approx(6.0f));
        CHECK(s2->items[0].ribbon.uvMode == "tile");
    }
    t.set(rb, "uv_mode", "per_segment");
    {
        const ScenePtr s2 = sceneOf(t, rb, 20);
        const Geometry& g = *s2->items[0].geometry;
        CHECK(pattr(g, "ribbonu").getFloat((size_t)g.primPoint(1, 1)) == doctest::Approx(0.5f));
    }
    // geo.lightning's width attribute thins the branches.
    TestGraph t2;
    Node& lt = t2.add("geo.lightning", {});
    Node& rb2 = t2.add("fx.ribbon", {{"source", "curves"}});
    t2.link(lt, rb2, 0);
    const ScenePtr s3 = sceneOf(t2, rb2, 1);
    const Geometry& lg = *s3->items[0].geometry;
    REQUIRE(lg.primCount() > 1);
    const Attribute& w = pattr(lg, "width");
    float trunk = 0, branch = 1e9f;
    for (size_t p = 0; p < lg.primCount(); ++p) {
        const float wp = w.getFloat((size_t)lg.primPoint(p, 0));
        if (p == 0) trunk = wp;
        else branch = std::min(branch, wp);
    }
    CHECK(branch < trunk);
}

TEST_CASE("REQ-RIB-011: fx.ribbon trail history") {
    TestGraph t;
    t.graph.settings.frameStart = 0;
    Node& mv = t.add("test.rbmover");
    Node& rb = t.add("fx.ribbon", {{"source", "trail"}, {"max_age", 0.2}, {"step", 1}, {"duration", 100}});
    t.link(mv, rb, 0);
    const ScenePtr s = sceneOf(t, rb, 20);
    const Geometry& g = *s->items[0].geometry;
    REQUIRE(g.primCount() == 2); // id 7 and id 9 (which appeared at frame 10)
    const std::vector<Vec3> a = primPoints(g, 0);
    CHECK(a.size() == 7); // K = floor(0.2 * 30 / 1) = 6 -> 7 samples
    CHECK(a[0].x == doctest::Approx(2.0f)); // head = the current position
    CHECK(polyLength(a) == doctest::Approx(3.0f * 0.2f).epsilon(0.01));
    CHECK(s->items[0].ribbon.spawnRate == doctest::Approx(30.0f));
    // Right after the start the ribbon is shorter (clamped at start_frame).
    const ScenePtr s2 = sceneOf(t, rb, 3);
    CHECK(primPoints(*s2->items[0].geometry, 0).size() == 4);
    // A point that did not exist yet ends its trail (id 9 exists from frame 10).
    const ScenePtr s3 = sceneOf(t, rb, 12);
    REQUIRE(s3->items[0].geometry->primCount() == 2);
    CHECK(primPoints(*s3->items[0].geometry, 1).size() == 3);
    // step 2 halves the samples.
    t.set(rb, "step", 2);
    CHECK(primPoints(*sceneOf(t, rb, 20)->items[0].geometry, 0).size() == 4);
}

TEST_CASE("REQ-RIB-012: fx.ribbon blade") {
    TestGraph t;
    t.graph.settings.frameStart = 0;
    Node& line = t.add("geo.line", {{"origin", json::array({0.5, 0, 0})}, {"direction", json::array({1, 0, 0})}, {"length", 1.0}, {"points", 2}});
    Node& xf = t.add("geo.transform", {{"rotate", json::array({0, json{{"expr", "$F * 6"}}, 0})}});
    t.link(line, xf, 0);
    Node& rb = t.add("fx.ribbon", {{"source", "blade"}, {"max_age", 0.3}, {"duration", 100}});
    t.link(xf, rb, 0);
    const ScenePtr s = sceneOf(t, rb, 15);
    const SceneItem& it = onlyItem(s);
    CHECK(it.ribbonFacing == RibbonFacing::Side);
    const Geometry& g = *it.geometry;
    REQUIRE(g.primCount() == 1);
    const Attribute &side = pattr(g, "side"), &w = pattr(g, "width");
    for (int v = 0; v < g.primVertexCount(0); ++v) {
        const size_t p = (size_t)g.primPoint(0, v);
        CHECK(length(side.getVec3(p)) == doctest::Approx(1.0f));
        CHECK(w.getFloat(p) == doctest::Approx(1.0f));
    }
    // Swept quads stay inside the circle of radius |tip| = 1.5.
    std::vector<RibbonQuad> q;
    buildRibbonQuads(it, RibbonView{Vec3(0, 5, 0), Vec3(0, -1, 0), true}, q);
    REQUIRE(!q.empty());
    for (const RibbonQuad& quad : q)
        for (const RibbonVertex& v : quad.v) CHECK(length(Vec3(v.p.x, 0, v.p.z)) <= 1.5f + 1e-4f);
    // The head is the blade midpoint at the current frame.
    CHECK(it.ribbon.hasHead);
    const float a = 15 * 6 * kDegToRad;
    CHECK(length(it.ribbon.head - Vec3(std::cos(a), 0, -std::sin(a))) < 1e-4f);
    CHECK(it.ribbon.bladeLength == doctest::Approx(1.0f));
    {
        // A blade that has not moved yet: zero trail length. The index fraction drives u and the length
        // ramps (out.vat copies UV / Cd / Alpha from its first frame).
        TestGraph t2;
        t2.graph.settings.frameStart = 0;
        Node& still = t2.add("geo.line", {{"origin", json::array({0.5, 0, 0})}, {"direction", json::array({1, 0, 0})}, {"length", 1.0}, {"points", 2}});
        Node& rb2 = t2.add("fx.ribbon", {{"source", "blade"}, {"max_age", 0.3}, {"duration", 100}, {"resample_count", 5},
                                         {"alpha_over_length", rampKeys({{0, 1}, {1, 0.2f}})},
                                         {"color_over_length", {{"interp", "linear"},
                                                                {"keys", json::array({{{"pos", 0}, {"value", json::array({1, 0, 0, 1})}},
                                                                                      {{"pos", 1}, {"value", json::array({0, 0, 1, 1})}}})}}}});
        t2.link(still, rb2, 0);
        for (double f : {0.0, 3.0}) {
            const ScenePtr ss = sceneOf(t2, rb2, f);
            const SceneItem& st = onlyItem(ss);
            const Geometry& sg = *st.geometry;
            REQUIRE(sg.primCount() == 1);
            REQUIRE(sg.primVertexCount(0) == 5);
            for (int v = 0; v < 5; ++v) {
                const size_t p = (size_t)sg.primPoint(0, v);
                const float x = (float)v / 4.0f;
                CHECK(pattr(sg, "ribbonu").getFloat(p) == doctest::Approx(x));
                CHECK(pattr(sg, "Alpha").getFloat(p) == doctest::Approx(1.0f - 0.8f * x));
                CHECK(pattr(sg, "Cd").getVec3(p).z == doctest::Approx(x));
            }
            t2.set(rb2, "uv_mode", "per_segment");
            const ScenePtr pss = sceneOf(t2, rb2, f);
            const SceneItem& ps = onlyItem(pss);
            CHECK(pattr(*ps.geometry, "ribbonu").getFloat((size_t)ps.geometry->primPoint(0, 4)) == doctest::Approx(1.0f));
            CHECK(pattr(*ps.geometry, "Alpha").getFloat((size_t)ps.geometry->primPoint(0, 4)) == doctest::Approx(0.2f));
            t2.set(rb2, "uv_mode", "stretch");
        }
    }
}

TEST_CASE("REQ-RIB-013: fx.ribbon from ribbon-id particles") {
    TestGraph t;
    Node& src = t.add("test.rbparticles");
    Node& rb = t.add("fx.ribbon", {{"source", "particles"}, {"duration", 100}});
    t.link(src, rb, 0);
    const Geometry& g = *onlyItem(sceneOf(t, rb, 1)).geometry;
    REQUIRE(g.primCount() == 2);
    for (size_t p = 0; p < 2; ++p) {
        const std::vector<Vec3> pts = primPoints(g, p);
        REQUIRE(pts.size() == 4);
        for (size_t i = 0; i < 4; ++i) CHECK(pts[i].x == doctest::Approx((float)i)); // float age ascending
    }
    t.set(rb, "link_order_attribute", "order");
    const Geometry& g2 = *onlyItem(sceneOf(t, rb, 1)).geometry;
    const std::vector<Vec3> pts = primPoints(g2, 0);
    for (size_t i = 0; i < 4; ++i) CHECK(pts[i].x == doctest::Approx(3.0f - (float)i)); // int order descending
    t.set(rb, "ribbon_id_attribute", "nope");
    CHECK(t.cookError(rb, 1).find("ribbon id") != std::string::npos);
    t.set(rb, "ribbon_id_attribute", "ribbon_id");
    t.set(rb, "link_order_attribute", "nope");
    CHECK(t.cookError(rb, 1).find("link order") != std::string::npos);
}

TEST_CASE("REQ-RIB-014: subdivisions, max_length, resample_count, min_segment") {
    TestGraph t;
    Node& src = t.add("test.rbcurves");
    Node& rb = t.add("fx.ribbon", {{"source", "curves"}, {"subdivisions", 3}});
    t.link(src, rb, 0);
    {
        const Geometry& g = *onlyItem(sceneOf(t, rb, 1)).geometry;
        const std::vector<Vec3> p = primPoints(g, 0);
        CHECK(p.size() == 3 * 4 + 1);
        for (int i = 0; i < 4; ++i) CHECK(length(p[(size_t)i * 4] - Vec3((float)i, 0, 0)) < 1e-5f);
    }
    t.set(rb, "subdivisions", 0);
    t.set(rb, "max_length", 1.5);
    CHECK(polyLength(primPoints(*onlyItem(sceneOf(t, rb, 1)).geometry, 0)) == doctest::Approx(1.5f).epsilon(1e-4));
    t.set(rb, "max_length", 0);
    t.set(rb, "resample_count", 7);
    {
        const std::vector<Vec3> p = primPoints(*onlyItem(sceneOf(t, rb, 1)).geometry, 0);
        REQUIRE(p.size() == 7);
        for (size_t i = 0; i < 7; ++i) CHECK(p[i].x == doctest::Approx(0.5f * (float)i).epsilon(0.01));
    }
    // A stationary trail collapses to no quads.
    TestGraph t2;
    Node& pt = t2.add("geo.line", {{"points", 2}});
    Node& rb2 = t2.add("fx.ribbon", {{"source", "trail"}, {"duration", 100}});
    t2.link(pt, rb2, 0);
    const SceneItem& it = onlyItem(sceneOf(t2, rb2, 10));
    std::vector<RibbonQuad> q;
    buildRibbonQuads(it, RibbonView{Vec3(0, 0, 5), Vec3(0, 0, -1), true}, q);
    CHECK(q.empty());
}

TEST_CASE("REQ-RIB-015: width, colour and alpha ramps, twist and facing") {
    TestGraph t;
    Node& src = t.add("test.rbcurves");
    Node& rb = t.add("fx.ribbon", {{"source", "curves"}, {"width", 0.4}, {"width_over_length", rampKeys({{0, 1}, {1, 0.5f}})},
                                   {"twist", 10}, {"twist_over_length", 90}, {"facing", "horizontal"}});
    t.link(src, rb, 0);
    const SceneItem& it = onlyItem(sceneOf(t, rb, 1));
    const Geometry& g = *it.geometry;
    const size_t head = (size_t)g.primPoint(0, 0), tail = (size_t)g.primPoint(0, 3);
    CHECK(pattr(g, "width").getFloat(head) == doctest::Approx(0.4f));
    CHECK(pattr(g, "width").getFloat(tail) == doctest::Approx(0.2f));
    CHECK(pattr(g, "Alpha").getFloat(head) == doctest::Approx(1.0f));
    CHECK(pattr(g, "Alpha").getFloat(tail) == doctest::Approx(0.0f)); // default tail fade
    CHECK(pattr(g, "twist").getFloat(head) == doctest::Approx(10.0f));
    CHECK(pattr(g, "twist").getFloat(tail) == doctest::Approx(100.0f));
    CHECK(it.ribbonFacing == RibbonFacing::Normal);
    CHECK(length(pattr(g, "N").getVec3(head) - Vec3(0, 1, 0)) < 1e-5f);
    t.set(rb, "facing", "side");
    CHECK(onlyItem(sceneOf(t, rb, 1)).ribbonFacing == RibbonFacing::Side);
    t.set(rb, "facing", "camera");
    CHECK(onlyItem(sceneOf(t, rb, 1)).ribbonFacing == RibbonFacing::Camera);
}

TEST_CASE("REQ-RIB-016: the geometry output (baked ribbon mesh)") {
    TestGraph t;
    t.graph.settings.frameStart = 0;
    Node& line = t.add("geo.line", {{"origin", json::array({0.5, 0, 0})}, {"direction", json::array({1, 0, 0})}, {"length", 1.0}, {"points", 2}});
    Node& xf = t.add("geo.transform", {{"rotate", json::array({0, json{{"expr", "$F * 6"}}, 0})}});
    t.link(line, xf, 0);
    Node& rb = t.add("fx.ribbon", {{"source", "blade"}, {"max_age", 0.3}, {"duration", 100}, {"resample_count", 12}});
    t.link(xf, rb, 0);
    size_t pts = 0, prims = 0;
    for (double f : {0.0, 2.0, 5.0, 15.0, 30.0}) {
        const GeometryPtr g = t.geo(rb, f, 1);
        if (f == 0.0) {
            pts = g->pointCount();
            prims = g->primCount();
            CHECK(pts == 24);
            CHECK(prims == 11);
        }
        CHECK(g->pointCount() == pts);
        CHECK(g->primCount() == prims);
        const Attribute& uv = pattr(*g, "uv");
        for (size_t p = 0; p < g->pointCount(); ++p) {
            const float v = uv.getVec2(p).y;
            CHECK((v == 0.0f || v == 1.0f));
        }
    }
    // Camera facing uses bake_view: a straight curve baked facing +Z lies in the XY plane.
    TestGraph t2;
    Node& src = t2.add("test.rbcurves");
    Node& rb2 = t2.add("fx.ribbon", {{"source", "curves"}, {"bake_view", json::array({0, 0, 1})}});
    t2.link(src, rb2, 0);
    const GeometryPtr g = t2.geo(rb2, 1, 1);
    CHECK(g->pointCount() == 2 * 4 + 2 * 3);
    CHECK(g->primCount() == 3 + 2);
    for (size_t p = 0; p < g->pointCount(); ++p) CHECK(std::abs(g->P(p).z) < 1e-5f);
    CHECK(length(pattr(*g, "N").getVec3(0) - Vec3(0, 0, 1)) < 1e-5f);
}

TEST_CASE("REQ-RIB-017: fx.beam") {
    TestGraph t;
    Node& bm = t.add("fx.beam", {{"start", json::array({0, 1, 0})}, {"end", json::array({3, 1, 0})}, {"points", 32},
                                 {"jitter_amplitude", 0.2}, {"duration", 100}, {"seed", 3}});
    const SceneItem it = onlyItem(sceneOf(t, bm, 10));
    CHECK(it.layerType == "beam");
    CHECK(it.ribbon.source == "beam");
    const std::vector<Vec3> p = primPoints(*it.geometry, 0);
    REQUIRE(p.size() == 32);
    CHECK(length(p.front() - Vec3(0, 1, 0)) < 1e-5f);
    CHECK(length(p.back() - Vec3(3, 1, 0)) < 1e-5f);
    float maxDev = 0;
    for (const Vec3& q : p) maxDev = std::max(maxDev, length(Vec3(0, q.y - 1, q.z)));
    CHECK(maxDev <= 0.2f + 1e-5f);
    CHECK(maxDev > 0.01f);
    // Smooth: consecutive frames move less than half the amplitude.
    const std::vector<Vec3> p11 = primPoints(*onlyItem(sceneOf(t, bm, 11)).geometry, 0);
    float step = 0;
    for (size_t i = 0; i < p.size(); ++i) step = std::max(step, length(p[i] - p11[i]));
    CHECK(step < 0.1f);
    // Flicker holds the shape within a window and changes across windows.
    t.set(bm, "jitter_mode", "flicker");
    t.set(bm, "flicker_rate", 4);
    const auto f8 = primPoints(*onlyItem(sceneOf(t, bm, 8)).geometry, 0), f9 = primPoints(*onlyItem(sceneOf(t, bm, 9)).geometry, 0),
               f12 = primPoints(*onlyItem(sceneOf(t, bm, 12)).geometry, 0);
    CHECK(length(f8[16] - f9[16]) < 1e-6f);
    CHECK(length(f8[16] - f12[16]) > 1e-4f);
    // Strands and determinism.
    t.set(bm, "strands", 3);
    const SceneItem a = onlyItem(sceneOf(t, bm, 10));
    CHECK(a.geometry->primCount() == 3);
    TestGraph t2;
    Node& bm2 = t2.add("fx.beam", {{"start", json::array({0, 1, 0})}, {"end", json::array({3, 1, 0})}, {"points", 32}, {"jitter_amplitude", 0.2},
                                   {"duration", 100}, {"seed", 3}, {"jitter_mode", "flicker"}, {"flicker_rate", 4}, {"strands", 3}});
    const SceneItem b = onlyItem(sceneOf(t2, bm2, 10));
    REQUIRE(a.geometry->pointCount() == b.geometry->pointCount());
    for (size_t i = 0; i < a.geometry->pointCount(); ++i) CHECK(length(a.geometry->P(i) - b.geometry->P(i)) == 0.0f);
    // Sag deflects the midpoint down by `sag`.
    TestGraph t3;
    Node& bm3 = t3.add("fx.beam", {{"start", json::array({0, 1, 0})}, {"end", json::array({2, 1, 0})}, {"points", 33}, {"jitter_amplitude", 0.0},
                                   {"sag", 0.3}, {"duration", 100}});
    const std::vector<Vec3> ps = primPoints(*onlyItem(sceneOf(t3, bm3, 5)).geometry, 0);
    CHECK(ps[16].y == doctest::Approx(0.7f).epsilon(1e-4));
}

// ------------------------------------------------------------------ export
namespace {

struct RibbonEffect {
    TestGraph t;
    Node *texOut = nullptr, *vatOut = nullptr, *out = nullptr;
};

// A blade swing (textured, scrolled, eroding) baked to a VAT, a trail with tile UVs, a beam and a sprite.
void buildRibbonEffect(RibbonEffect& e, const char* target) {
    TestGraph& t = e.t;
    t.graph.settings.frameStart = 0;
    t.graph.settings.frameEnd = 9;
    Node& tex = t.add("img.constant", {{"width", 8}, {"height", 8}}, "streaks");
    e.texOut = &t.add("out.texture", {{"name", "Streaks"}}, "streaks_out");
    t.link(tex, *e.texOut, 0);
    Node& line = t.add("geo.line", {{"origin", json::array({0.5, 0, 0})}, {"direction", json::array({1, 0, 0})}, {"length", 1.0}, {"points", 2}}, "blade_geo");
    Node& xf = t.add("geo.transform", {{"rotate", json::array({0, json{{"expr", "$F * 10"}}, 0})}}, "swing_xf");
    t.link(line, xf, 0);
    Node& swing = t.add("fx.ribbon", {{"source", "blade"}, {"duration", 10}, {"max_age", 0.2}, {"resample_count", 8}, {"uv_scroll", json::array({-2.0, 0.0})},
                                      {"erosion_over_life", rampKeys({{0, 0}, {1, 0.8f}})}},
                        "swing");
    t.link(xf, swing, 0);
    t.link(tex, swing, 1);
    t.link(tex, swing, 2);
    e.vatOut = &t.add("out.vat", {{"name", "Swing"}, {"start_frame", 0}, {"end_frame", 9}}, "swing_vat");
    t.link(swing, *e.vatOut, 0, 1);
    Node& mv = t.add("test.rbmover", {}, "mover");
    Node& trail = t.add("fx.ribbon", {{"source", "trail"}, {"duration", 10}, {"uv_mode", "tile"}, {"tile_length", 1.0}, {"twist", 30}}, "trail");
    t.link(mv, trail, 0);
    Node& beam = t.add("fx.beam", {{"duration", 10}, {"start", json::array({0, 1, 0})}, {"end", json::array({2, 1, 0})}}, "beam");
    Node& spr = t.add("fx.sprite", {{"duration", 10}, {"blend", "additive"}}, "flash");
    Node& merge = t.add("fx.merge", {}, "all");
    for (Node* n : {&swing, &trail, &beam, &spr}) t.link(*n, merge, 0);
    e.out = &t.add("out.effect", {{"name", "Ribbons"}, {"material_target", target}}, "fx_out");
    t.link(merge, *e.out, 0);
}

} // namespace

TEST_CASE("REQ-RIB-020 REQ-RIB-021: out.effect ribbon layers and niagara_steps") {
    RibbonEffect e;
    buildRibbonEffect(e, "particles");
    const Exported x = exportAll(e.t, *e.out, {e.texOut, e.vatOut}, "ribbon_layers");
    for (const std::string& w : x.warnings) CHECK_MESSAGE(w.find("not written by any out.") == std::string::npos, w);
    const json& sw = layerNamed(x.fx, "swing");
    CHECK(sw["type"] == "ribbon");
    CHECK(sw["kind"] == "ribbons");
    CHECK(sw["facing"] == "side");
    const json& r = sw["ribbon"];
    CHECK(r["source"] == "blade");
    CHECK(r["uv_mode"] == "stretch");
    CHECK(r["max_age_s"].get<double>() == doctest::Approx(0.2));
    CHECK(r["spawn_rate_hz"].get<double>() == doctest::Approx(30.0));
    CHECK(r["blade_length_m"].get<double>() == doctest::Approx(1.0));
    CHECK(r["width_max_m"].get<double>() == doctest::Approx(1.0));
    for (const char* k : {"width_over_length", "width_over_age", "color_over_length", "alpha_over_length", "color_over_age", "alpha_over_age"})
        CHECK_MESSAGE(r["ramps"].contains(k), k);
    const size_t frames = sw["curves"]["frames"].size();
    CHECK(frames == 10);
    for (const char* k : {"head_position", "head_position_ue_cm", "side_ue", "width"}) CHECK_MESSAGE(sw["curves"][k].size() == frames, k);
    // The head follows the blade midpoint (frame 3: 30 degrees around Y).
    const json& h3 = sw["curves"]["head_position"][3];
    CHECK(h3[0].get<double>() == doctest::Approx(std::cos(30 * kDegToRad)).epsilon(1e-3));
    CHECK(h3[2].get<double>() == doctest::Approx(-std::sin(30 * kDegToRad)).epsilon(1e-3));
    REQUIRE(sw.contains("baked_mesh"));
    CHECK(sw["baked_mesh"]["out_type"] == "out.vat");
    CHECK(sw["baked_mesh"]["asset"] == "SM_Swing_VAT");
    const json& tr = layerNamed(x.fx, "trail");
    CHECK(tr["ribbon"]["uv_mode"] == "tile");
    CHECK(tr["ribbon"]["twist_rad"].get<double>() == doctest::Approx(30 * kDegToRad).epsilon(1e-3));
    CHECK(!tr.contains("baked_mesh"));
    const json& bm = layerNamed(x.fx, "beam");
    CHECK(bm["type"] == "beam");
    CHECK(bm["ribbon"]["beam"]["end_ue_cm"] == json::array({200.0, 0.0, 100.0}));
    CHECK(bm["curves"]["beam_start"].size() == frames);
    // Non-ribbon layers have no ribbon keys.
    const json& fl = layerNamed(x.fx, "flash");
    CHECK(fl["kind"] == "sprites");
    CHECK(!fl.contains("ribbon"));
    CHECK(!fl["curves"].contains("head_position"));
    // niagara_steps
    std::string steps;
    for (const json& s : x.fx["niagara_steps"]) steps += s.get<std::string>() + "\n";
    CHECK(steps.find("Ribbon Renderer") != std::string::npos);
    CHECK(steps.find("Custom Side Vector") != std::string::npos);
    CHECK(steps.find("RibbonWidth = 100.0 cm") != std::string::npos);
    CHECK(steps.find("Tiled (By Segment Length)") != std::string::npos);
    CHECK(steps.find("Tiling Length 100 cm") != std::string::npos);
    CHECK(steps.find("Non-Uniform Scale (By Total Length)") != std::string::npos);
    CHECK(steps.find("spawn rate 30.0 /s") != std::string::npos);
    CHECK(steps.find("Dynamic Beam") != std::string::npos);
    CHECK(steps.find("RibbonTwist") != std::string::npos);
    // The VAT bake needs the out.vat World Position Offset, not the plain standalone material.
    CHECK(steps.find("baked VAT mesh SM_Swing_VAT with a material that puts the out.vat HLSL snippet on World Position Offset") != std::string::npos);
    CHECK(steps.find("SM_Swing_VAT with the *_Standalone material") == std::string::npos);
}

TEST_CASE("REQ-RIB-022 REQ-RIB-023 REQ-RIB-024: ribbon material plans, editor checks and the import script") {
    RibbonEffect e;
    buildRibbonEffect(e, "both");
    const Exported x = exportAll(e.t, *e.out, {e.texOut, e.vatOut}, "ribbon_plans");
    // Particle plan of the textured, scrolled, eroding blade.
    const json& sw = planNamed(x.meta, "M_FX_Ribbons_swing");
    CHECK(contains(sw["usage"], "used_with_niagara_ribbons"));
    CHECK(contains(sw["usage"], "used_with_beam_trails"));
    CHECK(!contains(sw["usage"], "used_with_niagara_sprites"));
    CHECK(sw["material_props"]["two_sided"] == true);
    const std::set<std::string> c = classes(sw);
    CHECK(c.count("MaterialExpressionPanner") == 1);
    CHECK(c.count("MaterialExpressionParticleSubUV") == 0);
    CHECK(c.count("MaterialExpressionParticleColor") == 1);
    CHECK(c.count("MaterialExpressionDynamicParameter") == 1);
    // No texture: the soft band across the ribbon.
    const json& tr = planNamed(x.meta, "M_FX_Ribbons_trail");
    const std::set<std::string> ct = classes(tr);
    for (const char* cls : {"MaterialExpressionComponentMask", "MaterialExpressionAbs", "MaterialExpressionSmoothStep", "MaterialExpressionOneMinus"})
        CHECK_MESSAGE(ct.count(cls) == 1, cls);
    CHECK(hasFeature(tr, "soft_band"));
    // Standalone plan: no particle nodes, vertex colour, the baked-mesh note.
    const json& st = planNamed(x.meta, "M_FX_Ribbons_swing_Standalone");
    for (const std::string& cls : classes(st)) {
        CHECK_MESSAGE(cls.find("MaterialExpressionParticle") == std::string::npos, cls);
        CHECK_MESSAGE(cls != "MaterialExpressionDynamicParameter", cls);
    }
    CHECK(classes(st).count("MaterialExpressionVertexColor") == 1);
    CHECK(anyContains(st["notes"], "baked ribbon mesh"));
    CHECK(anyContains(st["notes"], "no VAT World Position Offset"));
    // Editor checks: ribbon lines only with ribbon layers.
    CHECK(anyContains(x.meta["editor_checks"], "Used with Niagara Ribbons"));
    CHECK(anyContains(x.meta["editor_checks"], "blade ribbons"));
    CHECK(anyContains(x.meta["editor_checks"], "beam layers"));
    {
        TestGraph t;
        Node& spr = t.add("fx.sprite", {{"duration", 10}}, "puff");
        Node& out = t.add("out.effect", {{"name", "Plain"}}, "plain_out");
        t.link(spr, out, 0);
        const Exported p = exportAll(t, out, {}, "ribbon_plain");
        CHECK(!anyContains(p.meta["editor_checks"], "ribbon"));
    }
    // Refraction: a ribbon without a distortion texture gets no TexCoord bulge (huge on tiled U) and no
    // MP_REFRACTION, as in the preview; with a distortion texture it refracts; the sprite plan is unchanged.
    {
        RibbonEffect r;
        buildRibbonEffect(r, "particles");
        const Exported before = exportAll(r.t, *r.out, {r.texOut, r.vatOut}, "ribbon_refr0");
        for (const char* n : {"trail", "swing", "flash"}) r.t.set(*r.t.graph.findByName(n), "refraction", 0.2);
        r.t.link(*r.t.graph.findByName("streaks"), *r.t.graph.findByName("swing"), 3); // distortion texture
        const Exported rx = exportAll(r.t, *r.out, {r.texOut, r.vatOut}, "ribbon_refr");
        auto outputs = [](const json& plan) {
            std::set<std::string> o;
            for (const json& v : plan["outputs"]) o.insert(v["property"].get<std::string>());
            return o;
        };
        const json& trp = planNamed(rx.meta, "M_FX_Ribbons_trail");
        CHECK(outputs(trp).count("MP_REFRACTION") == 0);
        CHECK(!hasFeature(trp, "refraction"));
        CHECK(classes(trp).count("MaterialExpressionTextureCoordinate") == classes(planNamed(before.meta, "M_FX_Ribbons_trail")).count("MaterialExpressionTextureCoordinate"));
        CHECK(trp["nodes"].size() == planNamed(before.meta, "M_FX_Ribbons_trail")["nodes"].size());
        CHECK(anyContains(trp["notes"], "refraction is not built for a ribbon without a distortion texture"));
        const json& swp = planNamed(rx.meta, "M_FX_Ribbons_swing");
        CHECK(outputs(swp).count("MP_REFRACTION") == 1);
        CHECK(hasFeature(swp, "refraction"));
        const json& flp = planNamed(rx.meta, "M_FX_Ribbons_flash");
        CHECK(outputs(flp).count("MP_REFRACTION") == 1);
        CHECK(hasFeature(flp, "refraction"));
    }
    // The generated import script builds the ribbon material with the usage flag (stub 'unreal' module).
    if (!havePython()) {
        MESSAGE("python3 not found: skipping the stub run");
        return;
    }
    const std::string py = buildUnrealImportScript(x.manifest);
    const std::string script = (fs::path(x.dir) / "import_to_unreal.py").string();
    std::ofstream(script, std::ios::binary) << py;
    REQUIRE(std::system(("python3 -I -m py_compile \"" + script + "\"").c_str()) == 0);
    const std::string planFile = (fs::path(x.dir) / "plan.json").string();
    std::ofstream(planFile) << tr.dump();
    const std::string driver = (fs::path(x.dir) / "driver.py").string();
    std::ofstream(driver) << R"PY(
import sys, types, json
unreal = types.ModuleType("unreal")
class Meta(type):
    def __getattr__(cls, n):
        if n.startswith("__"): raise AttributeError(n)
        return cls.__name__ + "." + n
def anyclass(n): return Meta(n, (), {})
def module_getattr(n):
    if n.startswith("__"): raise AttributeError(n)
    return anyclass(n)
unreal.__getattr__ = module_getattr
class Obj:
    def __init__(self, cls=None): self.props = {}; self.cls = cls
    def set_editor_property(self, k, v): self.props[k] = v
    def get_name(self): return "obj"
mat = Obj()
class Lib:
    @staticmethod
    def delete_all_material_expressions(m): pass
    @staticmethod
    def create_material_expression(m, cls, x, y): return Obj(cls)
    @staticmethod
    def connect_material_expressions(a, ao, b, bi): return True
    @staticmethod
    def connect_material_property(a, ao, p): return True
    @staticmethod
    def layout_material_expressions(m): pass
    @staticmethod
    def recompile_material(m): pass
class Tools:
    def create_asset(self, name, dest, cls, factory): return mat
class LinearColor:
    def __init__(self, *a): self.a = a
unreal.MaterialEditingLibrary = Lib
unreal.MaterialFactoryNew = lambda: None
unreal.Material = object
unreal.LinearColor = LinearColor
unreal.AssetToolsHelpers = types.SimpleNamespace(get_asset_tools=lambda: Tools())
unreal.EditorAssetLibrary = types.SimpleNamespace(does_asset_exist=lambda p: False, save_loaded_asset=lambda o, f: True)
unreal.log = unreal.log_warning = unreal.log_error = lambda m: None
sys.modules["unreal"] = unreal
g = {"__name__": "vfx_import", "__file__": sys.argv[1]}
exec(compile(open(sys.argv[1]).read(), sys.argv[1], "exec"), g)
plan = json.load(open(sys.argv[2]))
m, problems = g["create_effect_material"](plan, "/Game/Test", {})
print(json.dumps({"props": {k: v for k, v in m.props.items() if isinstance(v, bool)}, "problems": problems}))
)PY";
    const std::string out = (fs::path(x.dir) / "out.json").string();
    REQUIRE(std::system(("python3 -I \"" + driver + "\" \"" + script + "\" \"" + planFile + "\" > \"" + out + "\"").c_str()) == 0);
    const json r = json::parse(readText(out));
    CHECK(r["props"]["used_with_niagara_ribbons"] == true);
    CHECK(r["props"]["used_with_beam_trails"] == true);
    CHECK_MESSAGE(r["problems"].empty(), r["problems"].dump());
}

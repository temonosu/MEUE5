// out.vat fluid mode (changing topology baked as a fixed-size triangle soup).
// Spec: docs/spec/20-liquids.md §4 REQ-LIQUID-030 (the soft / rigid modes are covered by test_export.cpp).
#include "test_util.h"

#include "core/image_io.h"
#include "export/export.h"

#include <filesystem>
#include <fstream>
#include <sstream>

#ifdef __APPLE__
#include <mach/mach.h>
#endif

using namespace vfxtest;
namespace fs = std::filesystem;

namespace {

// test.fluidmesh: a wavy strip of (1 + frame * grow) quads = 2 + 2 * frame * grow triangles, with Cd.
struct RegisterVatFluidTestNodes {
    RegisterVatFluidTestNodes() {
        NodeTypeDef d;
        d.name = "test.fluidmesh";
        d.outputs = {geoOut()};
        d.time = TimeBehavior::Dependent;
        d.params = {P::Int("grow", 1), P::Int("base", 1), P::Float("scale", 1.0), P::Float("shift", 0.0)};
        d.cook = [](CookContext& ctx) {
            const int f = (int)std::lround(ctx.frame());
            const int cols = ctx.i("base") + f * ctx.i("grow");
            const float sc = ctx.f("scale"), shift = ctx.f("shift");
            auto g = std::make_shared<Geometry>();
            Attribute& cd = g->points.addFloat("Cd", 3);
            for (int c = 0; c <= cols; ++c)
                for (int r = 0; r < 2; ++r) {
                    const float x = (float)c / (float)cols;
                    const int i = g->addPoint(Vec3(x * sc - 0.3f + shift, (0.2f + 0.1f * std::sin(6 * x + f)) * sc, (r * 0.5f + 0.05f * f) * sc));
                    cd.resize(g->pointCount());
                    cd.setVec3((size_t)i, Vec3(x, 0.25f + 0.5f * r, 0.1f * (f % 10)));
                }
            for (int c = 0; c < cols; ++c) g->addQuad(2 * c, 2 * c + 1, 2 * c + 3, 2 * c + 2);
            ctx.setOutput(g);
        };
        NodeRegistry::instance().add(d);
    }
} registerVatFluidTestNodes;

// Physical memory footprint of the process in bytes (0 where it is not available).
size_t currentFootprint() {
#ifdef __APPLE__
    task_vm_info_data_t info;
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &count) == KERN_SUCCESS) return (size_t)info.phys_footprint;
#endif
    return 0;
}

std::string freshVatDir(const std::string& name) {
    const fs::path p = fs::temp_directory_path() / "vfxtool_vat_fluid_tests" / name;
    fs::remove_all(p);
    fs::create_directories(p);
    return p.string();
}

ExportSink exportNode(TestGraph& t, const Node& n, const std::string& dir) {
    ExportSink s;
    s.directory = dir;
    t.eval.runExport(n.id, 0, s);
    return s;
}

const ExportedFile* findKind(const ExportSink& s, const std::string& kind, const std::string& role = "") {
    for (const ExportedFile& f : s.files)
        if (f.kind == kind && (role.empty() || f.meta.value("role", "") == role)) return &f;
    return nullptr;
}

std::string readText(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

// Source triangles (UE cm) of a frame in the order the exporter uses (triangleVertices).
std::vector<Vec3> sourceTriangles(TestGraph& t, const Node& src, double frame) {
    GeometryPtr g = t.geo(src, frame);
    std::vector<int32_t> tv;
    g->triangleVertices(tv);
    std::vector<Vec3> out;
    for (int32_t v : tv) out.push_back(toUnrealPosition(g->P((size_t)g->vertexPoint[(size_t)v])));
    return out;
}

void checkRoundTrip(const std::string& format, float tol, double shift = 0) {
    CAPTURE(format);
    CAPTURE(shift);
    TestGraph t;
    Node& src = t.add("test.fluidmesh", {{"grow", 2}, {"base", 1}, {"scale", 2.0}, {"shift", shift}});
    Node& vat = t.add("out.vat", {{"name", "splash"}, {"mode", "fluid"}, {"start_frame", 0}, {"end_frame", 5}, {"max_width", 16}, {"position_format", format}, {"colors", true}},
                      "out_vat_fluid");
    t.link(src, vat);
    const std::string dir = freshVatDir("roundtrip_" + format);
    ExportSink s = exportNode(t, vat, dir);
    const NodeStatus* st = t.eval.status(vat.id);
    CHECK((st == nullptr || st->warnings.empty()));

    // budget = largest frame: frame 5 has 1 + 5 * 2 = 11 quads = 22 triangles -> 66 vertices
    const int T = 22, V = 66, F = 6, W = 16, R = (V + W - 1) / W, H = F * R;
    const ExportedFile* vf = findKind(s, "vat");
    REQUIRE(vf);
    const json& m = vf->meta;
    CHECK(m["mode"] == "fluid");
    CHECK(m["frames"] == F);
    CHECK(m["width"] == W);
    CHECK(m["height"] == H);
    CHECK(m["rows_per_frame"] == R);
    CHECK(m["vertices"] == V);
    CHECK(m["triangles"] == T);
    CHECK(m["positions"] == "absolute");
    CHECK(m["normalized"] == (format == "png16"));
    CHECK(m["units"] == "cm");
    CHECK(m["space"] == "unreal");
    CHECK(m["name"] == "splash_VAT");
    CHECK(m["node"] == "out_vat_fluid");
    CHECK(m["decimated_frames"].empty());
    REQUIRE(m["triangles_per_frame"].size() == (size_t)F);
    for (int f = 0; f < F; ++f) CHECK(m["triangles_per_frame"][(size_t)f] == 2 + 4 * f);
    CHECK(m["files"]["color_texture"] == "T_splash_VAT_Col.png");
    CHECK(m["files"]["normal_texture"] == "T_splash_VAT_Nrm.png");
    CHECK(m["files"]["mesh"] == "SM_splash_VAT.glb");
    CHECK(m["bounds_min"].size() == 3);
    // the meta JSON on disk is the same description (without name / node / files)
    const json disk = json::parse(readText(vf->path));
    CHECK(disk["mode"] == "fluid");
    CHECK(disk["triangles_per_frame"] == m["triangles_per_frame"]);
    CHECK(disk["hlsl"] == "splash_VAT.ush");
    const std::string hlsl = readText((fs::path(dir) / "splash_VAT.ush").string());
    CHECK(hlsl.find("return p - LocalPos;") != std::string::npos);
    CHECK(hlsl.find("p += PositionOffset;") != std::string::npos);
    REQUIRE(m["position_offset"].size() == 3);
    const Vec3 offset(m["position_offset"][0].get<float>(), m["position_offset"][1].get<float>(), m["position_offset"][2].get<float>());
    CHECK(hlsl.find("RowsPerFrame = " + std::to_string(R)) != std::string::npos);

    // textures
    const ExportedFile* pf = findKind(s, "texture", "vat_position");
    REQUIRE(pf);
    CHECK(pf->meta["filter"] == "nearest");
    CHECK(pf->meta["srgb"] == false);
    CHECK(pf->meta["mipmaps"] == false);
    CHECK(pf->meta["lod_group"] == "16bit_data");
    auto pos = loadImageFile(pf->path, false);
    REQUIRE(pos);
    CHECK(pos->width == W);
    CHECK(pos->height == H);
    const float pmin = m["position_min"], pmax = m["position_max"];
    auto decode = [&](int f, int i) {
        Vec3 q = pos->at(i % W, f * R + i / W).xyz();
        if (format == "png16") q = Vec3(pmin) + q * (pmax - pmin);
        return q + offset; // both formats are relative to the centre of the animation bounds
    };
    for (int f = 0; f < F; ++f) {
        CAPTURE(f);
        const std::vector<Vec3> ref = sourceTriangles(t, src, f);
        REQUIRE(ref.size() == (size_t)(3 * (2 + 4 * f)));
        float worst = 0;
        for (size_t i = 0; i < ref.size(); ++i) worst = std::max(worst, length(decode(f, (int)i) - ref[i]));
        CHECK(worst <= tol);
        // unused slots collapse to a single point (zero area)
        for (int tr = (int)ref.size() / 3; tr < T; ++tr) {
            const Vec3 a = decode(f, 3 * tr), b = decode(f, 3 * tr + 1), c = decode(f, 3 * tr + 2);
            CHECK(length(cross(b - a, c - a)) < 1e-6f);
            CHECK(length(b - a) < 1e-4f);
        }
    }
    // colour texture holds Cd of the source points
    const ExportedFile* cf = findKind(s, "texture", "vat_color");
    REQUIRE(cf);
    auto col = loadImageFile(cf->path, false);
    REQUIRE(col);
    GeometryPtr g3 = t.geo(src, 3);
    std::vector<int32_t> tv;
    g3->triangleVertices(tv);
    for (size_t i = 0; i < tv.size(); ++i) {
        const Vec3 want = g3->points.find("Cd")->getVec3((size_t)g3->vertexPoint[(size_t)tv[i]]);
        const Vec4 got = col->at((int)(i % W), 3 * R + (int)(i / W));
        CHECK(length(got.xyz() - want) < 1.5f / 255.0f);
        CHECK(got.w == doctest::Approx(1.0f));
    }
    // normals: alpha 1, unit length after decoding
    const ExportedFile* nf = findKind(s, "texture", "vat_normal");
    REQUIRE(nf);
    auto nrm = loadImageFile(nf->path, false);
    REQUIRE(nrm);
    const Vec3 n0 = nrm->at(0, 0).xyz() * 2.0f - Vec3(1.0f);
    CHECK(length(n0) == doctest::Approx(1.0f).epsilon(0.02));
    CHECK(nrm->at(0, 0).w == doctest::Approx(1.0f));

    // rest mesh: T separate triangles with the uv2 lookup at texel centres of the frame-0 rows
    const ExportedFile* mf = findKind(s, "mesh");
    REQUIRE(mf);
    CHECK(mf->meta["vertices"] == V);
    CHECK(mf->meta["triangles"] == T);
    CHECK(mf->meta["vat"] == true);
    CHECK(mf->meta["vat_mode"] == "fluid");
    CHECK(mf->meta["vat_uv_channel"] == 1);
    CHECK(mf->meta["vat_bounds_max"].size() == 3);
    CHECK(fs::file_size(mf->path) > (size_t)V * 8);
}

} // namespace

TEST_CASE("REQ-LIQUID-030: fluid VAT decodes back to the source triangles (exr16 and png16)") {
    // exr16 stores half-float centimetres relative to the bounds centre: a ~200 cm liquid keeps ~0.06 cm
    checkRoundTrip("exr16", 0.2f);
    // png16 normalises by position_min / max: 1/65535 of the range
    checkRoundTrip("png16", 0.02f);
}

TEST_CASE("REQ-LIQUID-030: fluid VAT triangle budget, texture limit and errors") {
    TestGraph t;
    Node& src = t.add("test.fluidmesh", {{"grow", 20}, {"base", 1}});
    // budget below the larger frames: decimated with a warning, never above the budget
    Node& vat = t.add("out.vat", {{"name", "budget"}, {"mode", "fluid"}, {"start_frame", 0}, {"end_frame", 4}, {"max_triangles", 60}});
    t.link(src, vat);
    ExportSink s = exportNode(t, vat, freshVatDir("budget"));
    const json& m = findKind(s, "vat")->meta;
    CHECK(m["triangles"] == 60);
    CHECK(m["vertices"] == 180);
    for (const auto& n : m["triangles_per_frame"]) CHECK(n.get<int>() <= 60);
    CHECK(m["triangles_per_frame"][0] == 2);
    CHECK(m["decimated_frames"].size() >= 2);
    const NodeStatus* st = t.eval.status(vat.id);
    REQUIRE(st);
    bool warned = false;
    for (const std::string& w : st->warnings) warned = warned || w.find("decimated") != std::string::npos;
    CHECK(warned);

    // texture height limit: 3 texels wide x 4 frames -> at most 2048 triangles per frame
    Node& big = t.add("test.fluidmesh", {{"grow", 0}, {"base", 1500}}); // 3000 triangles
    Node& vat2 = t.add("out.vat", {{"name", "tall"}, {"mode", "fluid"}, {"start_frame", 0}, {"end_frame", 3}, {"max_width", 3}});
    t.link(big, vat2);
    ExportSink s2 = exportNode(t, vat2, freshVatDir("tall"));
    const json& m2 = findKind(s2, "vat")->meta;
    CHECK(m2["triangles"] == 2048);
    CHECK(m2["height"].get<int>() <= 8192);
    bool lowered = false;
    for (const std::string& w : t.eval.status(vat2.id)->warnings) lowered = lowered || w.find("budget is lowered") != std::string::npos;
    CHECK(lowered);

    // no triangles at all
    Node& line = t.add("test.fluidmesh", {{"grow", 0}, {"base", 0}});
    Node& vat3 = t.add("out.vat", {{"name", "none"}, {"mode", "fluid"}, {"start_frame", 0}, {"end_frame", 1}});
    t.link(line, vat3);
    ExportSink s3;
    s3.directory = freshVatDir("none");
    std::string err;
    try {
        t.eval.runExport(vat3.id, 0, s3);
    } catch (const CookError& e) {
        err = e.what();
    }
    CHECK(err.find("no triangles") != std::string::npos);
}

TEST_CASE("REQ-LIQUID-030: fluid VAT exr16 keeps its precision far from the origin and warns or fails when half floats cannot hold the liquid") {
    // Before the fix exr16 stored absolute positions: 3.4 cm error at 100 m, 15 cm at 400 m and saturation
    // (45 m error) at 700 m, without a warning.
    for (double shift : {100.0, 700.0, 5000.0}) checkRoundTrip("exr16", 0.2f, shift);
    checkRoundTrip("png16", 0.02f, 700.0);
    // a liquid wider than ~41 m (2048 cm from its centre) keeps less than 1 cm: warning
    {
        TestGraph t;
        Node& src = t.add("test.fluidmesh", {{"grow", 1}, {"base", 1}, {"scale", 60.0}});
        Node& vat = t.add("out.vat", {{"name", "wide"}, {"mode", "fluid"}, {"start_frame", 0}, {"end_frame", 1}});
        t.link(src, vat);
        exportNode(t, vat, freshVatDir("wide"));
        bool warned = false;
        for (const std::string& w : t.eval.status(vat.id)->warnings) warned = warned || w.find("png16") != std::string::npos;
        CHECK(warned);
    }
    // wider than half-float range: a clear error naming png16
    {
        TestGraph t;
        Node& src = t.add("test.fluidmesh", {{"grow", 1}, {"base", 1}, {"scale", 2000.0}});
        Node& vat = t.add("out.vat", {{"name", "huge"}, {"mode", "fluid"}, {"start_frame", 0}, {"end_frame", 1}});
        t.link(src, vat);
        ExportSink s;
        s.directory = freshVatDir("huge");
        std::string err;
        try {
            t.eval.runExport(vat.id, 0, s);
        } catch (const CookError& e) {
            err = e.what();
        }
        CHECK(err.find("png16") != std::string::npos);
    }
}

TEST_CASE("REQ-LIQUID-030: fluid VAT decimates every frame as soon as it is read (memory bounded by the budget)") {
    // Before the fix every frame's full triangle soup was kept until all frames were read: memory grew with
    // input triangles x frames (73 MB per frame for a 1M-triangle mesh with max_triangles 20000).
    // Counted by the soup size the exporter keeps: the number of decoded triangles per frame never exceeds the
    // budget, and the peak of memory growth during the frame loop stays well below the undecimated soups.
    TestGraph t;
    t.eval.setCacheLimit((size_t)16 << 20); // keep the evaluator's own geometry cache out of the measurement
    Node& src = t.add("test.fluidmesh", {{"grow", 0}, {"base", 60000}}); // 120000 triangles per frame
    const int F = 24;
    Node& vat = t.add("out.vat", {{"name", "mem"}, {"mode", "fluid"}, {"start_frame", 0}, {"end_frame", F - 1}, {"max_triangles", 500}, {"normals", false}});
    t.link(src, vat);
    ExportSink s;
    s.directory = freshVatDir("mem");
    size_t first = 0, peak = 0;
    s.progress = [&](float, const std::string&) {
        const size_t now = currentFootprint();
        if (!first) first = now;
        peak = std::max(peak, now);
    };
    t.eval.runExport(vat.id, 0, s);
    const json& m = findKind(s, "vat")->meta;
    CHECK(m["triangles"] == 500);
    CHECK(m["decimated_frames"].size() == (size_t)F);
    for (const auto& n : m["triangles_per_frame"]) CHECK(n.get<int>() <= 500);
    if (first) {
        const double grownMB = (double)(peak > first ? peak - first : 0) / 1048576.0;
        const double soupMB = (double)F * 120000.0 * 3 * 24 / 1048576.0; // what keeping every soup costs
        MESSAGE("fluid VAT frame loop: memory grew " << grownMB << " MB (undecimated soups: " << soupMB << " MB)");
        CHECK(grownMB < 0.5 * soupMB);
    }
}

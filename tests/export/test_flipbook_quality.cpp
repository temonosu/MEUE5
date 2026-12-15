// Tests for the flipbook quality options of out.flipbook / img.flipbook (docs/spec/10-export-ue5.md
// REQ-EXPORT-030..035, docs/spec/07-nodes-image.md REQ-IMG-075; design and motion-vector encoding in
// docs/spec/21-quality.md §7).
#include "test_util.h"

#include "core/image_io.h"
#include "export/export.h"

#include <cmath>
#include <filesystem>

using namespace vfxtest;
namespace fs = std::filesystem;

namespace {

std::string dirFor(const std::string& name) {
    const fs::path p = fs::temp_directory_path() / "vfxtool_flipbook_quality" / name;
    fs::remove_all(p);
    fs::create_directories(p);
    return p.string();
}

std::shared_ptr<Image> loadImage(const std::string& path) {
    std::string err;
    auto img = loadImageFile(path, false, &err);
    REQUIRE_MESSAGE(img, "cannot load " << path << ": " << err);
    return img;
}

ExportSink bake(TestGraph& t, const Node& n, const std::string& dir) {
    ExportSink s;
    s.directory = dir;
    t.eval.runExport(n.id, 0, s);
    return s;
}

const ExportedFile& fileWithRole(const ExportSink& s, const std::string& role) {
    for (const auto& f : s.files)
        if (f.meta.value("role", "") == role) return f;
    FAIL("no file with role " << role);
    return s.files[0];
}

// A white disk (radius r px) on transparent black, centred at (cx + speed * $F, cy).
Node& disk(TestGraph& t, int size, double r, double cx, double cy, double speed = 0) {
    const std::string code = "float dx = @x + 0.5 - (" + std::to_string(cx) + " + " + std::to_string(speed) + " * $F); float dy = @y + 0.5 - " +
                             std::to_string(cy) + "; float a = clamp(" + std::to_string(r) + " - sqrt(dx*dx + dy*dy) + 0.5, 0, 1); " +
                             "@C = set(a > 0 ? 1 : 0, a > 0 ? 1 : 0, a > 0 ? 1 : 0, a);";
    return t.add("img.wrangle", {{"width", size}, {"height", size}, {"code", code}});
}

} // namespace

TEST_CASE("REQ-EXPORT-030: supersample builds cells from an N x larger input with premultiplied filtering") {
    const std::string dir = dirFor("supersample");
    TestGraph t;
    Node& src = disk(t, 64, 20, 32, 32);
    Node& fb = t.add("out.flipbook", {{"name", "ss"}, {"columns", 2}, {"rows", 1}, {"format", "exr32"}, {"srgb", false}, {"supersample", 2}});
    t.link(src, fb);
    ExportSink s = bake(t, fb, dir);
    auto atlas = loadImage(fileWithRole(s, "color").path);
    REQUIRE(atlas->width == 64); // 2 cells of 32
    REQUIRE(atlas->height == 32);
    CHECK(fileWithRole(s, "color").meta["sub_uv"]["supersample"] == 2);
    // Edge texels keep the disk colour (white); only alpha is fractional. Coverage matches the disk area.
    double cover = 0;
    for (int y = 0; y < 32; ++y)
        for (int x = 0; x < 32; ++x) {
            const Vec4 c = atlas->at(x, y);
            cover += c.w;
            if (c.w > 0.01f) CHECK(c.x == doctest::Approx(1.0f).epsilon(1e-4));
        }
    CHECK(cover == doctest::Approx(kPi * 10 * 10).epsilon(0.03));
    // The same bake via cell_width (plain resize) darkens the anti-aliased edge: straight colour times coverage.
    Node& fb2 = t.add("out.flipbook", {{"name", "rs"}, {"columns", 2}, {"rows", 1}, {"format", "exr32"}, {"srgb", false}, {"cell_width", 32}, {"cell_height", 32}});
    t.link(src, fb2);
    const ExportSink s2 = bake(t, fb2, dir);
    auto plain = loadImage(fileWithRole(s2, "color").path);
    float darkest = 1;
    for (size_t i = 0; i < plain->pixelCount(); ++i)
        if (plain->data[i * 4 + 3] > 0.05f) darkest = std::min(darkest, plain->data[i * 4]);
    CHECK(darkest < 0.9f);
}

TEST_CASE("REQ-EXPORT-031: fit_to_content crops all frames with one rectangle recorded in the manifest") {
    const std::string dir = dirFor("fit");
    TestGraph t;
    Node& src = disk(t, 64, 6, 20, 30, 1.0); // a small disk moving right 1 px per frame (x 20 .. 23)
    Node& fb = t.add("out.flipbook", {{"name", "fit"}, {"columns", 2}, {"rows", 2}, {"format", "exr32"}, {"srgb", false}, {"fit_to_content", true}, {"fit_margin", 0.0},
                                      {"cell_width", 32}, {"cell_height", 32}});
    t.link(src, fb);
    ExportSink s = bake(t, fb, dir);
    const json& sub = fileWithRole(s, "color").meta["sub_uv"];
    REQUIRE(sub.contains("content_offset"));
    const double ox = sub["content_offset"][0], oy = sub["content_offset"][1], sx = sub["content_scale"][0], sy = sub["content_scale"][1];
    // Union of the disks: x 14 .. 29 (16 px), y 24 .. 36 (12 px) -> square crop of 16 px = 0.25 of the frame.
    CHECK(sx == doctest::Approx(0.25).epsilon(0.07));
    CHECK(sy == doctest::Approx(sx));
    auto atlas = loadImage(fileWithRole(s, "color").path);
    // Map the disk centre of frame 0 (20, 30) into cell 0 and check it is inside the disk there.
    const double cx = (20.0 / 64 - ox) / sx * 32, cy = (30.0 / 64 - oy) / sy * 32;
    CHECK(atlas->at((int)cx, (int)cy).w > 0.99f);
    // The content now covers a large part of the cell (cells are 32 px for a 16 px wide union).
    double cover = 0;
    for (int y = 0; y < 32; ++y)
        for (int x = 0; x < 32; ++x) cover += atlas->at(x, y).w;
    CHECK(cover / (32.0 * 32.0) > 0.35);
    // Old manifests are unchanged when the options are off.
    Node& plain = t.add("out.flipbook", {{"name", "plain"}, {"columns", 2}, {"rows", 2}});
    t.link(src, plain);
    const ExportSink ps = bake(t, plain, dir);
    const json m = fileWithRole(ps, "color").meta;
    CHECK(!m["sub_uv"].contains("content_offset"));
    CHECK(!m["sub_uv"].contains("frame_times"));
    CHECK(!m["sub_uv"].contains("premultiplied"));
    CHECK(!m.contains("emissive_scale"));
}

TEST_CASE("REQ-EXPORT-032: edge padding fills transparent colour; premultiply multiplies by alpha") {
    const std::string dir = dirFor("pad");
    TestGraph t;
    // Red square (alpha 1) in the middle of a transparent black 16 px frame.
    Node& src = t.add("img.wrangle", {{"width", 16}, {"height", 16}, {"code", "float in = (@x >= 6 && @x < 10 && @y >= 6 && @y < 10) ? 1 : 0; @C = set(in, 0.25 * in, 0, in);"}});
    Node& fb = t.add("out.flipbook", {{"name", "pad"}, {"columns", 1}, {"rows", 1}, {"format", "exr32"}, {"srgb", false}, {"edge_padding", true}});
    t.link(src, fb);
    ExportSink s = bake(t, fb, dir);
    auto a = loadImage(fileWithRole(s, "color").path);
    CHECK(fileWithRole(s, "color").meta["sub_uv"]["edge_padding"] == true);
    for (int y = 0; y < 16; ++y)
        for (int x = 0; x < 16; ++x) {
            const Vec4 c = a->at(x, y);
            CHECK(c.x == doctest::Approx(1.0f).epsilon(1e-4)); // every texel carries the visible colour
            CHECK(c.y == doctest::Approx(0.25f).epsilon(1e-4));
            const bool in = x >= 6 && x < 10 && y >= 6 && y < 10;
            CHECK(c.w == (in ? 1.0f : 0.0f)); // alpha untouched
        }
    t.set(fb, "premultiply", true);
    Node& half = t.add("img.wrangle", {{"width", 4}, {"height", 4}, {"code", "@C = set(0.8, 0.4, 0.2, 0.5);"}});
    t.link(half, fb);
    s = bake(t, fb, dir);
    auto p = loadImage(fileWithRole(s, "color").path);
    CHECK(fileWithRole(s, "color").meta["sub_uv"]["premultiplied"] == true);
    CHECK(p->at(1, 1).x == doctest::Approx(0.4f));
    CHECK(p->at(1, 1).y == doctest::Approx(0.2f));
    CHECK(p->at(1, 1).w == doctest::Approx(0.5f));
}

TEST_CASE("REQ-EXPORT-033: adaptive timing spends more cells where the image changes fast") {
    const std::string dir = dirFor("timing");
    TestGraph t;
    t.graph.settings.frameStart = 0;
    t.graph.settings.frameEnd = 63;
    // A disk that grows fast in the first 8 frames and then stays still.
    Node& src = t.add("img.wrangle", {{"width", 32}, {"height", 32},
                                       {"code", "float r = 2 + 12 * min($F, 8) / 8; float dx = @x - 16; float dy = @y - 16; float a = clamp(r - sqrt(dx*dx+dy*dy), 0, 1); @C = set(a, a, a, a);"}});
    Node& fb = t.add("out.flipbook", {{"name", "t"}, {"columns", 4}, {"rows", 4}, {"frame_step", 4}, {"timing", "adaptive"}});
    t.link(src, fb);
    ExportSink s = bake(t, fb, dir);
    const json& sub = fileWithRole(s, "color").meta["sub_uv"];
    REQUIRE(sub["timing"] == "adaptive");
    const json& ft = sub["frame_times"];
    REQUIRE(ft.size() == 16);
    CHECK(ft[0].get<double>() == 0);
    CHECK(ft[15].get<double>() == 60);
    int early = 0;
    for (size_t i = 0; i < ft.size(); ++i) {
        if (i > 0) CHECK(ft[i].get<double>() > ft[i - 1].get<double>());
        CHECK(ft[i].get<double>() == std::round(ft[i].get<double>())); // whole frames with frame_step >= 1
        early += ft[i].get<double>() <= 8;
    }
    CHECK(early >= 6); // uniform timing has 3 cells (0, 4, 8) in the first 8 frames
    // timing_strength 0 is uniform again.
    t.set(fb, "timing_strength", 0.0);
    const ExportSink us = bake(t, fb, dir);
    const json u = fileWithRole(us, "color").meta["sub_uv"]["frame_times"];
    for (size_t i = 0; i < u.size(); ++i) CHECK(u[i].get<double>() == 4.0 * i);
}

TEST_CASE("REQ-EXPORT-034: emissive_scale stores HDR values in 8-bit atlases") {
    const std::string dir = dirFor("emissive");
    TestGraph t;
    Node& src = t.add("img.wrangle", {{"width", 8}, {"height", 8}, {"code", "@C = set(4 * @uv.x, 1, 0.5, 1);"}});
    Node& fb = t.add("out.flipbook", {{"name", "hdr"}, {"columns", 1}, {"rows", 1}, {"srgb", false}, {"emissive_scale", 0.0}});
    t.link(src, fb);
    ExportSink s = bake(t, fb, dir);
    const json& m = fileWithRole(s, "color").meta;
    const float k = m["emissive_scale"].get<float>();
    CHECK(k == doctest::Approx(4.0f * 7.5f / 8.0f).epsilon(1e-3)); // brightest texel (uv.x of the last column)
    auto img = loadImage(fileWithRole(s, "color").path);
    for (int x = 0; x < 8; ++x) CHECK(img->at(x, 3).x * k == doctest::Approx(4.0f * (x + 0.5f) / 8.0f).epsilon(0.01));
    // A fixed scale divides by exactly that value.
    t.set(fb, "emissive_scale", 2.0);
    ExportSink s2 = bake(t, fb, dir);
    CHECK(fileWithRole(s2, "color").meta["emissive_scale"].get<float>() == 2.0f);
}

TEST_CASE("REQ-EXPORT-035: high-quality motion vectors measure a known motion accurately") {
    const std::string dir = dirFor("mv");
    TestGraph t;
    t.graph.settings.frameStart = 0;
    t.graph.settings.frameEnd = 15;
    // A textured blob moving (+1.5, +0.75) px per frame in a 48 px cell.
    const std::string code =
        "float dx = @x - (20 + 1.5 * $F); float dy = @y - (22 + 0.75 * $F); float e = exp(-(dx*dx + dy*dy) / 120);"
        "float v = 0.5 + 0.4 * sin(dx * 0.7) * cos(dy * 0.6); @C = set(v * e, v * e, v * e, e);";
    Node& src = t.add("img.wrangle", {{"width", 48}, {"height", 48}, {"code", code}});
    auto measure = [&](const std::string& quality, bool autoStrength, double& strength) {
        Node& fb = t.add("out.flipbook", {{"name", "mv_" + quality}, {"columns", 2}, {"rows", 1}, {"motion_vectors", true}, {"mv_quality", quality},
                                          {"mv_max_displacement", 0.1}, {"mv_auto_strength", autoStrength}});
        t.link(src, fb);
        ExportSink s = bake(t, fb, dir);
        const auto& f = fileWithRole(s, "motion_vector");
        strength = f.meta["motion_vector_strength"].get<double>();
        auto mv = loadImage(f.path);
        // Decode cell 0 (frame 0 -> 1): displacement px = (RG - 0.5) * 2 * strength * 48.
        double err = 0;
        int n = 0;
        for (int y = 0; y < 48; ++y)
            for (int x = 0; x < 48; ++x) {
                const double dx = x - 20, dy = y - 22;
                if (std::exp(-(dx * dx + dy * dy) / 120) < 0.5) continue;
                const Vec4 c = mv->at(x, y);
                const double ux = (c.x - 0.5) * 2 * strength * 48, uy = (c.y - 0.5) * 2 * strength * 48;
                err += std::hypot(ux - 1.5, uy - 0.75);
                ++n;
            }
        REQUIRE(n > 50);
        return err / n;
    };
    double s1 = 0, s2 = 0, s3 = 0;
    const double standard = measure("standard", false, s1);
    const double high = measure("high", false, s2);
    MESSAGE("mean end-point error: standard " << standard << " px, high " << high << " px (true motion 1.68 px)");
    CHECK(high < 0.25);
    CHECK(high < standard);
    const double autoErr = measure("high", true, s3);
    MESSAGE("auto strength " << s3 << ", error " << autoErr);
    CHECK(s3 < 0.1);  // tighter than the manual 0.1 (1.5 px of 48 = 0.031 UV)
    CHECK(s3 > 0.03);
    CHECK(autoErr < 0.25);
}

TEST_CASE("REQ-IMG-075: img.flipbook applies the same options as out.flipbook") {
    const std::string dir = dirFor("same");
    TestGraph t;
    t.graph.settings.frameStart = 0;
    t.graph.settings.frameEnd = 31;
    Node& src = disk(t, 32, 5, 10, 16, 0.5);
    std::initializer_list<std::pair<std::string, json>> opts = {{"columns", 3}, {"rows", 2}, {"supersample", 2}, {"fit_to_content", true}, {"edge_padding", true},
                                                                {"timing", "adaptive"}, {"frame_step", 2}};
    Node& img = t.add("img.flipbook", opts);
    Node& out = t.add("out.flipbook", opts);
    t.set(out, "name", "same");
    t.set(out, "format", "exr32");
    t.set(out, "srgb", false);
    t.link(src, img);
    t.link(src, out);
    ImagePtr a = t.image(img);
    const ExportSink sb = bake(t, out, dir);
    auto b = loadImage(fileWithRole(sb, "color").path);
    REQUIRE(a->width == b->width);
    REQUIRE(a->height == b->height);
    float worst = 0;
    for (size_t i = 0; i < a->data.size(); ++i) worst = std::max(worst, std::abs(a->data[i] - b->data[i]));
    CHECK(worst == 0.0f);
    // Cancellation stops the bake with an error.
    int calls = 0;
    t.eval.cancelCheck = [&] { return ++calls > 2; };
    t.set(img, "columns", 4);
    std::string err;
    try {
        t.image(img);
    } catch (const std::exception& e) {
        err = e.what();
    }
    CHECK(err.find("cancel") != std::string::npos);
}

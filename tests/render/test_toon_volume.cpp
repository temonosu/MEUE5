// Toon shading of the volume renderer: the ToonData G-buffer, the screen-space resolve, neutral defaults and
// the img.rendervolume toon parameters. Spec: docs/spec/25-toon.md §3 (REQ-TOON-010..012, 014).
#include "test_util.h"

#include "core/parallel.h"
#include "core/toon.h"
#include "render/render.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <set>
#include <tuple>

using namespace vfxtest;

namespace {

// toontest.density: sphere density (value inside r < 0.8) for node tests.
struct RegisterToonTestNodes {
    RegisterToonTestNodes() {
        NodeTypeDef d;
        d.name = "toontest.density";
        d.label = "Toon Test Density";
        d.category = "Test";
        d.description = "Sphere density volume for the toon render tests.";
        d.outputs = {volumeOut()};
        d.params = {P::Int("res", 24).hardRange(2, 64), P::Float("value", 1)};
        d.cook = [](CookContext& ctx) {
            const int n = ctx.i("res");
            auto v = std::make_shared<Volume>(n, n, n, 1, Vec3(-1), Vec3(1));
            for (int z = 0; z < n; ++z)
                for (int y = 0; y < n; ++y)
                    for (int x = 0; x < n; ++x) v->data[v->index(x, y, z)] = length(v->cellCenter(x, y, z)) < 0.8f ? ctx.f("value") : 0.0f;
            ctx.setOutput(v);
        };
        NodeRegistry::instance().add(d);
    }
} registerToonTestNodes;

// Density of spheres (centre, radius) with a soft edge of one voxel.
Volume spheres(int n, std::initializer_list<std::pair<Vec3, float>> s, float value = 1.0f) {
    Volume v(n, n, n, 1, Vec3(-1), Vec3(1));
    const float cell = 2.0f / n;
    for (int z = 0; z < n; ++z)
        for (int y = 0; y < n; ++y)
            for (int x = 0; x < n; ++x) {
                const Vec3 p = v.cellCenter(x, y, z);
                float d = 1e9f;
                for (const auto& [c, r] : s) d = std::min(d, length(p - c) - r);
                v.data[v.index(x, y, z)] = value * saturate(0.5f - d / cell);
            }
    return v;
}

VolumeRenderOptions base(int w = 96, int h = 96) {
    VolumeRenderOptions o;
    o.width = w;
    o.height = h;
    o.camera.yaw = 0;
    o.camera.pitch = 0;
    o.densityScale = 20;
    return o;
}

VolumeRenderOptions toonOpts(int w = 96, int h = 96) {
    VolumeRenderOptions o = base(w, h);
    o.lightDir = Vec3(-1, -0.2f, 0); // light from +x (camera right)
    o.toon.enabled = true;
    o.toon.outlineWidth = 0;
    o.toon.innerLineWidth = 0;
    return o;
}

bool sameBits(const Image& a, const Image& b) {
    return a.width == b.width && a.height == b.height && std::memcmp(a.data.data(), b.data.data(), a.data.size() * sizeof(float)) == 0;
}
using Rgb = std::tuple<float, float, float>;
// Colour rounded to 1e-4 (lerp toward the line colour from different bands may differ in the last bit).
Rgb rgb(Vec4 c) { return {std::round(c.x * 1e4f), std::round(c.y * 1e4f), std::round(c.z * 1e4f)}; }
bool near(Vec4 c, Vec3 r, float eps = 1e-5f) { return std::abs(c.x - r.x) < eps && std::abs(c.y - r.y) < eps && std::abs(c.z - r.z) < eps; }
bool transparentNeighbour(const Image& im, int x, int y) {
    const int d[4][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}};
    for (auto& o : d) {
        const int xx = x + o[0], yy = y + o[1];
        if (xx < 0 || yy < 0 || xx >= im.width || yy >= im.height) continue;
        if (im.at(xx, yy).w < 0.5f) return true;
    }
    return false;
}

} // namespace

TEST_CASE("REQ-TOON-010: ToonData G-buffer: light, opacity, heat and depth") {
    const Volume s = spheres(32, {{Vec3(0), 0.7f}});
    VolumeRenderOptions o = base();
    o.lightDir = Vec3(-1, 0, 0); // light from +x: the right half is lit
    o.output = VolumeOutput::ToonData;
    const auto g = renderVolumeCpu(s, o);
    o.output = VolumeOutput::Alpha;
    const auto a = renderVolumeCpu(s, o);
    REQUIRE(g->width == 96);
    double litL = 0, litR = 0;
    int nL = 0, nR = 0;
    for (int y = 0; y < g->height; ++y)
        for (int x = 0; x < g->width; ++x) {
            const Vec4 c = g->at(x, y);
            for (int k = 0; k < 4; ++k) {
                CHECK(c[k] >= 0.0f);
                CHECK(c[k] <= 1.0f);
            }
            CHECK(std::abs(c.y - a->at(x, y).w) < 1e-5f);
            CHECK(c.z == 0.0f); // no temperature
            if (c.y < 1e-6f) CHECK(c.w == 1.0f); // no hit
            if (c.y > 0.9f) {
                if (x < g->width / 2) { litL += c.x; ++nL; }
                else { litR += c.x; ++nR; }
            }
        }
    REQUIRE(nL > 50);
    REQUIRE(nR > 50);
    CHECK(litR / nR > litL / nL + 0.2);
    // Depth: the sphere's centre is nearer than its rim.
    const float zc = g->at(48, 48).w;
    float zEdge = 0;
    for (int x = 48; x < 96; ++x)
        if (g->at(x, 48).y > 0.6f) zEdge = g->at(x, 48).w;
    CHECK(zc < zEdge);
    CHECK(zc > 0.0f);
    // Heat only where the temperature is.
    Volume temp(32, 32, 32, 1, Vec3(-1), Vec3(1));
    for (int z = 0; z < 32; ++z)
        for (int y = 0; y < 32; ++y)
            for (int x = 0; x < 32; ++x) temp.data[temp.index(x, y, z)] = temp.cellCenter(x, y, z).x > 0.2f ? 1.0f : 0.0f;
    o.output = VolumeOutput::ToonData;
    o.temperature = &temp;
    const auto gh = renderVolumeCpu(s, o);
    int hot = 0;
    for (int y = 0; y < 96; ++y)
        for (int x = 0; x < 96; ++x) {
            const float b = gh->at(x, y).z;
            if ((x + 0.5f) / 96.0f < 0.5f) CHECK(b == 0.0f); // the left half never meets temperature > 0
            hot += b > 0.1f ? 1 : 0;
        }
    CHECK(hot > 100);
    // Thread count independence.
    setParallelThreadLimit(1);
    const auto g1 = renderVolumeCpu(s, o);
    setParallelThreadLimit(0);
    CHECK(sameBits(*g1, *gh));
}

TEST_CASE("REQ-TOON-011: the toon resolve: bands, hard alpha, outline, inner lines, fire, background, alpha") {
    const Volume s = spheres(40, {{Vec3(0), 0.7f}});
    VolumeRenderOptions o = toonOpts();
    o.toon.bands = 3;
    auto img = renderVolume(s, o);
    std::set<Rgb> colours;
    int opaque = 0;
    for (int y = 0; y < img->height; ++y)
        for (int x = 0; x < img->width; ++x) {
            const Vec4 c = img->at(x, y);
            CHECK((c.w == 0.0f || c.w == 1.0f));
            if (c.w == 1.0f) { colours.insert(rgb(c)); ++opaque; }
        }
    CHECK(opaque > 1000);
    CHECK(colours.size() >= 2);
    CHECK(colours.size() <= 3);

    // Outline 1: every opaque pixel touching transparency is exactly the line colour.
    o.toon.outlineWidth = 1;
    o.toon.lineColor = Vec4(0.9f, 0.1f, 0.2f, 1);
    img = renderVolume(s, o);
    int ring = 0;
    std::set<Rgb> all;
    for (int y = 0; y < img->height; ++y)
        for (int x = 0; x < img->width; ++x) {
            const Vec4 c = img->at(x, y);
            if (c.w < 0.5f) continue;
            all.insert(rgb(c));
            if (transparentNeighbour(*img, x, y)) {
                CHECK(near(c, Vec3(0.9f, 0.1f, 0.2f)));
                ++ring;
            }
        }
    CHECK(ring > 50);
    // Interior bands + the line + anti-aliased diagonal ring colours (line mixed into each band).
    CHECK(all.size() <= 3 + 1 + 3);
    // Outside outline grows the alpha.
    o.toon.outlineOutside = true;
    o.toon.outlineWidth = 2;
    const auto outside = renderVolume(s, o);
    o.toon.outlineWidth = 0;
    const auto none = renderVolume(s, o);
    int aOut = 0, aNone = 0;
    for (size_t i = 0; i < none->pixelCount(); ++i) {
        aOut += outside->data[i * 4 + 3] > 0 ? 1 : 0;
        aNone += none->data[i * 4 + 3] > 0 ? 1 : 0;
    }
    CHECK(aOut > aNone + 100);

    // Inner lines: a near sphere in front of a far one; line pixels away from the silhouette lie on the far sphere.
    const Volume two = spheres(48, {{Vec3(-0.25f, 0, 0.45f), 0.38f}, {Vec3(0.25f, 0.1f, -0.4f), 0.5f}});
    VolumeRenderOptions t = toonOpts();
    t.toon.innerLineWidth = 1;
    t.toon.lineColor = Vec4(1, 0, 1, 1);
    t.toon.bands = 1; // one flat colour: every magenta pixel is a line
    const auto ti = renderVolume(two, t);
    t.output = VolumeOutput::ToonData;
    const auto td = renderVolume(two, t);
    float zNear = 1.0f;
    for (size_t i = 0; i < td->pixelCount(); ++i) zNear = std::min(zNear, td->data[i * 4 + 3]);
    int inner = 0;
    for (int y = 0; y < ti->height; ++y)
        for (int x = 0; x < ti->width; ++x) {
            const Vec4 c = ti->at(x, y);
            if (c.w < 0.5f || !near(c, Vec3(1, 0, 1)) || transparentNeighbour(*ti, x, y)) continue;
            ++inner;
            // Far sphere: clearly deeper than the near sphere's front.
            CHECK(td->at(x, y).w > zNear + 0.1f);
        }
    CHECK(inner > 5);

    // Fire bands: bands 1 (flat light colour), emission bands 4 -> at most 3 fire colours, the hot centre = ramp(1).
    Volume temp(40, 40, 40, 1, Vec3(-1), Vec3(1));
    for (int z = 0; z < 40; ++z)
        for (int y = 0; y < 40; ++y)
            for (int x = 0; x < 40; ++x) temp.data[temp.index(x, y, z)] = length(temp.cellCenter(x, y, z)) < 0.75f ? 3.0f : 0.0f;
    const Ramp eramp = Ramp::colorKeys({{0, Vec4(0.2f, 0, 0, 1)}, {0.5f, Vec4(1, 0.4f, 0, 1)}, {1, Vec4(1, 1, 0.6f, 1)}});
    VolumeRenderOptions f = toonOpts();
    f.temperature = &temp;
    f.emissionRamp = &eramp;
    f.toon.bands = 1;
    f.toon.emissionBands = 4;
    const auto fi = renderVolume(s, f);
    std::set<Rgb> fc;
    for (size_t i = 0; i < fi->pixelCount(); ++i)
        if (fi->data[i * 4 + 3] > 0.5f) fc.insert(rgb(Vec4(fi->data[i * 4], fi->data[i * 4 + 1], fi->data[i * 4 + 2], 1)));
    CHECK(fc.size() <= 4); // the flat light colour + at most 3 fire colours
    CHECK(fc.size() >= 2);
    CHECK(near(fi->at(48, 48), Vec3(1, 1, 0.6f)));

    // Opaque background: every pixel is opaque; alpha output = the toon alpha.
    VolumeRenderOptions b = toonOpts();
    b.background = Vec4(0.1f, 0.2f, 0.3f, 1);
    const auto bi = renderVolume(s, b);
    for (size_t i = 0; i < bi->pixelCount(); ++i) CHECK(bi->data[i * 4 + 3] == 1.0f);
    CHECK(near(bi->at(0, 0), Vec3(0.1f, 0.2f, 0.3f)));
    b.background = Vec4(0, 0, 0, 0);
    b.toon.outlineWidth = 2;
    b.toon.outlineOutside = true;
    const auto beauty = renderVolume(s, b);
    b.output = VolumeOutput::Alpha;
    const auto alpha = renderVolume(s, b);
    for (size_t i = 0; i < alpha->pixelCount(); ++i) {
        CHECK(alpha->data[i * 4] == alpha->data[i * 4 + 3]);
        CHECK(alpha->data[i * 4 + 3] == doctest::Approx(beauty->data[i * 4 + 3]));
    }
}

TEST_CASE("REQ-TOON-012: toon options are neutral when disabled and ignored by six-way outputs") {
    const Volume s = spheres(32, {{Vec3(0.1f, 0, 0), 0.6f}});
    VolumeRenderOptions def = base();
    VolumeRenderOptions o = def;
    o.toon.bands = 7;
    o.toon.outlineWidth = 9;
    o.toon.innerLineWidth = 3;
    o.toon.rimWidth = 2;
    o.toon.smoothing = 4;
    o.toon.hardAlpha = false;
    CHECK(sameBits(*renderVolumeCpu(s, def), *renderVolumeCpu(s, o)));
    for (VolumeOutput m : {VolumeOutput::SixWayPositive, VolumeOutput::SixWayNegative}) {
        def.output = m;
        o.output = m;
        o.toon.enabled = true;
        CHECK(sameBits(*renderVolumeCpu(s, def), *renderVolumeCpu(s, o)));
    }
}

TEST_CASE("REQ-TOON-014: img.rendervolume toon parameters") {
    checkNodeMetadata("img.rendervolume");
    const NodeTypeDef* d = NodeRegistry::instance().find("img.rendervolume");
    REQUIRE(d);
    struct Expect { const char* name; double def; };
    const Expect nums[] = {{"toon_bands", 3}, {"toon_band_softness", 0}, {"toon_smoothing", 0}, {"toon_emission_bands", 4},
                           {"alpha_threshold", 0.5}, {"alpha_softness", 0}, {"outline_width", 1.5}, {"inner_line_width", 1},
                           {"line_depth_threshold", 0.08}, {"rim_width", 0}, {"rim_facing", 0.3}};
    for (const Expect& e : nums) {
        CAPTURE(e.name);
        const ParamDef* p = d->findParam(e.name);
        REQUIRE(p);
        CHECK(p->def[0] == doctest::Approx(e.def));
        CHECK(!p->help.empty());
        CHECK(p->visibleWhen == "shading==toon");
    }
    for (const char* n : {"shading", "toon_output", "toon_ramp", "opacity_mode", "outline_position", "line_color", "rim_color"}) {
        CAPTURE(n);
        const ParamDef* p = d->findParam(n);
        REQUIRE(p);
        CHECK(!p->help.empty());
    }
    CHECK(d->findParam("shading")->defString == "realistic");
    CHECK(d->findParam("opacity_mode")->defString == "hard");
    CHECK(d->findParam("outline_position")->defString == "inside");
    const ParamDef* out = d->findParam("toon_output");
    REQUIRE(out);
    CHECK(out->defString == "shaded");
    CHECK(std::find(out->menu.begin(), out->menu.end(), "data") != out->menu.end());

    TestGraph t;
    Node& den = t.add("toontest.density", {{"res", 24}});
    Node& r = t.add("img.rendervolume", {{"width", 64}, {"height", 64}, {"density_scale", 20}});
    t.link(den, r);
    const auto real = t.image(r);
    t.set(r, "shading", "toon");
    const auto toon = t.image(r);
    bool differs = false;
    for (size_t i = 0; i < real->data.size() && !differs; ++i) differs = real->data[i] != toon->data[i];
    CHECK(differs);
    for (size_t i = 0; i < toon->pixelCount(); ++i) CHECK((toon->data[i * 4 + 3] == 0.0f || toon->data[i * 4 + 3] == 1.0f));
    t.set(r, "toon_output", "data");
    const auto data = t.image(r);
    CHECK(data->at(32, 32).y > 0.9f);
    CHECK(data->at(0, 0).w == 1.0f);
    t.set(r, "toon_output", "shaded");
    // Six-way + toon warns.
    t.set(r, "output", "sixway_positive");
    t.image(r);
    const NodeStatus* st = t.eval.status(r.id);
    REQUIRE(st);
    bool warned = false;
    for (const std::string& w : st->warnings) warned = warned || w.find("six-way") != std::string::npos;
    CHECK(warned);
}

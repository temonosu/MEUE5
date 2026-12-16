// Toon recipes (toon_smoke_puff, toon_explosion_flipbook, anime_fire_loop). Spec: docs/spec/25-toon.md §6
// (REQ-TOON-050..053). REQ-SESSION-008 already applies, cooks and exports every recipe; these tests check the look.
#include "session_test_util.h"

#include "core/image.h"
#include "core/volume.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>

using namespace sessiontest;

namespace {

// Applies a recipe, shrinks the display render (the look is resolution independent up to the line widths).
void applySmall(Session& s, const std::string& recipe, int width, int height) {
    run(s, "apply_recipe", {{"name", recipe}});
    const Node* dn = s.graph().find(s.graph().displayNode);
    REQUIRE(dn != nullptr);
    const std::string display = dn->name;
    run(s, "set_params", {{"node", display}, {"params", {{"width", width}, {"height", height}, {"outline_width", 1.5}, {"inner_line_width", 1}}}});
}

ImagePtr cookDisplay(Session& s, double frame) {
    const Node* n = s.graph().find(s.graph().displayNode);
    REQUIRE(n != nullptr);
    DataPtr d = s.evaluator().cook(n->id, 0, frame);
    REQUIRE(d->type() == DataType::Image);
    return std::static_pointer_cast<const Image>(d);
}

struct Look {
    double hardAlpha = 0;    // fraction of pixels with A in {0, 1}
    double opaque = 0;       // fraction with A = 1
    double topCoverage = 0;  // fraction of the opaque pixels covered by the k most common colours
};

Look measure(const Image& im, int k) {
    Look l;
    std::map<std::array<int, 3>, int> colours;
    size_t hard = 0, opaque = 0;
    for (size_t i = 0; i < im.pixelCount(); ++i) {
        const float a = im.data[i * 4 + 3];
        hard += (a == 0.0f || a == 1.0f) ? 1 : 0;
        if (a != 1.0f) continue;
        ++opaque;
        std::array<int, 3> key;
        for (int c = 0; c < 3; ++c) key[c] = (int)std::lround(im.data[i * 4 + c] * 255.0f);
        ++colours[key];
    }
    std::vector<int> counts;
    for (const auto& [key, n] : colours) counts.push_back(n);
    std::sort(counts.rbegin(), counts.rend());
    size_t top = 0;
    for (int i = 0; i < k && i < (int)counts.size(); ++i) top += (size_t)counts[(size_t)i];
    l.hardAlpha = (double)hard / (double)im.pixelCount();
    l.opaque = (double)opaque / (double)im.pixelCount();
    l.topCoverage = opaque ? (double)top / (double)opaque : 0;
    return l;
}

} // namespace

TEST_CASE("REQ-TOON-050: toon_smoke_puff renders flat cel bands with hard alpha") {
    Session s;
    applySmall(s, "toon_smoke_puff", 160, 160);
    for (double f : {8.0, 16.0}) {
        CAPTURE(f);
        const Look l = measure(*cookDisplay(s, f), 3 + 1); // 3 bands + the line colour
        CHECK(l.hardAlpha >= 0.97);
        CHECK(l.opaque > 0.08);
        CHECK(l.topCoverage >= 0.85);
    }
}

TEST_CASE("REQ-TOON-051: toon_explosion_flipbook has fire bands that cool into two-tone smoke") {
    Session s;
    applySmall(s, "toon_explosion_flipbook", 160, 160);
    const ImagePtr early = cookDisplay(s, 10), late = cookDisplay(s, 46);
    const Look le = measure(*early, 2 + 3 + 1), ll = measure(*late, 2 + 3 + 1); // 2 smoke bands + 3 fire colours + line
    CHECK(le.hardAlpha >= 0.97);
    CHECK(ll.hardAlpha >= 0.97);
    CHECK(le.topCoverage >= 0.85);
    CHECK(ll.topCoverage >= 0.85);
    // Early frames are mostly fire (bright, red > blue), late frames mostly dark smoke.
    auto meanOpaque = [](const Image& im) {
        Vec4 sum(0, 0, 0, 0);
        double n = 0;
        for (size_t i = 0; i < im.pixelCount(); ++i)
            if (im.data[i * 4 + 3] == 1.0f) {
                sum = sum + Vec4(im.data[i * 4], im.data[i * 4 + 1], im.data[i * 4 + 2], 1);
                ++n;
            }
        return n > 0 ? sum * (float)(1.0 / n) : sum;
    };
    const Vec4 me = meanOpaque(*early), ml = meanOpaque(*late);
    CHECK(me.x > 0.6f);
    CHECK(me.x > me.z * 2.0f);
    CHECK(ml.x < 0.25f);
}

TEST_CASE("REQ-TOON-052: anime_fire_loop loops exactly and stays cel-shaded") {
    Session s;
    applySmall(s, "anime_fire_loop", 120, 160);
    const Node* puffs = s.graph().findByName("puffs");
    REQUIRE(puffs != nullptr);
    const double start = s.graph().settings.frameStart;
    for (int out : {0, 1}) {
        CAPTURE(out);
        DataPtr a = s.evaluator().cook(puffs->id, out, start), b = s.evaluator().cook(puffs->id, out, start + 24),
                c = s.evaluator().cook(puffs->id, out, start + 12);
        const auto& va = std::static_pointer_cast<const Volume>(a)->data;
        const auto& vb = std::static_pointer_cast<const Volume>(b)->data;
        const auto& vc = std::static_pointer_cast<const Volume>(c)->data;
        REQUIRE(va.size() == vb.size());
        CHECK(std::memcmp(va.data(), vb.data(), va.size() * sizeof(float)) == 0);
        CHECK(std::memcmp(va.data(), vc.data(), va.size() * sizeof(float)) != 0);
    }
    const ImagePtr f0 = cookDisplay(s, start), f24 = cookDisplay(s, start + 24);
    CHECK(std::memcmp(f0->data.data(), f24->data.data(), f0->data.size() * sizeof(float)) == 0);
    const Look l = measure(*f0, 2 + 3 + 1);
    CHECK(l.hardAlpha >= 0.97);
    CHECK(l.topCoverage >= 0.85);
}

TEST_CASE("REQ-TOON-053: toon recipes export SubUV atlases with the documented layout") {
    struct Want {
        const char* recipe;
        const char* texture;
        int columns, rows;
        bool loop;
    };
    for (const Want& w : {Want{"toon_smoke_puff", "T_ToonPuff_SubUV4x4", 4, 4, false},
                          Want{"toon_explosion_flipbook", "T_ToonExplosion_SubUV8x4", 8, 4, false},
                          Want{"anime_fire_loop", "T_AnimeFire_SubUV6x4", 6, 4, true}}) {
        CAPTURE(w.recipe);
        Session s;
        applySmall(s, w.recipe, 64, 64);
        const fs::path dir = tempDir(std::string("toon_") + w.recipe);
        const json ex = run(s, "export_assets", {{"directory", dir.string()}});
        REQUIRE(ex["files"].size() == 1);
        std::ifstream mf(dir / "export_manifest.json");
        const json manifest = json::parse(mf);
        REQUIRE(manifest["files"].size() == 1);
        const json& meta = manifest["files"][0]["meta"];
        CHECK(meta["name"] == w.texture);
        CHECK(meta["sub_uv"]["columns"] == w.columns);
        CHECK(meta["sub_uv"]["rows"] == w.rows);
        CHECK(meta["sub_uv"]["loop"] == w.loop);
        CHECK(meta["sub_uv"]["edge_padding"] == true);
        CHECK(fs::exists(ex["files"][0]["path"].get<std::string>()));
    }
}

TEST_CASE("REQ-TOON-060: the workflows guide covers toon effects") {
    const std::string wf = Session::guide("workflows");
    for (const char* key : {"toon", "vol.puffs", "img.toon", "toon_smoke_puff", "toon_explosion_flipbook", "anime_fire_loop"})
        CHECK_MESSAGE(wf.find(key) != std::string::npos, key);
}

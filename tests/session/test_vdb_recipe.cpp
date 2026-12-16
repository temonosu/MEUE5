// The explosion_vdb recipe (docs/spec/22-vdb.md REQ-VDB-030): the explosion simulation exported with out.vdb.
#include "session_test_util.h"

#include "core/image_io.h"
#include "export/vdb.h"

using namespace sessiontest;

TEST_CASE("REQ-VDB-030: recipe explosion_vdb exports a decodable OpenVDB sequence") {
    CwdGuard guard;
    Session s;
    json r;
    REQUIRE_NOTHROW(r = run(s, "apply_recipe", {{"name", "explosion_vdb"}}));
    CHECK(r["export_nodes"] == json::array({"explosion_vdb_out"}));
    s.graph().settings.frameStart = 0;
    s.graph().settings.frameEnd = 5;
    s.graph().touch();
    REQUIRE_NOTHROW(run(s, "inspect_node", {{"node", r["display_node"].get<std::string>()}, {"frame", 3}}));
    const fs::path dir = tempDir("recipe_explosion_vdb");
    json ex;
    REQUIRE_NOTHROW(ex = run(s, "export_assets", {{"directory", dir.string()}}));
    const json manifest = json::parse(std::ifstream(dir / "export_manifest.json"));
    REQUIRE(manifest["files"].size() == 1);
    const json& entry = manifest["files"][0];
    CHECK(entry["kind"] == "sparse_volume");
    CHECK(entry["path"] == "VDB_Explosion/VDB_Explosion_0000.vdb");
    const json& meta = entry["meta"];
    CHECK(meta["frames"] == 6);
    CHECK(meta["svt_channels"] == json{{"density", "A.r"}, {"temperature", "B.r"}, {"flame", "B.g"}});
    CHECK(meta["svt_formats"] == json{{"A", "unorm8"}, {"B", "float16"}});
    CHECK(meta["material"]["name"] == "M_VDB_Explosion");
    REQUIRE(meta["sequence"].size() == 6);
    size_t middleActive = 0;
    for (size_t k = 0; k < 6; ++k) {
        const std::string rel = meta["sequence"][k].get<std::string>();
        CHECK(rel == "VDB_Explosion/VDB_Explosion_000" + std::to_string(k) + ".vdb");
        std::vector<uint8_t> bytes;
        REQUIRE(readFileBytes((dir / rel).string(), bytes));
        vdb::DecodedFile f;
        std::string err;
        REQUIRE_MESSAGE(vdb::decode(bytes.data(), bytes.size(), f, &err), err);
        REQUIRE(f.grids.size() == 3);
        CHECK(f.grids[0].name == "density");
        CHECK(f.grids[1].name == "temperature");
        CHECK(f.grids[2].name == "flame");
        for (const vdb::DecodedGrid& g : f.grids) CHECK(g.half);
        if (k == 3) middleActive = f.grids[0].active.size();
        // Stored density stays within UE's 8-bit 0-1 range.
        float maxDensity = 0;
        for (const auto& [ijk, v] : f.grids[0].active) maxDensity = std::max(maxDensity, v[0]);
        CHECK(maxDensity <= 1.0f + 1e-3f);
    }
    CHECK(middleActive > 1000);
    CHECK(meta["active_voxels_max"].get<size_t>() >= middleActive);
}

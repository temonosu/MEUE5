// Tests for vol.frommesh, geo.isosurface and geo.particlesurface. Spec: docs/spec/20-liquids.md §3
#include "liquid_test_util.h"

#include "core/hash.h"

#include <chrono>
#include <cmath>

using namespace vfxtest;
using namespace liquidtest;

namespace {

// test.liq_field: analytic scalar fields on a grid [-1,1]^3 (or shifted by `offset`).
//   shape 0 = sphere SDF (radius r), 1 = 0.5 - sdf (density-like, iso 0.5 = the sphere), 2 = random noise in [-1, 1]
// test.liq_points: a block of nx^3 points with spacing, pscale and v; or a single point (count 1).
struct RegisterLiquidMeshTestNodes {
    RegisterLiquidMeshTestNodes() {
        NodeRegistry& r = NodeRegistry::instance();
        {
            NodeTypeDef d;
            d.name = "test.liq_field";
            d.outputs = {volumeOut()};
            d.params = {P::Int("res", 48), P::Int("shape", 0), P::Float("r", 0.6), P::Vec3("offset", 0, 0, 0)};
            d.cook = [](CookContext& ctx) {
                const int n = ctx.i("res");
                const Vec3 off = ctx.v3("offset");
                auto v = std::make_shared<Volume>(n, n, n, 1, Vec3(-1) + off, Vec3(1) + off);
                const float r = ctx.f("r");
                const int shape = ctx.i("shape");
                for (int z = 0; z < n; ++z)
                    for (int y = 0; y < n; ++y)
                        for (int x = 0; x < n; ++x) {
                            const float sdf = length(v->cellCenter(x, y, z)) - r;
                            float val = sdf;
                            if (shape == 1) val = 0.5f - sdf;
                            if (shape == 2) val = hashToFloat(hash3(x, y, z, 7)) * 2 - 1;
                            v->data[v->index(x, y, z)] = val;
                        }
                ctx.setOutput(v);
            };
            r.add(d);
        }
        {
            NodeTypeDef d;
            d.name = "test.liq_points";
            d.outputs = {geoOut()};
            d.params = {P::Int("count", 10), P::Float("spacing", 0.05), P::Float("pscale", 0.025), P::Bool("with_pscale", true), P::Vec3("v", 0, 0, 0)};
            d.cook = [](CookContext& ctx) {
                auto g = std::make_shared<Geometry>();
                const int n = ctx.i("count");
                const float sp = ctx.f("spacing");
                if (n == 1) g->addPoint(Vec3(0.1f, 0.2f, -0.1f));
                else
                    for (int z = 0; z < n; ++z)
                        for (int y = 0; y < n; ++y)
                            for (int x = 0; x < n; ++x) g->addPoint(Vec3((x - (n - 1) * 0.5f) * sp, (y - (n - 1) * 0.5f) * sp, (z - (n - 1) * 0.5f) * sp));
                if (ctx.b("with_pscale")) g->points.addFloat("pscale", 1, ctx.f("pscale"));
                Attribute& v = g->points.addFloat("v", 3);
                for (size_t i = 0; i < g->pointCount(); ++i) v.setVec3(i, ctx.v3("v"));
                ctx.setOutput(g);
            };
            r.add(d);
        }
    }
} registerLiquidMeshTestNodes;

float boxSdf(Vec3 p, Vec3 half) {
    const Vec3 q(std::abs(p.x) - half.x, std::abs(p.y) - half.y, std::abs(p.z) - half.z);
    const Vec3 qp = vmax(q, Vec3(0));
    return length(qp) + std::min(std::max(q.x, std::max(q.y, q.z)), 0.0f);
}

} // namespace

TEST_CASE("REQ-LIQUID-020: vol.frommesh signed distance of closed meshes") {
    TestGraph t;
    SUBCASE("box (unwelded faces), any orientation") {
        Node& box = t.add("geo.box", {{"size", json::array({1.0, 0.6, 0.8})}, {"center", json::array({0.1, 0.2, -0.1})}});
        Node& rev = t.add("geo.reverse");
        t.link(box, rev);
        for (Node* src : {&box, &rev}) {
            Node& sdf = t.add("vol.frommesh", {{"resolution", 40}, {"padding", 0.3}});
            t.link(*src, sdf);
            VolumePtr v = t.volume(sdf);
            CHECK(v->components == 1);
            CHECK(v->name == "sdf");
            const float h = v->cellSize().x;
            CHECK(v->cellSize().y == doctest::Approx(h));
            int wrongSign = 0, wrongDist = 0;
            for (int z = 0; z < v->nz; ++z)
                for (int y = 0; y < v->ny; ++y)
                    for (int x = 0; x < v->nx; ++x) {
                        const Vec3 p = v->cellCenter(x, y, z) - Vec3(0.1f, 0.2f, -0.1f);
                        const float ref = boxSdf(p, Vec3(0.5f, 0.3f, 0.4f));
                        const float got = v->scalar(x, y, z);
                        if (std::abs(ref) > h && (ref < 0) != (got < 0)) ++wrongSign;
                        if (std::abs(std::abs(got) - std::abs(ref)) > h) ++wrongDist;
                    }
            CHECK(wrongSign == 0);
            CHECK(wrongDist == 0);
        }
    }
    SUBCASE("sphere") {
        Node& sph = t.add("geo.sphere", {{"radius", 0.5}, {"rows", 32}, {"columns", 64}});
        Node& sdf = t.add("vol.frommesh", {{"resolution", 48}, {"padding", 0.2}});
        t.link(sph, sdf);
        VolumePtr v = t.volume(sdf);
        const float h = v->cellSize().x;
        int wrongSign = 0, wrongDist = 0;
        for (int z = 0; z < v->nz; ++z)
            for (int y = 0; y < v->ny; ++y)
                for (int x = 0; x < v->nx; ++x) {
                    const float ref = length(v->cellCenter(x, y, z)) - 0.5f;
                    const float got = v->scalar(x, y, z);
                    if (std::abs(ref) > h && (ref < 0) != (got < 0)) ++wrongSign;
                    if (std::abs(got - ref) > h) ++wrongDist;
                }
        CHECK(wrongSign == 0);
        CHECK(wrongDist == 0);
        // occupancy keeps the volume
        t.set(sdf, "mode", "occupancy");
        VolumePtr occ = t.volume(sdf);
        CHECK(occ->name == "occupancy");
        double sum = 0;
        for (float o : occ->data) {
            CHECK(o >= 0.0f);
            CHECK(o <= 1.0f);
            sum += o;
        }
        const Vec3 cs = occ->cellSize();
        CHECK(sum * cs.x * cs.y * cs.z == doctest::Approx(4.0 / 3.0 * kPi * 0.125).epsilon(0.05));
        // band clamps the distance
        t.set(sdf, "mode", "sdf");
        t.set(sdf, "band", 0.1);
        VolumePtr b = t.volume(sdf);
        for (float d : b->data) CHECK(std::abs(d) <= 0.1f + 1e-6f);
    }
}

TEST_CASE("REQ-LIQUID-020: vol.frommesh reference grid, unsigned mode and open meshes") {
    TestGraph t;
    Node& ref = t.add("test.liq_field", {{"res", 20}});
    Node& box = t.add("geo.box", {{"size", json::array({0.8, 0.8, 0.8})}});
    Node& sdf = t.add("vol.frommesh");
    t.link(box, sdf);
    t.link(ref, sdf, 1);
    VolumePtr v = t.volume(sdf);
    CHECK(v->nx == 20);
    CHECK(v->ny == 20);
    CHECK(v->nz == 20);
    CHECK(v->bmin.x == doctest::Approx(-1.0f));
    CHECK(v->bmax.z == doctest::Approx(1.0f));
    CHECK(v->sampleScalar(Vec3(0)) < 0);
    CHECK(v->sampleScalar(Vec3(0.9f, 0.9f, 0.9f)) > 0);

    // open mesh: a plane. Unsigned is >= 0 and equals |y|; signed stays finite.
    Node& grid = t.add("geo.grid", {{"size", json::array({1.0, 1.0})}, {"rows", 4}, {"columns", 4}});
    Node& un = t.add("vol.frommesh", {{"mode", "unsigned"}, {"resolution", 16}, {"padding", 0.25}});
    t.link(grid, un);
    VolumePtr u = t.volume(un);
    CHECK(u->name == "distance");
    for (int z = 0; z < u->nz; ++z)
        for (int y = 0; y < u->ny; ++y)
            for (int x = 0; x < u->nx; ++x) {
                const Vec3 p = u->cellCenter(x, y, z);
                const float d = u->scalar(x, y, z);
                CHECK(d >= 0);
                if (std::abs(p.x) < 0.5f && std::abs(p.z) < 0.5f) CHECK(d == doctest::Approx(std::abs(p.y)).epsilon(1e-3));
            }
    t.set(un, "mode", "sdf");
    for (float d : t.volume(un)->data) CHECK(std::isfinite(d));

    // no triangles (a polyline): warning, positive everywhere
    Node& lines = t.add("geo.line");
    Node& es = t.add("vol.frommesh", {{"resolution", 8}});
    t.link(lines, es);
    for (float d : t.volume(es)->data) CHECK(d > 0);
}

TEST_CASE("REQ-LIQUID-021: geo.isosurface of an analytic sphere is accurate, watertight and outward") {
    TestGraph t;
    Node& f = t.add("test.liq_field", {{"res", 48}, {"shape", 0}, {"r", 0.6}});
    Node& iso = t.add("geo.isosurface", {{"iso", 0.0}, {"inside", "below"}});
    t.link(f, iso);
    GeometryPtr g = t.geo(iso);
    const MeshCheck m = checkMesh(*g);
    CHECK(m.triangles > 1000);
    CHECK(m.watertight);
    CHECK(m.badEdges == 0);
    CHECK(m.area == doctest::Approx(4 * kPi * 0.36).epsilon(0.03));
    CHECK(m.volume == doctest::Approx(4.0 / 3.0 * kPi * 0.216).epsilon(0.03));
    CHECK(m.volume > 0);
    CHECK(normalAgreement(*g) > 0.97);
    for (size_t i = 0; i < g->pointCount(); ++i) CHECK(length(g->P(i)) == doctest::Approx(0.6).epsilon(0.02));

    // density field (inside above): the same surface
    Node& fd = t.add("test.liq_field", {{"res", 48}, {"shape", 1}, {"r", 0.6}});
    Node& iso2 = t.add("geo.isosurface", {{"iso", 0.5}, {"inside", "above"}});
    t.link(fd, iso2);
    GeometryPtr g2 = t.geo(iso2);
    const MeshCheck m2 = checkMesh(*g2);
    CHECK(m2.watertight);
    CHECK(m2.volume == doctest::Approx(m.volume).epsilon(0.01));
    CHECK(m2.triangles == m.triangles);
    CHECK(normalAgreement(*g2) > 0.97);

    // face normals / none
    t.set(iso, "normals", "none");
    CHECK(t.geo(iso)->points.find("N") == nullptr);
    t.set(iso, "normals", "face");
    CHECK(normalAgreement(*t.geo(iso)) > 0.99);
}

TEST_CASE("REQ-LIQUID-021: geo.isosurface closes shapes at the grid border and stays manifold on noise") {
    TestGraph t;
    Node& f = t.add("test.liq_field", {{"res", 24}, {"shape", 0}, {"r", 0.7}, {"offset", json::array({0.8, 0.0, 0.0})}});
    Node& iso = t.add("geo.isosurface", {{"iso", 0.0}, {"inside", "below"}, {"close_boundary", true}});
    t.link(f, iso);
    const MeshCheck closed = checkMesh(*t.geo(iso));
    CHECK(closed.watertight);
    CHECK(closed.volume > 0);
    t.set(iso, "close_boundary", false);
    CHECK_FALSE(checkMesh(*t.geo(iso)).watertight);

    // random field: every ambiguous face and cube configuration occurs; still a closed oriented manifold
    Node& noise = t.add("test.liq_field", {{"res", 14}, {"shape", 2}});
    Node& iso3 = t.add("geo.isosurface", {{"iso", 0.0}, {"inside", "below"}});
    t.link(noise, iso3);
    GeometryPtr g = t.geo(iso3);
    const MeshCheck m = checkMesh(*g);
    CHECK(m.triangles > 500);
    CHECK(m.watertight);
    CHECK(m.volume > 0);
    t.set(iso3, "inside", "above");
    const MeshCheck m2 = checkMesh(*t.geo(iso3));
    CHECK(m2.watertight);
    CHECK(m2.volume > 0);

    // a scalar volume is required
    Node& vec = t.add("vol.uniform", {{"type", "vector"}});
    Node& iso4 = t.add("geo.isosurface");
    t.link(vec, iso4);
    CHECK(t.cookError(iso4).find("scalar") != std::string::npos);
}

TEST_CASE("REQ-LIQUID-022: geo.particlesurface meshes particles into a closed smooth surface") {
    TestGraph t;
    SUBCASE("single particle -> sphere of the particle radius") {
        Node& pts = t.add("test.liq_points", {{"count", 1}, {"with_pscale", false}});
        Node& surf = t.add("geo.particlesurface", {{"radius", 0.1}, {"voxel_size", 0.01}, {"smoothing", 0}});
        t.link(pts, surf);
        GeometryPtr g = t.geo(surf);
        const MeshCheck m = checkMesh(*g);
        CHECK(m.watertight);
        CHECK(m.volume > 0);
        for (size_t i = 0; i < g->pointCount(); ++i) CHECK(length(g->P(i) - Vec3(0.1f, 0.2f, -0.1f)) == doctest::Approx(0.1).epsilon(0.1));
        CHECK(normalAgreement(*g) > 0.97);
    }
    SUBCASE("block of particles, velocity, smoothing, empty input") {
        Node& pts = t.add("test.liq_points", {{"count", 10}, {"spacing", 0.05}, {"pscale", 0.025}, {"v", json::array({1.0, 2.0, 3.0})}});
        Node& surf = t.add("geo.particlesurface", {{"radius_scale", 2.0}});
        t.link(pts, surf);
        GeometryPtr g = t.geo(surf);
        const MeshCheck m = checkMesh(*g);
        CHECK(m.watertight);
        CHECK(m.volume > 0);
        // block of 10 particles spaced 5 cm with radius 5 cm: about 0.5 + 2 * ~0.03 m wide
        CHECK(m.volume > 0.5 * 0.5 * 0.5 * 0.8);
        CHECK(m.volume < 0.6 * 0.6 * 0.6);
        const BBox b = g->bounds();
        CHECK(b.size().x == doctest::Approx(0.55).epsilon(0.1));
        const Attribute* v = g->points.find("v");
        REQUIRE(v);
        for (size_t i = 0; i < g->pointCount(); ++i) CHECK(length(v->getVec3(i) - Vec3(1, 2, 3)) < 1e-3f);
        // Taubin smoothing removes bumps: less area, closed, about the same volume
        t.set(surf, "mesh_smoothing", 10);
        const MeshCheck ms = checkMesh(*t.geo(surf));
        CHECK(ms.watertight);
        CHECK(ms.area < m.area);
        CHECK(ms.volume == doctest::Approx(m.volume).epsilon(0.1));
        t.set(surf, "velocity", false);
        CHECK(t.geo(surf)->points.find("v") == nullptr);

        Node& none = t.add("test.liq_points", {{"count", 0}});
        Node& s2 = t.add("geo.particlesurface");
        t.link(none, s2);
        CHECK(t.geo(s2)->pointCount() == 0);
    }
}

namespace {
bool warned(TestGraph& t, const Node& n, const std::string& text) {
    const NodeStatus* st = t.eval.status(n.id);
    if (!st) return false;
    for (const std::string& w : st->warnings)
        if (w.find(text) != std::string::npos) return true;
    return false;
}
} // namespace

TEST_CASE("REQ-LIQUID-007: geo.particlesurface keeps its grid within 256 voxels per axis and 8M voxels for any spread") {
    // Before the fix the voxel-size guard gave up after 64 tries: 8 points 40 km apart allocated 4.2 GB,
    // 400 km apart ~400 GB (the process was killed).
    for (double size : {40000.0, 400000.0, 2000000.0}) {
        CAPTURE(size);
        TestGraph t;
        Node& box = t.add("geo.box", {{"size", json::array({size, size, size})}});
        Node& surf = t.add("geo.particlesurface", {{"radius", 0.01}, {"velocity", false}});
        t.link(box, surf);
        const auto t0 = std::chrono::steady_clock::now();
        GeometryPtr g = t.geo(surf);
        const double sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        REQUIRE(g);
        CHECK(sec < 10);
        CHECK(warned(t, surf, "voxel size was increased"));
    }
    // A tiny voxel_size over a 1 m spread is raised too (it asked for ~1e24 voxels).
    TestGraph t;
    Node& pts = t.add("test.liq_points", {{"count", 6}, {"spacing", 0.2}, {"pscale", 0.05}});
    Node& surf = t.add("geo.particlesurface", {{"voxel_size", 1e-8}, {"velocity", false}});
    t.link(pts, surf);
    GeometryPtr g = t.geo(surf);
    const MeshCheck m = checkMesh(*g);
    CHECK(m.watertight);
    CHECK(m.volume > 0);
    CHECK(warned(t, surf, "voxel size was increased"));
}

TEST_CASE("REQ-LIQUID-060: liquid node metadata") {
    for (const char* n : {"sim.liquid", "sim.ripple", "geo.isosurface", "geo.particlesurface", "vol.frommesh"}) {
        const NodeTypeDef* d = NodeRegistry::instance().find(n);
        REQUIRE_MESSAGE(d, n);
        checkNodeMetadata(n);
        for (const ParamDef& p : d->params) {
            CAPTURE(p.name);
            CHECK(!p.help.empty());
            if (p.isNumeric() && p.type != ParamType::Bool) CHECK(p.max > p.min);
        }
    }
}

// Tests for vol.upres (docs/spec/08-nodes-sim-volume.md REQ-VOL-020).
#include "test_util.h"

#include "core/parallel.h"

#include <cstring>

using namespace vfxtest;

namespace {

constexpr int kN = 16;
constexpr float kCell = 2.0f / kN;            // 0.125 m
constexpr float kSpeed = kCell * 30.0f;        // one low-res cell per frame at 30 fps

// test.movingblob: a soft blob that moves +x by one cell per frame; test.uniformvel: (kSpeed, 0, 0).
struct RegisterUpresTestNodes {
    RegisterUpresTestNodes() {
        NodeRegistry& r = NodeRegistry::instance();
        {
            NodeTypeDef d;
            d.name = "test.movingblob";
            d.outputs = {volumeOut()};
            d.params = {P::Float("scale", 1)};
            d.time = TimeBehavior::Dependent;
            d.cook = [](CookContext& ctx) {
                auto v = std::make_shared<Volume>(kN, kN, kN, 1, Vec3(-1), Vec3(1));
                const float cx = -0.5f + kCell * (float)ctx.frame();
                for (int z = 0; z < kN; ++z)
                    for (int y = 0; y < kN; ++y)
                        for (int x = 0; x < kN; ++x) {
                            const Vec3 p = v->cellCenter(x, y, z) - Vec3(cx, 0, 0);
                            v->data[v->index(x, y, z)] = ctx.f("scale") * std::max(0.0f, 1.0f - length(p) / 0.6f);
                        }
                ctx.setOutput(v);
            };
            r.add(d);
        }
        {
            NodeTypeDef d;
            d.name = "test.uniformvel";
            d.outputs = {volumeOut()};
            d.cook = [](CookContext& ctx) {
                auto v = std::make_shared<Volume>(kN, kN, kN, 3, Vec3(-1), Vec3(1));
                for (int z = 0; z < kN; ++z)
                    for (int y = 0; y < kN; ++y)
                        for (int x = 0; x < kN; ++x) v->setVector(x, y, z, Vec3(kSpeed, 0, 0));
                ctx.setOutput(v);
            };
            r.add(d);
        }
    }
} gRegisterUpresTestNodes;

struct UpresGraph {
    TestGraph t;
    Node* blob = nullptr;
    Node* vel = nullptr;
    Node* up = nullptr;
    UpresGraph(bool withVelocity, std::initializer_list<std::pair<std::string, json>> params = {}) {
        blob = &t.add("test.movingblob");
        up = &t.add("vol.upres", params);
        t.link(*blob, "volume", *up, "density");
        if (withVelocity) {
            vel = &t.add("test.uniformvel");
            t.link(*vel, "volume", *up, "velocity");
        }
    }
};

// Local averages: the mean of the hi-res voxels over each 3x3x3 neighbourhood of low-res cells compared with the
// mean of the low-res values over the same neighbourhood (what preserve_average keeps); largest difference.
double maxBlockError(const Volume& lo, const Volume& hi, double& total) {
    const int s = hi.nx / lo.nx;
    std::vector<double> cellMean((size_t)lo.nx * lo.ny * lo.nz);
    total = 0;
    for (int z = 0; z < lo.nz; ++z)
        for (int y = 0; y < lo.ny; ++y)
            for (int x = 0; x < lo.nx; ++x) {
                double sum = 0;
                for (int k = 0; k < s; ++k)
                    for (int j = 0; j < s; ++j)
                        for (int i = 0; i < s; ++i) sum += hi.scalar(x * s + i, y * s + j, z * s + k);
                cellMean[((size_t)z * lo.ny + y) * lo.nx + x] = sum / (s * s * s);
                total += lo.scalar(x, y, z);
            }
    double worst = 0;
    for (int z = 0; z < lo.nz; ++z)
        for (int y = 0; y < lo.ny; ++y)
            for (int x = 0; x < lo.nx; ++x) {
                double a = 0, b = 0;
                for (int dz = -1; dz <= 1; ++dz)
                    for (int dy = -1; dy <= 1; ++dy)
                        for (int dx = -1; dx <= 1; ++dx) {
                            const int xx = std::clamp(x + dx, 0, lo.nx - 1), yy = std::clamp(y + dy, 0, lo.ny - 1), zz = std::clamp(z + dz, 0, lo.nz - 1);
                            a += cellMean[((size_t)zz * lo.ny + yy) * lo.nx + xx];
                            b += lo.scalar(xx, yy, zz);
                        }
                worst = std::max(worst, std::abs(a - b) / 27.0);
            }
    return worst;
}

} // namespace

TEST_CASE("REQ-VOL-020: vol.upres grid, preserved low-res averages and added detail") {
    UpresGraph g(true);
    auto lo = g.t.volume(*g.blob, 5);
    auto hi = g.t.volume(*g.up, 5, 0);
    CHECK(hi->nx == 3 * kN);
    CHECK(hi->ny == 3 * kN);
    CHECK(hi->nz == 3 * kN);
    CHECK(length(hi->bmin - lo->bmin) == 0);
    CHECK(length(hi->bmax - lo->bmax) == 0);
    CHECK(hi->components == 1);
    double total = 0, hiTotal = 0;
    const double err = maxBlockError(*lo, *hi, total);
    for (float f : hi->data) hiTotal += f;
    MESSAGE("largest local (3x3x3 low-res cells) average error: " << err << " (densities up to 1)");
    CHECK(total > 10);
    CHECK(err < 0.07); // 7% of the peak density (smooth correction limited to 1/3 .. 3)
    CHECK(hiTotal / 27.0 == doctest::Approx(total).epsilon(0.01));
    // Detail: the hi-res field deviates from the smooth trilinear up-sampling of the input.
    double dev = 0, cnt = 0;
    for (int z = 0; z < hi->nz; ++z)
        for (int y = 0; y < hi->ny; ++y)
            for (int x = 0; x < hi->nx; ++x) {
                const float a = hi->scalar(x, y, z), b = lo->sampleScalar(hi->cellCenter(x, y, z));
                if (b > 0.2f) { dev += std::abs(a - b) / b; cnt += 1; }
            }
    MESSAGE("mean relative deviation from trilinear: " << dev / cnt);
    CHECK(dev / cnt > 0.1);
    for (float f : hi->data) REQUIRE(std::isfinite(f));
    // detail = 0 and warp = 0 give back the smooth up-sampling (still with the averages kept).
    UpresGraph smooth(true, {{"detail", 0}, {"warp", 0}});
    auto hs = smooth.t.volume(*smooth.up, 5, 0);
    double dev2 = 0;
    for (int z = 0; z < hs->nz; ++z)
        for (int y = 0; y < hs->ny; ++y)
            for (int x = 0; x < hs->nx; ++x) {
                const float b = lo->sampleScalar(hs->cellCenter(x, y, z));
                if (b > 0.2f) dev2 += std::abs(hs->scalar(x, y, z) - b) / b;
            }
    CHECK(dev2 / cnt < 0.5 * dev / cnt);
    // preserve_average off: the average is no longer forced.
    UpresGraph free(true, {{"preserve_average", false}});
    double total2 = 0;
    const double freeErr = maxBlockError(*lo, *free.t.volume(*free.up, 5, 0), total2);
    MESSAGE("local average error without preserve_average: " << freeErr);
    CHECK(err < 0.7 * freeErr);
}

TEST_CASE("REQ-VOL-020: the detail is advected with the velocity (coherent over time)") {
    // The blob and the detail move one low-res cell (3 hi-res cells) per frame. Compare frame f+1 shifted back
    // with frame f, with and without the velocity input.
    auto shiftError = [](UpresGraph& g) {
        auto a = g.t.volume(*g.up, 6, 0), b = g.t.volume(*g.up, 7, 0);
        double err = 0, mag = 0;
        for (int z = 0; z < a->nz; ++z)
            for (int y = 0; y < a->ny; ++y)
                for (int x = 6; x < a->nx - 3; ++x) {
                    err += std::abs(b->scalar(x + 3, y, z) - a->scalar(x, y, z));
                    mag += a->scalar(x, y, z);
                }
        return err / std::max(mag, 1e-9);
    };
    UpresGraph moving(true, {{"regen_period", 1000}, {"energy_mask", 0}});
    UpresGraph fixed(false, {{"energy_mask", 0}});
    const double em = shiftError(moving), ef = shiftError(fixed);
    MESSAGE("relative change along the flow: advected " << em << ", static noise " << ef);
    CHECK(em < 0.25 * ef);
}

TEST_CASE("REQ-VOL-020: deterministic, frame-jump consistent, thread-count independent; outputs and limits") {
    UpresGraph a(true), b(true);
    for (int f = 0; f <= 9; ++f) a.t.volume(*a.up, f);
    auto va = a.t.volume(*a.up, 9, 0);
    setParallelThreadLimit(1);
    auto vb = b.t.volume(*b.up, 9, 0);
    setParallelThreadLimit(0);
    REQUIRE(va->data.size() == vb->data.size());
    CHECK(std::memcmp(va->data.data(), vb->data.data(), va->data.size() * sizeof(float)) == 0);
    // Temperature / flame inputs follow the same detail and keep their averages; without them the outputs are zero.
    UpresGraph c(true);
    Node& temp = c.t.add("test.movingblob", {{"scale", 2}});
    c.t.link(temp, "volume", *c.up, "temperature");
    auto th = c.t.volume(*c.up, 4, 1), fl = c.t.volume(*c.up, 4, 2);
    double total = 0;
    CHECK(maxBlockError(*c.t.volume(temp, 4), *th, total) < 0.1); // peak 2
    CHECK(th->nx == 3 * kN);
    double flameSum = 0;
    for (float f : fl->data) flameSum += f;
    CHECK(flameSum == 0);
    CHECK(fl->nx == 3 * kN);
    // A scale that would exceed 256 cells is limited (with a warning) and a vector density is rejected.
    UpresGraph big(false, {{"scale", 99}});
    CHECK(big.t.volume(*big.up, 0, 0)->nx == 8 * kN);
    TestGraph e;
    Node& v = e.add("test.uniformvel");
    Node& u = e.add("vol.upres");
    e.link(v, "volume", u, "density");
    CHECK(e.cookError(u).find("scalar") != std::string::npos);
}

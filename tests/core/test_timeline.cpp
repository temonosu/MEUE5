// Markers and key reduction of the effect timeline (docs/spec/28-timeline.md §3, §4.2): REQ-TL-002, 003, 012.
#include <doctest.h>

#include "core/timeline.h"

#include <algorithm>
#include <cmath>
#include <random>
#include <string>

using namespace vfx;

namespace {

SceneMarker marker(const std::string& name, double frame) {
    SceneMarker m;
    m.name = name;
    m.frame = frame;
    return m;
}
std::string list(const std::vector<SceneMarker>& m) {
    std::string s;
    for (const SceneMarker& x : m) s += (s.empty() ? "" : " ") + x.name + "@" + std::to_string((int)std::lround(x.frame * 10));
    return s; // frames x 10
}

// Largest |linear interpolation of the kept samples - sample| / tolerance over all samples and components.
double worstError(const std::vector<double>& t, const std::vector<double>& v, size_t dim, const std::vector<double>& tol, const std::vector<size_t>& keep) {
    double worst = 0;
    for (size_t i = 0; i < t.size(); ++i)
        for (size_t c = 0; c < dim; ++c) {
            double x = v[keep.back() * dim + c];
            if (i <= keep.front()) x = v[keep.front() * dim + c];
            for (size_t k = 1; k < keep.size(); ++k)
                if (i >= keep[k - 1] && i <= keep[k]) {
                    const double u = (t[i] - t[keep[k - 1]]) / (t[keep[k]] - t[keep[k - 1]]);
                    x = v[keep[k - 1] * dim + c] * (1 - u) + v[keep[k] * dim + c] * u;
                }
            worst = std::max(worst, std::abs(x - v[i * dim + c]) / tol[c]);
        }
    return worst;
}

} // namespace

TEST_CASE("REQ-TL-002: marker lists are joined in order, a repeated marker is kept once, names become unique") {
    std::vector<SceneMarker> all{marker("fire", 10)};
    appendMarkers(all, {marker("hit", 20), marker("fire", 5)});
    CHECK(list(all) == "fire@100 hit@200 fire@50");
    appendMarkers(all, {marker("hit", 20)}); // the same branch connected twice
    CHECK(all.size() == 3);
    SceneMarker other = marker("hit", 20);
    other.comment = "left hand";
    appendMarkers(all, {other}); // differs in the comment: another marker
    CHECK(all.size() == 4);
    appendMarkers(all, {marker("tick", 1), marker("tick", 1)}); // repeats inside one list are the user's own
    CHECK(all.size() == 6);

    const auto u = uniqueMarkers({marker("hit", 30), marker("hit", 10), marker("hit_2", 20), marker("", 5), marker("hit", 10)});
    CHECK(list(u) == "marker@50 hit@100 hit_3@100 hit_2@200 hit_4@300");
}

TEST_CASE("REQ-TL-003: marker frames follow the inverse of the timeshift mapping") {
    using R = TimeShiftMap::Range;
    const std::vector<SceneMarker> m{marker("a", 20)};
    TimeShiftMap map;
    map.delay = 10;
    map.speed = 0.5;
    CHECK(list(shiftMarkers(m, map)) == "a@500"); // 0 + 10 + 20 / 0.5
    map.start = 4;
    CHECK(list(shiftMarkers(m, map)) == "a@460"); // 4 + 10 + 16 / 0.5
    map.speed = -1;
    CHECK(list(shiftMarkers(m, map)) == "a@-20"); // 4 + 10 - 16
    map.speed = 0;
    CHECK(shiftMarkers(m, map).empty());

    TimeShiftMap loop;
    loop.range = R::Loop;
    loop.lo = 10;
    loop.hi = 29; // 20 frames
    loop.outFirst = 0;
    loop.outLast = 60;
    CHECK(list(shiftMarkers({marker("b", 15), marker("out", 5), marker("out2", 30)}, loop)) == "b@150 b_2@350 b_3@550");
    loop.speed = 2; // every 10 output frames; input 15 is first reached at output 7.5
    loop.outLast = 30;
    CHECK(list(shiftMarkers({marker("b", 15)}, loop)) == "b@75 b_2@175 b_3@275");
    loop.speed = -1; // runs backwards: input 15 at output -15 + 20 k
    CHECK(list(shiftMarkers({marker("b", 15)}, loop)) == "b@50 b_2@250");

    TimeShiftMap clamp;
    clamp.range = R::Clamp;
    clamp.lo = 10;
    clamp.hi = 20;
    clamp.delay = 3;
    CHECK(list(shiftMarkers({marker("in", 10), marker("edge", 20), marker("out", 21), marker("before", 9)}, clamp)) == "in@130 edge@230");
}

TEST_CASE("REQ-TL-012: reduced keys stay within the tolerance and few") {
    std::vector<double> t;
    for (int i = 0; i <= 120; ++i) t.push_back(i);
    const auto make = [&](auto&& f) {
        std::vector<double> v;
        for (double x : t) v.push_back(f(x));
        return v;
    };
    struct Case {
        std::string name;
        std::vector<double> v;
        double tol;
        size_t most;
    };
    std::mt19937 rng(7);
    std::uniform_real_distribution<double> noise(-1, 1);
    const std::vector<Case> cases{
        {"constant", make([](double) { return 3.5; }), 0.01, 1},
        {"line", make([](double x) { return 2 - 0.3 * x; }), 0.01, 2},
        {"sine", make([](double x) { return std::sin(x * 0.02); }), 0.002, 50},
        {"step", make([](double x) { return x < 50 ? 0.0 : 1.0; }), 0.001, 4},
        {"pulse", make([](double x) { return x == 33 ? 1.0 : 0.0; }), 0.001, 5},
        {"noise", make([&](double) { return noise(rng); }), 0.001, 121},
        {"almost constant", make([](double x) { return 1e-5 * std::sin(x); }), 0.001, 2},
    };
    for (const Case& c : cases) {
        CAPTURE(c.name);
        const auto keep = reduceKeys(t, c.v, 1, {c.tol});
        REQUIRE(!keep.empty());
        CHECK(keep.size() <= c.most);
        CHECK(std::is_sorted(keep.begin(), keep.end()));
        CHECK(keep.front() == 0);
        if (keep.size() > 1) CHECK(keep.back() == t.size() - 1);
        CHECK(worstError(t, c.v, 1, {c.tol}, keep) <= 1.0 + 1e-9);
    }
    // Several components share their key times; each keeps its own tolerance. Uneven sample times.
    std::vector<double> tt, v;
    double x = 0;
    for (int i = 0; i < 80; ++i) {
        tt.push_back(x);
        v.insert(v.end(), {std::sin(x * 0.2), 10 * std::cos(x * 0.05), x});
        x += 0.5 + 0.4 * std::sin(i);
    }
    const std::vector<double> tol{0.01, 0.2, 1e-6};
    const auto keep = reduceKeys(tt, v, 3, tol);
    CHECK(keep.size() < 60);
    CHECK(worstError(tt, v, 3, tol, keep) <= 1.0 + 1e-9);
    CHECK(reduceKeys({}, {}, 1, {0.1}).empty());
    CHECK(reduceKeys({4.0}, {1.0}, 1, {0.1}) == std::vector<size_t>{0});
}

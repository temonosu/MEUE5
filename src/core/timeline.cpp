// Markers and key reduction of the effect timeline. Spec: docs/spec/28-timeline.md §3, §4.2 (REQ-TL-002, 003, 012)
#include "core/timeline.h"

#include <algorithm>
#include <cmath>
#include <set>
#include <string>
#include <utility>

namespace vfx {

void appendMarkers(std::vector<SceneMarker>& into, const std::vector<SceneMarker>& from) {
    const auto same = [](const SceneMarker& a, const SceneMarker& b) {
        return a.name == b.name && a.frame == b.frame && a.comment == b.comment && a.color.x == b.color.x && a.color.y == b.color.y &&
               a.color.z == b.color.z && a.color.w == b.color.w;
    };
    const size_t before = into.size(); // repeats inside `from` are the user's own
    for (const SceneMarker& m : from)
        if (std::none_of(into.begin(), into.begin() + (std::ptrdiff_t)before, [&](const SceneMarker& o) { return same(o, m); })) into.push_back(m);
}

std::vector<SceneMarker> uniqueMarkers(std::vector<SceneMarker> markers) {
    std::stable_sort(markers.begin(), markers.end(), [](const SceneMarker& a, const SceneMarker& b) { return a.frame < b.frame; });
    std::set<std::string> used, wanted;
    for (SceneMarker& m : markers) {
        if (m.name.empty()) m.name = "marker";
        wanted.insert(m.name);
    }
    for (SceneMarker& m : markers) {
        if (used.insert(m.name).second) continue;
        std::string name;
        int n = 2;
        do name = m.name + "_" + std::to_string(n++);
        while (used.count(name) || wanted.count(name));
        used.insert(name);
        m.name = name;
    }
    return markers;
}

bool TimeShiftMap::plays(double in) const {
    constexpr double kEps = 1e-6;
    if (range == Range::None) return true;
    if (range == Range::Clamp) return in >= lo - kEps && in <= hi + kEps;
    return in >= lo - kEps && in < hi + 1.0 - kEps; // the last frame of a loop is shown for a whole frame
}

std::vector<SceneMarker> shiftMarkers(const std::vector<SceneMarker>& markers, const TimeShiftMap& map) {
    std::vector<SceneMarker> out;
    if (!(std::abs(map.speed) > 1e-9) || !std::isfinite(map.speed)) return out;
    constexpr double kEps = 1e-6;
    constexpr int kMaxRepeats = 256;
    for (const SceneMarker& m : markers) {
        if (!map.plays(m.frame)) continue;
        SceneMarker moved = m;
        moved.frame = map.start + map.delay + (m.frame - map.start) / map.speed;
        if (map.range != TimeShiftMap::Range::Loop) {
            out.push_back(std::move(moved));
            continue;
        }
        const double len = map.hi - map.lo + 1.0; // the last frame of the range is shown for a whole frame
        const double period = len / std::abs(map.speed), base = moved.frame;
        const double k0 = std::ceil((map.outFirst - base) / period - kEps);
        for (int n = 0; n < kMaxRepeats; ++n) {
            moved.frame = base + (k0 + n) * period;
            if (moved.frame > map.outLast + kEps) break;
            moved.name = n == 0 ? m.name : m.name + "_" + std::to_string(n + 1);
            out.push_back(moved);
        }
    }
    return out;
}

std::vector<size_t> reduceKeys(const std::vector<double>& times, const std::vector<double>& values, size_t dim, const std::vector<double>& tol) {
    std::vector<size_t> keep;
    const size_t n = times.size();
    if (n == 0 || dim == 0 || values.size() < n * dim) return keep;
    const auto v = [&](size_t i, size_t c) { return values[i * dim + c]; };
    const auto limit = [&](size_t c) { return c < tol.size() ? std::max(0.0, tol[c]) : 0.0; };
    bool constant = true;
    for (size_t i = 1; i < n && constant; ++i)
        for (size_t c = 0; c < dim; ++c) constant = constant && v(i, c) == v(0, c);
    if (constant) return {0};
    // Split at the sample that is worst relative to its tolerance until every sample is within it (an explicit stack: a long
    // noisy curve would recurse once per sample).
    std::vector<char> on(n, 0);
    on[0] = on[n - 1] = 1;
    std::vector<std::pair<size_t, size_t>> todo{{0, n - 1}};
    while (!todo.empty()) {
        const auto [a, b] = todo.back();
        todo.pop_back();
        if (b <= a + 1) continue;
        const double span = times[b] - times[a];
        double worst = 1.0;
        size_t at = 0;
        for (size_t i = a + 1; i < b; ++i) {
            const double t = span > 0 ? (times[i] - times[a]) / span : 0.0;
            for (size_t c = 0; c < dim; ++c) {
                const double err = std::abs(v(a, c) + (v(b, c) - v(a, c)) * t - v(i, c));
                const double lim = limit(c);
                const double rel = lim > 0 ? err / lim : (err > 0 ? 1e30 : 0.0);
                if (rel > worst) {
                    worst = rel;
                    at = i;
                }
            }
        }
        if (at == 0) continue;
        on[at] = 1;
        todo.push_back({a, at});
        todo.push_back({at, b});
    }
    for (size_t i = 0; i < n; ++i)
        if (on[i]) keep.push_back(i);
    return keep;
}

} // namespace vfx

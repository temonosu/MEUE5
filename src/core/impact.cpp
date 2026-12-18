// Spec: docs/spec/29-impact.md §3 (REQ-IMP-002..006)
#include "core/impact.h"

#include "core/hash.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>

namespace vfx {

namespace {
constexpr double kEps = 1e-6; // frames: a sample this close to a boundary belongs to the later side
constexpr double kMaxStopSpeed = 0.95;
constexpr double kLineSteps = 15.0; // speed-line patterns per second ("on twos" at 30 fps)

float finite(float v, float def = 0.0f) { return std::isfinite(v) ? v : def; }
double safeFps(double fps) { return std::isfinite(fps) && fps > 1e-6 ? fps : 30.0; }
double stopSpeed(double s) { return std::isfinite(s) ? std::clamp(s, 0.0, kMaxStopSpeed) : 0.0; }

// Relative frequencies of the shake axes (right, up, back, pitch, yaw, roll): unequal, so the motion never repeats a line.
constexpr float kShakeRate[6] = {1.0f, 1.13f, 0.71f, 1.07f, 0.93f, 0.79f};
constexpr float kShakeWeight[6] = {1.0f, 1.0f, 0.5f, 1.0f, 1.0f, 1.0f};

bool hasScreen(const SceneImpact& s) {
    return s.frameAmount > 0 || s.flash.w > 0 || s.radialBlur > 0 || s.chromatic > 0 || s.speedLines > 0;
}

double frameLength(const SceneImpactEvent& e) { return e.frameAmount > 0 ? (double)std::max(0, e.frameCount) * std::max(1, e.frameHold) : 0.0; }
double stopLength(const SceneImpactEvent& e) { return e.stopFrames > 0 ? e.stopFrames / (1.0 - stopSpeed(e.stopSpeed)) : 0.0; }

// The two-tone picture and the flash at age `a` >= 0: what photosensitivity depends on. Returns the age of the effects that
// follow the impact frames (negative while those play).
double evaluateTones(SceneImpact& s, const SceneImpactEvent& e, double a) {
    const int hold = std::max(1, e.frameHold);
    const double framesEnd = frameLength(e);
    if (a < framesEnd - kEps && e.frameAmount > 0) {
        const int k = (int)std::floor(a / hold + kEps);
        s.frameAmount = std::min(1.0f, finite(e.frameAmount));
        s.frameThreshold = e.frameThreshold;
        s.frameInvert = ((e.frameInvertFirst ? 1 : 0) + (e.frameAlternate ? k : 0)) % 2 ? 1.0f : 0.0f;
        s.frameDark = e.frameDark;
        s.frameLight = e.frameLight;
    }
    const double after = a - framesEnd;
    if (after >= -kEps) {
        s.flash = Vec4(e.flashColor, std::min(1.0f, finite(e.flashAmount) * impactEnvelope(after, e.flashDuration, e.flashDecay)));
        s.flashFalloff = e.flashFalloff;
    }
    return after;
}

SceneImpact evaluateEvent(const SceneImpactEvent& e, double fps) {
    SceneImpact s;
    s.center = e.center;
    double a = e.age;
    if (!std::isfinite(a) || a < -kEps) return s;
    a = std::max(a, 0.0);
    const double seconds = a / fps;

    const float env = impactEnvelope(a, e.shakeDuration, e.shakeDecay);
    if (env > 0) {
        float v[6];
        const double x = 2.0 * std::max(0.0f, finite(e.shakeFrequency)) * seconds;
        for (int i = 0; i < 6; ++i)
            v[i] = impactShakeNoise(x * kShakeRate[i], i, e.shakeSeed) * kShakeWeight[i] * env * finite(i < 3 ? e.shakeOffset : e.shakeRotation);
        s.shakeOffset = {v[0], v[1], v[2]};
        s.shakeRotation = {v[3], v[4], v[5]};
    }
    s.fovDelta = finite(e.fovPunch) * impactEnvelope(a, e.fovDuration, e.fovDecay);

    // The two-tone pictures stay crisp: flash, blur and fringes follow them.
    const double after = evaluateTones(s, e, a);
    if (after >= -kEps) {
        s.radialBlur = std::min(0.95f, finite(e.blurAmount) * impactEnvelope(after, e.blurDuration, e.blurDecay));
        s.chromatic = std::min(0.5f, finite(e.chromaAmount) * impactEnvelope(after, e.chromaDuration, e.chromaDecay));
    }
    s.speedLines = std::min(1.0f, finite(e.linesAmount) * impactEnvelope(a, e.linesDuration, e.linesDecay));
    s.lineDensity = e.lineDensity;
    s.lineInner = e.lineInner;
    s.lineColor = e.lineColor;
    s.lineSeed = (float)((e.shakeSeed & 1023) * 37 % 1024 + std::floor(seconds * kLineSteps + kEps));
    s.active = hasScreen(s) || s.fovDelta != 0 || length(s.shakeOffset) > 0 || length(s.shakeRotation) > 0;
    return s;
}

// Adds a newer (or equally old) event's state to `into`.
void addState(SceneImpact& into, const SceneImpact& s) {
    if (!s.active) return;
    into.active = true;
    into.shakeOffset += s.shakeOffset;
    into.shakeRotation += s.shakeRotation;
    into.fovDelta += s.fovDelta;
    if (hasScreen(s) || !hasScreen(into)) into.center = s.center;
    if (s.frameAmount > 0 && s.frameAmount >= into.frameAmount) {
        into.frameAmount = s.frameAmount;
        into.frameThreshold = s.frameThreshold;
        into.frameInvert = s.frameInvert;
        into.frameDark = s.frameDark;
        into.frameLight = s.frameLight;
    }
    if (s.flash.w > 0 && s.flash.w >= into.flash.w) {
        into.flash = s.flash;
        into.flashFalloff = s.flashFalloff;
    }
    into.radialBlur = std::max(into.radialBlur, s.radialBlur);
    into.chromatic = std::max(into.chromatic, s.chromatic);
    if (s.speedLines > 0 && s.speedLines >= into.speedLines) {
        into.speedLines = s.speedLines;
        into.lineDensity = s.lineDensity;
        into.lineInner = s.lineInner;
        into.lineSeed = s.lineSeed;
        into.lineColor = s.lineColor;
    }
}
} // namespace

double HitStopMap::length() const { return frames > 0 ? frames / (1.0 - stopSpeed(speed)) : 0.0; }

double HitStopMap::toInput(double out) const {
    if (!(frames > 0) || out <= start) return out;
    const double d = out - start, L = length();
    // Whole frames after the stop stay whole: out - frames is exact there.
    return d < L - kEps ? start + d * stopSpeed(speed) : out - frames;
}

double HitStopMap::toOutput(double in) const {
    if (!(frames > 0) || in <= start + kEps) return in;
    const double c = stopSpeed(speed), d = in - start;
    return c > 0 && d < length() * c - kEps ? start + d / c : in + frames;
}

float impactEnvelope(double t, float duration, float decay) {
    if (!(duration > 0) || !std::isfinite(t) || t < -kEps || t >= (double)duration - kEps) return 0.0f;
    const double u = std::clamp(1.0 - std::max(t, 0.0) / (double)duration, 0.0, 1.0);
    return (float)std::pow(u, (double)std::clamp(finite(decay, 1.0f), 0.01f, 32.0f));
}

float impactShakeNoise(double x, int axis, int seed) {
    if (!std::isfinite(x)) return 0.0f;
    x = std::clamp(x, 0.0, 1e6);
    const int k = (int)std::floor(x);
    const float t = (float)(x - k);
    const uint32_t s = hashCombine((uint32_t)seed, (uint32_t)axis * 0x9e37u + 11u);
    const float first = rand01(0, s, 7) < 0.5f ? -1.0f : 1.0f; // direction of the first kick
    auto v = [&](int i) { return (i & 1 ? -first : first) * (0.6f + 0.4f * rand01((uint32_t)i, s)); };
    return lerp(v(k), v(k + 1), t * t * (3.0f - 2.0f * t));
}

SceneImpact evaluateImpactEvents(const std::vector<SceneImpactEvent>& events, double fps) {
    fps = safeFps(fps);
    SceneImpact out;
    std::vector<const SceneImpactEvent*> order;
    for (const SceneImpactEvent& e : events) order.push_back(&e);
    std::stable_sort(order.begin(), order.end(), [](const SceneImpactEvent* a, const SceneImpactEvent* b) { return a->age > b->age; }); // oldest first
    for (const SceneImpactEvent* e : order) addState(out, evaluateEvent(*e, fps));
    out.events = events;
    return out;
}

double impactLength(const SceneImpactEvent& e) {
    const double frames = frameLength(e);
    double n = frames;
    auto last = [&](bool shows, double end) {
        if (shows && std::isfinite(end)) n = std::max(n, end);
    };
    last(e.stopFrames > 0, e.stopDelay + stopLength(e));
    last(e.shakeOffset != 0 || e.shakeRotation != 0, e.shakeDuration);
    last(e.fovPunch != 0, e.fovDuration);
    last(e.linesAmount > 0, e.linesDuration);
    last(e.flashAmount > 0, frames + e.flashDuration);
    last(e.blurAmount > 0, frames + e.blurDuration);
    last(e.chromaAmount > 0, frames + e.chromaDuration);
    return n;
}

void addImpactEvents(std::vector<SceneImpactEvent>& into, const std::vector<SceneImpactEvent>& from) {
    auto same = [](const SceneImpactEvent& a, const SceneImpactEvent& b) {
        return std::abs(a.age - b.age) < 1e-4 && a.shakeSeed == b.shakeSeed && a.still == b.still &&
               length(a.center - b.center) <= 1e-4f * std::max(1.0f, length(a.center)) && a.name == b.name;
    };
    const size_t before = into.size();
    for (const SceneImpactEvent& e : from)
        if (std::none_of(into.begin(), into.begin() + (std::ptrdiff_t)before, [&](const SceneImpactEvent& o) { return same(o, e); })) into.push_back(e);
}

std::vector<SceneImpactEvent> shiftImpactEvents(const std::vector<SceneImpactEvent>& events, const TimeShiftMap& map, double out, double cooked, double at, double ahead) {
    constexpr int kMaxRepeats = 256; // repetitions of one hit that play at the same time
    const double speed = std::abs(map.speed);
    const bool still = !(speed > 1e-9) || !std::isfinite(speed);
    std::vector<SceneImpactEvent> list;
    for (SceneImpactEvent e : events) {
        const double hit = cooked - e.age; // input frame
        if (!e.still && !map.plays(hit)) continue;
        e.still = e.still || still;
        if (e.still) {
            list.push_back(std::move(e));
            continue;
        }
        e.age = (at - hit) / map.speed;
        if (map.speed < 0) e.stopDelay = -(float)(e.stopDelay + stopLength(e)); // the hold lies on the other side of the hit
        e.stopDelay = (float)(e.stopDelay / speed);
        e.stopFrames = (float)(e.stopFrames / speed);
        if (map.range != TimeShiftMap::Range::Loop) {
            list.push_back(std::move(e));
            continue;
        }
        const double period = (map.hi - map.lo + 1.0) / speed, length = impactLength(e) + 1.0; // one sample more: the hit's end is seen
        const double first = e.age - std::max(0.0, std::floor((e.age + ahead) / period)) * period;
        for (int n = 0; n < kMaxRepeats; ++n) {
            e.age = first + n * period;
            if (n > 0 && e.age >= length) break;
            if (out - e.age < map.outFirst - kEps) break;
            list.push_back(e);
        }
    }
    return list;
}

double impactFlashesPerSecond(const std::vector<SceneImpactEvent>& events, double fps, const SceneImpactEvent* around) {
    fps = safeFps(fps);
    // Frames, counted from the cooked one, during which an event shows impact frames or a flash.
    struct Span {
        const SceneImpactEvent* e;
        double lo, hi;
    };
    auto spanOf = [](const SceneImpactEvent& e) {
        const double len = e.still ? 0.0 : frameLength(e) + (e.flashAmount > 0 ? std::max(0.0f, finite(e.flashDuration)) : 0.0f); // a still picture does not flash
        return std::isfinite(e.age) && len > 0 ? Span{&e, -e.age, -e.age + len} : Span{&e, 0, -1};
    };
    double from = -std::numeric_limits<double>::infinity(), to = -from;
    if (around) {
        const Span s = spanOf(*around);
        if (!(s.hi > s.lo)) return 0.0;
        from = s.lo - fps - 1.0;
        to = s.hi + fps + 1.0;
    }
    std::vector<Span> spans;
    for (const SceneImpactEvent& e : events)
        if (const Span s = spanOf(e); s.hi > s.lo && s.hi >= from && s.lo <= to) spans.push_back(s);
    std::stable_sort(spans.begin(), spans.end(), [](const Span& a, const Span& b) { return a.lo < b.lo; }); // oldest first

    auto lum = [](Vec3 c) { return clampT(0.2126f * c.x + 0.7152f * c.y + 0.0722f * c.z, 0.0f, 1.0f); };
    struct Content {
        float level, extreme; // mean luminance of the picture; the last turning point
        int dir = 0;
        std::vector<double> turns; // frames at which the picture has changed by 10 % against the previous direction
    } contents[2] = {{0.02f, 0.02f}, {0.6f, 0.6f}}; // a dark and a bright picture
    int budget = 20000;
    for (size_t i = 0, n; i < spans.size(); i = n) {
        double end = spans[i].hi; // spans that touch are sampled together; between them the picture is at rest
        for (n = i + 1; n < spans.size() && spans[n].lo <= end + 1.0; ++n) end = std::max(end, spans[n].hi);
        size_t live = i;
        for (double f = spans[i].lo; f < end + 1.0 && budget > 0; f += 1.0, --budget) {
            while (live < n && spans[live].hi <= f) ++live;
            SceneImpact s;
            for (size_t k = live; k < n && spans[k].lo <= f + kEps; ++k) {
                if (spans[k].hi <= f) continue;
                SceneImpact one;
                evaluateTones(one, *spans[k].e, std::max(0.0, f - spans[k].lo));
                one.active = true;
                addState(s, one);
            }
            for (Content& c : contents) {
                float L = c.level;
                if (s.frameAmount > 0) {
                    const bool light = (c.level > 0.2f) != (s.frameInvert > 0.5f);
                    L = lerp(L, lum(light ? s.frameLight : s.frameDark), s.frameAmount);
                }
                // The flash is mixed on display-encoded values (docs/spec/29-impact.md §4.2).
                if (s.flash.w > 0) L = srgbToLinear(lerp(linearToSrgb(L), linearToSrgb(lum(s.flash.xyz())), s.flash.w));
                if (c.dir != 0 && (L - c.extreme) * (float)c.dir > 0) c.extreme = L; // still going the same way
                else if (std::abs(L - c.extreme) >= 0.1f) {                         // turned (or the first change)
                    c.dir = L > c.extreme ? 1 : -1;
                    c.extreme = L;
                    c.turns.push_back(f);
                }
            }
        }
    }
    double worst = 0;
    for (const Content& c : contents)
        for (size_t i = 0, j = 0; i < c.turns.size(); ++i) {
            while (j < c.turns.size() && c.turns[j] < c.turns[i] + fps - kEps) ++j;
            worst = std::max(worst, (double)(j - i) / 2.0);
        }
    return worst;
}

std::string impactFlashWarning(double flashesPerSecond) {
    if (!(flashesPerSecond > kMaxFlashesPerSecond)) return {};
    char buf[320];
    std::snprintf(buf, sizeof(buf), "photosensitivity: the impact frames and flashes reach %.3g full-screen flashes per second (limit %g, WCAG 2.3.1), "
                  "which can trigger seizures: lower frames_count, turn frames_alternate or the flash off, or space the impacts out", flashesPerSecond,
                  kMaxFlashesPerSecond);
    return buf;
}

} // namespace vfx

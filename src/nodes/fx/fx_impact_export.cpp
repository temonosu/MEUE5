// Spec: docs/spec/29-impact.md §5.1
#include "nodes/fx/fx_impact_export.h"

#include "core/impact.h"
#include "render/impact_post.h"
#include "render/render_internal.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>
#include <set>
#include <vector>

namespace vfx::fxexp {

namespace {
double r5(double v) { return std::isfinite(v) ? std::round(v * 1e5) / 1e5 + 0.0 : 0.0; }
json vec(Vec3 v) { return json::array({r5(v.x), r5(v.y), r5(v.z)}); }
Vec3 ueCm(Vec3 v) { return {v.x * 100.0f, v.z * 100.0f, v.y * 100.0f}; } // metres Y up -> Unreal centimetres Z up
Vec3 ueDir(Vec3 v) { return {v.x, v.z, v.y}; }
constexpr double kDeg = 180.0 / 3.14159265358979323846;

// Unreal rotator (pitch, yaw, roll in degrees) of a camera basis.
Vec3 ueRotator(const CameraBasis& b) {
    const Vec3 f = normalize(ueDir(b.fwd)), r = normalize(ueDir(b.right)), u = normalize(ueDir(b.up));
    const double yaw = std::atan2((double)f.y, (double)f.x);
    const Vec3 flatRight((float)-std::sin(yaw), (float)std::cos(yaw), 0);
    return {(float)(std::asin(clampT((double)f.z, -1.0, 1.0)) * kDeg), (float)(yaw * kDeg), (float)(std::atan2((double)dot(u, flatRight), (double)dot(r, flatRight)) * kDeg)};
}
float unwind(float a) { return a - 360.0f * std::round(a / 360.0f); }

std::string hitStopStep(const json& e) { // what the game does when the effect has nothing but the hold
    const json& h = e["hit_stop"];
    char buf[512];
    const double delay = h["delay_seconds"].get<double>(); // negative: the effect plays backwards and holds before the hit
    std::snprintf(buf, sizeof(buf), "Hit stop '%s': %.3g s %s the hit set Custom Time Dilation = %.3g on the attacker and the target, and back to 1 after %.3g s "
                  "(Set Timer by Event). Do not dilate the effect: its exported curves already contain the hold, so it would hold twice.",
                  e["name"].get_ref<const std::string&>().c_str(), std::abs(delay),
                  delay < 0 ? "before" : "after", std::max(0.001, h["speed"].get<double>()), h["hold_seconds"].get<double>());
    return buf;
}
} // namespace

struct ImpactExporter::Impl {
    double start, end, step, fps;
    struct Hit {
        SceneImpactEvent e; // as first seen: the place of the hit is where it begins
        double frame = 0;
        double age = 0;  // at the last frame it was seen
        int seen = -1;   // number of that frame
    };
    std::vector<Hit> hits;               // played in the range
    std::set<std::string> played;        // fx.impact names with a hit in `hits`
    std::map<std::string, double> every; // fx.impact names met at all -> longest effect in frames
    json cols = json::object();          // column -> one value per active frame
    int index = -1;                      // number of the current frame

    // The hit `e` belongs to at output frame f, null when none. A hit is its name, seed and time; its place may move. `drift`: when an
    // expression animates the speed or delay of an fx.timeshift the time moves too; then it is the hit that went on from the frame before.
    Hit* find(const SceneImpactEvent& e, double f, bool drift) {
        Hit* best = nullptr;
        double bestScore = 0;
        for (Hit& h : hits) {
            if (h.seen == index || h.e.shakeSeed != e.shakeSeed || h.e.still != e.still) continue; // each hit stands for one event of a frame
            if (drift && (e.still || h.seen != index - 1)) continue;
            const double d = drift ? e.age - h.age : e.still ? e.age - h.e.age : f - e.age - h.frame;
            if (drift ? d <= 1e-6 || d > 2.0 * step + 1e-6 : std::abs(d) >= 1e-3) continue;
            if (h.e.name != e.name) continue;
            const double score = drift ? std::abs(d - step) : length(h.e.center - e.center);
            if (!best || score < bestScore) best = &h, bestScore = score;
        }
        return best;
    }

    void put(const char* column, json value) {
        json& c = cols[column];
        if (c.is_null()) c = json::array();
        c.push_back(std::move(value));
    }
};

ImpactExporter::ImpactExporter(double start, double end, double step, double fps) : d(new Impl) {
    d->start = start;
    d->end = end;
    d->step = step;
    d->fps = std::isfinite(fps) && fps > 0 ? fps : 30.0;
}
ImpactExporter::~ImpactExporter() = default;

void ImpactExporter::frame(const Scene& s, double f) {
    const SceneImpact& m = s.impact;
    ++d->index;
    if (m.events.empty()) return;
    std::vector<const SceneImpactEvent*> open; // playing, not one of the known hits by its time
    for (const SceneImpactEvent& e : m.events) {
        const double first = e.stopFrames > 0 ? std::min(0.0, (double)e.stopDelay) : 0.0; // played backwards, the hold comes before the hit
        const double length = impactLength(e);
        double& longest = d->every[e.name];
        longest = std::max(longest, length - first);
        if (!std::isfinite(e.age) || e.age < first - 1e-6 || e.age >= length - 1e-6) continue; // not yet, or over
        if (Impl::Hit* h = d->find(e, f, false)) {
            h->age = e.age;
            h->seen = d->index;
        } else {
            open.push_back(&e);
        }
    }
    for (const SceneImpactEvent* e : open) {
        Impl::Hit* h = d->find(*e, f, true);
        if (!h) {
            d->played.insert(e->name);
            h = &d->hits.emplace_back(Impl::Hit{*e, f - e->age});
        }
        h->age = e->age;
        h->seen = d->index;
    }
    if (!m.active) return;

    // The camera of the preview with and without the hit, as Unreal location and rotation.
    Camera cam;
    if (s.camera.valid) {
        cam.target = s.camera.target;
        cam.yaw = s.camera.yaw;
        cam.pitch = s.camera.pitch;
        cam.distance = s.camera.distance;
        cam.fovY = s.camera.fovY;
    }
    const CameraBasis still = cameraBasis(cam);
    Camera moved = cam;
    applyImpactCamera(moved, s, SceneRenderOptions{});
    const CameraBasis hit = cameraBasis(moved);
    const Vec3 r0 = ueRotator(still), r1 = ueRotator(hit);

    d->put("frames", r5(f));
    d->put("seconds", r5((f - d->start) / d->fps));
    d->put("camera_location_delta_cm", vec(ueCm(hit.pos) - ueCm(still.pos)));
    d->put("camera_rotation_delta_deg", vec(Vec3(unwind(r1.x - r0.x), unwind(r1.y - r0.y), unwind(r1.z - r0.z))));
    d->put("shake_local_cm", vec(Vec3(-m.shakeOffset.z, m.shakeOffset.x, m.shakeOffset.y) * 100.0f)); // forward, right, up
    d->put("shake_local_deg", vec(m.shakeRotation));                                                    // pitch, yaw, roll
    d->put("camera_fov_deg", r5(cam.fovY));
    d->put("fov_deg", r5(moved.fovY));
    d->put("center_ue_cm", vec(ueCm(m.center)));
    d->put("frame_amount", r5(m.frameAmount));
    d->put("frame_invert", r5(m.frameInvert));
    d->put("frame_threshold", r5(m.frameThreshold));
    d->put("frame_dark", vec(m.frameDark));
    d->put("frame_light", vec(m.frameLight));
    d->put("flash_amount", r5(m.flash.w));
    d->put("flash_falloff", r5(m.flashFalloff));
    d->put("flash_color", vec(m.flash.xyz()));
    d->put("radial_blur", r5(m.radialBlur));
    d->put("chromatic", r5(m.chromatic));
    d->put("speed_lines", r5(m.speedLines));
    d->put("line_seed", r5(m.lineSeed));
    d->put("line_density", r5(m.lineDensity));
    d->put("line_inner", r5(m.lineInner));
    d->put("line_color", vec(m.lineColor));
}

json ImpactExporter::finish(CookContext& ctx, const std::string& fxName) {
    for (const auto& [name, length] : d->every) {
        if (d->played.count(name)) continue;
        if (length > 0)
            ctx.warn("fx.impact '" + name + "' has no hit between the exported frames " + std::to_string((int)d->start) + " and " + std::to_string((int)d->end) +
                     "; it is not exported (check its frame and out.effect's range)");
        else
            ctx.warn("fx.impact '" + name + "' does nothing (strength 0, or the hit stop and every effect off); it is not exported");
    }
    if (d->hits.empty()) return nullptr;
    if (d->step > 1.0 + 1e-9) ctx.warn("frame_step is above 1: the impact frames and the shake of fx.impact are sampled too coarsely for the Level Sequence; use frame_step 1");
    std::stable_sort(d->hits.begin(), d->hits.end(), [](const Impl::Hit& a, const Impl::Hit& b) { return a.frame < b.frame; });

    const double fps = d->fps;
    // Every hit of the range together, whatever node or loop it comes from.
    std::vector<SceneImpactEvent> all;
    for (const Impl::Hit& h : d->hits) {
        all.push_back(h.e);
        all.back().age = -h.frame;
    }
    const double flashes = impactFlashesPerSecond(all, fps);
    if (const std::string w = impactFlashWarning(flashes); !w.empty()) ctx.warn(w);

    json events = json::array();
    for (const Impl::Hit& h : d->hits) {
        const SceneImpactEvent& e = h.e;
        const double twoTone = e.frameAmount > 0 ? (double)e.frameCount * e.frameHold : 0.0;
        json j = {{"name", e.name}, {"frame", r5(h.frame)}, {"seconds", r5((h.frame - d->start) / fps)}, {"center_m", vec(e.center)}, {"center_ue_cm", vec(ueCm(e.center))}};
        auto fade = [&](float duration, float decay, double from) {
            return json{{"start_seconds", r5(from / fps)}, {"duration_seconds", r5(duration / fps)}, {"decay", r5(decay)}};
        };
        if (e.stopFrames > 0) {
            HitStopMap stop;
            stop.frames = e.stopFrames;
            stop.speed = e.stopSpeed;
            j["hit_stop"] = {{"delay_seconds", r5(e.stopDelay / fps)}, {"hold_seconds", r5(stop.length() / fps)}, {"speed", r5(e.stopSpeed)}, {"frames_added", r5(e.stopFrames)},
                             {"first_frame", r5(h.frame + e.stopDelay)}, {"last_frame", r5(h.frame + e.stopDelay + stop.length())}};
        }
        if (e.shakeDuration > 0 && (e.shakeOffset != 0 || e.shakeRotation != 0)) {
            j["shake"] = fade(e.shakeDuration, e.shakeDecay, 0);
            j["shake"].update({{"amplitude_cm", r5(e.shakeOffset * 100.0)}, {"rotation_deg", r5(e.shakeRotation)}, {"frequency_hz", r5(e.shakeFrequency)}, {"seed", e.shakeSeed}});
        }
        if (e.fovDuration > 0 && e.fovPunch != 0) {
            j["fov_punch"] = fade(e.fovDuration, e.fovDecay, 0);
            j["fov_punch"]["degrees"] = r5(e.fovPunch);
        }
        if (twoTone > 0)
            j["impact_frames"] = {{"count", e.frameCount}, {"hold_seconds", r5(e.frameHold / fps)}, {"amount", r5(e.frameAmount)}, {"threshold", r5(e.frameThreshold)},
                                  {"alternate", e.frameAlternate}, {"invert_first", e.frameInvertFirst}, {"dark", vec(e.frameDark)}, {"light", vec(e.frameLight)}};
        if (e.flashAmount > 0 && e.flashDuration > 0) {
            j["flash"] = fade(e.flashDuration, e.flashDecay, twoTone);
            j["flash"].update({{"amount", r5(e.flashAmount)}, {"falloff", r5(e.flashFalloff)}, {"color", vec(e.flashColor)}});
        }
        if (e.blurAmount > 0 && e.blurDuration > 0) {
            j["radial_blur"] = fade(e.blurDuration, e.blurDecay, twoTone);
            j["radial_blur"]["amount"] = r5(e.blurAmount);
        }
        if (e.chromaAmount > 0 && e.chromaDuration > 0) {
            j["chromatic"] = fade(e.chromaDuration, e.chromaDecay, twoTone);
            j["chromatic"]["amount"] = r5(e.chromaAmount);
        }
        if (e.linesAmount > 0 && e.linesDuration > 0) {
            j["speed_lines"] = fade(e.linesDuration, e.linesDecay, 0);
            j["speed_lines"].update({{"amount", r5(e.linesAmount)}, {"density", r5(e.lineDensity)}, {"inner", r5(e.lineInner)}, {"seed", (e.shakeSeed & 1023) * 37 % 1024}, {"color", vec(e.lineColor)}});
        }
        events.push_back(std::move(j));
    }

    json out = json::object();
    out["version"] = 1;
    out["flashes_per_second"] = r5(flashes);
    out["flashes_per_second_limit"] = kMaxFlashesPerSecond;
    if (d->cols.empty()) { // only a hit stop plays in the range: nothing for a camera or the screen, so no assets are named
        out["note"] = "Output time: the curves of this file already contain the hit stop. No camera or screen effect plays in the exported frames: there are no samples "
                      "and no CS_ / PP_ / MPC_ assets; gameplay_steps says how to hold the game.";
        out["gameplay_steps"] = json::array();
        for (const json& e : events) out["gameplay_steps"].push_back(hitStopStep(e));
        out["events"] = std::move(events);
        return out;
    }
    out["note"] = "Output time: the curves of this file already contain the hit stop. samples = the preview's state at every active frame; "
                  "camera deltas are Unreal centimetres / degrees (pitch, yaw, roll) against the unshaken preview camera.";
    out["assets"] = {{"material", "PP_" + fxName}, {"collection", "MPC_" + fxName}};
    for (const json& e : events) // CS_ is only made for a shake or a lens punch
        if (e.contains("shake") || e.contains("fov_punch")) out["assets"]["shake"] = "CS_" + fxName;
    out["events"] = std::move(events);
    out["samples"] = std::move(d->cols);
    return out;
}

} // namespace vfx::fxexp

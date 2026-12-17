// fx.volume scene pass: setup shared with the GPU renderer, CPU march and composite (docs/spec/26-fx-volume.md §4).
#include "render/scene_volume_pass.h"

#include "core/parallel.h"
#include "core/toon.h"
#include "render/render_internal.h"

#include <algorithm>
#include <cmath>

namespace vfx {

namespace {
inline float finiteOr(float v, float fb) { return std::isfinite(v) ? v : fb; }
inline bool finite3v(Vec3 v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }
inline float lum3(Vec3 c) { return 0.2126f * c.x + 0.7152f * c.y + 0.0722f * c.z; }

void localBox(const SceneVolume& v, Vec3& bmin, Vec3& bmax) {
    bmin = v.density->bmin;
    bmax = v.density->bmax;
}

bool boxOk(Vec3 bmin, Vec3 bmax) {
    return bmax.x > bmin.x && bmax.y > bmin.y && bmax.z > bmin.z && finite3v(bmin) && finite3v(bmax);
}

void corners(const Mat4& M, Vec3 bmin, Vec3 bmax, Vec3 out[8]) {
    for (int i = 0; i < 8; ++i)
        out[i] = M.transformPoint(Vec3((i & 1) ? bmax.x : bmin.x, (i & 2) ? bmax.y : bmin.y, (i & 4) ? bmax.z : bmin.z));
}
} // namespace

VolumeView makeVolumeView(const Camera& cam, int w, int h, int ss) {
    VolumeView v;
    v.cam = cam;
    v.ss = std::max(1, ss);
    v.W = std::max(1, w * v.ss);
    v.H = std::max(1, h * v.ss);
    const float aspect = (float)w / (float)std::max(1, h);
    const CameraBasis cb = cameraBasis(cam);
    v.pos = cb.pos;
    v.fwd = cb.fwd;
    v.right = cb.right;
    v.up = cb.up;
    v.ortho = cam.ortho;
    v.tanY = std::tan(clampT(cam.fovY, 1.0f, 170.0f) * kDegToRad * 0.5f);
    v.tanX = v.tanY * aspect;
    v.hh = std::max(cam.orthoHeight, 1e-6f) * 0.5f;
    v.hw = v.hh * aspect;
    v.vp = cam.projection(aspect) * cam.view();
    const float zf = std::max(cam.farZ, std::max(cam.nearZ, 1e-5f) * 2.0f); // Camera::projection's far plane
    if (std::isfinite(zf)) v.farD = zf;
    return v;
}

VolumeRenderOptions toRenderOptions(const SceneVolume& v) {
    const SceneVolumeShading& s = v.shading;
    VolumeRenderOptions o;
    o.densityScale = std::max(0.0f, finiteOr(s.densityScale * v.densityMul, 0.0f));
    o.shadowDensity = std::max(0.0f, finiteOr(s.shadowDensity, 1.0f));
    o.steps = clampT(s.steps, 1, 4096);
    o.shadowSteps = clampT(s.shadowSteps, 1, 1024);
    o.albedo = s.albedo;
    o.temperature = v.temperature && !v.temperature->empty() ? v.temperature.get() : nullptr;
    o.emissionRamp = s.emissionRamp.keys.empty() ? nullptr : &s.emissionRamp;
    o.emissionScale = std::max(0.0f, finiteOr(s.emissionScale * v.emissiveMul, 0.0f));
    o.multiScatter = s.multiScatter;
    o.anisotropy = s.anisotropy;
    o.blackbody = s.blackbody;
    o.blackbodyKelvin = s.blackbodyKelvin;
    o.blackbodyIntensity = s.blackbodyIntensity;
    o.fireLight = s.fireLight;
    o.fireLightRadius = s.fireLightRadius;
    o.light2Color = Vec3(0);
    o.skyAmbient = s.skyAmbient;
    o.groundColor = s.groundColor;
    o.ambientOcclusion = s.ambientOcclusion;
    o.jitter = s.jitter;
    o.jitterSeed = s.jitterSeed;
    o.adaptive = s.adaptive;
    o.adaptiveThreshold = s.adaptiveThreshold;
    o.adaptiveRefine = s.adaptiveRefine;
    o.detailAmount = s.detailAmount;
    o.detailScale = s.detailScale;
    o.detailOctaves = s.detailOctaves;
    o.detailOffset = s.detailOffset;
    o.shadowTint = s.shadowTint;
    o.albedoDense = s.albedoDense;
    const SceneVolumeToon& t = s.toon;
    o.toon.enabled = t.enabled;
    o.toon.bands = t.bands;
    o.toon.bandSoftness = t.bandSoftness;
    o.toon.ramp = t.ramp.keys.empty() ? nullptr : &t.ramp;
    o.toon.smoothing = t.smoothing;
    o.toon.emissionBands = t.emissionBands;
    o.toon.hardAlpha = t.hardAlpha;
    o.toon.alphaThreshold = t.alphaThreshold;
    o.toon.alphaSoftness = t.alphaSoftness;
    o.toon.outlineWidth = t.outlineWidth;
    o.toon.outlineOutside = t.outlineOutside;
    o.toon.lineColor = t.lineColor;
    o.toon.innerLineWidth = t.innerLineWidth;
    o.toon.lineDepthThreshold = t.lineDepthThreshold;
    o.toon.rimWidth = t.rimWidth;
    o.toon.rimColor = t.rimColor;
    o.toon.rimFacing = t.rimFacing;
    o.background = Vec4(0, 0, 0, 0);
    return o;
}

void expandVolumeBounds(BBox& box, const SceneItem& item) {
    if (!item.volume || !item.volume->density || item.volume->density->empty()) return;
    Vec3 bmin, bmax;
    localBox(*item.volume, bmin, bmax);
    if (!boxOk(bmin, bmax)) return;
    Vec3 c[8];
    corners(item.transform, bmin, bmax, c);
    for (const Vec3& p : c)
        if (finite3v(p)) box.expand(p);
}

void setupSceneVolumes(ScenePassVolumes& out, const Scene& s, const VolumeView& view, bool buildGrids) {
    out.vols.clear();
    out.droppedLights = 0;
    out.fog = false;
    out.lt.clear();
    out.beer.clear();
    // Key light of toon volumes: the first directional light of the scene.
    Vec3 keyTravel(-0.4f, -0.8f, -0.45f);
    for (const SceneLight& l : s.lights)
        if (l.type == SceneLight::Type::Directional && finite3v(l.direction) && length(l.direction) > 1e-6f) {
            keyTravel = l.direction;
            break;
        }
    keyTravel = normalize(keyTravel);
    for (size_t idx = 0; idx < s.items.size(); ++idx) {
        const SceneItem& it = s.items[idx];
        if (it.kind != SceneItemKind::Volume || !it.volume) continue;
        const SceneVolume& v = *it.volume;
        if (!v.density || v.density->empty() || v.density->components != 1) continue;
        Vec3 bmin, bmax;
        localBox(v, bmin, bmax);
        if (!boxOk(bmin, bmax)) continue;
        const Mat4 M = it.transform;
        const Mat4 Mi = M.inverse();
        bool finiteM = true;
        for (float f : Mi.m) finiteM = finiteM && std::isfinite(f);
        for (float f : M.m) finiteM = finiteM && std::isfinite(f);
        if (!finiteM) continue;
        // A singular transform (scale 0) has no visible volume.
        {
            const Vec3 ex = M.transformDir(Vec3(1, 0, 0)), ey = M.transformDir(Vec3(0, 1, 0)), ez = M.transformDir(Vec3(0, 0, 1));
            const float det = dot(ex, cross(ey, ez));
            if (!(std::abs(det) > 1e-12f)) continue;
        }
        SceneVolumeEntry e;
        e.item = &it;
        e.index = (int)idx;
        Vec3 cw[8];
        corners(M, bmin, bmax, cw);
        BBox wb;
        for (const Vec3& p : cw) wb.expand(p);
        const Vec3 centreW = M.transformPoint((bmin + bmax) * 0.5f);
        e.key = length2(centreW - view.pos);
        // Screen rectangle: rays outside the projected box miss it (exact); a corner behind the camera = full screen.
        bool full = false;
        float sx0 = 1e30f, sy0 = 1e30f, sx1 = -1e30f, sy1 = -1e30f;
        for (const Vec3& p : cw) {
            const Vec4 c = view.vp.transform(Vec4(p, 1.0f));
            if (!(c.w > 1e-6f) || !std::isfinite(c.x + c.y + c.w)) { full = true; break; }
            const float sx = (c.x / c.w * 0.5f + 0.5f) * (float)view.W, sy = (0.5f - c.y / c.w * 0.5f) * (float)view.H;
            sx0 = std::min(sx0, sx);
            sx1 = std::max(sx1, sx);
            sy0 = std::min(sy0, sy);
            sy1 = std::max(sy1, sy);
        }
        if (full) {
            e.x0 = e.y0 = 0;
            e.x1 = view.W;
            e.y1 = view.H;
        } else {
            e.x0 = clampT((int)std::floor(sx0) - 1, 0, view.W);
            e.y0 = clampT((int)std::floor(sy0) - 1, 0, view.H);
            e.x1 = clampT((int)std::ceil(sx1) + 1, 0, view.W);
            e.y1 = clampT((int)std::ceil(sy1) + 1, 0, view.H);
        }
        if (e.x1 <= e.x0 || e.y1 <= e.y0) continue;

        auto m = std::make_unique<volq::VolumeMarcher>();
        volq::VolumeMarcher& mm = *m;
        mm.vol = &v;
        mm.opts = toRenderOptions(v);
        const VolumeRenderOptions& o = mm.opts;
        const SceneVolumeShading& sh = v.shading;
        mm.den = volq::ScalarField(v.density.get());
        if (!mm.den.valid()) continue;
        mm.temp = volq::ScalarField(o.temperature, true);
        mm.flame = volq::ScalarField(v.flame && !v.flame->empty() && v.flame->components == 1 ? v.flame.get() : nullptr, true);
        mm.M = M;
        mm.Mi = Mi;
        mm.bmin = bmin;
        mm.bmax = bmax;
        mm.diag = length(bmax - bmin);
        mm.steps = o.steps;
        mm.dt = mm.diag / (float)mm.steps;
        mm.sigmaScale = o.densityScale;
        mm.shadowScale = mm.sigmaScale * o.shadowDensity;
        mm.emissionK = o.emissionScale * mm.sigmaScale;
        mm.fallbackRamp = volq::defaultEmissionRamp();
        mm.ramp = o.emissionRamp ? o.emissionRamp : &mm.fallbackRamp;
        mm.emission = mm.temp.valid();
        const float flameI = std::max(0.0f, finiteOr(sh.flameIntensity, 0.0f)) * std::max(0.0f, finiteOr(v.emissiveMul, 0.0f));
        mm.flameK = Vec3(std::max(0.0f, finiteOr(sh.flameColor.x, 0.0f)), std::max(0.0f, finiteOr(sh.flameColor.y, 0.0f)),
                        std::max(0.0f, finiteOr(sh.flameColor.z, 0.0f))) * flameI;
        mm.flameOn = mm.flame.valid() && (mm.flameK.x > 0 || mm.flameK.y > 0 || mm.flameK.z > 0);
        mm.albedo = sh.albedo;
        mm.lm.ms = saturate(finiteOr(o.multiScatter, 0.0f));
        mm.lm.g = clampT(finiteOr(o.anisotropy, 0.0f), -0.95f, 0.95f);
        mm.lm.tinted = o.shadowTint.x != 1 || o.shadowTint.y != 1 || o.shadowTint.z != 1;
        if (mm.lm.tinted)
            mm.lm.invTint = Vec3(1.0f / clampT(o.shadowTint.x, 0.05f, 20.0f), 1.0f / clampT(o.shadowTint.y, 0.05f, 20.0f),
                                 1.0f / clampT(o.shadowTint.z, 0.05f, 20.0f));
        mm.dense = o.albedoDense.x != 1 || o.albedoDense.y != 1 || o.albedoDense.z != 1;
        mm.albedoDense = o.albedoDense;
        mm.detail = o.detailAmount > 0;
        mm.detailA = clampT(o.detailAmount, 0.0f, 0.95f);
        mm.detailInv = 1.0f / std::max(o.detailScale, 1e-4f);
        mm.detailOffset = o.detailOffset;
        mm.detailOctaves = o.detailOctaves;
        mm.adaptive = o.adaptive;
        mm.refine = clampT(o.adaptiveRefine, 2, 16);
        mm.adaptThr = clampT(o.adaptiveThreshold, 1e-3f, 1.0f);
        mm.blackbody = o.blackbody;
        mm.bbK = std::max(0.0f, o.blackbodyKelvin);
        mm.bbI = std::max(0.0f, o.blackbodyIntensity);
        mm.jitter = o.jitter;
        mm.jitterSeed = o.jitterSeed;
        mm.toon = sh.toon.enabled;
        mm.toonTheta = clampT(finiteOr(sh.toon.alphaThreshold, 0.5f), 0.001f, 0.999f);
        mm.keyTravelW = keyTravel;
        const float ambK = std::max(0.0f, finiteOr(sh.ambientScale, 0.0f));
        mm.ambient = s.environment.ambient * ambK;
        mm.groundColor = o.groundColor;
        mm.sky = o.skyAmbient;

        // Lights: the four most important (luminance x falloff at the nearest point of the world box).
        struct Cand {
            float imp;
            size_t index;
        };
        std::vector<Cand> cand;
        for (size_t li = 0; li < s.lights.size(); ++li) {
            const SceneLight& l = s.lights[li];
            const Vec3 rad = l.color * (std::isfinite(l.intensity) ? std::max(0.0f, l.intensity) : 0.0f);
            if (!finite3v(rad)) continue;
            float att = 1.0f;
            if (l.type == SceneLight::Type::Point) {
                if (!finite3v(l.position)) continue;
                const Vec3 q(clampT(l.position.x, wb.min.x, wb.max.x), clampT(l.position.y, wb.min.y, wb.max.y), clampT(l.position.z, wb.min.z, wb.max.z));
                const float f = 1.0f - saturate(length(l.position - q) / std::max(l.radius, 1e-4f));
                att = f * f;
            } else if (!finite3v(l.direction) || !(length(l.direction) > 1e-6f)) {
                continue;
            }
            const float imp = lum3(rad) * att;
            if (imp > 0) cand.push_back({imp, li});
        }
        std::stable_sort(cand.begin(), cand.end(), [](const Cand& a, const Cand& b) { return a.imp > b.imp; });
        if ((int)cand.size() > volq::kMaxVolumeLights) {
            out.droppedLights += cand.size() - (size_t)volq::kMaxVolumeLights;
            cand.resize((size_t)volq::kMaxVolumeLights);
        }
        std::sort(cand.begin(), cand.end(), [](const Cand& a, const Cand& b) { return a.index < b.index; });
        for (const Cand& c : cand) {
            const SceneLight& l = s.lights[c.index];
            volq::MarchLight ml;
            ml.point = l.type == SceneLight::Type::Point;
            ml.rad = l.color * std::max(0.0f, l.intensity);
            if (ml.point) {
                ml.posW = l.position;
                ml.posL = Mi.transformPoint(l.position);
                ml.radius = std::max(l.radius, 1e-4f);
            } else {
                ml.travelW = normalize(l.direction);
                ml.travelL = normalize(Mi.transformDir(ml.travelW));
            }
            mm.lights.push_back(std::move(ml));
        }
        if (buildGrids) {
            const int shSteps = o.shadowSteps;
            for (volq::MarchLight& ml : mm.lights) {
                if (ml.point) volq::buildPointShadow(ml.shadow, mm.den, ml.posL, mm.shadowScale, shSteps);
                else ml.shadow.build(mm.den, ml.travelL, mm.shadowScale, shSteps);
            }
            if (mm.sky) {
                const float occ = mm.shadowScale * std::max(0.0f, o.ambientOcclusion);
                mm.skyT.build(mm.den, normalize(Mi.transformDir(Vec3(0, -1, 0))), occ, shSteps, volq::kAmbientGridMax);
                mm.groundT.build(mm.den, normalize(Mi.transformDir(Vec3(0, 1, 0))), occ, shSteps, volq::kAmbientGridMax);
            }
            if (mm.toon) mm.keyShadow.build(mm.den, normalize(Mi.transformDir(keyTravel)), mm.shadowScale, shSteps);
        }
        mm.fire = buildGrids && !mm.toon ? volq::buildFireLightGrid(*v.density, o) : volq::LightGrid{};
        mm.fireK = std::max(0.0f, o.fireLight);
        e.toon = mm.toon;
        e.m = std::move(m);
        out.vols.push_back(std::move(e));
    }
    std::stable_sort(out.vols.begin(), out.vols.end(), [](const SceneVolumeEntry& a, const SceneVolumeEntry& b) {
        if (a.key != b.key) return a.key > b.key;
        return a.index < b.index;
    });
    out.fog = !out.vols.empty() && !s.environment.volumeBehindTranslucency;
}

void toonPrePass(ScenePassVolumes& vp, const VolumeView& view, const float* depth) {
    for (SceneVolumeEntry& e : vp.vols) {
        if (!e.toon) continue;
        const volq::VolumeMarcher& m = *e.m;
        Image data(view.W, view.H, Vec4(0, 0, 0, 1));
        e.toonDepth.assign((size_t)view.W * view.H, -1.0f);
        parallelFor(e.y0, e.y1, 2, [&](int64_t yb, int64_t ye) {
            for (int y = (int)yb; y < (int)ye; ++y)
                for (int x = e.x0; x < e.x1; ++x) {
                    const size_t idx = (size_t)y * view.W + x;
                    Vec3 ro, rd;
                    view.ray(x, y, ro, rd);
                    const float tEnd = depth ? view.rayEnd(ro, rd, depth[idx]) : std::numeric_limits<float>::infinity();
                    float vdHit;
                    data.set(x, y, volq::marchVolumeToon(m, ro, rd, tEnd, x, y, view.pos, view.fwd, vdHit));
                    e.toonDepth[idx] = vdHit;
                }
        });
        VolumeRenderOptions o = m.opts;
        o.width = view.W;
        o.height = view.H;
        o.camera = view.cam;
        o.autoFrame = false;
        o.output = VolumeOutput::Beauty;
        o.background = Vec4(0, 0, 0, 0);
        o.lightDir = m.keyTravelW;
        const float ss = (float)view.ss;
        o.toon.outlineWidth *= ss;
        o.toon.innerLineWidth *= ss;
        o.toon.rimWidth *= ss;
        e.toonColor = volq::resolveToon(data, *m.vol->density, o);
    }
}

void runVolumePassCpu(ScenePassVolumes& vp, const VolumeView& view, std::vector<Vec4>& acc, const std::vector<float>& depth) {
    if (vp.vols.empty()) return;
    const int W = view.W, H = view.H;
    toonPrePass(vp, view, depth.data());
    int rx0 = W, ry0 = H, rx1 = 0, ry1 = 0;
    for (const SceneVolumeEntry& e : vp.vols) {
        rx0 = std::min(rx0, e.x0);
        ry0 = std::min(ry0, e.y0);
        rx1 = std::max(rx1, e.x1);
        ry1 = std::max(ry1, e.y1);
    }
    if (vp.fog) {
        vp.lt.assign((size_t)W * H, Vec4(0, 0, 0, 1));
        vp.beer.assign((size_t)W * H, Vec2(std::numeric_limits<float>::infinity(), -std::numeric_limits<float>::infinity()));
    }
    if (rx1 <= rx0 || ry1 <= ry0) return;
    const float inf = std::numeric_limits<float>::infinity();
    parallelFor(ry0, ry1, 1, [&](int64_t yb, int64_t ye) {
        for (int y = (int)yb; y < (int)ye; ++y)
            for (int x = rx0; x < rx1; ++x) {
                const size_t idx = (size_t)y * W + x;
                Vec3 ro, rd;
                view.ray(x, y, ro, rd);
                const float tEnd = view.rayEnd(ro, rd, depth[idx]);
                Vec3 Lc(0), Ec(0);
                float Tc = 1.0f, vdA = inf, vdB = -inf;
                bool any = false;
                for (const SceneVolumeEntry& e : vp.vols) {
                    if (x < e.x0 || x >= e.x1 || y < e.y0 || y >= e.y1) continue;
                    if (e.toon) {
                        const Vec4 c = e.toonColor->at(x, y);
                        const float a = saturate(c.w);
                        if (!(a > 0)) continue;
                        Lc = Vec3(c.x, c.y, c.z) * a + Lc * (1.0f - a);
                        Ec = Ec * (1.0f - a);
                        Tc *= 1.0f - a;
                        const float vh = e.toonDepth[idx];
                        if (vh >= 0) {
                            vdA = std::min(vdA, vh);
                            vdB = std::max(vdB, vh + 1e-4f);
                        }
                        any = true;
                        continue;
                    }
                    const volq::MarchResult r = volq::marchVolume(*e.m, ro, rd, tEnd, x, y, view.pos, view.fwd);
                    if (r.T == 1.0f && r.L.x == 0 && r.L.y == 0 && r.L.z == 0 && r.E.x == 0 && r.E.y == 0 && r.E.z == 0) continue;
                    Lc = (r.L + r.E) + Lc * r.T;
                    Ec = r.E + Ec * r.T;
                    Tc *= r.T;
                    if (r.hit) {
                        vdA = std::min(vdA, r.vdA);
                        vdB = std::max(vdB, r.vdB);
                    }
                    any = true;
                }
                if (!any) continue;
                Vec4& dst = acc[idx];
                const float Av = saturate(std::max(1.0f - Tc, lum3(Ec)));
                dst.x = Lc.x + Tc * dst.x;
                dst.y = Lc.y + Tc * dst.y;
                dst.z = Lc.z + Tc * dst.z;
                dst.w = Av + (1.0f - Av) * dst.w;
                if (vp.fog) {
                    vp.lt[idx] = Vec4(Lc, Tc);
                    vp.beer[idx] = Vec2(vdA, vdB);
                }
            }
    });
}

} // namespace vfx

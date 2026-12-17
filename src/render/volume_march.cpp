// Per-ray march of an fx.volume scene layer (docs/spec/26-fx-volume.md §4.3). The per-step maths mirrors the quality
// path of renderVolumeCpu (src/render/volume_render.cpp) with a list of directional / point lights, local space,
// an opaque hold-out and flame emission; with one directional light, an identity transform and no hold-out it gives
// img.rendervolume's picture (REQ-FXVOL-010).
#include "render/volume_march.h"

#include <algorithm>
#include <cmath>

namespace vfx::volq {

void buildPointShadow(ShadowGrid& g, const ScalarField& den, Vec3 posL, float sigmaScale, int steps, int maxRes) {
    const Volume& v = *den.v;
    g.nx = std::min(v.nx, maxRes);
    g.ny = std::min(v.ny, maxRes);
    g.nz = std::min(v.nz, maxRes);
    g.bmin = v.bmin;
    g.bmax = v.bmax;
    const Vec3 size = g.bmax - g.bmin;
    const Vec3 cell(size.x / g.nx, size.y / g.ny, size.z / g.nz);
    g.invCell = Vec3(cell.x != 0 ? 1.0f / cell.x : 0.0f, cell.y != 0 ? 1.0f / cell.y : 0.0f, cell.z != 0 ? 1.0f / cell.z : 0.0f);
    g.T.assign((size_t)g.nx * g.ny * g.nz, 1.0f);
    if (!(sigmaScale > 0) || !std::isfinite(posL.x + posL.y + posL.z)) return;
    steps = std::max(1, steps);
    parallelFor(0, (int64_t)g.nz * g.ny, 4, [&](int64_t b, int64_t e) {
        for (int64_t zy = b; zy < e; ++zy) {
            const int z = (int)(zy / g.ny), y = (int)(zy % g.ny);
            for (int x = 0; x < g.nx; ++x) {
                const Vec3 p(g.bmin.x + (x + 0.5f) * cell.x, g.bmin.y + (y + 0.5f) * cell.y, g.bmin.z + (z + 0.5f) * cell.z);
                const Vec3 dv = posL - p;
                const float dist = length(dv);
                if (!(dist > 1e-6f)) continue;
                const Vec3 dir = dv / dist;
                float t0, t1;
                if (!intersectBox(p, dir, g.bmin, g.bmax, t0, t1)) continue;
                const float tE = std::min(t1, dist);
                const float ds = tE / (float)steps;
                float sum = 0;
                for (int k = 0; k < steps; ++k) sum += den.sample(p + dir * ((k + 0.5f) * ds));
                g.T[((size_t)z * g.ny + y) * g.nx + x] = std::exp(-sigmaScale * sum * ds);
            }
        }
    });
}

namespace {

struct LocalRay {
    Vec3 o, d;          // local origin and unit direction
    float k = 1;        // local length of one world metre along the ray
    float s0 = 0, s1 = 0, sEnd = 0;
    float vd0 = 0, vdK = 0; // view depth at s: vd0 + s * vdK
    bool ok = false;
};

LocalRay localRay(const VolumeMarcher& m, Vec3 ro, Vec3 rd, float tEnd, Vec3 camPos, Vec3 camFwd) {
    LocalRay r;
    r.o = m.Mi.transformPoint(ro);
    const Vec3 dL = m.Mi.transformDir(rd);
    r.k = length(dL);
    if (!(r.k > 1e-12f) || !std::isfinite(r.k) || !std::isfinite(r.o.x + r.o.y + r.o.z)) return r;
    r.d = dL / r.k;
    r.sEnd = tEnd * r.k;
    if (!intersectBox(r.o, r.d, m.bmin, m.bmax, r.s0, r.s1)) return r;
    if (!(r.s0 < r.sEnd)) return r;
    r.vd0 = dot(ro - camPos, camFwd);
    r.vdK = dot(rd, camFwd) / r.k;
    r.ok = true;
    return r;
}

} // namespace

MarchResult marchVolume(const VolumeMarcher& m, Vec3 ro, Vec3 rd, float tEnd, int px, int py, Vec3 camPos, Vec3 camFwd) {
    MarchResult res;
    if (!m.valid()) return res;
    const LocalRay r = localRay(m, ro, rd, tEnd, camPos, camFwd);
    if (!r.ok) return res;
    const float s0 = r.s0, sEnd = r.sEnd;
    const int n = clampT((int)std::ceil((r.s1 - s0) / m.dt), 1, m.steps * 2);
    const float ds = (r.s1 - s0) / (float)n;
    const float j = m.jitter ? jitterOffset(px, py, m.jitterSeed) : 0.5f;
    const int nl = (int)m.lights.size();
    float cosL[kMaxVolumeLights] = {0, 0, 0, 0};
    bool anyPoint = false;
    for (int l = 0; l < nl; ++l) {
        if (m.lights[(size_t)l].point) anyPoint = true;
        else cosL[l] = dot(m.lights[(size_t)l].travelW, -rd);
    }
    const bool phasePoint = m.lm.g != 0.0f;
    float T = 1.0f;
    Vec3 L(0), E(0);
    float sFirst = -1.0f, sLast = s0;

    auto densityAt = [&](Vec3 p) {
        float d = std::max(0.0f, m.den.sample(p));
        if (m.detail) d = erode(d, p, m.detailA, m.detailInv, m.detailOffset, m.detailOctaves);
        return d;
    };
    // One integration step at p (local) with density d over local length dl starting at sStart. False when opaque.
    auto step = [&](Vec3 p, float d, float dl, float sStart) {
        if (m.emission) {
            const float tv = m.temp.sample(p);
            if (tv > 0) {
                const Vec3 c = m.blackbody ? blackbodyChroma(tv * m.bbK) * (m.bbI * tv * tv * tv * tv) : m.ramp->eval(tv).xyz();
                E += c * (m.emissionK * dl * T);
                if (sFirst < 0 && (c.x + c.y + c.z) * (m.emissionK * dl) > 1e-6f) sFirst = sStart; // Beer map start (§4.5)
            }
        }
        if (m.flameOn) {
            const float fv = m.flame.sample(p);
            if (fv > 0) {
                E += m.flameK * (fv * dl * T);
                if (sFirst < 0 && (m.flameK.x + m.flameK.y + m.flameK.z) * (fv * dl) > 1e-6f) sFirst = sStart;
            }
        }
        if (d <= 0) return true;
        const float a = 1.0f - std::exp(-d * m.sigmaScale * dl);
        const float wgt = T * a;
        if (sFirst < 0 && d * m.sigmaScale * dl > 1e-6f) sFirst = sStart;
        Vec3 Li(0);
        Vec3 pW(0);
        if (anyPoint) pW = m.M.transformPoint(p);
        for (int l = 0; l < nl; ++l) {
            const MarchLight& lt = m.lights[(size_t)l];
            const float Ts = lt.shadow.sample(p);
            if (!lt.point) {
                Li += lt.rad * m.lm.eval(Ts, cosL[l], true);
                continue;
            }
            const Vec3 dv = pW - lt.posW;
            const float dist = length(dv);
            const float f = 1.0f - saturate(dist / lt.radius);
            const float att = f * f;
            if (!(att > 0)) continue;
            const bool usePhase = phasePoint && dist > 1e-6f;
            const float c = usePhase ? dot(dv / dist, -rd) : 0.0f;
            Li += lt.rad * (m.lm.eval(Ts, c, usePhase) * att);
        }
        if (m.sky) Li += m.ambient * m.skyT.sample(p) + m.groundColor * m.groundT.sample(p);
        else Li += m.ambient;
        if (!m.fire.empty()) Li += sampleLightGrid(m.fire, p) * m.fireK;
        Vec3 alb = m.albedo;
        if (m.dense) alb = m.albedo * lerp(Vec3(1), m.albedoDense, saturate(d));
        L += alb * Li * wgt;
        T *= 1.0f - a;
        if (T < 1e-5f) { T = 0; return false; }
        return true;
    };

    for (int i = 0; i < n; ++i) {
        const float a0 = s0 + (float)i * ds;
        if (!(a0 < sEnd)) break;
        const bool last = a0 + ds > sEnd;
        const float len = last ? sEnd - a0 : ds;
        // Unclipped steps sample exactly where renderVolumeCpu does (the step grid does not move with the hold-out).
        const float sS = last ? a0 + j * len : s0 + ((float)i + j) * ds;
        const Vec3 p = r.o + r.d * sS;
        const float d = densityAt(p);
        sLast = a0 + len;
        if (m.adaptive && 1.0f - std::exp(-d * m.sigmaScale * len) > m.adaptThr) {
            const float dl = len / (float)m.refine;
            bool go = true;
            for (int k = 0; k < m.refine && go; ++k) {
                const float sq = last ? a0 + ((float)k + j) * dl : s0 + ((float)i + ((float)k + j) / (float)m.refine) * ds;
                const Vec3 q = r.o + r.d * sq;
                go = step(q, densityAt(q), dl, a0 + (float)k * dl);
            }
            if (!go) break;
        } else if (!step(p, d, len, a0)) {
            break;
        }
        if (last) break;
    }
    res.L = L;
    res.E = E;
    res.T = T;
    if (sFirst >= 0) {
        res.hit = true;
        res.vdA = r.vd0 + sFirst * r.vdK;
        res.vdB = r.vd0 + sLast * r.vdK;
    }
    return res;
}

Vec4 marchVolumeToon(const VolumeMarcher& m, Vec3 ro, Vec3 rd, float tEnd, int px, int py, Vec3 camPos, Vec3 camFwd, float& vdHit) {
    vdHit = -1.0f;
    const Vec4 none(0, 0, 0, 1);
    if (!m.valid()) return none;
    const LocalRay r = localRay(m, ro, rd, tEnd, camPos, camFwd);
    if (!r.ok) return none;
    const float s0 = r.s0, sEnd = r.sEnd;
    const int n = clampT((int)std::ceil((r.s1 - s0) / m.dt), 1, m.steps * 2);
    const float ds = (r.s1 - s0) / (float)n;
    const float j = m.jitter ? jitterOffset(px, py, m.jitterSeed) : 0.5f;
    // Depth reference in local space (renderVolumeCpu: toonDepthRef with the camera position and forward).
    const Vec3 camL = m.Mi.transformPoint(camPos);
    const Vec3 fwdL = normalize(m.Mi.transformDir(camFwd));
    const float toonRef = toonDepthRef(*m.den.v, camL, fwdL);
    const float sixNorm = 1.0f / (1.0f + 0.875f * m.lm.ms);
    float T = 1.0f, lc = 0.0f, hsum = 0.0f, sHit = 0.0f;
    bool hit = false;
    auto densityAt = [&](Vec3 p) {
        float d = std::max(0.0f, m.den.sample(p));
        if (m.detail) d = erode(d, p, m.detailA, m.detailInv, m.detailOffset, m.detailOctaves);
        return d;
    };
    auto step = [&](Vec3 p, float d, float dl, float ts) {
        if (m.emission) {
            const float tv = m.temp.sample(p);
            if (tv > 0) hsum += tv * m.emissionK * dl * T;
        }
        if (d <= 0) return true;
        const float a = 1.0f - std::exp(-d * m.sigmaScale * dl);
        const float wgt = T * a;
        lc += m.lm.eval(m.keyShadow.sample(p), 0.0f, false).x * (wgt * sixNorm);
        T *= 1.0f - a;
        if (!hit && 1.0f - T >= m.toonTheta) {
            hit = true;
            sHit = ts;
        }
        if (T < 1e-5f) { T = 0; return false; }
        return true;
    };
    for (int i = 0; i < n; ++i) {
        const float a0 = s0 + (float)i * ds;
        if (!(a0 < sEnd)) break;
        const bool last = a0 + ds > sEnd;
        const float len = last ? sEnd - a0 : ds;
        const float sS = last ? a0 + j * len : s0 + ((float)i + j) * ds;
        const Vec3 p = r.o + r.d * sS;
        const float d = densityAt(p);
        if (m.adaptive && 1.0f - std::exp(-d * m.sigmaScale * len) > m.adaptThr) {
            const float dl = len / (float)m.refine;
            bool go = true;
            for (int k = 0; k < m.refine && go; ++k) {
                const float sq = last ? a0 + ((float)k + j) * dl : s0 + ((float)i + ((float)k + j) / (float)m.refine) * ds;
                const Vec3 q = r.o + r.d * sq;
                go = step(q, densityAt(q), dl, sq);
            }
            if (!go) break;
        } else if (!step(p, d, len, sS)) {
            break;
        }
        if (last) break;
    }
    const float op = 1.0f - T;
    if (hit) vdHit = r.vd0 + sHit * r.vdK;
    return Vec4(op > 1e-6f ? saturate(lc / op) : 0.0f, op, 1.0f - std::exp(-hsum),
                hit ? saturate((sHit - toonRef) / std::max(m.diag, 1e-6f)) : 1.0f);
}

} // namespace vfx::volq

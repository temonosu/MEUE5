// sim.particles — point particle system. Spec: docs/spec/08-nodes-sim-volume.md §C1 REQ-SIM-001; collisions,
// secondary emission, extra forces, rotation and flipbook frames: REQ-SIM-030..033 (design: docs/spec/21-quality.md §5).
// Particles are kept as a points-only Geometry (so step_code can read and write any attribute) plus the
// per-particle base size. Each frame advances in `substeps` semi-implicit Euler steps; particles emitted
// inside a step are born at evenly spread sub-times and advanced by their partial age.
#include "core/hash.h"
#include "core/noise.h"
#include "core/parallel.h"
#include "core/sim.h"
#include "core/wrangle.h"

#include <cctype>
#include <cstdio>

namespace vfx {
namespace {

struct ParticleState {
    Geometry geo;
    std::vector<float> baseSize;    // pscale before size_over_life, aligned with the points
    std::vector<float> spin;        // angular velocity (deg/s), aligned with the points
    std::vector<float> frameOffset; // flipbook start frame offset, aligned with the points
    std::vector<uint8_t> stuck;     // collision_response = stick: the particle no longer moves
    std::vector<uint8_t> hit;       // collided during the current step (secondary emission)
    double carry = 0;               // fractional emission carried to the next step
    uint32_t nextId = 0;
    bool havePrevCenter = false;
    Vec3 prevCenter;                // emitter centre of the previous frame (inherit_emitter_motion)
};

// Per-particle vectors kept aligned with the points.
void growAux(ParticleState& st) {
    const size_t n = st.geo.pointCount();
    st.baseSize.resize(n, 0.0f);
    st.spin.resize(n, 0.0f);
    st.frameOffset.resize(n, 0.0f);
    st.stuck.resize(n, 0);
    st.hit.resize(n, 0);
}

// Options of REQ-SIM-030..033; everything is off by default so old projects simulate exactly as before.
struct Extras {
    // collisions
    const Volume* collider = nullptr;
    bool colliderSdf = true;
    float colliderIso = 0.5f;
    int response = 0; // 0 bounce, 1 stick, 2 kill
    // secondary emission (only generation-0 particles spawn)
    float trailRate = 0;
    int deathSpawn = 0, collisionSpawn = 0;
    Vec2 secSpeed, secLife, secSize;
    float secCosSpread = 1, secInherit = 0;
    bool secondary = false;
    // rotation / flipbook frames
    bool rotation = false;
    Vec2 rot0, spinRange;
    float spinDrag = 0;
    int frames = 0, frameMode = 0;
    float frameRate = 30;
    bool frameRandom = false;
    uint32_t seed = 0;
};

Extras readExtras(const EvalParams& p, const Volume* collider) {
    Extras x;
    x.collider = collider;
    x.colliderSdf = p.menu("collider_mode") == 0;
    x.colliderIso = p.f("collider_iso");
    x.response = p.menu("collision_response");
    x.trailRate = std::max(0.0f, p.f("trail_rate"));
    x.deathSpawn = clampT(p.i("death_spawn"), 0, 1000);
    x.collisionSpawn = clampT(p.i("collision_spawn"), 0, 1000);
    x.secSpeed = p.v2("secondary_speed");
    x.secLife = p.v2("secondary_life");
    x.secSize = p.v2("secondary_size");
    x.secCosSpread = std::cos(clampT(p.f("secondary_spread"), 0.0f, 180.0f) * kDegToRad);
    x.secInherit = p.f("secondary_inherit");
    x.secondary = x.trailRate > 0 || x.deathSpawn > 0 || x.collisionSpawn > 0;
    x.rotation = p.b("rotation");
    x.rot0 = p.v2("rotation_range");
    x.spinRange = p.v2("spin_range");
    x.spinDrag = std::max(0.0f, p.f("spin_drag"));
    x.frames = clampT(p.i("flipbook_frames"), 0, 65536);
    x.frameMode = p.menu("frame_mode");
    x.frameRate = p.f("frame_rate");
    x.frameRandom = p.b("frame_random_start");
    x.seed = (uint32_t)p.i("seed");
    return x;
}

// Attributes that exist only when their option is on (old outputs keep their attribute set).
void addExtraAttributes(Geometry& g, const Extras& x) {
    if (x.secondary) g.points.addInt("generation");
    if (x.rotation) g.points.addFloat("rot");
    if (x.frames > 0) g.points.addFloat("frame");
}

void addStandardAttributes(Geometry& g) {
    g.points.addFloat("v", 3);
    g.points.addFloat("age");
    g.points.addFloat("life");
    g.points.addFloat("nage");
    g.points.addInt("id");
    g.points.addFloat("pscale", 1, 1.0f);
    g.points.addFloat("Cd", 3, 1.0f);
    g.points.addFloat("Alpha", 1, 1.0f);
}

// Replaces $F / $T / $TN in a snippet by the values of the simulated step (the wrangle host would
// otherwise use the frame being cooked, which breaks "jump = sequential" determinism).
std::string bindStepTime(const std::string& code, double frame, double fps, double tn) {
    std::string out;
    out.reserve(code.size());
    for (size_t i = 0; i < code.size();) {
        if (code[i] == '$') {
            size_t j = i + 1;
            while (j < code.size() && (std::isalnum((unsigned char)code[j]) || code[j] == '_')) ++j;
            const std::string name = code.substr(i + 1, j - i - 1);
            double v = 0;
            bool known = true;
            if (name == "F") v = frame;
            else if (name == "T") v = frame / fps;
            else if (name == "TN") v = tn;
            else known = false;
            if (known) {
                char buf[64];
                std::snprintf(buf, sizeof buf, "(%.9g)", v);
                out += buf;
                i = j;
                continue;
            }
        }
        out += code[i++];
    }
    return out;
}

// Parameters of one simulated frame.
struct Forces {
    Vec3 gravity, wind, vortexAxis, vortexCenter, attractPoint;
    float drag = 0, turbulence = 0, turbFreq = 1, turbSpeed = 0, vortex = 0, attract = 0;
    bool attractAxis = false;
    Vec3 attractDir{0, 1, 0};
    const Extras* x = nullptr;
    bool ground = false;
    float groundY = 0, bounce = 0, friction = 0;
    const Volume* field = nullptr;
    bool fieldVelocity = false;
    float fieldStrength = 1;
    NoiseParams np;
};

// Collider test at P: signed distance (negative = inside) and outward normal. SDF volumes give the distance
// directly; density volumes are inside where density > iso, with the distance estimated as (iso - d) / |grad d|.
bool colliderHit(const Extras& x, Vec3 P, float& phi, Vec3& n) {
    const Volume& c = *x.collider;
    for (int k = 0; k < 3; ++k)
        if (!(P[k] >= c.bmin[k] && P[k] <= c.bmax[k])) return false;
    const float v = c.sampleScalar(P);
    const Vec3 h = c.cellSize();
    const Vec3 g((c.sampleScalar(P + Vec3(h.x, 0, 0)) - c.sampleScalar(P - Vec3(h.x, 0, 0))) / (2 * h.x),
                 (c.sampleScalar(P + Vec3(0, h.y, 0)) - c.sampleScalar(P - Vec3(0, h.y, 0))) / (2 * h.y),
                 (c.sampleScalar(P + Vec3(0, 0, h.z)) - c.sampleScalar(P - Vec3(0, 0, h.z))) / (2 * h.z));
    const float gl = length(g);
    if (x.colliderSdf) {
        if (!(v < 0)) return false;
        phi = v;
        n = gl > 1e-12f ? g / gl : Vec3(0, 1, 0);
    } else {
        if (!(v > x.colliderIso)) return false;
        phi = gl > 1e-12f ? (x.colliderIso - v) / gl : 0.0f;
        phi = std::max(phi, -std::max(h.x, std::max(h.y, h.z)));
        n = gl > 1e-12f ? -g / gl : Vec3(0, 1, 0);
    }
    return std::isfinite(phi) && std::isfinite(n.x) && std::isfinite(n.y) && std::isfinite(n.z);
}

// Velocity response to a contact with outward normal n; returns 1 (bounce), 2 (stick) or 3 (kill).
int respond(const Forces& f, Vec3& v, Vec3 n) {
    const int r = f.x ? f.x->response : 0;
    if (r == 1) { v = Vec3(0); return 2; }
    if (r == 2) return 3;
    const float vn = dot(v, n);
    if (vn < 0) {
        Vec3 vt = v - n * vn;
        vt = vt * (1.0f - f.friction);
        v = vt - n * (vn * f.bounce);
    }
    return 1;
}

// Advances one particle by dt; t = time at the end of the step. Returns 0 (no contact) or the respond() code.
int integrate(const Forces& f, Vec3& P, Vec3& v, float dt, float t) {
    int contact = 0;
    Vec3 a = f.gravity;
    if (f.turbulence != 0) {
        const Vec3 q = P * f.turbFreq + Vec3(0.37f, 0.71f, -0.53f) * (f.turbSpeed * t);
        a += curlNoise3(f.np, q) * f.turbulence;
    }
    if (f.vortex != 0) {
        Vec3 r = P - f.vortexCenter;
        r -= f.vortexAxis * dot(r, f.vortexAxis);
        const float d = length(r);
        a += cross(f.vortexAxis, r) * (f.vortex / std::max(d, 0.05f));
    }
    if (f.attract != 0) {
        Vec3 r = f.attractPoint - P;
        if (f.attractAxis) r -= f.attractDir * dot(r, f.attractDir); // towards the nearest point of the axis line
        a += r * (f.attract / std::max(length(r), 0.05f));
    }
    Vec3 fv;
    if (f.field) {
        fv = f.field->sampleVector(P) * f.fieldStrength;
        if (!f.fieldVelocity) a += fv;
    }
    if (f.field && f.fieldVelocity) v = fv; // the field sets the velocity; forces only perturb it
    v += a * dt;
    if (f.drag > 0) v = f.wind + (v - f.wind) * std::exp(-f.drag * dt);
    P += v * dt;
    if (f.ground && P.y < f.groundY) {
        P.y = f.groundY;
        if (f.x && f.x->response != 0) contact = respond(f, v, Vec3(0, 1, 0));
        else {
            if (v.y < 0) v.y = -v.y * f.bounce;
            v.x *= 1.0f - f.friction;
            v.z *= 1.0f - f.friction;
            contact = 1;
        }
    }
    if (f.x && f.x->collider) {
        float phi = 0;
        Vec3 n;
        if (colliderHit(*f.x, P, phi, n)) {
            P -= n * phi; // project to the surface
            contact = std::max(contact, respond(f, v, n));
        }
    }
    for (int k = 0; k < 3; ++k) { // keep the state finite whatever the parameters are
        if (!std::isfinite(P[k])) P[k] = 0;
        if (!std::isfinite(v[k])) v[k] = 0;
        P[k] = clampT(P[k], -1e7f, 1e7f);
        v[k] = clampT(v[k], -1e6f, 1e6f);
    }
    return contact;
}

struct Emitter {
    GeometryPtr hold; // keeps `geo` alive
    const Geometry* geo = nullptr;
    const Attribute* vAttr = nullptr;
    int shape = 0;
    Vec3 size, center, dir;
    float cosSpread = 1;
    Vec2 life, speed, pscale;
    float inherit = 0;
    Vec3 motion;            // emitter velocity (m/s) * inherit_emitter_motion
    Vec3 prevOffset;        // previous centre - current centre (interpolate_emitter)
    bool interpolate = false;
    uint32_t seed = 0;
};

// Uniform random direction inside the cone around `dir` with cos(half angle) = cosSpread.
Vec3 coneDirection(Vec3 dir, float cosSpread, float r1, float r2) {
    const float c = 1.0f - r1 * (1.0f - cosSpread), s = std::sqrt(std::max(0.0f, 1.0f - c * c));
    const float phi = kTwoPi * r2;
    Vec3 x, y, z;
    orthoFrame(dir, std::abs(dir.y) < 0.99f ? Vec3(0, 1, 0) : Vec3(1, 0, 0), x, y, z);
    return x * (s * std::cos(phi)) + y * (s * std::sin(phi)) + z * c;
}

// Rotation / frame / generation of a new particle (index i).
void initExtras(ParticleState& st, const Extras* x, size_t i, uint32_t id, int generation) {
    growAux(st);
    if (!x) return;
    Geometry& g = st.geo;
    auto r = [&](uint32_t stream) { return rand01(id, x->seed, stream); };
    if (x->secondary) g.points.find("generation")->i[i] = generation;
    if (x->rotation) {
        g.points.find("rot")->f[i] = lerp(x->rot0.x, x->rot0.y, r(20));
        st.spin[i] = lerp(x->spinRange.x, x->spinRange.y, r(21));
    }
    if (x->frames > 0 && x->frameRandom) st.frameOffset[i] = std::floor(r(22) * (float)x->frames);
}

// Appends one particle with the given id and age 0 at its emission position. `sub` in [0, 1] is the emission
// time inside the frame (for interpolate_emitter).
void spawn(ParticleState& st, const Emitter& em, uint32_t id, const Extras* x = nullptr, float sub = 1.0f) {
    auto r = [&](uint32_t stream) { return rand01(id, em.seed, stream); };
    Vec3 pos = em.center, inheritV;
    if (em.geo) {
        const size_t n = em.geo->pointCount();
        const size_t k = std::min(n - 1, (size_t)(r(1) * (float)n));
        pos = em.geo->P(k);
        if (em.vAttr) inheritV = em.vAttr->getVec3(k) * em.inherit;
    } else {
        const Vec3 h = em.size * 0.5f;
        switch (em.shape) {
            case 1: { // sphere (ellipsoid), uniform in volume
                const Vec3 d = coneDirection(Vec3(0, 1, 0), -1.0f, r(1), r(2));
                pos += d * h * std::cbrt(r(3));
                break;
            }
            case 2: pos += Vec3((r(1) * 2 - 1) * h.x, (r(2) * 2 - 1) * h.y, (r(3) * 2 - 1) * h.z); break; // box
            case 3: { // disk in the XZ plane, uniform in area
                const float a = kTwoPi * r(1), rr = std::sqrt(r(2));
                pos += Vec3(std::cos(a) * h.x * rr, 0, std::sin(a) * h.z * rr);
                break;
            }
            case 4: { // ring in the XZ plane
                const float a = kTwoPi * r(1);
                pos += Vec3(std::cos(a) * h.x, 0, std::sin(a) * h.z);
                break;
            }
            default: break; // point
        }
    }
    if (em.interpolate) pos += em.prevOffset * (1.0f - sub);
    const Vec3 d = coneDirection(em.dir, em.cosSpread, r(4), r(5));
    const Vec3 v = d * lerp(em.speed.x, em.speed.y, r(6)) + inheritV + em.motion;
    Geometry& g = st.geo;
    const int i = g.addPoint(pos);
    g.points.find("v")->setVec3(i, v);
    g.points.find("life")->setFloat(i, std::max(1e-4f, lerp(em.life.x, em.life.y, r(7))));
    g.points.find("id")->i[i] = (int32_t)id;
    st.baseSize.push_back(std::max(0.0f, lerp(em.pscale.x, em.pscale.y, r(8))));
    initExtras(st, x, (size_t)i, id, 0);
}

// Secondary particle (trail / death / collision child) of a parent at `pos` with velocity `pv`.
void spawnChild(ParticleState& st, const Extras& x, Vec3 pos, Vec3 pv, Vec3 dir, uint32_t id, int generation) {
    auto r = [&](uint32_t stream) { return rand01(id, x.seed ^ 0x9e3779b9u, stream); };
    if (length(dir) < 1e-6f) dir = Vec3(0, 1, 0);
    const Vec3 d = coneDirection(normalize(dir), x.secCosSpread, r(4), r(5));
    Geometry& g = st.geo;
    const int i = g.addPoint(pos);
    g.points.find("v")->setVec3(i, d * lerp(x.secSpeed.x, x.secSpeed.y, r(6)) + pv * x.secInherit);
    g.points.find("life")->setFloat(i, std::max(1e-4f, lerp(x.secLife.x, x.secLife.y, r(7))));
    g.points.find("id")->i[i] = (int32_t)id;
    st.baseSize.push_back(std::max(0.0f, lerp(x.secSize.x, x.secSize.y, r(8))));
    initExtras(st, &x, (size_t)i, id, generation);
}

// Emission settings of one frame. `ok` is false when a connected emitter has no points.
Emitter makeEmitter(const EvalParams& p, const GeometryPtr& emGeo, bool connected, bool& ok) {
    Emitter em;
    if (emGeo && emGeo->pointCount() > 0) {
        em.hold = emGeo;
        em.geo = emGeo.get();
        em.vAttr = emGeo->points.find("v");
        if (em.vAttr && em.vAttr->type != AttribType::Float) em.vAttr = nullptr;
    }
    ok = !connected || em.geo;
    em.shape = p.menu("emitter_shape");
    em.size = p.v3("emitter_size");
    em.center = p.v3("emitter_center");
    em.dir = normalize(p.v3("direction"));
    if (length(em.dir) == 0) em.dir = Vec3(0, 1, 0);
    em.cosSpread = std::cos(clampT(p.f("spread"), 0.0f, 180.0f) * kDegToRad);
    em.life = p.v2("life");
    em.speed = p.v2("speed");
    em.pscale = p.v2("size");
    em.inherit = p.f("inherit_velocity");
    em.seed = (uint32_t)p.i("seed");
    return em;
}

// Centre of the emitter (built-in shape centre, or the bounding-box centre of the emitter geometry).
Vec3 emitterCenter(const Emitter& em) {
    if (!em.geo) return em.center;
    Vec3 lo(1e30f), hi(-1e30f);
    for (size_t k = 0; k < em.geo->pointCount(); ++k) {
        const Vec3 q = em.geo->P(k);
        for (int a = 0; a < 3; ++a) { lo[a] = std::min(lo[a], q[a]); hi[a] = std::max(hi[a], q[a]); }
    }
    return (lo + hi) * 0.5f;
}

// Removes particles with age > life. With death_spawn, generation-0 particles leave children where they die.
void removeDead(ParticleState& st, const Extras* x = nullptr, size_t maxParticles = SIZE_MAX) {
    Geometry& g = st.geo;
    growAux(st);
    const Attribute* age = g.points.find("age");
    const Attribute* life = g.points.find("life");
    if (!age || !life || age->type != AttribType::Float || life->type != AttribType::Float) return;
    const size_t n = g.pointCount();
    std::vector<uint8_t> keep(n);
    size_t dead = 0;
    for (size_t i = 0; i < n; ++i) {
        keep[i] = age->f[i] <= life->f[i] && std::isfinite(age->f[i]) ? 1 : 0;
        dead += !keep[i];
    }
    if (!dead) return;
    if (x && x->deathSpawn > 0) {
        const Attribute* gen = g.points.find("generation");
        const Attribute* V = g.points.find("v");
        for (size_t i = 0; i < n; ++i) {
            if (keep[i] || (gen && gen->type == AttribType::Int && gen->i[i] != 0)) continue;
            const Vec3 pos = g.P(i), pv = V ? V->getVec3(i) : Vec3(0);
            for (int k = 0; k < x->deathSpawn && g.pointCount() < maxParticles; ++k) {
                spawnChild(st, *x, pos, pv, pv, st.nextId++, 1);
                keep.push_back(1);
            }
        }
    }
    g.points.compact(keep);
    size_t w = 0;
    for (size_t i = 0; i < keep.size(); ++i)
        if (keep[i]) {
            st.baseSize[w] = st.baseSize[i];
            st.spin[w] = st.spin[i];
            st.frameOffset[w] = st.frameOffset[i];
            st.stuck[w] = st.stuck[i];
            st.hit[w] = st.hit[i];
            ++w;
        }
    st.baseSize.resize(w);
    st.spin.resize(w);
    st.frameOffset.resize(w);
    st.stuck.resize(w);
    st.hit.resize(w);
}

// Fill nage / pscale / Cd / Alpha from age, life and the over-life ramps.
void applyOverLife(ParticleState& st, const EvalParams& p, const Extras* x = nullptr) {
    Geometry& g = st.geo;
    const Ramp &sizeR = p.ramp("size_over_life"), &colR = p.ramp("color_over_life"), &alphaR = p.ramp("alpha_over_life");
    Attribute &age = *g.points.find("age"), &life = *g.points.find("life"), &nage = g.points.addFloat("nage"),
              &ps = g.points.addFloat("pscale", 1, 1.0f), &cd = g.points.addFloat("Cd", 3, 1.0f), &al = g.points.addFloat("Alpha", 1, 1.0f);
    parallelFor(0, (int64_t)g.pointCount(), 2048, [&](int64_t b, int64_t e) {
        for (int64_t i = b; i < e; ++i) {
            const float t = saturate(age.f[i] / std::max(1e-6f, life.f[i]));
            nage.f[i] = t;
            ps.f[i] = st.baseSize[i] * sizeR.evalFloat(t);
            cd.setVec3(i, colR.eval(t).xyz());
            al.f[i] = alphaR.evalFloat(t);
        }
    });
    if (x && x->frames > 0) {
        Attribute& fr = g.points.addFloat("frame");
        const float F = (float)x->frames;
        growAux(st);
        for (size_t i = 0; i < g.pointCount(); ++i) {
            float v;
            if (x->frameMode == 0) v = std::min(std::floor(nage.f[i] * F), F - 1.0f) + st.frameOffset[i]; // over life
            else v = std::floor(age.f[i] * x->frameRate) + st.frameOffset[i];                                  // fixed rate
            v = std::fmod(v, F);
            if (v < 0) v += F;
            fr.f[i] = std::isfinite(v) ? v : 0.0f;
        }
    }
}

void stepParticles(CookContext& ctx, ParticleState& st, int frame) {
    const EvalParams p = ctx.paramsAt(frame);
    const double fps = ctx.fps() > 0 ? ctx.fps() : 30.0;
    const int substeps = clampT(p.i("substeps"), 1, 64);
    const float dt = (float)(1.0 / fps / substeps);

    Forces f;
    f.gravity = p.v3("gravity");
    f.wind = p.v3("wind");
    f.drag = std::max(0.0f, p.f("drag"));
    f.turbulence = p.f("turbulence");
    f.turbFreq = p.f("turbulence_frequency");
    f.turbSpeed = p.f("turbulence_speed");
    f.vortex = p.f("vortex_strength");
    f.vortexAxis = normalize(p.v3("vortex_axis"));
    if (length(f.vortexAxis) == 0) f.vortex = 0;
    f.vortexCenter = p.v3("vortex_center");
    f.attract = p.f("attract_strength");
    f.attractPoint = p.v3("attract_point");
    f.attractAxis = p.menu("attract_mode") == 1;
    f.attractDir = normalize(p.v3("attract_axis"));
    if (length(f.attractDir) == 0) f.attractDir = Vec3(0, 1, 0);
    f.ground = p.b("ground");
    f.groundY = p.f("ground_y");
    f.bounce = saturate(p.f("bounce"));
    f.friction = saturate(p.f("friction"));
    f.np.octaves = 2;
    f.np.seed = (uint32_t)p.i("seed");
    VolumePtr field = ctx.volumeAt(1, frame);
    if (field && !field->empty()) {
        f.field = field.get();
        f.fieldVelocity = p.menu("field_mode") == 1;
        f.fieldStrength = p.f("field_strength");
    }

    VolumePtr collider = ctx.volumeAt(2, frame);
    if (collider && !collider->empty() && collider->components != 1) ctx.fail("collider input must be a scalar volume (SDF or density)");
    const Extras x = readExtras(p, collider && !collider->empty() ? collider.get() : nullptr);
    f.x = &x;
    addExtraAttributes(st.geo, x);
    growAux(st);

    bool canEmit = false;
    Emitter em = makeEmitter(p, ctx.geoAt(0, frame), ctx.hasInput(0), canEmit);
    {
        const Vec3 c = emitterCenter(em);
        const Vec3 prev = st.havePrevCenter ? st.prevCenter : c;
        em.motion = (c - prev) * (float)(fps * p.f("inherit_emitter_motion"));
        em.prevOffset = prev - c;
        em.interpolate = p.b("interpolate_emitter");
        st.prevCenter = c;
        st.havePrevCenter = true;
    }
    const size_t maxParticles = (size_t)std::max(0, p.i("max_particles"));
    const double rate = std::max(0.0, (double)p.f("rate"));
    const int burstFrame = (int)std::lround(p.f("burst_frame"));
    const int burstCount = std::max(0, p.i("burst_count"));
    std::string code = p.s("step_code");
    const bool hasCode = code.find_first_not_of(" \t\r\n") != std::string::npos;

    for (int sub = 0; sub < substeps; ++sub) {
        const double tEnd = ((double)frame - 1.0 + (sub + 1.0) / substeps) / fps;
        Geometry& g = st.geo;
        growAux(st);
        Attribute &P = g.Pattr(), &V = *g.points.find("v"), &age = *g.points.find("age"), &lifeA = *g.points.find("life");
        Attribute* rotA = x.rotation ? g.points.find("rot") : nullptr;
        const Attribute* genA = x.secondary ? g.points.find("generation") : nullptr;
        const size_t n0 = g.pointCount();
        std::vector<Vec3> prevP;
        if (x.trailRate > 0) prevP.resize(n0);
        // Existing particles.
        parallelFor(0, (int64_t)n0, 1024, [&](int64_t b, int64_t e) {
            for (int64_t i = b; i < e; ++i) {
                st.hit[i] = 0;
                if (st.stuck[i]) { age.f[i] += dt; continue; }
                Vec3 pos = P.getVec3(i), vel = V.getVec3(i);
                if (!prevP.empty()) prevP[i] = pos;
                const float speed0 = length(vel);
                const int c = integrate(f, pos, vel, dt, (float)tEnd);
                if (c == 2) st.stuck[i] = 1;
                if (c == 3) age.f[i] = lifeA.f[i] + 1.0f; // killed by the collision
                if (c != 0 && speed0 > 0.25f) st.hit[i] = 1;
                P.setVec3(i, pos);
                V.setVec3(i, vel);
                if (c != 3) age.f[i] += dt;
                if (rotA) {
                    rotA->f[i] = std::fmod(rotA->f[i] + st.spin[i] * dt, 360.0f);
                    st.spin[i] = st.stuck[i] ? 0.0f : st.spin[i] * std::exp(-x.spinDrag * dt);
                }
            }
        });
        // Secondary emission from generation-0 particles, in index order (deterministic ids).
        if (x.secondary) {
            for (size_t i = 0; i < n0; ++i) {
                if (genA && genA->i[i] != 0) continue;
                const Vec3 pos = g.P(i), pv = g.points.find("v")->getVec3(i);
                if (x.trailRate > 0 && !st.stuck[i]) {
                    const float a1 = g.points.find("age")->f[i], a0 = a1 - dt;
                    const int cnt = (int)(std::floor(a1 * x.trailRate) - std::floor(std::max(0.0f, a0) * x.trailRate));
                    for (int k = 0; k < cnt && g.pointCount() < maxParticles; ++k)
                        spawnChild(st, x, lerp(prevP[i], pos, ((float)k + 0.5f) / (float)cnt), pv, -pv, st.nextId++, 1);
                }
                if (x.collisionSpawn > 0 && st.hit[i])
                    for (int k = 0; k < x.collisionSpawn && g.pointCount() < maxParticles; ++k)
                        spawnChild(st, x, pos, pv, pv, st.nextId++, 1);
            }
        }
        // Continuous emission with the fraction carried over, born at evenly spread sub-times.
        st.carry += rate * dt;
        const int count = (int)std::min(std::floor(st.carry), 1e7);
        st.carry -= count;
        const size_t first = g.pointCount();
        for (int k = 0; k < count && canEmit; ++k) {
            if (g.pointCount() >= maxParticles) break;
            spawn(st, em, st.nextId++, &x, ((float)sub + ((float)k + 0.5f) / (float)count) / (float)substeps);
        }
        Attribute &P2 = g.Pattr(), &V2 = *g.points.find("v"), &age2 = *g.points.find("age");
        const size_t spawned = g.pointCount() - first;
        for (size_t k = 0; k < spawned; ++k) {
            const size_t i = first + k;
            const float a = dt * (1.0f - ((float)k + 0.5f) / (float)count);
            Vec3 pos = P2.getVec3(i), vel = V2.getVec3(i);
            const int c = integrate(f, pos, vel, a, (float)tEnd);
            if (c == 2) st.stuck[i] = 1;
            P2.setVec3(i, pos);
            V2.setVec3(i, vel);
            age2.f[i] = c == 3 ? g.points.find("life")->f[i] + 1.0f : a;
            if (x.rotation) {
                Attribute* ra = g.points.find("rot");
                ra->f[i] = std::fmod(ra->f[i] + st.spin[i] * a, 360.0f);
            }
        }
        // Burst at the end of the step that reaches burst_frame.
        if (sub == substeps - 1 && frame == burstFrame && canEmit)
            for (int k = 0; k < burstCount && g.pointCount() < maxParticles; ++k) spawn(st, em, st.nextId++, &x);
        removeDead(st, &x, maxParticles);
        applyOverLife(st, p, &x);
        if (hasCode && g.pointCount() > 0) {
            const double span = ctx.frameEnd() - ctx.frameStart();
            const double fr = tEnd * fps;
            runAttribWrangle(ctx, g, AttribOwner::Point, bindStepTime(code, fr, fps, span > 0 ? (fr - ctx.frameStart()) / span : 0.0));
            addStandardAttributes(g); // the snippet may have changed attribute types; keep ours usable
            addExtraAttributes(g, x);
            growAux(st);
            removeDead(st, &x, maxParticles);
        }
    }
}

void cookParticles(CookContext& ctx) {
    const int startFrame = (int)std::lround(clampT(ctx.f("start_frame"), -1e6f, 1e6f));
    const ParticleState& st = simulate<ParticleState>(
        ctx, startFrame,
        [&](ParticleState& s) {
            s = ParticleState();
            addStandardAttributes(s.geo);
            const EvalParams p = ctx.paramsAt(startFrame);
            VolumePtr col = ctx.volumeAt(2, startFrame);
            const Extras x = readExtras(p, col && !col->empty() ? col.get() : nullptr);
            addExtraAttributes(s.geo, x);
            {
                bool ok0 = false;
                const Emitter e0 = makeEmitter(p, ctx.geoAt(0, startFrame), ctx.hasInput(0), ok0);
                s.prevCenter = emitterCenter(e0);
                s.havePrevCenter = true;
            }
            // A burst on the start frame belongs to the initial state.
            if ((int)std::lround(p.f("burst_frame")) == startFrame && p.i("burst_count") > 0) {
                bool ok = false;
                const Emitter em = makeEmitter(p, ctx.geoAt(0, startFrame), ctx.hasInput(0), ok);
                if (!ok) return;
                const size_t maxParticles = (size_t)std::max(0, p.i("max_particles"));
                for (int k = 0; k < p.i("burst_count") && s.geo.pointCount() < maxParticles; ++k) spawn(s, em, s.nextId++, &x);
                applyOverLife(s, p, &x);
            }
        },
        [&](ParticleState& s, int frame) { stepParticles(ctx, s, frame); });

    auto out = std::make_shared<Geometry>();
    if (ctx.frame() + 1e-6 >= startFrame) *out = st.geo;
    else {
        addStandardAttributes(*out);
        addExtraAttributes(*out, readExtras(ctx.params(), nullptr));
    }
    ctx.setOutput(out);
}

NodeTypeDef makeParticles() {
    NodeTypeDef d;
    d.name = "sim.particles";
    d.label = "Particles";
    d.category = "Simulation";
    d.description =
        "Particle system: emits points from an emitter geometry or a built-in shape and moves them with gravity, drag, "
        "wind, curl-noise turbulence, vortex, attractor (point or axis), an optional vector-field volume, ground and "
        "collider-volume collisions (bounce / stick / kill), secondary emission (trails, death and collision spawns), "
        "sprite rotation and flipbook frames. Outputs points with P, v, age, life, nage, id, pscale, Cd and Alpha "
        "(plus rot, frame and generation when enabled) for sprites, trails or point caches.";
    d.inputs = {geoIn("emitter", true), volumeIn("field", true), volumeIn("collider", true)};
    d.inputs[0].help = "Emit from random points of this geometry (its v attribute can be inherited).";
    d.inputs[1].help = "Vector field volume used as a force or as the particle velocity (field_mode).";
    d.inputs[2].help = "Collider: a signed distance volume (negative inside, e.g. vol.fromgeo sdf) or a density volume (collider_mode).";
    d.outputs = {geoOut()};
    d.params = {
        // emission
        P::Float("start_frame", 0).range(0, 100).tip("First simulated frame; there are no particles before it."),
        P::Float("rate", 200).range(0, 5000).minHard(0).tip("Particles emitted per second (expressions allowed; fractions carry over)."),
        P::Int("burst_count", 0).hardRange(0, 5000000).tip("Extra particles emitted at once on burst_frame (never more than max_particles)."),
        P::Float("burst_frame", 0).range(0, 100).tip("Frame on which the burst particles appear."),
        P::Int("max_particles", 100000).hardRange(0, 5000000).tip("Emission stops while this many particles are alive."),
        P::Int("seed", 0).range(0, 1000).tip("Random seed for emission and turbulence."),
        // shape
        P::Menu("emitter_shape", {"point", "sphere", "box", "disk", "ring"}, 0)
            .tip("Built-in emitter used when no emitter geometry is connected (disk and ring lie in the XZ plane)."),
        P::Vec3("emitter_size", 0.2, 0.2, 0.2).range(0, 10).tip("Full size (diameter) of the built-in emitter per axis, metres."),
        P::Vec3("emitter_center", 0, 0, 0).range(-10, 10).tip("Centre of the built-in emitter, metres."),
        // initial state
        P::Vec2("life", 1, 2).range(0, 10).tip("Lifetime range in seconds (min, max)."),
        P::Vec2("speed", 1, 2).range(0, 20).tip("Initial speed range in m/s (min, max)."),
        P::Vec3("direction", 0, 1, 0).range(-1, 1).tip("Main emission direction."),
        P::Float("spread", 30).hardRange(0, 180).tip("Cone half-angle around direction in degrees (180 = all directions)."),
        P::Float("inherit_velocity", 0).range(0, 2).tip("Factor of the emitter's v attribute added to the initial velocity."),
        P::Vec2("size", 0.05, 0.1).range(0, 1).tip("Base pscale range (min, max), multiplied by size_over_life."),
        // forces
        P::Vec3("gravity", 0, -9.8, 0).range(-20, 20).tip("Constant acceleration in m/s^2."),
        P::Float("drag", 0.5).range(0, 10).minHard(0).tip("Air drag rate (1/s): velocity relaxes towards the wind velocity."),
        P::Vec3("wind", 0, 0, 0).range(-10, 10).tip("Air velocity in m/s (acts through drag)."),
        P::Float("turbulence", 0).range(0, 20).tip("Strength of the curl-noise acceleration (m/s^2)."),
        P::Float("turbulence_frequency", 1).range(0.01, 10).tip("Spatial frequency of the turbulence noise (cycles per metre)."),
        P::Float("turbulence_speed", 0.5).range(0, 5).tip("How fast the turbulence pattern drifts over time."),
        P::Float("vortex_strength", 0).range(-20, 20).tip("Swirl acceleration around vortex_axis (positive = counter-clockwise seen from the axis tip)."),
        P::Vec3("vortex_axis", 0, 1, 0).range(-1, 1).tip("Direction of the vortex axis."),
        P::Vec3("vortex_center", 0, 0, 0).range(-10, 10).tip("A point the vortex axis passes through."),
        P::Float("attract_strength", 0).range(-20, 20).tip("Acceleration towards attract_point in m/s^2 (negative repels)."),
        P::Vec3("attract_point", 0, 0, 0).range(-10, 10).tip("Attractor position in metres."),
        P::Menu("attract_mode", {"point", "axis"}, 0).tip("point: pull towards attract_point; axis: pull towards the line through attract_point along attract_axis (tornado / column)."),
        P::Vec3("attract_axis", 0, 1, 0).range(-1, 1).tip("Direction of the attractor line (attract_mode = axis)."),
        P::Float("inherit_emitter_motion", 0).range(0, 2).tip("Factor of the emitter's own velocity (motion of emitter_center or of the emitter geometry's centre between frames) added to new particles."),
        P::Bool("interpolate_emitter", false).tip("Spread the births of a moving emitter along its path within the frame (no clumps at fast motion)."),
        // field
        P::Menu("field_mode", {"force", "velocity"}, 0).tip("force: the field is an acceleration; velocity: particles move with the field."),
        P::Float("field_strength", 1).range(0, 10).tip("Multiplier for the field input."),
        // collision
        P::Bool("ground", false).tip("Collide with a horizontal ground plane."),
        P::Float("ground_y", 0).range(-10, 10).tip("Height of the ground plane in metres."),
        P::Float("bounce", 0.4).hardRange(0, 1).tip("Fraction of the normal velocity kept after a ground hit."),
        P::Float("friction", 0.2).hardRange(0, 1).tip("Fraction of the tangential velocity removed per ground or collider contact."),
        P::Menu("collider_mode", {"sdf", "density"}, 0).tip("How the collider input is read: sdf (inside where < 0) or density (inside where > collider_iso)."),
        P::Float("collider_iso", 0.5).range(0, 2).tip("Density above which a density collider is solid."),
        P::Menu("collision_response", {"bounce", "stick", "kill"}, 0).tip("What happens on a ground or collider contact: bounce (bounce / friction), stick (stop moving) or kill (die; death_spawn still applies)."),
        // secondary emission
        P::Float("trail_rate", 0).range(0, 200).minHard(0).tip("Trail particles left behind per second by every primary particle (0 = off)."),
        P::Int("death_spawn", 0).hardRange(0, 1000).tip("Particles spawned where a primary particle dies (0 = off)."),
        P::Int("collision_spawn", 0).hardRange(0, 1000).tip("Particles spawned when a primary particle hits the ground or the collider (0 = off)."),
        P::Vec2("secondary_speed", 0, 0.5).range(0, 20).tip("Speed range of secondary particles (m/s), in a cone around the parent's direction (trails: backwards)."),
        P::Float("secondary_spread", 60).hardRange(0, 180).tip("Cone half-angle of the secondary particles in degrees."),
        P::Vec2("secondary_life", 0.2, 0.5).range(0, 10).tip("Lifetime range of secondary particles in seconds."),
        P::Vec2("secondary_size", 0.02, 0.04).range(0, 1).tip("Base pscale range of secondary particles."),
        P::Float("secondary_inherit", 0.2).range(0, 2).tip("Factor of the parent velocity added to secondary particles."),
        // rotation / flipbook frame
        P::Bool("rotation", false).tip("Give particles a sprite rotation attribute rot (degrees) and an angular velocity."),
        P::Vec2("rotation_range", 0, 360).range(-360, 360).tip("Initial rot range in degrees."),
        P::Vec2("spin_range", -90, 90).range(-1440, 1440).tip("Angular velocity range in degrees per second."),
        P::Float("spin_drag", 0).range(0, 10).minHard(0).tip("Rate (1/s) at which the spin slows down."),
        P::Int("flipbook_frames", 0).hardRange(0, 65536).tip("Number of SubUV frames: writes a frame attribute (0 .. frames - 1) for flipbook sprites (0 = off)."),
        P::Menu("frame_mode", {"over_life", "rate"}, 0).tip("over_life: the flipbook plays once over the particle's life; rate: frame_rate frames per second, looping."),
        P::Float("frame_rate", 30).range(1, 60).tip("Flipbook frames per second (frame_mode = rate)."),
        P::Bool("frame_random_start", false).tip("Start every particle on a random frame (wrapping)."),
        // over life
        P::Ramp("size_over_life", Ramp::constant(1)).tip("pscale multiplier over the normalised age (nage)."),
        P::ColorRamp("color_over_life", Ramp::colorKeys({{0.0f, Vec4(1, 1, 1, 1)}, {1.0f, Vec4(1, 1, 1, 1)}}))
            .tip("Cd over the normalised age (nage)."),
        P::Ramp("alpha_over_life", Ramp::floatKeys({{0.0f, 1.0f}, {1.0f, 0.0f}})).tip("Alpha over the normalised age (nage)."),
        // custom
        P::Int("substeps", 1).hardRange(1, 64).tip("Integration steps per frame (more = accurate fast forces and collisions)."),
        P::Code("step_code", "")
            .tip("VEXpr run per particle after every step: read/write @P @v @age @life @nage @Cd @Alpha @pscale @id. "
                 "Set @age > @life to kill a particle. $F/$T are the simulated step's time."),
    };
    d.time = TimeBehavior::Dependent;
    d.cook = cookParticles;
    return d;
}
VFX_REGISTER_NODE(makeParticles);

} // namespace
} // namespace vfx

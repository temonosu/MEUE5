// sim.particles — point particle system. Spec: docs/spec/08-nodes-sim-volume.md §C1 REQ-SIM-001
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
    std::vector<float> baseSize; // pscale before size_over_life, aligned with the points
    double carry = 0;            // fractional emission carried to the next step
    uint32_t nextId = 0;
};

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
    bool ground = false;
    float groundY = 0, bounce = 0, friction = 0;
    const Volume* field = nullptr;
    bool fieldVelocity = false;
    float fieldStrength = 1;
    NoiseParams np;
};

// Advances one particle by dt; t = time at the end of the step.
void integrate(const Forces& f, Vec3& P, Vec3& v, float dt, float t) {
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
        const Vec3 r = f.attractPoint - P;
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
        if (v.y < 0) v.y = -v.y * f.bounce;
        v.x *= 1.0f - f.friction;
        v.z *= 1.0f - f.friction;
    }
    for (int k = 0; k < 3; ++k) { // keep the state finite whatever the parameters are
        if (!std::isfinite(P[k])) P[k] = 0;
        if (!std::isfinite(v[k])) v[k] = 0;
        P[k] = clampT(P[k], -1e7f, 1e7f);
        v[k] = clampT(v[k], -1e6f, 1e6f);
    }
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

// Appends one particle with the given id and age 0 at its emission position.
void spawn(ParticleState& st, const Emitter& em, uint32_t id) {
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
    const Vec3 d = coneDirection(em.dir, em.cosSpread, r(4), r(5));
    const Vec3 v = d * lerp(em.speed.x, em.speed.y, r(6)) + inheritV;
    Geometry& g = st.geo;
    const int i = g.addPoint(pos);
    g.points.find("v")->setVec3(i, v);
    g.points.find("life")->setFloat(i, std::max(1e-4f, lerp(em.life.x, em.life.y, r(7))));
    g.points.find("id")->i[i] = (int32_t)id;
    st.baseSize.push_back(std::max(0.0f, lerp(em.pscale.x, em.pscale.y, r(8))));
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

void removeDead(ParticleState& st) {
    Geometry& g = st.geo;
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
    g.points.compact(keep);
    size_t w = 0;
    for (size_t i = 0; i < n; ++i)
        if (keep[i]) st.baseSize[w++] = st.baseSize[i];
    st.baseSize.resize(w);
}

// Fill nage / pscale / Cd / Alpha from age, life and the over-life ramps.
void applyOverLife(ParticleState& st, const EvalParams& p) {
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

    bool canEmit = false;
    const Emitter em = makeEmitter(p, ctx.geoAt(0, frame), ctx.hasInput(0), canEmit);
    const size_t maxParticles = (size_t)std::max(0, p.i("max_particles"));
    const double rate = std::max(0.0, (double)p.f("rate"));
    const int burstFrame = (int)std::lround(p.f("burst_frame"));
    const int burstCount = std::max(0, p.i("burst_count"));
    std::string code = p.s("step_code");
    const bool hasCode = code.find_first_not_of(" \t\r\n") != std::string::npos;

    for (int sub = 0; sub < substeps; ++sub) {
        const double tEnd = ((double)frame - 1.0 + (sub + 1.0) / substeps) / fps;
        Geometry& g = st.geo;
        Attribute &P = g.Pattr(), &V = *g.points.find("v"), &age = *g.points.find("age");
        // Existing particles.
        parallelFor(0, (int64_t)g.pointCount(), 1024, [&](int64_t b, int64_t e) {
            for (int64_t i = b; i < e; ++i) {
                Vec3 pos = P.getVec3(i), vel = V.getVec3(i);
                integrate(f, pos, vel, dt, (float)tEnd);
                P.setVec3(i, pos);
                V.setVec3(i, vel);
                age.f[i] += dt;
            }
        });
        // Continuous emission with the fraction carried over, born at evenly spread sub-times.
        st.carry += rate * dt;
        const int count = (int)std::min(std::floor(st.carry), 1e7);
        st.carry -= count;
        const size_t first = g.pointCount();
        for (int k = 0; k < count && canEmit; ++k) {
            if (g.pointCount() >= maxParticles) break;
            spawn(st, em, st.nextId++);
        }
        Attribute &P2 = g.Pattr(), &V2 = *g.points.find("v"), &age2 = *g.points.find("age");
        const size_t spawned = g.pointCount() - first;
        for (size_t k = 0; k < spawned; ++k) {
            const size_t i = first + k;
            const float a = dt * (1.0f - ((float)k + 0.5f) / (float)count);
            Vec3 pos = P2.getVec3(i), vel = V2.getVec3(i);
            integrate(f, pos, vel, a, (float)tEnd);
            P2.setVec3(i, pos);
            V2.setVec3(i, vel);
            age2.f[i] = a;
        }
        // Burst at the end of the step that reaches burst_frame.
        if (sub == substeps - 1 && frame == burstFrame && canEmit)
            for (int k = 0; k < burstCount && g.pointCount() < maxParticles; ++k) spawn(st, em, st.nextId++);
        removeDead(st);
        applyOverLife(st, p);
        if (hasCode && g.pointCount() > 0) {
            const double span = ctx.frameEnd() - ctx.frameStart();
            const double fr = tEnd * fps;
            runAttribWrangle(ctx, g, AttribOwner::Point, bindStepTime(code, fr, fps, span > 0 ? (fr - ctx.frameStart()) / span : 0.0));
            addStandardAttributes(g); // the snippet may have changed attribute types; keep ours usable
            removeDead(st);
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
            // A burst on the start frame belongs to the initial state.
            const EvalParams p = ctx.paramsAt(startFrame);
            if ((int)std::lround(p.f("burst_frame")) == startFrame && p.i("burst_count") > 0) {
                bool ok = false;
                const Emitter em = makeEmitter(p, ctx.geoAt(0, startFrame), ctx.hasInput(0), ok);
                if (!ok) return;
                const size_t maxParticles = (size_t)std::max(0, p.i("max_particles"));
                for (int k = 0; k < p.i("burst_count") && s.geo.pointCount() < maxParticles; ++k) spawn(s, em, s.nextId++);
                applyOverLife(s, p);
            }
        },
        [&](ParticleState& s, int frame) { stepParticles(ctx, s, frame); });

    auto out = std::make_shared<Geometry>();
    if (ctx.frame() + 1e-6 >= startFrame) *out = st.geo;
    else addStandardAttributes(*out);
    ctx.setOutput(out);
}

NodeTypeDef makeParticles() {
    NodeTypeDef d;
    d.name = "sim.particles";
    d.label = "Particles";
    d.category = "Simulation";
    d.description =
        "Particle system: emits points from an emitter geometry or a built-in shape and moves them with gravity, drag, "
        "wind, curl-noise turbulence, vortex, attractor, an optional vector-field volume and ground collision. Outputs "
        "points with P, v, age, life, nage, id, pscale, Cd and Alpha for sprites, trails or point caches.";
    d.inputs = {geoIn("emitter", true), volumeIn("field", true)};
    d.inputs[0].help = "Emit from random points of this geometry (its v attribute can be inherited).";
    d.inputs[1].help = "Vector field volume used as a force or as the particle velocity (field_mode).";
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
        // field
        P::Menu("field_mode", {"force", "velocity"}, 0).tip("force: the field is an acceleration; velocity: particles move with the field."),
        P::Float("field_strength", 1).range(0, 10).tip("Multiplier for the field input."),
        // collision
        P::Bool("ground", false).tip("Collide with a horizontal ground plane."),
        P::Float("ground_y", 0).range(-10, 10).tip("Height of the ground plane in metres."),
        P::Float("bounce", 0.4).hardRange(0, 1).tip("Fraction of the normal velocity kept after a ground hit."),
        P::Float("friction", 0.2).hardRange(0, 1).tip("Fraction of the tangential velocity removed per ground contact."),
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

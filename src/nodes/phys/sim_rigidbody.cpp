// sim.rigidbody — rigid-body simulation of fracture pieces with Jolt Physics. Spec: docs/spec/17-rigid-bodies.md §3.1
// Pieces (prim/point `piece`, else connected components) become convex-hull / box / sphere bodies that collide
// with each other, a ground plane and an optional static triangle mesh. Inactive pieces are kinematic bodies at
// rest; glue bonds are fixed constraints that break when the force they carry exceeds glue_strength. The state
// is advanced with core/sim.h (re-simulated from start_frame on edits or when scrubbing backwards).
#include "core/sim.h"
#include "nodes/phys/jolt_common.h"
#include "nodes/phys/rbd_pieces.h"

#include <algorithm>
#include <cmath>
#include <map>

#if VFX_HAVE_JOLT
#include <Jolt/Jolt.h>

#include <Jolt/Core/TempAllocator.h>
#include <Jolt/Physics/Body/BodyCreationSettings.h>
#include <Jolt/Physics/Body/BodyLock.h>
#include <Jolt/Physics/Collision/ContactListener.h>
#include <Jolt/Physics/Collision/Shape/BoxShape.h>
#include <Jolt/Physics/Collision/Shape/ConvexHullShape.h>
#include <Jolt/Physics/Collision/Shape/MeshShape.h>
#include <Jolt/Physics/Collision/Shape/SphereShape.h>
#include <Jolt/Physics/Constraints/FixedConstraint.h>
#include <Jolt/Physics/PhysicsSettings.h>
#include <Jolt/Physics/PhysicsSystem.h>
#endif

namespace vfx {
namespace {

// Glue limits (REQ-RBD-011/014): bonds per piece (fracture pieces have far fewer face neighbours) and
// touching pairs considered in total (beyond it the cook fails instead of building millions of constraints).
constexpr int kMaxBondsPerPiece = 32;
constexpr size_t kMaxBondCandidates = 1000000;

// ---------------------------------------------------------------- settings (read at start_frame)

struct Settings {
    int start = 0;
    float timeScale = 1;
    int substeps = 2, iterations = 10;
    Vec3 gravity;
    float linDamp = 0.05f, angDamp = 0.05f;
    int shape = 0;    // 0 convex_hull, 1 box, 2 sphere
    bool useMass = false;
    float density = 1000, mass = 1, minSize = 0.01f;
    float friction = 0.6f, restitution = 0.2f;
    Vec3 initV, initW;
    bool usePointVelocity = true;
    bool impulse = false;
    float impulseFrame = 0, impulseRadius = 1, impulseStrength = 5, impulseFalloff = 1;
    Vec3 impulseCenter;
    int activation = 0; // 0 all, 1 at_frame, 2 on_hit, 3 radius
    float activateFrame = 0, activateSpeed = 0.5f, activateRadius = 0, activateGrowth = 2;
    Vec3 activateCenter;
    bool glue = false;
    float glueStrength = 5000, glueDistance = 0.02f;
    bool ground = true, sleep = true;
    float groundY = 0, sleepThreshold = 0.05f;
    int maxPieces = 10000;
};

float finiteOr(float v, float def) { return std::isfinite(v) ? v : def; }
Vec3 finiteOr(Vec3 v) { return {finiteOr(v.x, 0), finiteOr(v.y, 0), finiteOr(v.z, 0)}; }

Settings readSettings(const EvalParams& p) {
    Settings s;
    s.start = (int)std::lround(clampT(finiteOr(p.f("start_frame"), 0), -1e6f, 1e6f));
    s.timeScale = clampT(finiteOr(p.f("time_scale"), 1), 0.0f, 10.0f);
    s.substeps = clampT(p.i("substeps"), 1, 16);
    s.iterations = clampT(p.i("iterations"), 1, 50);
    s.gravity = finiteOr(p.v3("gravity"));
    s.linDamp = clampT(finiteOr(p.f("linear_damping"), 0), 0.0f, 100.0f);
    s.angDamp = clampT(finiteOr(p.f("angular_damping"), 0), 0.0f, 100.0f);
    s.shape = clampT(p.menu("shape"), 0, 2);
    s.useMass = p.menu("mass_mode") == 1;
    s.density = clampT(finiteOr(p.f("density"), 1000), 1e-3f, 1e6f);
    s.mass = clampT(finiteOr(p.f("mass"), 1), 1e-6f, 1e9f);
    s.minSize = clampT(finiteOr(p.f("min_size"), 0.01f), 1e-4f, 10.0f);
    s.friction = clampT(finiteOr(p.f("friction"), 0.6f), 0.0f, 10.0f);
    s.restitution = clampT(finiteOr(p.f("restitution"), 0.2f), 0.0f, 1.0f);
    s.initV = finiteOr(p.v3("initial_velocity"));
    s.initW = finiteOr(p.v3("initial_angular_velocity"));
    s.usePointVelocity = p.b("use_point_velocity");
    s.impulse = p.b("impulse");
    s.impulseFrame = finiteOr(p.f("impulse_frame"), 0);
    s.impulseCenter = finiteOr(p.v3("impulse_center"));
    s.impulseRadius = std::max(0.0f, finiteOr(p.f("impulse_radius"), 0));
    s.impulseStrength = clampT(finiteOr(p.f("impulse_strength"), 0), -1000.0f, 1000.0f);
    s.impulseFalloff = clampT(finiteOr(p.f("impulse_falloff"), 1), 0.0f, 16.0f);
    s.activation = clampT(p.menu("activation"), 0, 3);
    s.activateFrame = finiteOr(p.f("activate_frame"), 0);
    s.activateSpeed = std::max(0.0f, finiteOr(p.f("activate_speed"), 0));
    s.activateCenter = finiteOr(p.v3("activate_center"));
    s.activateRadius = std::max(0.0f, finiteOr(p.f("activate_radius"), 0));
    s.activateGrowth = std::max(0.0f, finiteOr(p.f("activate_growth"), 0));
    s.glue = p.b("glue");
    s.glueStrength = std::max(0.0f, finiteOr(p.f("glue_strength"), 0));
    s.glueDistance = clampT(finiteOr(p.f("glue_distance"), 0.02f), 0.0f, 10.0f);
    s.ground = p.b("ground");
    s.groundY = clampT(finiteOr(p.f("ground_y"), 0), -1e5f, 1e5f);
    s.sleep = p.b("sleep");
    s.sleepThreshold = clampT(finiteOr(p.f("sleep_threshold"), 0.05f), 1e-4f, 10.0f);
    s.maxPieces = clampT(p.i("max_pieces"), 1, 100000);
    return s;
}

bool finite3(Vec3 p) { return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z); }

// Rest information of one piece (no physics needed).
struct PieceRest {
    Vec3 bmin{0}, bmax{0};
    bool finite = true;
    Vec3 size() const { return bmax - bmin; }
    Vec3 center() const { return (bmin + bmax) * 0.5f; }
};

std::vector<PieceRest> restInfo(const rbd::PieceSet& ps) {
    std::vector<PieceRest> out(ps.points.size());
    for (size_t k = 0; k < ps.points.size(); ++k) {
        PieceRest& r = out[k];
        bool first = true;
        for (int p : ps.points[k]) {
            const Vec3 q = ps.geo->P((size_t)p);
            if (!finite3(q)) { r.finite = false; continue; }
            if (first) { r.bmin = r.bmax = q; first = false; }
            r.bmin = vmin(r.bmin, q);
            r.bmax = vmax(r.bmax, q);
        }
        if (first) r.finite = false;
    }
    return out;
}

// Quaternion helpers (x, y, z, w), rotation of v.
Vec3 rotateQ(Vec4 q, Vec3 v) {
    const Vec3 u(q.x, q.y, q.z);
    const Vec3 t = cross(u, v) * 2.0f;
    return v + t * q.w + cross(u, t);
}

// Per-piece state written by the simulation after every frame.
struct PieceFrame {
    Vec3 origin{0};          // body origin (= rest centre at rest)
    Vec4 q{0, 0, 0, 1};      // rotation from the rest pose
    Vec3 com{0}, v{0}, w{0}; // centre of mass, velocities
    int active = 0;          // 0 never/not yet active, 1 moving, 2 sleeping
    bool moved = false;      // stepped at least once as a dynamic body
};

struct PieceStatic {
    bool simulated = false;  // has a body
    Vec3 restCom{0};         // rest centre of mass
    Vec3 restOrigin{0};      // body origin at rest
    Vec3 size{0};
    float radius = 0, mass = 0;
    Vec3 meanV{0}, meanW{0}; // from point attributes v / w
    bool startActive = false; // point or prim attribute `active` > 0 on any element of the piece
};

struct BondOut {
    int a = 0, b = 0;
    float load = 0; // last force / glue_strength
};

#if VFX_HAVE_JOLT
// ---------------------------------------------------------------- Jolt world

namespace Layers {
constexpr JPH::ObjectLayer kStatic = 0;
constexpr JPH::ObjectLayer kMoving = 1;
} // namespace Layers

class BPLayers final : public JPH::BroadPhaseLayerInterface {
public:
    JPH::uint GetNumBroadPhaseLayers() const override { return 2; }
    JPH::BroadPhaseLayer GetBroadPhaseLayer(JPH::ObjectLayer l) const override { return JPH::BroadPhaseLayer((JPH::uint8)(l == Layers::kStatic ? 0 : 1)); }
#if defined(JPH_EXTERNAL_PROFILE) || defined(JPH_PROFILE_ENABLED)
    const char* GetBroadPhaseLayerName(JPH::BroadPhaseLayer l) const override { return (JPH::BroadPhaseLayer::Type)l == 0 ? "STATIC" : "MOVING"; }
#endif
};
class ObjVsBp final : public JPH::ObjectVsBroadPhaseLayerFilter {
public:
    bool ShouldCollide(JPH::ObjectLayer a, JPH::BroadPhaseLayer b) const override { return a == Layers::kMoving || (JPH::BroadPhaseLayer::Type)b == 1; }
};
class ObjPair final : public JPH::ObjectLayerPairFilter {
public:
    bool ShouldCollide(JPH::ObjectLayer a, JPH::ObjectLayer b) const override { return a == Layers::kMoving || b == Layers::kMoving; }
};

// Collects "an inactive (kinematic) piece was hit by a moving piece" events (called from worker threads;
// sorted afterwards so that the result does not depend on callback order).
class HitListener final : public JPH::ContactListener {
public:
    bool enabled = false;
    float minSpeed = 0.5f;
    std::mutex mutex;
    std::vector<uint32_t> hits;

    void check(const JPH::Body& b1, const JPH::Body& b2, const JPH::ContactManifold& m) {
        if (!enabled || m.mRelativeContactPointsOn1.empty()) return;
        const JPH::uint64 u1 = b1.GetUserData(), u2 = b2.GetUserData();
        if (!u1 || !u2) return; // ground / collider contacts never activate
        const bool k1 = b1.IsKinematic(), k2 = b2.IsKinematic();
        if (k1 == k2) return;
        const JPH::RVec3 pt = m.GetWorldSpaceContactPointOn1(0);
        const JPH::Vec3 rel = b1.GetPointVelocity(pt) - b2.GetPointVelocity(pt);
        if (rel.Length() < minSpeed) return;
        std::lock_guard<std::mutex> lock(mutex);
        hits.push_back((uint32_t)((k1 ? u1 : u2) - 1));
    }
    void OnContactAdded(const JPH::Body& b1, const JPH::Body& b2, const JPH::ContactManifold& m, JPH::ContactSettings&) override { check(b1, b2, m); }
    void OnContactPersisted(const JPH::Body& b1, const JPH::Body& b2, const JPH::ContactManifold& m, JPH::ContactSettings&) override { check(b1, b2, m); }
};

struct Bond {
    int a = 0, b = 0;
    JPH::Ref<JPH::Constraint> c;
    float lever = 1;
    float load = 0;
    bool broken = false;
};

struct World {
    BPLayers bp;
    ObjVsBp ovb;
    ObjPair op;
    HitListener hits;
    std::unique_ptr<JPH::TempAllocator> temp;
    std::unique_ptr<JPH::PhysicsSystem> sys;
    std::vector<JPH::BodyID> ids; // per piece (invalid when not simulated)
    std::vector<Bond> bonds;
    ~World() {
        if (sys)
            for (Bond& b : bonds)
                if (!b.broken && b.c) sys->RemoveConstraint(b.c.GetPtr());
        bonds.clear();
        sys.reset();
        temp.reset();
    }
};

JPH::Vec3 J(Vec3 v) { return JPH::Vec3(v.x, v.y, v.z); }
Vec3 V(JPH::Vec3 v) { return Vec3(v.GetX(), v.GetY(), v.GetZ()); }
#endif

struct RbdState {
    Settings s;
    std::shared_ptr<const rbd::PieceSet> pieces;
    std::vector<PieceStatic> info;
    std::vector<PieceFrame> cur;
    std::vector<std::string> warnings;
    bool impulseDone = false;
    size_t bondsTotal = 0, bondsBroken = 0;
    std::vector<BondOut> bonds;
#if VFX_HAVE_JOLT
    std::shared_ptr<World> world;
#endif
};

// Mean of a float vec3 point attribute over a piece.
Vec3 meanAttr(const Geometry& g, const std::vector<int>& pts, const char* name) {
    const Attribute* a = g.points.find(name);
    if (!a || a->type != AttribType::Float || a->tupleSize < 3 || pts.empty()) return Vec3(0);
    Vec3 s(0);
    for (int p : pts) s += a->getVec3((size_t)p);
    s /= (float)pts.size();
    return finite3(s) ? s : Vec3(0);
}

// Builds the pieces and their rest data (shared by the simulated and the pass-through path).
void initPieces(CookContext& ctx, RbdState& st, GeometryPtr in) {
    auto ps = std::make_shared<rbd::PieceSet>(rbd::buildPieces(*in));
    const size_t n = ps->points.size();
    if ((int)n > st.s.maxPieces)
        ctx.fail("the input has " + std::to_string(n) + " pieces, more than max_pieces " + std::to_string(st.s.maxPieces) +
                 " (pieces are " + ps->source + "); raise max_pieces or fracture into fewer pieces");
    if (ps->loosePoints) st.warnings.push_back(std::to_string(ps->loosePoints) + " point(s) belong to no polygon and no piece; they stay still");
    const std::vector<PieceRest> rest = restInfo(*ps);
    st.info.assign(n, PieceStatic());
    st.cur.assign(n, PieceFrame());
    size_t nonFinite = 0;
    for (size_t k = 0; k < n; ++k) {
        PieceStatic& in2 = st.info[k];
        in2.size = rest[k].size();
        in2.restCom = in2.restOrigin = rest[k].center();
        in2.radius = 0.5f * length(in2.size);
        in2.meanV = meanAttr(*ps->geo, ps->points[k], "v");
        in2.meanW = meanAttr(*ps->geo, ps->points[k], "w");
        if (!rest[k].finite) ++nonFinite;
        if (const Attribute* a = ps->geo->points.find("active"); a && (a->type == AttribType::Int || a->type == AttribType::Float))
            for (int p : ps->points[k]) in2.startActive |= rbd::attribInt(*a, (size_t)p) > 0;
        st.cur[k].origin = in2.restOrigin;
        st.cur[k].com = in2.restCom;
    }
    if (nonFinite) st.warnings.push_back(std::to_string(nonFinite) + " piece(s) have non-finite point positions; they are not simulated");
    if (const Attribute* a = ps->geo->prims.find("active"); a && (a->type == AttribType::Int || a->type == AttribType::Float)) {
        const Attribute* pr = ps->geo->prims.find("piece");
        std::map<int, int> slot;
        for (size_t k = 0; k < n; ++k) slot.emplace(ps->value[k], (int)k);
        for (size_t r = 0; r < ps->geo->primCount(); ++r)
            if (rbd::attribInt(*a, r) > 0) st.info[(size_t)slot[pr->i[r]]].startActive = true;
    }
    st.pieces = ps;
}

#if VFX_HAVE_JOLT
// ---------------------------------------------------------------- simulation

struct BodyPlan {
    JPH::RefConst<JPH::Shape> shape;
    std::vector<Vec3> planeN; // rest-space planes for glue adjacency
    std::vector<float> planeD;
    std::vector<Vec3> probe;  // points tested against the neighbour's planes
};

void boxPlanes(BodyPlan& bp, Vec3 lo, Vec3 hi) {
    const Vec3 ax[3] = {Vec3(1, 0, 0), Vec3(0, 1, 0), Vec3(0, 0, 1)};
    for (int k = 0; k < 3; ++k) {
        bp.planeN.push_back(ax[k]);
        bp.planeD.push_back(hi[k]);
        bp.planeN.push_back(-ax[k]);
        bp.planeD.push_back(-lo[k]);
    }
}

void activatePiece(RbdState& st, World& w, size_t k) {
    PieceFrame& f = st.cur[k];
    if (f.active != 0 || !st.info[k].simulated) return;
    JPH::BodyInterface& bi = w.sys->GetBodyInterface();
    bi.SetMotionType(w.ids[k], JPH::EMotionType::Dynamic, JPH::EActivation::Activate);
    const PieceStatic& in = st.info[k];
    const Vec3 v = st.s.initV + (st.s.usePointVelocity ? in.meanV : Vec3(0));
    const Vec3 om = st.s.initW + (st.s.usePointVelocity ? in.meanW : Vec3(0));
    bi.SetLinearAndAngularVelocity(w.ids[k], J(v), J(om));
    f.active = 1;
}

void snapshot(RbdState& st, World& w) {
    JPH::BodyInterface& bi = w.sys->GetBodyInterface();
    for (size_t k = 0; k < st.cur.size(); ++k) {
        if (!st.info[k].simulated) continue;
        PieceFrame& f = st.cur[k];
        if (f.active == 0) continue; // still at rest (kinematic, never moved)
        JPH::RVec3 pos;
        JPH::Quat q;
        bi.GetPositionAndRotation(w.ids[k], pos, q);
        f.origin = V(JPH::Vec3(pos));
        f.q = Vec4(q.GetX(), q.GetY(), q.GetZ(), q.GetW());
        f.com = V(JPH::Vec3(bi.GetCenterOfMassPosition(w.ids[k])));
        f.v = V(bi.GetLinearVelocity(w.ids[k]));
        f.w = V(bi.GetAngularVelocity(w.ids[k]));
        f.active = bi.IsActive(w.ids[k]) ? 1 : 2;
        if (!finite3(f.origin) || !finite3(f.com)) { // never let a numerical blow-up escape
            f.origin = st.info[k].restOrigin;
            f.com = st.info[k].restCom;
            f.q = Vec4(0, 0, 0, 1);
            f.v = f.w = Vec3(0);
        }
    }
    st.bonds.clear();
    for (const Bond& b : w.bonds)
        if (!b.broken) st.bonds.push_back({b.a, b.b, b.load});
}

void initSim(CookContext& ctx, RbdState& st) {
    st = RbdState();
    const EvalParams p = ctx.paramsAt(ctx.f("start_frame"));
    st.s = readSettings(p);
    const Settings& s = st.s;
    GeometryPtr in = ctx.geoAt(0, s.start);
    if (!in) in = std::make_shared<Geometry>();
    initPieces(ctx, st, in);
    const rbd::PieceSet& ps = *st.pieces;
    const size_t n = ps.points.size();

    rbd::ensureJolt();
    auto w = std::make_shared<World>();
    st.world = w;
    const JPH::uint maxBodies = (JPH::uint)n + 8;
    w->temp = std::make_unique<JPH::TempAllocatorImplWithMallocFallback>((JPH::uint)std::min<size_t>(256u << 20, (16u << 20) + n * (16u << 10)));
    w->sys = std::make_unique<JPH::PhysicsSystem>();
    w->sys->Init(maxBodies, 0, (JPH::uint)std::max<size_t>(65536, n * 32), (JPH::uint)std::max<size_t>(10240, n * 16), w->bp, w->ovb, w->op);
    JPH::PhysicsSettings phs;
    phs.mNumVelocitySteps = (JPH::uint)s.iterations;
    phs.mNumPositionSteps = (JPH::uint)std::max(2, s.iterations / 4);
    phs.mAllowSleeping = s.sleep;
    phs.mPointVelocitySleepThreshold = s.sleepThreshold;
    phs.mPenetrationSlop = 0.005f;
    w->sys->SetPhysicsSettings(phs);
    w->sys->SetGravity(J(s.gravity));
    w->hits.enabled = s.activation == 2;
    w->hits.minSpeed = s.activateSpeed;
    w->sys->SetContactListener(&w->hits);
    JPH::BodyInterface& bi = w->sys->GetBodyInterface();

    // Static world: ground box (top face at ground_y) and the collider mesh.
    if (s.ground) {
        JPH::BodyCreationSettings g(new JPH::BoxShape(JPH::Vec3(1000, 1, 1000)), JPH::RVec3(0, s.groundY - 1, 0), JPH::Quat::sIdentity(),
                                    JPH::EMotionType::Static, Layers::kStatic);
        g.mFriction = s.friction;
        g.mRestitution = s.restitution;
        bi.CreateAndAddBody(g, JPH::EActivation::DontActivate);
    }
    if (ctx.hasInput(1)) {
        GeometryPtr col = ctx.geoAt(1, s.start);
        JPH::TriangleList tris;
        if (col) {
            std::vector<int32_t> tv;
            col->triangleVertices(tv);
            for (size_t t = 0; t + 2 < tv.size(); t += 3) {
                const Vec3 a = col->P((size_t)col->vertexPoint[(size_t)tv[t]]), b = col->P((size_t)col->vertexPoint[(size_t)tv[t + 1]]),
                           c = col->P((size_t)col->vertexPoint[(size_t)tv[t + 2]]);
                if (!finite3(a) || !finite3(b) || !finite3(c) || length2(cross(b - a, c - a)) < 1e-14f) continue;
                // Jolt collides with the front side only: add both windings so the collider works
                // from either side whatever the mesh orientation.
                tris.push_back(JPH::Triangle(J(a), J(b), J(c)));
                tris.push_back(JPH::Triangle(J(a), J(c), J(b)));
            }
        }
        if (tris.empty()) {
            st.warnings.push_back("the collider input has no usable triangles; it is ignored");
        } else {
            JPH::MeshShapeSettings ms(tris);
            JPH::Shape::ShapeResult r = ms.Create();
            if (r.HasError()) {
                st.warnings.push_back(std::string("the collider mesh could not be built (") + r.GetError().c_str() + "); it is ignored");
            } else {
                JPH::BodyCreationSettings c(r.Get(), JPH::RVec3::sZero(), JPH::Quat::sIdentity(), JPH::EMotionType::Static, Layers::kStatic);
                c.mFriction = s.friction;
                c.mRestitution = s.restitution;
                bi.CreateAndAddBody(c, JPH::EActivation::DontActivate);
            }
        }
    }

    // Piece bodies in slot order (deterministic).
    const std::vector<PieceRest> rest = restInfo(ps);
    std::vector<BodyPlan> plans(n);
    w->ids.assign(n, JPH::BodyID());
    size_t fallback = 0;
    std::string fallbackWhy;
    std::vector<Vec3> pts;
    for (size_t k = 0; k < n; ++k) {
        if (ctx.cancelled()) ctx.fail("cancelled");
        PieceStatic& info = st.info[k];
        if (!rest[k].finite) continue;
        BodyPlan& plan = plans[k];
        const Vec3 lo = rest[k].bmin, hi = rest[k].bmax, size = hi - lo;
        const float minExt = std::min(size.x, std::min(size.y, size.z));
        Vec3 origin = rest[k].center();
        bool useBox = s.shape == 1;
        if (s.shape == 0) {
            pts.clear();
            for (int pi : ps.points[k]) pts.push_back(ps.geo->P((size_t)pi));
            rbd::Hull hull;
            std::string err;
            bool ok = minExt >= 0.5f * s.minSize && rbd::buildHull(pts, std::max(1e-5f, 1e-4f * length(size)), hull, err);
            if (!ok && err.empty()) err = "thinner than min_size";
            if (ok) {
                origin = hull.centerOfMass;
                JPH::Array<JPH::Vec3> local;
                for (int v : hull.vertices) local.push_back(J(pts[(size_t)v] - origin));
                JPH::ConvexHullShapeSettings hs(local, std::min(0.02f, 0.05f * minExt));
                hs.mDensity = s.density;
                JPH::Shape::ShapeResult r = hs.Create();
                if (r.HasError()) {
                    ok = false;
                    err = r.GetError().c_str();
                } else {
                    plan.shape = r.Get();
                    plan.planeN = hull.normals;
                    plan.planeD = hull.offsets;
                    for (int v : hull.vertices) plan.probe.push_back(pts[(size_t)v]);
                }
            }
            if (!ok) {
                useBox = true;
                origin = rest[k].center();
                ++fallback;
                fallbackWhy = err;
            }
        }
        if (useBox || s.shape == 2) {
            const Vec3 ext = vmax(size, Vec3(s.minSize));
            if (s.shape == 2) {
                JPH::SphereShapeSettings ss(0.5f * std::max(ext.x, std::max(ext.y, ext.z)));
                ss.mDensity = s.density;
                plan.shape = ss.Create().Get();
            } else {
                const Vec3 h = ext * 0.5f;
                JPH::BoxShapeSettings bs(J(h), std::min(0.02f, 0.5f * std::min(h.x, std::min(h.y, h.z))));
                bs.mDensity = s.density;
                plan.shape = bs.Create().Get();
            }
            plan.planeN.clear();
            plan.planeD.clear();
            boxPlanes(plan, origin - ext * 0.5f, origin + ext * 0.5f);
            plan.probe.clear();
            for (int c = 0; c < 8; ++c)
                plan.probe.push_back(Vec3((c & 1) ? hi.x : lo.x, (c & 2) ? hi.y : lo.y, (c & 4) ? hi.z : lo.z));
        }
        if (!plan.shape) continue;
        const bool dynamic = s.activation == 0 || info.startActive;
        JPH::BodyCreationSettings b(plan.shape, JPH::RVec3(origin.x, origin.y, origin.z), JPH::Quat::sIdentity(),
                                    dynamic ? JPH::EMotionType::Dynamic : JPH::EMotionType::Kinematic, Layers::kMoving);
        b.mAllowDynamicOrKinematic = true;
        b.mFriction = s.friction;
        b.mRestitution = s.restitution;
        b.mLinearDamping = s.linDamp;
        b.mAngularDamping = s.angDamp;
        b.mAllowSleeping = s.sleep;
        b.mMotionQuality = JPH::EMotionQuality::LinearCast;
        b.mUserData = (JPH::uint64)k + 1;
        if (s.useMass) {
            b.mOverrideMassProperties = JPH::EOverrideMassProperties::CalculateInertia;
            b.mMassPropertiesOverride.mMass = s.mass;
        }
        JPH::Body* body = bi.CreateBody(b);
        if (!body) ctx.fail("the physics world is full (" + std::to_string(n) + " pieces); lower the piece count");
        w->ids[k] = body->GetID();
        info.simulated = true;
        info.restOrigin = origin;
        info.restCom = V(JPH::Vec3(body->GetCenterOfMassPosition()));
        const float invMass = body->GetMotionProperties() ? body->GetMotionProperties()->GetInverseMass() : 0.0f;
        info.mass = invMass > 0 ? 1.0f / invMass : 0.0f;
        info.radius = 0;
        for (int pi : ps.points[k]) info.radius = std::max(info.radius, length(ps.geo->P((size_t)pi) - info.restCom));
        st.cur[k].origin = origin;
        st.cur[k].com = info.restCom;
    }
    // Add in slot order, then give the initially active bodies their start velocity.
    for (size_t k = 0; k < n; ++k)
        if (st.info[k].simulated) bi.AddBody(w->ids[k], JPH::EActivation::DontActivate);
    for (size_t k = 0; k < n; ++k)
        if (s.activation == 0 || st.info[k].startActive) activatePiece(st, *w, k);
    if (fallback) st.warnings.push_back(std::to_string(fallback) + " piece(s) have no usable convex hull (" + fallbackWhy + "); a box of at least min_size is used");

    // Glue: bond pieces whose points lie on (within glue_distance of) the neighbour's hull.
    if (s.glue && n > 1) {
        std::vector<size_t> order;
        for (size_t k = 0; k < n; ++k)
            if (st.info[k].simulated) order.push_back(k);
        std::sort(order.begin(), order.end(), [&](size_t a, size_t b) { return rest[a].bmin.x != rest[b].bmin.x ? rest[a].bmin.x < rest[b].bmin.x : a < b; });
        const float tol = s.glueDistance;
        auto touches = [&](size_t a, size_t b) { // >= 3 probe points of a within tol of b's convex shape
            int count = 0;
            for (const Vec3& q : plans[a].probe) {
                float d = -1e30f;
                for (size_t f = 0; f < plans[b].planeN.size(); ++f) d = std::max(d, dot(plans[b].planeN[f], q) - plans[b].planeD[f]);
                if (d <= tol && ++count >= 3) return true;
            }
            return false;
        };
        // Pieces that overlap deeply (a centre of mass inside the other's hull: duplicates, stacked copies)
        // are not neighbours of a fracture and are not glued: otherwise every overlapping pair would get a
        // bond (O(n^2) constraints). Each piece keeps at most kMaxBondsPerPiece bonds, the total is capped.
        auto inside = [&](size_t a, size_t b) {
            // Copies: the same bounds (flat pieces have no inside, so this test is needed too).
            if (length(rest[a].bmin - rest[b].bmin) <= tol && length(rest[a].bmax - rest[b].bmax) <= tol) return true;
            if (plans[b].planeN.empty()) return false;
            const Vec3 q = st.info[a].restCom;
            float d = -1e30f;
            for (size_t f = 0; f < plans[b].planeN.size(); ++f) d = std::max(d, dot(plans[b].planeN[f], q) - plans[b].planeD[f]);
            return d < -tol;
        };
        std::vector<std::pair<int, int>> pairs;
        size_t overlapping = 0;
        for (size_t i = 0; i < order.size(); ++i) {
            const size_t a = order[i];
            for (size_t j = i + 1; j < order.size(); ++j) {
                const size_t b = order[j];
                if (rest[b].bmin.x > rest[a].bmax.x + tol) break;
                bool overlap = true;
                for (int c = 0; c < 3; ++c) overlap &= rest[b].bmin[c] <= rest[a].bmax[c] + tol && rest[a].bmin[c] <= rest[b].bmax[c] + tol;
                if (!overlap || !(touches(a, b) || touches(b, a))) continue;
                if (inside(a, b) || inside(b, a)) { ++overlapping; continue; }
                pairs.emplace_back((int)std::min(a, b), (int)std::max(a, b));
                if (pairs.size() > kMaxBondCandidates)
                    ctx.fail("glue: more than " + std::to_string(kMaxBondCandidates) + " touching piece pairs; the pieces overlap heavily or are too many. " +
                             "Fracture into fewer pieces, remove overlapping copies or lower glue_distance");
            }
            if (ctx.cancelled()) ctx.fail("cancelled");
        }
        std::sort(pairs.begin(), pairs.end());
        std::vector<int> perPiece(n, 0);
        size_t capped = 0;
        for (const auto& [a, b] : pairs) {
            if ((w->bonds.size() & 1023) == 1023 && ctx.cancelled()) ctx.fail("cancelled");
            if (perPiece[(size_t)a] >= kMaxBondsPerPiece || perPiece[(size_t)b] >= kMaxBondsPerPiece) { ++capped; continue; }
            ++perPiece[(size_t)a];
            ++perPiece[(size_t)b];
            JPH::FixedConstraintSettings fs;
            fs.mAutoDetectPoint = true;
            JPH::TwoBodyConstraint* c = bi.CreateConstraint(&fs, w->ids[(size_t)a], w->ids[(size_t)b]);
            if (!c) continue;
            w->sys->AddConstraint(c);
            Bond bond;
            bond.a = a;
            bond.b = b;
            bond.c = c;
            bond.lever = std::max(1e-3f, length(st.info[(size_t)a].restCom - st.info[(size_t)b].restCom));
            w->bonds.push_back(std::move(bond));
        }
        st.bondsTotal = w->bonds.size();
        if (overlapping)
            st.warnings.push_back("glue: " + std::to_string(overlapping) + " piece pair(s) overlap deeply (a centre inside the other piece) and were not glued");
        if (capped)
            st.warnings.push_back("glue: " + std::to_string(capped) + " bond(s) left out: a piece keeps at most " + std::to_string(kMaxBondsPerPiece) +
                                  " bonds (overlapping or very small pieces?)");
    }
    w->sys->OptimizeBroadPhase();
    snapshot(st, *w);
}

void breakBond(RbdState& st, World& w, Bond& b, float force) {
    w.sys->RemoveConstraint(b.c.GetPtr());
    b.broken = true;
    b.load = st.s.glueStrength > 0 ? force / st.s.glueStrength : 1e9f;
    ++st.bondsBroken;
    // Freed pieces wake up (a sleeping island would otherwise ignore the break).
    JPH::BodyInterface& bi = w.sys->GetBodyInterface();
    if (st.cur[(size_t)b.a].active) bi.ActivateBody(w.ids[(size_t)b.a]);
    if (st.cur[(size_t)b.b].active) bi.ActivateBody(w.ids[(size_t)b.b]);
}

void stepSim(CookContext& ctx, RbdState& st, int frame) {
    if (!st.world) return;
    World& w = *st.world;
    const Settings& s = st.s;
    const double fps = ctx.fps() > 0 ? ctx.fps() : 30.0;
    const float dt = (float)(s.timeScale / fps / s.substeps);
    const size_t n = st.cur.size();
    JPH::BodyInterface& bi = w.sys->GetBodyInterface();
    for (int sub = 0; sub < s.substeps; ++sub) {
        if (ctx.cancelled()) {
            ctx.state().reset(); // a partially stepped frame must not be reused
            ctx.fail("cancelled");
        }
        const double tFrame = (double)(frame - 1) + (double)sub / s.substeps; // frame number at the start of this step
        // Activation by frame / growing radius.
        if (s.activation == 1 && tFrame + 1e-9 >= s.activateFrame)
            for (size_t k = 0; k < n; ++k) activatePiece(st, w, k);
        if (s.activation == 3 && tFrame + 1e-9 >= s.activateFrame) {
            const float r = s.activateRadius + s.activateGrowth * (float)((tFrame - s.activateFrame) / fps);
            for (size_t k = 0; k < n; ++k)
                if (st.cur[k].active == 0 && length(st.info[k].restCom - s.activateCenter) <= r) activatePiece(st, w, k);
        }
        // Explosion impulse: once, at the start of the first step from impulse_frame on.
        if (s.impulse && !st.impulseDone && tFrame + 1e-9 >= s.impulseFrame) {
            st.impulseDone = true;
            for (size_t k = 0; k < n; ++k) {
                if (!st.info[k].simulated || s.impulseRadius <= 0) continue;
                const Vec3 com = st.cur[k].com;
                const float d = length(com - s.impulseCenter);
                if (d >= s.impulseRadius) continue;
                activatePiece(st, w, k);
                const float speed = s.impulseStrength * std::pow(1.0f - d / s.impulseRadius, s.impulseFalloff);
                const Vec3 dir = d > 1e-6f ? (com - s.impulseCenter) / d : Vec3(0, 1, 0);
                const Vec3 at = com - dir * (0.5f * st.info[k].radius); // the side facing the centre: adds spin
                bi.AddImpulse(w.ids[k], J(dir * (speed * st.info[k].mass)), JPH::RVec3(at.x, at.y, at.z));
            }
        }
        // Glue, before the step: a bond that would have to cancel a sudden relative velocity (explosion
        // impulse, activation) with more than glue_strength breaks now, so the blast does not spread over
        // the whole glued structure before the overload is noticed after the step.
        if (dt > 0)
            for (Bond& b : w.bonds) {
                if (b.broken) continue;
                const size_t a = (size_t)b.a, c = (size_t)b.b;
                const bool da = st.cur[a].active != 0, dc = st.cur[c].active != 0;
                if (!da && !dc) continue;
                const JPH::Vec3 ca(bi.GetCenterOfMassPosition(w.ids[a])), cc(bi.GetCenterOfMassPosition(w.ids[c]));
                const JPH::Vec3 mid = (ca + cc) * 0.5f;
                const JPH::Vec3 va = da ? bi.GetLinearVelocity(w.ids[a]) + bi.GetAngularVelocity(w.ids[a]).Cross(mid - ca) : JPH::Vec3::sZero();
                const JPH::Vec3 vc = dc ? bi.GetLinearVelocity(w.ids[c]) + bi.GetAngularVelocity(w.ids[c]).Cross(mid - cc) : JPH::Vec3::sZero();
                const float ma = st.info[a].mass, mc = st.info[c].mass;
                const float mu = da && dc ? ma * mc / std::max(1e-9f, ma + mc) : (da ? ma : mc);
                const float force = mu * (va - vc).Length() / dt;
                if (force > s.glueStrength) breakBond(st, w, b, force);
            }
        if (dt > 0) {
            std::lock_guard<std::mutex> lock(rbd::jobMutex());
            w.sys->Update(dt, 1, w.temp.get(), &rbd::jobSystem());
        }
        for (size_t k = 0; k < n; ++k) // pieces that took part in a dynamic step have left the rest pose
            if (st.cur[k].active != 0) st.cur[k].moved = true;
        // Hits on inactive pieces (sorted: callbacks arrive in thread order).
        if (!w.hits.hits.empty()) {
            std::vector<uint32_t> hits;
            hits.swap(w.hits.hits);
            std::sort(hits.begin(), hits.end());
            hits.erase(std::unique(hits.begin(), hits.end()), hits.end());
            for (uint32_t k : hits)
                if (k < n) activatePiece(st, w, k);
        }
        // Glue: break bonds whose force exceeds the strength.
        if (dt > 0)
            for (Bond& b : w.bonds) {
                if (b.broken) continue;
                const auto* fc = static_cast<const JPH::FixedConstraint*>(b.c.GetPtr());
                const float force = (fc->GetTotalLambdaPosition().Length() + fc->GetTotalLambdaRotation().Length() / b.lever) / dt;
                b.load = s.glueStrength > 0 ? force / s.glueStrength : (force > 0 ? 1e9f : 0.0f);
                if (force > s.glueStrength) breakBond(st, w, b, force);
            }
    }
    snapshot(st, w);
}
#endif

// ---------------------------------------------------------------- outputs

void writeOutputs(CookContext& ctx, const RbdState& st) {
    const rbd::PieceSet& ps = *st.pieces;
    const Geometry& rest = *ps.geo;
    auto out = std::make_shared<Geometry>(rest);
    const size_t n = st.cur.size();
    // Velocity of every point (rigid: v + w x r), 0 for still pieces.
    Attribute& vel = out->points.addFloat("v", 3);
    Attribute* pN = out->points.find("N");
    if (pN && (pN->type != AttribType::Float || pN->tupleSize < 3)) pN = nullptr;
    Attribute* pUp = out->points.find("up");
    if (pUp && (pUp->type != AttribType::Float || pUp->tupleSize < 3)) pUp = nullptr;
    Attribute* vN = out->vertices.find("N");
    if (vN && (vN->type != AttribType::Float || vN->tupleSize < 3)) vN = nullptr;
    for (size_t p = 0; p < out->pointCount(); ++p) {
        const int k = ps.pointPiece[p];
        if (k < 0) { vel.setVec3(p, Vec3(0)); continue; }
        const PieceFrame& f = st.cur[(size_t)k];
        const PieceStatic& in = st.info[(size_t)k];
        if (!f.moved) { vel.setVec3(p, f.active ? f.v + cross(f.w, rest.P(p) - in.restCom) : Vec3(0)); continue; }
        const Vec3 q = rotateQ(f.q, rest.P(p) - in.restOrigin) + f.origin;
        out->setP(p, q);
        vel.setVec3(p, f.v + cross(f.w, q - f.com));
        if (pN) pN->setVec3(p, rotateQ(f.q, pN->getVec3(p)));
        if (pUp) pUp->setVec3(p, rotateQ(f.q, pUp->getVec3(p)));
    }
    if (vN)
        for (size_t v = 0; v < out->vertexCount(); ++v) {
            const int k = ps.pointPiece[(size_t)out->vertexPoint[v]];
            if (k >= 0 && st.cur[(size_t)k].moved) vN->setVec3(v, rotateQ(st.cur[(size_t)k].q, vN->getVec3(v)));
        }
    ctx.setOutput(0, out);

    // One point per piece.
    auto pts = std::make_shared<Geometry>();
    pts->addPoints(n);
    Attribute& orient = pts->points.addFloat("orient", 4);
    Attribute& pv = pts->points.addFloat("v", 3);
    Attribute& pw = pts->points.addFloat("w", 3);
    Attribute& piece = pts->points.addInt("piece");
    Attribute& id = pts->points.addInt("id");
    Attribute& active = pts->points.addInt("active");
    Attribute& mass = pts->points.addFloat("mass");
    Attribute& size = pts->points.addFloat("size", 3);
    Attribute& pscale = pts->points.addFloat("pscale", 1, 1.0f);
    Attribute& restA = pts->points.addFloat("rest", 3);
    for (size_t k = 0; k < n; ++k) {
        const PieceFrame& f = st.cur[k];
        const PieceStatic& in = st.info[k];
        pts->setP(k, f.moved ? f.com : in.restCom);
        orient.setVec4(k, f.moved ? f.q : Vec4(0, 0, 0, 1));
        pv.setVec3(k, f.active ? f.v : Vec3(0));
        pw.setVec3(k, f.active ? f.w : Vec3(0));
        piece.i[k] = id.i[k] = ps.value[k];
        active.i[k] = f.active;
        mass.f[k] = in.mass;
        size.setVec3(k, in.size);
        pscale.f[k] = in.radius;
        restA.setVec3(k, in.restCom);
    }
    ctx.setOutput(1, pts);

    // Intact glue bonds as two-point polylines between the piece centres.
    auto bonds = std::make_shared<Geometry>();
    Attribute& load = bonds->prims.addFloat("load");
    for (const BondOut& b : st.bonds) {
        const int a = bonds->addPoint(pts->P((size_t)b.a)), c = bonds->addPoint(pts->P((size_t)b.b));
        const int ab[2] = {a, c};
        const int r = bonds->addPrim(ab, false);
        load.f[(size_t)r] = b.load;
    }
    ctx.setOutput(2, bonds);
}

void cookRigidBody(CookContext& ctx) {
#if VFX_HAVE_JOLT
    const int start = readSettings(ctx.paramsAt(ctx.f("start_frame"))).start;
    const RbdState& st = simulate<RbdState>(ctx, start, [&](RbdState& s) { initSim(ctx, s); }, [&](RbdState& s, int frame) { stepSim(ctx, s, frame); });
    for (const std::string& w : st.warnings) ctx.warn(w);
    writeOutputs(ctx, st);
#else
    RbdState st;
    st.s = readSettings(ctx.params());
    GeometryPtr in = ctx.geo(0);
    initPieces(ctx, st, in ? in : std::make_shared<Geometry>());
    for (size_t k = 0; k < st.info.size(); ++k) st.info[k].radius = 0.5f * length(st.info[k].size);
    ctx.warn("VFXTool was built with VFX_BUILD_PHYS=OFF: the pieces are passed through without simulation; rebuild with -DVFX_BUILD_PHYS=ON");
    writeOutputs(ctx, st);
#endif
}

NodeTypeDef makeRigidBody() {
    NodeTypeDef d;
    d.name = "sim.rigidbody";
    d.label = "Rigid Body Simulation";
    d.category = "Simulation";
    d.description =
        "Rigid-body simulation (Jolt Physics) of fracture pieces: prim/point int piece attribute (geo.voronoifracture), else "
        "connected components. Pieces collide with each other, a ground plane and an optional static collider mesh; convex "
        "hull, box or sphere shapes; explosion impulse, delayed activation (frame, hit, growing radius) and breakable glue "
        "between neighbours. Outputs the moved pieces (all attributes kept, int piece, rigid v; bake with out.vat rigid), "
        "one point per piece (P, orient, v, w, piece, active, mass, size) and the intact glue bonds.";
    d.inputs = {geoIn("pieces"), geoIn("collider", true)};
    d.inputs[0].help = "Polygons to simulate; pieces from prim/point int 'piece', else connected components. Evaluated at start_frame.";
    d.inputs[1].help = "Static collision mesh (triangulated), evaluated at start_frame.";
    d.outputs = {geoOut("geometry"), geoOut("points"), geoOut("constraints")};
    d.outputs[0].help = "Pieces moved rigidly for the current frame (input attributes kept, int piece on points and prims).";
    d.outputs[1].help = "One point per piece: P (centre of mass), orient, v, w, piece, id, active, mass, size, pscale, rest.";
    d.outputs[2].help = "Intact glue bonds as polylines between piece centres (prim float load = force / glue_strength).";
    d.params = {
        // time
        P::Float("start_frame", 0).range(0, 100).tip("First simulated frame: the input pose. Scrubbing back re-simulates from here."),
        P::Float("time_scale", 1).hardRange(0, 10).tip("Simulated seconds per real second (0.5 = slow motion)."),
        P::Int("substeps", 2).hardRange(1, 16).tip("Physics steps per frame (more = fewer missed collisions with fast or small pieces)."),
        P::Int("iterations", 10).hardRange(1, 50).tip("Velocity solver iterations per step (more = stiffer stacks and glue)."),
        // forces
        P::Vec3("gravity", 0, -9.8, 0).range(-20, 20).tip("Gravity acceleration in m/s^2."),
        P::Float("linear_damping", 0.05).range(0, 2).minHard(0).tip("Linear velocity damping per second (air drag)."),
        P::Float("angular_damping", 0.05).range(0, 2).minHard(0).tip("Angular velocity damping per second."),
        // shape and mass
        P::Menu("shape", {"convex_hull", "box", "sphere"}, 0)
            .tip("Collision shape per piece: convex hull of its points (concave pieces are filled), its bounding box, or a sphere of half its largest extent."),
        P::Menu("mass_mode", {"density", "mass"}, 0).tip("density: mass = density x shape volume; mass: every piece weighs 'mass'."),
        P::Float("density", 1000).range(1, 10000).minHard(0.001).tip("Density in kg/m^3 (water 1000, wood 600, stone 2400, steel 7800)."),
        P::Float("mass", 1).range(0.01, 100).minHard(0.000001).tip("Mass per piece in kg (mass_mode = mass)."),
        P::Float("min_size", 0.01).range(0.001, 0.1).minHard(0.0001)
            .tip("Smallest box size in metres used for pieces without a usable hull (flat, tiny or coincident points)."),
        // surface
        P::Float("friction", 0.6).hardRange(0, 10).tip("Friction coefficient of pieces, ground and collider (0 = ice, 1 = rough)."),
        P::Float("restitution", 0.2).hardRange(0, 1).tip("Bounciness: 0 = no bounce, 1 = elastic."),
        // initial motion
        P::Vec3("initial_velocity", 0, 0, 0).range(-20, 20).tip("Velocity in m/s every piece gets when it becomes active."),
        P::Vec3("initial_angular_velocity", 0, 0, 0).range(-20, 20).tip("Angular velocity in rad/s every piece gets when it becomes active."),
        P::Bool("use_point_velocity", true).tip("Add the mean of the point attributes v (m/s) and w (rad/s) of each piece to its initial motion."),
        // impulse
        P::Bool("impulse", false).tip("Apply an explosion impulse once at impulse_frame."),
        P::Float("impulse_frame", 0).range(0, 100).tip("Frame at which the impulse is applied (pieces move from the next frame on)."),
        P::Vec3("impulse_center", 0, 0, 0).range(-10, 10).tip("Centre of the explosion in metres."),
        P::Float("impulse_radius", 1).range(0, 10).minHard(0).tip("Pieces whose centre is closer than this (metres) are pushed and activated."),
        P::Float("impulse_strength", 5).range(0, 50).tip("Outward velocity change in m/s at the centre (negative pulls inwards)."),
        P::Float("impulse_falloff", 1).hardRange(0, 16).tip("Exponent of (1 - distance / radius): 0 = same push everywhere, higher = concentrated."),
        // activation
        P::Menu("activation", {"all", "at_frame", "on_hit", "radius"}, 0)
            .tip("When pieces start moving: all at once; at activate_frame; when hit by a moving piece; inside a radius growing from activate_center. Inactive pieces stay perfectly still but collide."),
        P::Float("activate_frame", 0).range(0, 100).tip("at_frame: frame at which every piece activates; radius: frame at which the radius starts growing."),
        P::Float("activate_speed", 0.5).range(0, 10).minHard(0).tip("on_hit: minimum relative speed (m/s) at the contact to wake a piece."),
        P::Vec3("activate_center", 0, 0, 0).range(-10, 10).tip("radius: centre of the activation sphere (metres)."),
        P::Float("activate_radius", 0).range(0, 10).minHard(0).tip("radius: radius at activate_frame in metres."),
        P::Float("activate_growth", 2).range(0, 20).minHard(0).tip("radius: growth speed of the activation radius in m/s."),
        // glue
        P::Bool("glue", false).tip("Glue touching pieces together at start_frame; bonds break when overloaded (progressive cracking)."),
        P::Float("glue_strength", 5000).range(0, 100000).minHard(0).tip("Force in newtons a bond carries before it breaks (bond impulse per step / step time)."),
        P::Float("glue_distance", 0.02).hardRange(0, 10).tip("Pieces are neighbours when 3+ of their points lie within this distance (metres) of the other's hull."),
        // ground and sleeping
        P::Bool("ground", true).tip("Collide with an infinite horizontal ground plane."),
        P::Float("ground_y", 0).range(-10, 10).tip("Height of the ground plane in metres."),
        P::Bool("sleep", true).tip("Let pieces that came to rest sleep (stop exactly, faster)."),
        P::Float("sleep_threshold", 0.05).range(0.001, 1).minHard(0.0001).tip("Pieces slower than this (m/s) for half a second fall asleep."),
        // limits
        P::Int("max_pieces", 10000).hardRange(1, 100000).tip("Fail instead of simulating more pieces than this."),
    };
    d.time = TimeBehavior::Dependent;
    d.cook = cookRigidBody;
    return d;
}
VFX_REGISTER_NODE(makeRigidBody);

} // namespace
} // namespace vfx

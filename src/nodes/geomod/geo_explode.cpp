// geo.explode — closed-form rigid ballistic motion of pieces (no simulation state). Spec: docs/spec/06-nodes-geometry.md
#include "core/hash.h"
#include "nodes/geomod/geomod_util.h"

#include <unordered_map>

namespace vfx {
namespace {

Vec3 randomUnit(uint32_t h, uint32_t seed, uint32_t stream) {
    const float z = rand01(h, seed, stream) * 2 - 1, phi = rand01(h, seed, stream + 1) * kTwoPi;
    const float r = std::sqrt(std::max(0.0f, 1 - z * z));
    return {r * std::cos(phi), z, r * std::sin(phi)};
}

struct Piece {
    int value = 0;          // piece attribute value (drives the randomness)
    std::vector<int> pts;   // output point indices
    Vec3 c{0}, v0{0}, axis{0, 1, 0};
    float omega = 0, t0 = 0; // angular speed (rad/s), start delay (s)
};

void cookExplode(CookContext& ctx) {
    GeometryPtr in = ctx.geo(0);
    const Vec3 center = ctx.v3("center");
    const float strength = ctx.f("strength"), randomness = ctx.f("randomness"), upBias = ctx.f("up_bias");
    const float spin = ctx.f("spin") * kDegToRad, gravity = ctx.f("gravity");
    const float delay = std::max(0.0f, ctx.f("delay_by_distance"));
    const bool ground = ctx.b("ground");
    const float groundY = ctx.f("ground_y");
    const uint32_t seed = (uint32_t)ctx.i("seed");
    const double fps = ctx.fps() > 0 ? ctx.fps() : 30.0;
    const float tGlobal = (float)((ctx.frame() - ctx.f("start_frame")) / fps);

    // Piece of every primitive: prim "piece", else point "piece" of its first corner, else the prim number.
    const Attribute* prPiece = in->prims.find("piece");
    const Attribute* ptPiece = in->points.find("piece");
    if (prPiece && prPiece->type != AttribType::Int) prPiece = nullptr;
    if (ptPiece && ptPiece->type != AttribType::Int) ptPiece = nullptr;
    const int loosePieceBase = (int)in->primCount();

    // Rebuild so that no point is shared between pieces (shared points are duplicated per piece).
    geomod::GeoBuilder bld(*in);
    Geometry& g = *bld.out;
    std::unordered_map<int, int> pieceIndex;
    std::vector<Piece> pieces;
    std::unordered_map<uint64_t, int> pointOf;
    std::vector<uint8_t> used(in->pointCount(), 0);
    auto pieceSlot = [&](int value) {
        auto [it, isNew] = pieceIndex.try_emplace(value, (int)pieces.size());
        if (isNew) pieces.push_back(Piece{value});
        return it->second;
    };
    auto pointFor = [&](int slot, int p) {
        auto [it, isNew] = pointOf.try_emplace(((uint64_t)(uint32_t)slot << 32) | (uint32_t)p, -1);
        if (isNew) { it->second = bld.addPoint(p); pieces[(size_t)slot].pts.push_back(it->second); }
        return it->second;
    };
    std::vector<int> pts;
    for (size_t r = 0; r < in->primCount(); ++r) {
        const int s = in->primVertexStart(r), c = in->primVertexCount(r);
        const int value = prPiece ? prPiece->i[r] : (ptPiece && c > 0) ? ptPiece->i[(size_t)in->vertexPoint[s]] : (int)r;
        const int slot = pieceSlot(value);
        pts.clear();
        for (int k = 0; k < c; ++k) { used[(size_t)in->vertexPoint[s + k]] = 1; pts.push_back(pointFor(slot, in->vertexPoint[s + k])); }
        const int v0 = bld.addPrim(pts, in->primClosed[r], (int)r);
        for (int k = 0; k < c; ++k) bld.setVertex(v0 + k, s + k);
    }
    for (size_t p = 0; p < in->pointCount(); ++p) // loose points: their own piece (or their point piece)
        if (!used[p]) pointFor(pieceSlot(ptPiece ? ptPiece->i[p] : loosePieceBase + (int)p), (int)p);

    const Vec3 gvec(0, gravity, 0);
    Attribute& vel = g.points.addFloat("v", 3);
    std::vector<Vec3> rotAxis(g.pointCount(), Vec3(0, 1, 0));
    std::vector<float> rotAngle(g.pointCount(), 0.0f);
    for (Piece& pc : pieces) {
        for (int p : pc.pts) pc.c += g.P((size_t)p);
        pc.c /= (float)std::max<size_t>(1, pc.pts.size());
        const uint32_t h = hashU32((uint32_t)pc.value);
        Vec3 dir = pc.c - center;
        dir = length2(dir) > 1e-12f ? normalize(dir) : Vec3(0, 1, 0);
        pc.v0 = (dir + randomUnit(h, seed, 0) * randomness + Vec3(0, upBias, 0)) * strength;
        pc.axis = randomUnit(h, seed, 2);
        pc.omega = spin * (0.5f + rand01(h, seed, 4));
        pc.t0 = delay * length(pc.c - center);

        // Rest positions relative to the centroid.
        std::vector<Vec3> rel(pc.pts.size());
        for (size_t k = 0; k < rel.size(); ++k) rel[k] = g.P((size_t)pc.pts[k]) - pc.c;
        auto centreAt = [&](float t) { return pc.c + pc.v0 * t + gvec * (0.5f * t * t); };
        auto lowest = [&](float t) {
            float y = 1e30f;
            const Vec3 ct = centreAt(t);
            for (const Vec3& r : rel) y = std::min(y, ct.y + rotateAround(r, pc.axis, pc.omega * t).y);
            return y;
        };
        float t = std::max(0.0f, tGlobal - pc.t0);
        bool resting = false;
        if (ground && t > 0 && !rel.empty()) {
            // First time the lowest point dips under the floor, searched on a fixed 1/120 s grid then bisected.
            const float floorY = std::min(groundY, lowest(0));
            const float dt = 1.0f / 120.0f;
            float prev = 0;
            float rmax = 0;
            for (const Vec3& r : rel) rmax = std::max(rmax, length(r));
            t = std::min(t, 3600.0f);
            for (int step = 1; prev < t; ++step) {
                const float cur = std::min(t, step * dt);
                if (centreAt(cur).y - rmax >= floorY) { prev = cur; continue; } // cheap reject: cannot touch yet
                if (lowest(cur) < floorY) {
                    float lo = prev, hi = cur;
                    for (int it = 0; it < 40; ++it) { const float mid = 0.5f * (lo + hi); (lowest(mid) < floorY ? hi : lo) = mid; }
                    t = lo;
                    resting = true;
                    break;
                }
                prev = cur;
            }
        }
        const Vec3 ct = centreAt(t);
        const Vec3 vc = resting || t <= 0 ? Vec3(0) : pc.v0 + gvec * t;
        const Vec3 w = resting || t <= 0 ? Vec3(0) : pc.axis * pc.omega;
        for (size_t k = 0; k < rel.size(); ++k) {
            const size_t p = (size_t)pc.pts[k];
            const Vec3 r = rotateAround(rel[k], pc.axis, pc.omega * t);
            g.setP(p, ct + r);
            vel.setVec3(p, vc + cross(w, r));
            rotAxis[p] = pc.axis;
            rotAngle[p] = pc.omega * t;
        }
    }
    // Rotate directional attributes (v is already final, so exclude it from the rotation).
    std::vector<float> vtmp = vel.f;
    geomod::rotateDirections(g, rotAxis, rotAngle);
    vel.f = std::move(vtmp);
    ctx.setOutput(bld.out);
}

NodeTypeDef makeExplode() {
    NodeTypeDef d;
    d.name = "geo.explode";
    d.label = "Explode";
    d.category = "Geometry/Fracture";
    d.description = "Blow pieces (int `piece` attribute, else every primitive) apart with closed-form rigid ballistic motion "
                    "evaluated directly at the current frame: radial + random + upward launch, spin about the centroid, "
                    "gravity and an optional ground plane. Writes point v.";
    d.inputs = {geoIn()};
    d.outputs = {geoOut()};
    d.time = TimeBehavior::Dependent;
    d.params = {
        P::Vec3("center", 0, 0, 0).range(-10, 10).tip("Explosion centre; pieces fly away from it."),
        P::Float("strength", 3).range(0, 20).tip("Launch speed in m/s."),
        P::Float("randomness", 0.3).range(0, 2).tip("Random direction added to the launch (relative to the radial direction)."),
        P::Float("up_bias", 0.5).range(-1, 2).tip("Extra upward (+Y) launch component (relative)."),
        P::Float("spin", 180).range(0, 1080).tip("Average spin speed in degrees per second (random axis and 0.5-1.5x per piece)."),
        P::Float("gravity", -9.8).range(-20, 20).tip("Vertical acceleration in m/s^2 (negative = down)."),
        P::Float("start_frame", 0).range(0, 100).tip("Frame at which the explosion starts; earlier frames show the input."),
        P::Float("delay_by_distance", 0).minHard(0).range(0, 2).tip("Start delay in seconds per metre from the centre (shock-wave effect)."),
        P::Bool("ground", false).tip("Stop pieces when they touch the ground plane."),
        P::Float("ground_y", 0).range(-10, 10).tip("Height of the ground plane.").showIf("ground==1"),
        P::Int("seed", 0).range(0, 100).tip("Random seed for directions and spin."),
    };
    d.cook = cookExplode;
    return d;
}
VFX_REGISTER_NODE(makeExplode);

} // namespace
} // namespace vfx

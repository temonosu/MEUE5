// Jolt Physics glue shared by the rigid-body nodes. Spec: docs/spec/17-rigid-bodies.md §1
#include "nodes/phys/jolt_common.h"
#if VFX_HAVE_JOLT

#include <Jolt/Jolt.h>

#include <Jolt/Core/Factory.h>
#include <Jolt/Core/JobSystemThreadPool.h>
#include <Jolt/Geometry/ConvexHullBuilder.h>
#include <Jolt/Physics/PhysicsSettings.h>
#include <Jolt/RegisterTypes.h>

#include <algorithm>
#include <climits>
#include <cmath>
#include <thread>

namespace vfx::rbd {

void ensureJolt() {
    static std::once_flag once;
    std::call_once(once, [] {
        JPH::RegisterDefaultAllocator();
        JPH::Factory::sInstance = new JPH::Factory();
        JPH::RegisterTypes();
    });
}

JPH::JobSystem& jobSystem() {
    ensureJolt();
    static JPH::JobSystemThreadPool* pool = [] {
        const unsigned hw = std::max(1u, std::thread::hardware_concurrency());
        const int threads = (int)std::clamp(hw - 1, 1u, 8u);
        return new JPH::JobSystemThreadPool(JPH::cMaxPhysicsJobs, JPH::cMaxPhysicsBarriers, threads);
    }(); // intentionally leaked: worker threads must outlive every static simulation cache
    return *pool;
}

std::mutex& jobMutex() {
    static std::mutex m;
    return m;
}

bool buildHull(const std::vector<Vec3>& pts, float tolerance, Hull& out, std::string& error) {
    out = Hull();
    if (pts.size() < 4) { error = "fewer than 4 points"; return false; }
    Vec3 c(0);
    for (const Vec3& p : pts) {
        if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z)) { error = "non-finite point positions"; return false; }
        c += p;
    }
    c /= (float)pts.size();
    ensureJolt();
    JPH::ConvexHullBuilder::Positions positions;
    positions.reserve(pts.size());
    for (const Vec3& p : pts) positions.push_back(JPH::Vec3(p.x - c.x, p.y - c.y, p.z - c.z));
    JPH::ConvexHullBuilder builder(positions);
    const char* err = nullptr;
    const auto res = builder.Initialize(INT_MAX, std::max(tolerance, 1e-7f), err);
    if (res != JPH::ConvexHullBuilder::EResult::Success && res != JPH::ConvexHullBuilder::EResult::MaxVerticesReached) {
        error = err ? err : "degenerate hull";
        return false;
    }
    JPH::Vec3 com;
    float volume = 0;
    builder.GetCenterOfMassAndVolume(com, volume);
    if (!(volume > 0) || !std::isfinite(volume)) { error = "the points enclose no volume"; return false; }
    std::vector<uint8_t> usedVertex(pts.size(), 0);
    for (const JPH::ConvexHullBuilder::Face* f : builder.GetFaces()) {
        if (f->mRemoved || !f->mFirstEdge) continue;
        std::vector<int> idx;
        const JPH::ConvexHullBuilder::Edge* e = f->mFirstEdge;
        do {
            idx.push_back(e->mStartIdx);
            e = e->mNextEdge;
        } while (e && e != f->mFirstEdge && idx.size() <= pts.size());
        if (idx.size() < 3) continue;
        const JPH::Vec3 n = f->mNormal.NormalizedOr(JPH::Vec3::sZero());
        if (n.IsNearZero()) continue;
        const Vec3 nn(n.GetX(), n.GetY(), n.GetZ());
        for (int k : idx) usedVertex[(size_t)k] = 1;
        out.faces.push_back(std::move(idx));
        out.normals.push_back(nn);
        out.offsets.push_back(dot(nn, pts[(size_t)out.faces.back()[0]]));
    }
    if (out.faces.size() < 4) { out = Hull(); error = "too few hull faces"; return false; }
    // Plane offsets from the average of the face's corners (robust against slightly non-planar merged faces).
    for (size_t k = 0; k < out.faces.size(); ++k) {
        float d = 0;
        for (int i : out.faces[k]) d += dot(out.normals[k], pts[(size_t)i]);
        out.offsets[k] = d / (float)out.faces[k].size();
    }
    for (size_t i = 0; i < pts.size(); ++i)
        if (usedVertex[i]) out.vertices.push_back((int)i);
    out.centerOfMass = c + Vec3(com.GetX(), com.GetY(), com.GetZ());
    out.volume = volume;
    return true;
}

} // namespace vfx::rbd
#endif

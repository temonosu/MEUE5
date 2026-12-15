// Helper for time-stepped (simulation) nodes. See docs/spec/04-graph-eval.md §Simulation.
#pragma once
#include "core/node.h"

#include <climits>
#include <cmath>
#include <functional>
#include <string>

namespace vfx {

// Advances a per-node persistent State to the context's frame and returns it.
//  - `init(state)` builds the state for `startFrame`.
//  - `step(state, frame)` advances from frame-1 to frame (called once per integer frame).
// The state is rebuilt from `startFrame` when the node's signature changes (any parameter or upstream
// edit) or when an earlier frame than the cached one is requested. Frames before startFrame return the
// initial state. The node must declare TimeBehavior::Dependent.
inline constexpr int kMaxSimSteps = 100000;

template <class State>
const State& simulate(CookContext& ctx, int startFrame, const std::function<void(State&)>& init,
                      const std::function<void(State&, int)>& step) {
    struct Cache {
        uint64_t sig = 0;
        int frame = INT_MIN;
        int start = INT_MIN;
        State state;
    };
    std::shared_ptr<void>& slot = ctx.state();
    auto cache = std::static_pointer_cast<Cache>(slot);
    const int target = std::max(startFrame, (int)std::floor(ctx.frame() + 1e-6));
    // Every frame from startFrame is stepped: refuse a request that could never finish.
    if ((long long)target - (long long)startFrame > kMaxSimSteps)
        ctx.fail("the simulation would need " + std::to_string((long long)target - (long long)startFrame) + " steps from start_frame " + std::to_string(startFrame) +
                 " (limit " + std::to_string(kMaxSimSteps) + "); move start_frame closer to the frame range");
    if (!cache || cache->sig != ctx.signature() || cache->start != startFrame || target < cache->frame) {
        cache = std::make_shared<Cache>();
        cache->sig = ctx.signature();
        cache->start = startFrame;
        init(cache->state);
        cache->frame = startFrame;
        slot = cache;
    }
    while (cache->frame < target) {
        if (ctx.cancelled()) ctx.fail("cancelled");
        step(cache->state, cache->frame + 1);
        ++cache->frame;
    }
    return cache->state;
}

} // namespace vfx

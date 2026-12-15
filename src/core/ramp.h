// Ramp parameter: a 1D curve of float or colour keys (Houdini "ramp"). See docs/spec/04-graph-eval.md §Parameters.
#pragma once
#include "core/json.h"
#include "core/math.h"

#include <vector>

namespace vfx {

class Hasher;

struct Ramp {
    enum class Interp : uint8_t { Linear = 0, Constant, Smooth };
    struct Key {
        float pos = 0;
        Vec4 value{0, 0, 0, 1}; // float ramps use .x
    };
    std::vector<Key> keys;
    Interp interp = Interp::Linear;

    // Evaluate at t (clamped to the first/last key). Keys are kept sorted by pos.
    Vec4 eval(float t) const;
    float evalFloat(float t) const { return eval(t).x; }
    void sort();
    void hash(Hasher& h) const;

    // {"interp":"linear","keys":[{"pos":0,"value":0.0}|{"pos":0,"value":[r,g,b,a]}]}
    json toJson(bool color) const;
    static Ramp fromJson(const json& j); // throws std::runtime_error on malformed input

    static Ramp linear01();                        // 0 -> 1
    static Ramp constant(float v);                 // flat
    static Ramp floatKeys(std::initializer_list<std::pair<float, float>> k, Interp i = Interp::Linear);
    static Ramp colorKeys(std::initializer_list<std::pair<float, Vec4>> k, Interp i = Interp::Linear);
    static Ramp blackWhite();                      // colour ramp black -> white
};

} // namespace vfx

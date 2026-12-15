// Appends many geometries in order (geo.array, geo.copytopoints). Header only.
//
// Geometry::merge onto one growing output costs time proportional to the output so far, which made
// 100000 small copies quadratic (36 s and 1.7 GB for 2.5M points). Pieces are therefore merged into
// blocks of doubling size first, so every element is copied O(log n) times.
#pragma once
#include "core/geometry.h"

#include <memory>
#include <string>
#include <vector>

namespace vfx {

// Largest geometry the copying nodes build: more points or vertices than this fail with a clear message
// instead of cooking for minutes and exhausting memory.
inline constexpr double kMaxCopyPoints = 5'000'000, kMaxCopyVertices = 20'000'000;

// Empty when `copies` copies of `piece` fit, otherwise the error message for ctx.fail.
inline std::string copyLimitError(double copies, const Geometry& piece) {
    const double points = copies * (double)piece.pointCount(), vertices = copies * (double)piece.vertexCount();
    if (points <= kMaxCopyPoints && vertices <= kMaxCopyVertices) return {};
    return "the output would have " + std::to_string((long long)points) + " points and " + std::to_string((long long)vertices) +
           " vertices (" + std::to_string((long long)copies) + " copies of " + std::to_string(piece.pointCount()) + " points / " +
           std::to_string(piece.vertexCount()) + " vertices); the limit is 5,000,000 points and 20,000,000 vertices: " +
           "lower the number of copies or simplify the input";
}

class GeoAccumulator {
public:
    void add(std::shared_ptr<Geometry> piece) {
        stack_.push_back({std::move(piece), 1});
        while (stack_.size() >= 2 && stack_[stack_.size() - 2].pieces <= stack_.back().pieces) mergeTop();
    }
    // Appends everything, in the order it was added, to `out` (as repeated out->merge(piece) would).
    void finishInto(Geometry& out) {
        while (stack_.size() >= 2) mergeTop();
        if (!stack_.empty()) out.merge(*stack_.front().g);
        stack_.clear();
    }

private:
    struct Block {
        std::shared_ptr<Geometry> g;
        size_t pieces;
    };
    void mergeTop() {
        Block& below = stack_[stack_.size() - 2];
        below.g->merge(*stack_.back().g);
        below.pieces += stack_.back().pieces;
        stack_.pop_back();
    }
    std::vector<Block> stack_;
};

} // namespace vfx

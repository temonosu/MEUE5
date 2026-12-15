// Piece identification shared by the rigid-body nodes (no Jolt dependency).
// Spec: docs/spec/17-rigid-bodies.md §1.1
#pragma once
#include "core/geometry.h"

#include <memory>
#include <string>
#include <vector>

namespace vfx::rbd {

struct PieceSet {
    std::shared_ptr<Geometry> geo;           // input copy: points shared by different pieces duplicated, int `piece` on points + prims
    std::vector<int> value;                  // piece slot -> piece value (ascending)
    std::vector<std::vector<int>> points;    // piece slot -> point indices of `geo`
    std::vector<int> pointPiece;             // point -> piece slot, -1 = belongs to no piece (stays still)
    size_t loosePoints = 0;                  // points without prim and without a point `piece` value
    std::string source;                      // "prim piece" | "point piece" | "connected components" | "none"
};

// Groups the polygons of `in` into pieces: prim `piece`, else point `piece` (of a prim's first corner),
// else connected components. Deterministic: slots are ordered by piece value.
PieceSet buildPieces(const Geometry& in);

// Integer value of attribute element `idx` (Int, or Float rounded); `ok` false for other types.
int attribInt(const Attribute& a, size_t idx);

} // namespace vfx::rbd

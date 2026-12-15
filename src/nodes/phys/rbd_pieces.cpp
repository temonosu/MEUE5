// Piece identification for the rigid-body nodes. Spec: docs/spec/17-rigid-bodies.md §1.1
#include "nodes/phys/rbd_pieces.h"

#include <cmath>
#include <map>
#include <numeric>
#include <unordered_map>

namespace vfx::rbd {

int attribInt(const Attribute& a, size_t idx) {
    if (a.type == AttribType::Int) return a.i[idx];
    if (a.type == AttribType::Float) {
        const float v = a.f[idx * (size_t)a.tupleSize];
        return std::isfinite(v) ? (int)std::lround(std::fmax(-2e9f, std::fmin(2e9f, v))) : 0;
    }
    return 0;
}

namespace {

int findRoot(std::vector<int>& parent, int x) {
    while (parent[(size_t)x] != x) {
        parent[(size_t)x] = parent[(size_t)parent[(size_t)x]];
        x = parent[(size_t)x];
    }
    return x;
}

const Attribute* usablePiece(const AttributeSet& set) {
    const Attribute* a = set.find("piece");
    return a && (a->type == AttribType::Int || a->type == AttribType::Float) ? a : nullptr;
}

} // namespace

PieceSet buildPieces(const Geometry& in) {
    PieceSet ps;
    ps.geo = std::make_shared<Geometry>(in);
    Geometry& g = *ps.geo;
    const size_t np = in.pointCount(), nr = in.primCount();
    const Attribute* prPiece = usablePiece(in.prims);
    const Attribute* ptPiece = usablePiece(in.points);

    // Piece value of every primitive.
    std::vector<int> primValue(nr, 0);
    if (prPiece) {
        ps.source = "prim piece";
        for (size_t r = 0; r < nr; ++r) primValue[r] = attribInt(*prPiece, r);
    } else if (ptPiece) {
        ps.source = "point piece";
        for (size_t r = 0; r < nr; ++r) primValue[r] = in.primVertexCount(r) > 0 ? attribInt(*ptPiece, (size_t)in.primPoint(r, 0)) : 0;
    } else {
        ps.source = nr ? "connected components" : "none";
        std::vector<int> parent(np);
        std::iota(parent.begin(), parent.end(), 0);
        for (size_t r = 0; r < nr; ++r) {
            const int c = in.primVertexCount(r);
            for (int k = 1; k < c; ++k) {
                const int a = findRoot(parent, in.primPoint(r, 0)), b = findRoot(parent, in.primPoint(r, k));
                if (a != b) parent[(size_t)std::max(a, b)] = std::min(a, b);
            }
        }
        // Components numbered in order of their first primitive.
        std::unordered_map<int, int> label;
        for (size_t r = 0; r < nr; ++r) {
            if (in.primVertexCount(r) == 0) { primValue[r] = (int)label.size(); label.emplace(-1 - (int)r, primValue[r]); continue; }
            const int root = findRoot(parent, in.primPoint(r, 0));
            auto [it, isNew] = label.try_emplace(root, (int)label.size());
            primValue[r] = it->second;
        }
    }

    // Slots sorted by value: prim pieces, plus loose points with a point piece value.
    std::vector<uint8_t> used(np, 0);
    for (size_t r = 0; r < nr; ++r)
        for (int k = 0; k < in.primVertexCount(r); ++k) used[(size_t)in.primPoint(r, k)] = 1;
    std::map<int, int> slotOf;
    for (size_t r = 0; r < nr; ++r) slotOf.emplace(primValue[r], 0);
    if (ptPiece)
        for (size_t p = 0; p < np; ++p)
            if (!used[p]) slotOf.emplace(attribInt(*ptPiece, p), 0);
    for (auto& [v, s] : slotOf) {
        s = (int)ps.value.size();
        ps.value.push_back(v);
    }
    ps.points.resize(ps.value.size());

    // Assign points; a point used by several pieces is duplicated for every further piece.
    ps.pointPiece.assign(np, -1);
    std::unordered_map<uint64_t, int> dup;
    for (size_t r = 0; r < nr; ++r) {
        const int slot = slotOf[primValue[r]];
        const int s = in.primVertexStart(r), c = in.primVertexCount(r);
        for (int k = 0; k < c; ++k) {
            const int p = in.vertexPoint[(size_t)(s + k)];
            int& owner = ps.pointPiece[(size_t)p];
            if (owner < 0) {
                owner = slot;
                ps.points[(size_t)slot].push_back(p);
                continue;
            }
            if (owner == slot) continue;
            auto [it, isNew] = dup.try_emplace(((uint64_t)(uint32_t)slot << 32) | (uint32_t)p, -1);
            if (isNew) {
                it->second = g.addPoints(1);
                g.points.copyElement(in.points, (size_t)p, (size_t)it->second);
                ps.pointPiece.push_back(slot);
                ps.points[(size_t)slot].push_back(it->second);
            }
            g.vertexPoint[(size_t)(s + k)] = it->second;
        }
    }
    for (size_t p = 0; p < np; ++p) {
        if (used[p]) continue;
        if (ptPiece) {
            const int slot = slotOf[attribInt(*ptPiece, p)];
            ps.pointPiece[p] = slot;
            ps.points[(size_t)slot].push_back((int)p);
        } else {
            ++ps.loosePoints;
        }
    }

    // Integer piece attributes (an existing float attribute of that name is replaced).
    std::vector<int32_t> pointValues(g.pointCount(), 0);
    for (size_t p = 0; p < g.pointCount(); ++p) {
        const int slot = ps.pointPiece[p];
        pointValues[p] = slot >= 0 ? ps.value[(size_t)slot] : (ptPiece ? attribInt(*ptPiece, p < np ? p : 0) : -1);
    }
    Attribute& pa = g.points.addInt("piece", -1);
    pa.i = std::move(pointValues);
    Attribute& ra = g.prims.addInt("piece", 0);
    for (size_t r = 0; r < nr; ++r) ra.i[r] = primValue[r];
    return ps;
}

} // namespace vfx::rbd

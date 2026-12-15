// Shared helpers for the attribute / UV / colour nodes (src/nodes/geoattr).
#pragma once
#include "core/node.h"

#include <string>
#include <vector>

namespace vfx::geoattr {

// Owner for the common `class` menu {point|vertex|primitive|detail}.
inline AttribOwner ownerFromMenu(int idx) {
    static const AttribOwner owners[] = {AttribOwner::Point, AttribOwner::Vertex, AttribOwner::Primitive, AttribOwner::Detail};
    return owners[clampT(idx, 0, 3)];
}
inline ParamDef classParam(int def = 0) {
    return P::Menu("class", {"point", "vertex", "primitive", "detail"}, def).tip("Attribute class (owner): point, vertex, primitive or detail.");
}

// Split a list of names separated by whitespace and/or commas.
inline std::vector<std::string> splitNames(const std::string& s) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : s) {
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == ',') {
            if (!cur.empty()) out.push_back(std::move(cur));
            cur.clear();
        } else {
            cur += c;
        }
    }
    if (!cur.empty()) out.push_back(std::move(cur));
    return out;
}

// Glob match with '*' (any run) and '?' (one character).
inline bool globMatch(std::string_view pat, std::string_view s) {
    size_t p = 0, i = 0, star = std::string_view::npos, mark = 0;
    while (i < s.size()) {
        if (p < pat.size() && (pat[p] == '?' || pat[p] == s[i])) { ++p; ++i; }
        else if (p < pat.size() && pat[p] == '*') { star = p++; mark = i; }
        else if (star != std::string_view::npos) { p = star + 1; i = ++mark; }
        else return false;
    }
    while (p < pat.size() && pat[p] == '*') ++p;
    return p == pat.size();
}
inline bool matchesAny(const std::vector<std::string>& patterns, std::string_view name) {
    for (const auto& p : patterns)
        if (globMatch(p, name)) return true;
    return false;
}

// Attribute names: [A-Za-z_][A-Za-z0-9_]*
inline bool validAttribName(std::string_view n) {
    if (n.empty() || (n[0] >= '0' && n[0] <= '9')) return false;
    for (char c : n)
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_')) return false;
    return true;
}

// Prim index of every vertex.
inline std::vector<int32_t> vertexPrims(const Geometry& g) {
    std::vector<int32_t> vp(g.vertexCount());
    for (size_t r = 0; r < g.primCount(); ++r)
        for (int v = g.primStart[r]; v < g.primStart[r + 1]; ++v) vp[(size_t)v] = (int32_t)r;
    return vp;
}

// Reads component `comp` of a numeric attribute `name` for every element of `owner` (point or vertex),
// looking it up on the same class first and then converting from the other classes (point values are
// shared by their vertices, vertex/primitive values are averaged onto points, detail is broadcast).
// Returns false when the attribute does not exist or is a string.
inline bool gatherFloat(const Geometry& g, std::string_view name, AttribOwner owner, int comp, std::vector<float>& out) {
    const size_t n = g.attribs(owner).size();
    out.assign(n, 0.0f);
    auto value = [comp](const Attribute& a, size_t idx) {
        if (a.type == AttribType::Int) return (float)a.i[idx];
        return a.getFloat(idx, std::min(comp, a.tupleSize - 1));
    };
    const AttribOwner order[] = {owner, AttribOwner::Point, AttribOwner::Vertex, AttribOwner::Primitive, AttribOwner::Detail};
    for (AttribOwner src : order) {
        const Attribute* a = g.attribs(src).find(name);
        if (!a || a->type == AttribType::String) continue;
        if (src == owner) {
            for (size_t i = 0; i < n; ++i) out[i] = value(*a, i);
        } else if (src == AttribOwner::Detail) {
            std::fill(out.begin(), out.end(), value(*a, 0));
        } else if (owner == AttribOwner::Vertex) { // from point or primitive
            const std::vector<int32_t> vprim = src == AttribOwner::Primitive ? vertexPrims(g) : std::vector<int32_t>{};
            for (size_t v = 0; v < n; ++v) out[v] = value(*a, src == AttribOwner::Point ? (size_t)g.vertexPoint[v] : (size_t)vprim[v]);
        } else if (owner == AttribOwner::Point) { // average from vertex or primitive
            std::vector<int> cnt(n, 0);
            for (size_t r = 0; r < g.primCount(); ++r)
                for (int v = g.primStart[r]; v < g.primStart[r + 1]; ++v) {
                    const size_t p = (size_t)g.vertexPoint[(size_t)v];
                    out[p] += value(*a, src == AttribOwner::Vertex ? (size_t)v : r);
                    ++cnt[p];
                }
            for (size_t i = 0; i < n; ++i)
                if (cnt[i]) out[i] /= (float)cnt[i];
        } else {
            continue;
        }
        return true;
    }
    return false;
}

} // namespace vfx::geoattr

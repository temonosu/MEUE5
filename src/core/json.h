// Project-wide JSON alias (nlohmann, insertion-ordered so files and MCP output are stable and diffable).
#pragma once
#include <nlohmann/json.hpp>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string_view>

namespace vfx {
using json = nlohmann::ordered_json;

// A float as the shortest decimal that reads back to the same float (0.15f -> 0.15, not
// 0.15000000596046448). Keeps project files diffable and MCP results small. Non-finite -> 0.
inline double jsonFloat(float v) {
    if (!std::isfinite(v)) return 0.0;
    char buf[32];
    for (int digits = 6; digits <= 9; ++digits) {
        std::snprintf(buf, sizeof buf, "%.*g", digits, (double)v);
        const double d = std::strtod(buf, nullptr);
        if ((float)d == v) return d;
    }
    return (double)v;
}

// True when `text` opens more than `maxDepth` nested arrays/objects. Checked on untrusted input before
// it is parsed: nlohmann parses iteratively, but copying and dumping a value recurse once per level.
inline bool jsonNestingExceeds(std::string_view text, int maxDepth) {
    int depth = 0;
    bool inString = false;
    for (size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (inString) {
            if (c == '\\') ++i;
            else if (c == '"') inString = false;
        } else if (c == '"') inString = true;
        else if (c == '[' || c == '{') {
            if (++depth > maxDepth) return true;
        } else if (c == ']' || c == '}') --depth;
    }
    return false;
}
inline constexpr int kMaxJsonNesting = 128;

} // namespace vfx

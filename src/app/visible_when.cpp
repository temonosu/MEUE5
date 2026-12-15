// Evaluator for ParamDef::visibleWhen (core has no formal grammar; see app.h for the accepted forms).
// Forms used by the node library today: "name==value" on Menu params (e.g. "mode==random") and on
// Bool params ("ground==1"). The header documents "name!=value" and '|'-separated alternatives too.
#include "app/app.h"

#include <cmath>
#include <cstdlib>

namespace vfx::app {

namespace {

std::string trim(std::string_view s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace((unsigned char)s[a])) ++a;
    while (b > a && std::isspace((unsigned char)s[b - 1])) --b;
    return std::string(s.substr(a, b - a));
}

std::string lower(std::string s) {
    for (char& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

std::vector<std::string> split(std::string_view s, std::string_view sep) {
    std::vector<std::string> out;
    size_t start = 0;
    while (true) {
        const size_t p = s.find(sep, start);
        if (p == std::string_view::npos) {
            out.push_back(std::string(s.substr(start)));
            break;
        }
        out.push_back(std::string(s.substr(start, p - start)));
        start = p + sep.size();
    }
    return out;
}

bool parseNumber(const std::string& s, double& out) {
    const std::string l = lower(s);
    if (l == "true" || l == "on" || l == "yes") { out = 1; return true; }
    if (l == "false" || l == "off" || l == "no") { out = 0; return true; }
    if (s.empty()) return false;
    char* end = nullptr;
    out = std::strtod(s.c_str(), &end);
    return end && *end == 0;
}

// Does parameter `pd` with value `pv` equal `value`?
bool equals(const ParamDef& pd, const ParamValue& pv, const std::string& value) {
    switch (pd.type) {
        case ParamType::Menu: {
            if (pv.s == value) return true;
            double idx;
            if (parseNumber(value, idx))
                for (size_t k = 0; k < pd.menu.size(); ++k)
                    if (pd.menu[k] == pv.s) return (double)k == idx;
            return false;
        }
        case ParamType::String:
        case ParamType::File:
        case ParamType::Code: return pv.s == value;
        case ParamType::Bool: {
            double want;
            if (!parseNumber(value, want)) return false;
            return (pv.v[0] != 0) == (want != 0);
        }
        case ParamType::Ramp:
        case ParamType::ColorRamp: return false;
        default: {
            double want;
            if (!parseNumber(value, want)) return false;
            return std::fabs(pv.v[0] - want) < 1e-9;
        }
    }
}

bool truthy(const ParamDef& pd, const ParamValue& pv) {
    switch (pd.type) {
        case ParamType::Menu: return !pv.s.empty() && pv.s != "none" && pv.s != "off";
        case ParamType::String:
        case ParamType::File:
        case ParamType::Code: return !pv.s.empty();
        case ParamType::Ramp:
        case ParamType::ColorRamp: return true;
        default: return pv.v[0] != 0 || pv.hasExpr();
    }
}

bool clause(const Node& node, const std::string& text) {
    std::string c = trim(text);
    if (c.empty()) return true;
    size_t op = c.find("!=");
    bool negate = true;
    if (op == std::string::npos) {
        op = c.find("==");
        negate = false;
        if (op == std::string::npos) {
            // A single '=' is accepted as '=='.
            op = c.find('=');
            if (op == std::string::npos) {
                // Bare name (truthiness) or !name.
                bool inv = false;
                if (c[0] == '!') { inv = true; c = trim(c.substr(1)); }
                const int k = node.def->paramIndex(c);
                if (k < 0) return true;
                return truthy(node.def->params[(size_t)k], node.params[(size_t)k]) != inv;
            }
            const std::string name = trim(c.substr(0, op));
            const std::string rhs = c.substr(op + 1);
            c = name + "==" + rhs;
            op = name.size();
        }
    }
    const std::string name = trim(c.substr(0, op));
    const std::string rhs = c.substr(op + 2);
    const int k = node.def->paramIndex(name);
    if (k < 0) return true; // fail-open: never hide a parameter because of a typo in a condition
    const ParamDef& pd = node.def->params[(size_t)k];
    const ParamValue& pv = node.params[(size_t)k];
    bool any = false;
    for (const std::string& v : split(rhs, "|")) {
        std::string value = trim(v);
        if (value.size() >= 2 && (value.front() == '"' || value.front() == '\'') && value.back() == value.front()) value = value.substr(1, value.size() - 2);
        if (equals(pd, pv, value)) { any = true; break; }
    }
    return negate ? !any : any;
}

} // namespace

bool paramVisible(const Node& node, const ParamDef& def) {
    if (def.visibleWhen.empty()) return true;
    // '||' alternatives of '&&' (or ',') conjunctions.
    for (const std::string& alt : split(def.visibleWhen, "||")) {
        bool all = true;
        std::string conj = alt;
        for (size_t p; (p = conj.find("&&")) != std::string::npos;) conj.replace(p, 2, ",");
        for (const std::string& c : split(conj, ","))
            if (!clause(node, c)) { all = false; break; }
        if (all) return true;
    }
    return false;
}

} // namespace vfx::app

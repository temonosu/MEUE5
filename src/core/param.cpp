#include "core/param.h"

#include "core/hash.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace vfx {

const char* paramTypeName(ParamType t) {
    switch (t) {
        case ParamType::Float: return "float";
        case ParamType::Int: return "int";
        case ParamType::Bool: return "bool";
        case ParamType::Vec2: return "vec2";
        case ParamType::Vec3: return "vec3";
        case ParamType::Vec4: return "vec4";
        case ParamType::Color: return "color";
        case ParamType::String: return "string";
        case ParamType::Menu: return "menu";
        case ParamType::Ramp: return "ramp";
        case ParamType::ColorRamp: return "color_ramp";
        case ParamType::Code: return "code";
        default: return "file";
    }
}

int ParamDef::components() const {
    switch (type) {
        case ParamType::Vec2: return 2;
        case ParamType::Vec3: return 3;
        case ParamType::Vec4:
        case ParamType::Color: return 4;
        case ParamType::Float:
        case ParamType::Int:
        case ParamType::Bool: return 1;
        default: return 0;
    }
}

namespace {

std::string autoLabel(const std::string& name) {
    std::string out;
    bool up = true;
    for (char c : name) {
        if (c == '_') { out += ' '; up = true; continue; }
        out += up ? (char)std::toupper((unsigned char)c) : c;
        up = false;
    }
    return out;
}

ParamDef make(std::string name, ParamType t) {
    ParamDef d;
    d.label = autoLabel(name);
    d.name = std::move(name);
    d.type = t;
    return d;
}

} // namespace

namespace P {
ParamDef Float(std::string name, double def) { ParamDef d = make(std::move(name), ParamType::Float); d.def[0] = def; d.max = std::max(1.0, def * 2); return d; }
ParamDef Int(std::string name, int def) { ParamDef d = make(std::move(name), ParamType::Int); d.def[0] = def; d.max = std::max(10, def * 2); return d; }
ParamDef Bool(std::string name, bool def) { ParamDef d = make(std::move(name), ParamType::Bool); d.def[0] = def ? 1 : 0; return d; }
ParamDef Vec2(std::string name, double x, double y) { ParamDef d = make(std::move(name), ParamType::Vec2); d.def[0] = x; d.def[1] = y; d.min = -1; return d; }
ParamDef Vec3(std::string name, double x, double y, double z) {
    ParamDef d = make(std::move(name), ParamType::Vec3);
    d.def[0] = x; d.def[1] = y; d.def[2] = z; d.min = -1;
    return d;
}
ParamDef Vec4(std::string name, double x, double y, double z, double w) {
    ParamDef d = make(std::move(name), ParamType::Vec4);
    d.def[0] = x; d.def[1] = y; d.def[2] = z; d.def[3] = w; d.min = -1;
    return d;
}
ParamDef Color(std::string name, double r, double g, double b, double a) {
    ParamDef d = make(std::move(name), ParamType::Color);
    d.def[0] = r; d.def[1] = g; d.def[2] = b; d.def[3] = a;
    return d;
}
ParamDef String(std::string name, std::string def) { ParamDef d = make(std::move(name), ParamType::String); d.defString = std::move(def); return d; }
ParamDef Menu(std::string name, std::vector<std::string> items, int defIndex) {
    ParamDef d = make(std::move(name), ParamType::Menu);
    d.menu = std::move(items);
    if (!d.menu.empty()) d.defString = d.menu[(size_t)clampT(defIndex, 0, (int)d.menu.size() - 1)];
    return d;
}
ParamDef Ramp(std::string name, vfx::Ramp def) { ParamDef d = make(std::move(name), ParamType::Ramp); d.defRamp = std::move(def); return d; }
ParamDef ColorRamp(std::string name, vfx::Ramp def) { ParamDef d = make(std::move(name), ParamType::ColorRamp); d.defRamp = std::move(def); return d; }
ParamDef Code(std::string name, std::string def) { ParamDef d = make(std::move(name), ParamType::Code); d.defString = std::move(def); return d; }
ParamDef File(std::string name, std::string def) { ParamDef d = make(std::move(name), ParamType::File); d.defString = std::move(def); return d; }
} // namespace P

void ParamValue::hash(const ParamDef& def, Hasher& h) const {
    if (!link.empty()) {
        h.i32(2).str(link);
        return;
    }
    int n = def.components();
    for (int c = 0; c < n; ++c) {
        if (expr[c].empty()) h.i32(0).f64(v[c]);
        else h.i32(1).str(expr[c]);
    }
    if (n == 0) {
        if (def.type == ParamType::Ramp || def.type == ParamType::ColorRamp) ramp.hash(h);
        else h.str(s);
    }
}

void paramValueFromJson(const ParamDef& def, const json& j, ParamValue& out); // the value forms, without links

ParamValue paramDefault(const ParamDef& def) {
    ParamValue v;
    for (int c = 0; c < 4; ++c) v.v[c] = def.def[c];
    v.s = def.defString;
    v.ramp = def.defRamp;
    if (!def.defExpr.empty() && def.components() >= 1) v.expr[0] = def.defExpr;
    return v;
}

json paramToJson(const ParamDef& def, const ParamValue& v) {
    if (!v.link.empty()) return json{{"link", v.link}};
    auto comp = [&](int c) -> json {
        if (!v.expr[c].empty()) return json{{"expr", v.expr[c]}};
        if (def.type == ParamType::Int) return (int64_t)std::llround(v.v[c]);
        return v.v[c];
    };
    switch (def.type) {
        case ParamType::Float:
        case ParamType::Int: return comp(0);
        case ParamType::Bool:
            if (!v.expr[0].empty()) return json{{"expr", v.expr[0]}};
            return v.v[0] != 0;
        case ParamType::Vec2:
        case ParamType::Vec3:
        case ParamType::Vec4:
        case ParamType::Color: {
            json a = json::array();
            for (int c = 0; c < def.components(); ++c) a.push_back(comp(c));
            return a;
        }
        case ParamType::Ramp: return v.ramp.toJson(false);
        case ParamType::ColorRamp: return v.ramp.toJson(true);
        default: return v.s;
    }
}

namespace {

void setComponent(const ParamDef& def, const json& j, ParamValue& out, int c) {
    auto bad = [&]() -> std::runtime_error {
        return std::runtime_error("parameter '" + def.name + "' (" + paramTypeName(def.type) +
                                  ") expects a number, {\"expr\":\"...\"} or an \"=expression\" string per component");
    };
    if (j.is_number()) {
        double d = j.get<double>();
        if (def.type == ParamType::Int) d = std::round(d);
        if (def.hardMin && d < def.min) d = def.min;
        if (def.hardMax && d > def.max) d = def.max;
        out.v[c] = d;
        out.expr[c].clear();
    } else if (j.is_boolean()) {
        out.v[c] = j.get<bool>() ? 1 : 0;
        out.expr[c].clear();
    } else if (j.is_object() && j.contains("expr") && j["expr"].is_string()) {
        out.expr[c] = j["expr"].get<std::string>();
        if (out.expr[c].empty()) throw bad();
    } else if (j.is_string()) {
        std::string s = j.get<std::string>();
        if (!s.empty() && s[0] == '=') s.erase(0, 1);
        if (s.empty()) throw bad();
        out.expr[c] = s;
    } else {
        throw bad();
    }
}

} // namespace

void paramFromJson(const ParamDef& def, const json& j, ParamValue& out) {
    if (j.is_object() && j.contains("link")) {
        if (!j["link"].is_string() || j.size() != 1) throw std::runtime_error("parameter '" + def.name + "': a link is written {\"link\": \"../name\"}");
        const std::string l = j["link"].get<std::string>();
        std::string_view rest = l;
        int levels = 0;
        while (rest.rfind("../", 0) == 0) {
            rest.remove_prefix(3);
            ++levels;
        }
        if (levels == 0 || !validIdentifier(rest))
            throw std::runtime_error("parameter '" + def.name + "': link \"" + l + "\" must be \"../name\" (a parameter of the enclosing subnet; \"../../name\" for the one around it)");
        out.link = l;
        return;
    }
    ParamValue keep = out; // a failed assignment must not drop an existing link
    out.link.clear();
    try {
        paramValueFromJson(def, j, out);
    } catch (...) {
        out = std::move(keep);
        throw;
    }
}

bool validIdentifier(std::string_view n) {
    if (n.empty() || !(std::isalpha((unsigned char)n[0]) || n[0] == '_')) return false;
    for (char c : n)
        if (!(std::isalnum((unsigned char)c) || c == '_')) return false;
    return true;
}

ParamDef paramDefFromJson(const json& j) {
    if (!j.is_object()) throw std::runtime_error("a parameter definition is an object {\"name\", \"type\", ...}");
    if (!j.contains("name") || !j["name"].is_string()) throw std::runtime_error("a parameter definition needs a \"name\" string");
    const std::string name = j["name"].get<std::string>();
    if (!validIdentifier(name) || name.size() > 64)
        throw std::runtime_error("invalid parameter name '" + name + "' (use letters, digits and '_', not starting with a digit, at most 64 characters)");
    if (!j.contains("type") || !j["type"].is_string()) throw std::runtime_error("parameter '" + name + "' needs a \"type\"");
    const std::string type = j["type"].get<std::string>();
    ParamDef d;
    bool known = false;
    for (int t = 0; t <= (int)ParamType::File; ++t)
        if (type == paramTypeName((ParamType)t)) {
            known = true;
            switch ((ParamType)t) {
                case ParamType::Float: d = P::Float(name); break;
                case ParamType::Int: d = P::Int(name); break;
                case ParamType::Bool: d = P::Bool(name); break;
                case ParamType::Vec2: d = P::Vec2(name); break;
                case ParamType::Vec3: d = P::Vec3(name); break;
                case ParamType::Vec4: d = P::Vec4(name); break;
                case ParamType::Color: d = P::Color(name); break;
                case ParamType::String: d = P::String(name); break;
                case ParamType::Menu: d = P::Menu(name, {}); break;
                case ParamType::Ramp: d = P::Ramp(name); break;
                case ParamType::ColorRamp: d = P::ColorRamp(name); break;
                case ParamType::Code: d = P::Code(name); break;
                default: d = P::File(name); break;
            }
        }
    if (!known)
        throw std::runtime_error("parameter '" + name + "': unknown type '" + type +
                                 "' (float, int, bool, vec2, vec3, vec4, color, string, menu, ramp, color_ramp, code, file)");
    auto str = [&](const char* key, std::string& out) {
        if (!j.contains(key)) return;
        if (!j[key].is_string()) throw std::runtime_error("parameter '" + name + "': \"" + key + "\" must be a string");
        out = j[key].get<std::string>();
    };
    str("label", d.label);
    str("help", d.help);
    str("visible_when", d.visibleWhen);
    auto num = [&](const char* key, double& out) {
        if (!j.contains(key)) return false;
        if (!j[key].is_number() || !std::isfinite(j[key].get<double>())) throw std::runtime_error("parameter '" + name + "': \"" + key + "\" must be a finite number");
        out = j[key].get<double>();
        return true;
    };
    num("min", d.min);
    num("max", d.max);
    if (d.max < d.min) throw std::runtime_error("parameter '" + name + "': max is smaller than min");
    auto flag = [&](const char* key, bool& out) {
        if (!j.contains(key)) return;
        if (!j[key].is_boolean()) throw std::runtime_error("parameter '" + name + "': \"" + key + "\" must be true or false");
        out = j[key].get<bool>();
    };
    flag("hard_min", d.hardMin);
    flag("hard_max", d.hardMax);
    if (d.type == ParamType::Menu) {
        if (!j.contains("items") || !j["items"].is_array() || j["items"].empty())
            throw std::runtime_error("menu parameter '" + name + "' needs \"items\": a non-empty array of item names");
        for (const auto& it : j["items"]) {
            if (!it.is_string() || it.get<std::string>().empty()) throw std::runtime_error("menu parameter '" + name + "': items must be non-empty strings");
            const std::string item = it.get<std::string>();
            for (const auto& have : d.menu)
                if (have == item) throw std::runtime_error("menu parameter '" + name + "': duplicate item '" + item + "'");
            d.menu.push_back(item);
        }
        if (d.menu.size() > 256) throw std::runtime_error("menu parameter '" + name + "': at most 256 items");
        d.defString = d.menu[0];
    }
    if (j.contains("default")) {
        ParamValue v = paramDefault(d);
        paramFromJson(d, j["default"], v);
        if (!v.link.empty()) throw std::runtime_error("parameter '" + name + "': the default cannot be a link");
        for (int c = 0; c < 4; ++c) d.def[c] = v.v[c];
        d.defString = v.s;
        d.defRamp = v.ramp;
        d.defExpr.clear();
        if (v.hasExpr()) {
            if (d.components() != 1) throw std::runtime_error("parameter '" + name + "': only single-component parameters can have a default expression");
            d.defExpr = v.expr[0];
        }
    }
    return d;
}

namespace {
void paramValueFromJsonImpl(const ParamDef& def, const json& j, ParamValue& out) {
    switch (def.type) {
        case ParamType::Float:
        case ParamType::Int:
        case ParamType::Bool: setComponent(def, j, out, 0); break;
        case ParamType::Vec2:
        case ParamType::Vec3:
        case ParamType::Vec4:
        case ParamType::Color: {
            int n = def.components();
            if (j.is_number()) { // uniform shorthand: 2 -> [2,2,2]
                for (int c = 0; c < n; ++c) setComponent(def, j, out, c);
                if (def.type == ParamType::Color) { out.v[3] = 1; }
                break;
            }
            int minN = def.type == ParamType::Color ? 3 : n;
            if (!j.is_array() || (int)j.size() < minN || (int)j.size() > n)
                throw std::runtime_error("parameter '" + def.name + "' (" + paramTypeName(def.type) + ") expects an array of " +
                                         std::to_string(n) + " components");
            for (int c = 0; c < (int)j.size(); ++c) setComponent(def, j[(size_t)c], out, c);
            if ((int)j.size() < n) { out.v[3] = 1; out.expr[3].clear(); } // colour without alpha
            break;
        }
        case ParamType::Menu: {
            std::string item;
            if (j.is_string()) item = j.get<std::string>();
            else if (j.is_number_integer()) {
                int idx = j.get<int>();
                if (idx < 0 || idx >= (int)def.menu.size()) throw std::runtime_error("parameter '" + def.name + "': menu index out of range");
                item = def.menu[(size_t)idx];
            } else {
                throw std::runtime_error("parameter '" + def.name + "' (menu) expects one of the item names");
            }
            bool ok = false;
            for (const auto& m : def.menu) ok = ok || m == item;
            if (!ok) {
                std::string list;
                for (const auto& m : def.menu) list += (list.empty() ? "" : ", ") + m;
                throw std::runtime_error("parameter '" + def.name + "': '" + item + "' is not a valid item (valid: " + list + ")");
            }
            out.s = item;
            break;
        }
        case ParamType::Ramp:
        case ParamType::ColorRamp:
            try {
                out.ramp = Ramp::fromJson(j);
            } catch (const std::exception& e) {
                throw std::runtime_error("parameter '" + def.name + "': " + e.what());
            }
            break;
        default:
            if (!j.is_string()) throw std::runtime_error("parameter '" + def.name + "' (" + paramTypeName(def.type) + ") expects a string");
            out.s = j.get<std::string>();
            break;
    }
}
} // namespace

void paramValueFromJson(const ParamDef& def, const json& j, ParamValue& out) { paramValueFromJsonImpl(def, j, out); }

json paramDefToJson(const ParamDef& def, bool full) {
    json j;
    j["name"] = def.name;
    j["label"] = def.label;
    j["type"] = paramTypeName(def.type);
    j["default"] = paramToJson(def, paramDefault(def));
    if (def.type == ParamType::Float || def.type == ParamType::Int || (full && def.components() > 1)) {
        j["min"] = def.min;
        j["max"] = def.max;
        if (def.hardMin) j["hard_min"] = true;
        if (def.hardMax) j["hard_max"] = true;
    }
    if (def.type == ParamType::Menu) j["items"] = def.menu;
    if (!def.help.empty()) j["help"] = def.help;
    if (!def.visibleWhen.empty()) j["visible_when"] = def.visibleWhen;
    return j;
}

bool EvalParams::has(std::string_view name) const {
    for (const Entry& e : entries)
        if (e.def->name == name) return true;
    return false;
}

const EvalParams::Entry& EvalParams::get(std::string_view name) const {
    for (const Entry& e : entries)
        if (e.def->name == name) return e;
    throw std::logic_error("internal error: node accessed unknown parameter '" + std::string(name) + "'");
}

int EvalParams::i(std::string_view name) const {
    const double v = get(name).v[0]; // clamped first: converting an out-of-range double to int is undefined
    return (int)std::llround(std::clamp(v, (double)std::numeric_limits<int>::min(), (double)std::numeric_limits<int>::max()));
}

int EvalParams::menu(std::string_view name) const {
    const Entry& e = get(name);
    for (size_t k = 0; k < e.def->menu.size(); ++k)
        if (e.def->menu[k] == e.raw->s) return (int)k;
    return 0;
}

} // namespace vfx

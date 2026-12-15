// Node parameters: definitions, stored values (constants or per-component expressions) and evaluated
// values. See docs/spec/04-graph-eval.md §Parameters.
#pragma once
#include "core/json.h"
#include "core/math.h"
#include "core/ramp.h"

#include <string>
#include <string_view>
#include <vector>

namespace vfx {

class Hasher;

enum class ParamType : uint8_t { Float = 0, Int, Bool, Vec2, Vec3, Vec4, Color, String, Menu, Ramp, ColorRamp, Code, File };
const char* paramTypeName(ParamType t);

struct ParamDef {
    std::string name, label;
    ParamType type = ParamType::Float;
    double def[4] = {0, 0, 0, 0};
    std::string defString; // String / Code / File default, or the default Menu item
    Ramp defRamp;
    double min = 0, max = 1; // UI slider range (soft unless hardMin/hardMax)
    bool hardMin = false, hardMax = false;
    std::vector<std::string> menu; // Menu item identifiers
    std::string help;
    std::string visibleWhen; // UI hint: "other==value" / "other!=value" (values separated by '|')
    std::string defExpr;     // default expression for single-component numeric parameters (e.g. "$F")

    int components() const;
    bool isNumeric() const { return type <= ParamType::Color; }

    // Fluent modifiers.
    ParamDef& range(double lo, double hi) { min = lo; max = hi; return *this; }
    ParamDef& hardRange(double lo, double hi) { min = lo; max = hi; hardMin = hardMax = true; return *this; }
    ParamDef& minHard(double lo) { min = lo; hardMin = true; return *this; }
    ParamDef& tip(std::string h) { help = std::move(h); return *this; }
    ParamDef& named(std::string l) { label = std::move(l); return *this; }
    ParamDef& showIf(std::string cond) { visibleWhen = std::move(cond); return *this; }
    ParamDef& expr(std::string e) { defExpr = std::move(e); return *this; }
};

// Constructors for parameter definitions: P::Float("radius", 1.0).range(0, 10).tip("...")
namespace P {
ParamDef Float(std::string name, double def = 0.0);
ParamDef Int(std::string name, int def = 0);
ParamDef Bool(std::string name, bool def = false);
ParamDef Vec2(std::string name, double x = 0, double y = 0);
ParamDef Vec3(std::string name, double x = 0, double y = 0, double z = 0);
ParamDef Vec4(std::string name, double x = 0, double y = 0, double z = 0, double w = 0);
ParamDef Color(std::string name, double r = 1, double g = 1, double b = 1, double a = 1);
ParamDef String(std::string name, std::string def = {});
ParamDef Menu(std::string name, std::vector<std::string> items, int defIndex = 0);
ParamDef Ramp(std::string name, vfx::Ramp def = vfx::Ramp::linear01());
ParamDef ColorRamp(std::string name, vfx::Ramp def = vfx::Ramp::blackWhite());
ParamDef Code(std::string name, std::string def = {});
ParamDef File(std::string name, std::string def = {});
} // namespace P

// The stored (unevaluated) value of one parameter on one node.
struct ParamValue {
    double v[4] = {0, 0, 0, 0};
    std::string expr[4]; // per-component expression source; empty = use v[]
    std::string s;       // String / Code / File / Menu item
    Ramp ramp;
    // Non-empty: the value follows a parameter of an enclosing container ("../name", "../../name") and
    // the fields above are ignored while it is set. See docs/spec/16-subnets-assets-loops.md §3.4.
    std::string link;

    bool hasExpr() const { return !expr[0].empty() || !expr[1].empty() || !expr[2].empty() || !expr[3].empty(); }
    void hash(const ParamDef& def, Hasher& h) const;
};

ParamValue paramDefault(const ParamDef& def);
// JSON encoding (project files and MCP):
//   Float/Int      : number | {"expr":"..."} | "=expr"
//   Bool           : true/false (numbers and expressions also accepted)
//   Vec2/3/4/Color : [c0, c1, ...] where each component is a number | {"expr":"..."} | "=expr"
//   String/Code/File : string;  Menu : item string (or item index)
//   Ramp/ColorRamp : {"interp":"linear|constant|smooth","keys":[{"pos":p,"value":v}]}
//   any type       : {"link":"../name"} follows a parameter of the enclosing container
json paramToJson(const ParamDef& def, const ParamValue& v);
// Throws std::runtime_error with a message that names the expected form.
void paramFromJson(const ParamDef& def, const json& j, ParamValue& out);
// JSON description of a definition (for list/describe node type). `full` adds what is needed to rebuild
// the definition with paramDefFromJson (ranges of vector parameters).
json paramDefToJson(const ParamDef& def, bool full = false);
// Inverse of paramDefToJson: {"name", "type", "label"?, "default"?, "min"?, "max"?, "hard_min"?,
// "hard_max"?, "items"? (menu), "help"?, "visible_when"?}. Throws std::runtime_error naming the problem.
ParamDef paramDefFromJson(const json& j);
// True when `name` can be a parameter (and node) name: letters, digits and '_', not starting with a digit.
bool validIdentifier(std::string_view name);

// Parameters of one node evaluated at one frame (expressions resolved).
class EvalParams {
public:
    struct Entry {
        const ParamDef* def = nullptr;
        const ParamValue* raw = nullptr;
        double v[4] = {0, 0, 0, 0};
    };
    std::vector<Entry> entries;

    bool has(std::string_view name) const;
    float f(std::string_view name) const { return (float)get(name).v[0]; }
    double d(std::string_view name) const { return get(name).v[0]; }
    int i(std::string_view name) const;
    bool b(std::string_view name) const { return get(name).v[0] != 0; }
    Vec2 v2(std::string_view name) const { const Entry& e = get(name); return {(float)e.v[0], (float)e.v[1]}; }
    Vec3 v3(std::string_view name) const { const Entry& e = get(name); return {(float)e.v[0], (float)e.v[1], (float)e.v[2]}; }
    Vec4 v4(std::string_view name) const { const Entry& e = get(name); return {(float)e.v[0], (float)e.v[1], (float)e.v[2], (float)e.v[3]}; }
    const std::string& s(std::string_view name) const { return get(name).raw->s; }
    // Index of the selected menu item.
    int menu(std::string_view name) const;
    bool menuIs(std::string_view name, std::string_view item) const { return get(name).raw->s == item; }
    const Ramp& ramp(std::string_view name) const { return get(name).raw->ramp; }

private:
    const Entry& get(std::string_view name) const; // throws std::logic_error for unknown names
};

} // namespace vfx

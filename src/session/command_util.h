// Helpers shared by the command implementations (commands.cpp, subnets.cpp, assets.cpp): JSON schema
// builders, argument access and node addressing. Internal to src/session.
#pragma once
#include "session/session.h"

#include <cctype>
#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

namespace vfx::cmd {

// ---------------------------------------------------------------- schema helpers
// Could the text read a parameter of an enclosing container: a string literal "../..." or '../...'
// (expressions and snippets accept both quotes). A quick test before the exact regex.
inline bool mayReadOuter(const std::string& text) { return text.find("\"../") != std::string::npos || text.find("'../") != std::string::npos; }

inline json sStr(const char* d) { return {{"type", "string"}, {"description", d}}; }
inline json sNum(const char* d) { return {{"type", "number"}, {"description", d}}; }
inline json sInt(const char* d) { return {{"type", "integer"}, {"description", d}}; }
inline json sBool(const char* d) { return {{"type", "boolean"}, {"description", d}}; }
inline json sAny(const char* d) { return {{"description", d}}; }
inline json sArr(json items, const char* d) { return {{"type", "array"}, {"items", std::move(items)}, {"description", d}}; }
inline json sObjFree(const char* d) { return {{"type", "object"}, {"description", d}}; }
inline json sEnum(std::initializer_list<const char*> values, const char* d) {
    json e = json::array();
    for (const char* v : values) e.push_back(v);
    return {{"type", "string"}, {"enum", std::move(e)}, {"description", d}};
}
inline json schema(std::initializer_list<std::pair<const char*, json>> props, std::initializer_list<const char*> required = {}) {
    json p = json::object();
    for (const auto& [k, v] : props) p[k] = v;
    json j = {{"type", "object"}, {"properties", std::move(p)}};
    if (required.size()) {
        json r = json::array();
        for (const char* k : required) r.push_back(k);
        j["required"] = std::move(r);
    }
    j["additionalProperties"] = false;
    return j;
}

// ---------------------------------------------------------------- argument helpers
inline const json* arg(const json& a, const char* k) {
    if (!a.is_object()) return nullptr;
    auto it = a.find(k);
    return it == a.end() || it->is_null() ? nullptr : &*it;
}
inline std::string argStr(const json& a, const char* k) {
    const json* v = arg(a, k);
    if (!v) throw CommandError(std::string("missing required argument '") + k + "'");
    if (v->is_number_integer()) return std::to_string(v->get<long long>());
    if (!v->is_string()) throw CommandError(std::string("argument '") + k + "' must be a string");
    return v->get<std::string>();
}
inline std::string argStr(const json& a, const char* k, const std::string& def) { return arg(a, k) ? argStr(a, k) : def; }
inline double argNum(const json& a, const char* k, double def) {
    const json* v = arg(a, k);
    if (!v) return def;
    if (!v->is_number()) throw CommandError(std::string("argument '") + k + "' must be a number");
    return v->get<double>();
}
inline bool argBool(const json& a, const char* k, bool def) {
    const json* v = arg(a, k);
    if (!v) return def;
    if (v->is_boolean()) return v->get<bool>();
    if (v->is_number()) return v->get<double>() != 0;
    throw CommandError(std::string("argument '") + k + "' must be true or false");
}
inline std::vector<std::string> argStrList(const json& a, const char* k) {
    std::vector<std::string> out;
    const json* v = arg(a, k);
    if (!v) return out;
    auto one = [&](const json& e) {
        if (e.is_number_integer()) out.push_back(std::to_string(e.get<long long>()));
        else if (e.is_string()) out.push_back(e.get<std::string>());
        else throw CommandError(std::string("argument '") + k + "' must be an array of strings");
    };
    if (v->is_array())
        for (const json& e : *v) one(e);
    else one(*v);
    return out;
}

inline std::string lower(std::string s) {
    for (char& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

// ---------------------------------------------------------------- node addressing (spec 16 §3.5)
// The graph a command works in: the inside of the container named by 'parent', or the top level.
Graph& contextGraph(Graph& root, const json& a);
// A node reference: a name with '/' is a path from the top level, a plain name is looked up in
// `context`, a number is a project-wide node id.
Node& resolveIn(Graph& context, const std::string& ref);
// "flow.subnet" / "flow.repeat" ... of a container, for messages.
std::string describeNode(const Node& n);

// ---------------------------------------------------------------- operations implemented outside commands.cpp
// Subnets (subnets.cpp). They change the graph directly; callers wrap them in Session::mutate.
json opCollapse(Graph& root, const json& a);  // -> {node, inputs, outputs, moved}
json opExpand(Graph& root, const json& a);    // -> {nodes, renamed}
json opPromote(Graph& root, const json& a);   // -> {container, param, value, inner}
json opInterface(Graph& root, const json& a); // -> {node, interface, warnings?}

// Node types that are assets (assets.cpp).
// Throws CommandError with suggestions when `type` ("asset.<name>") is neither in the library nor embedded.
void requireAssetType(const Graph& root, const std::string& type);
// Entries of list_node_types / describe_node_type for the assets the session can create.
json assetTypeList(const Graph& root, bool full);
json assetTypeJson(const Graph& root, const std::string& type);

void registerAssetCommands(std::vector<CommandDef>& table);
void registerSubnetCommands(std::vector<CommandDef>& table);

} // namespace vfx::cmd

// Helpers shared by the subnet / asset command tests (tests/session).
#pragma once

#include <doctest.h>

#include "session/session.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

namespace sessiontest {

using namespace vfx;
namespace fs = std::filesystem;

inline json run(Session& s, const std::string& cmd, json args = json::object()) { return s.execute(cmd, args, "test").data; }

inline std::string errorOf(Session& s, const std::string& cmd, json args = json::object()) {
    try {
        s.execute(cmd, args, "test");
    } catch (const CommandError& e) {
        return e.what();
    }
    return {};
}

inline bool has(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

inline fs::path tempDir(const std::string& name) {
    fs::path p = fs::temp_directory_path() / ("vfxtool_test_" + name);
    std::error_code ec;
    fs::remove_all(p, ec);
    fs::create_directories(p, ec);
    return p;
}

inline void setEnv(const char* name, const std::string& value) {
#if defined(_WIN32)
    _putenv_s(name, value.c_str());
#else
    if (value.empty()) unsetenv(name);
    else setenv(name, value.c_str(), 1);
#endif
}

// The directory every test session uses as the user directory unless a test picks its own: tests must
// never read or write the real one.
inline const fs::path& sharedUserDir() {
    static const fs::path dir = tempDir("userdir");
    return dir;
}

// A private, empty user directory for one test (assets saved with scope "user" land in <dir>/assets).
// Restores the shared one afterwards and re-reads the asset library, which is process-wide.
struct AssetEnv {
    fs::path user;
    explicit AssetEnv(const std::string& name) : user(tempDir("user_" + name)) {
        setEnv("VFXTOOL_USER_DIR", user.string());
        setEnv("VFXTOOL_ASSET_PATH", "");
    }
    ~AssetEnv() {
        setEnv("VFXTOOL_USER_DIR", sharedUserDir().string());
        setEnv("VFXTOOL_ASSET_PATH", "");
        Session reset; // its constructor rescans
    }
    fs::path assets() const { return user / "assets"; }
};

// Restores the working directory (opening / saving projects changes it).
struct CwdGuard {
    fs::path cwd = fs::current_path();
    ~CwdGuard() {
        std::error_code ec;
        fs::current_path(cwd, ec);
    }
};

inline std::string readText(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

inline void writeText(const fs::path& p, const std::string& text) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    std::ofstream out(p, std::ios::binary);
    out << text;
}

// The numeric summary of a node's output (counts, bounds, value ranges): equal summaries = same result.
inline json outputOf(Session& s, const std::string& node, double frame = 0) {
    return run(s, "inspect_node", {{"node", node}, {"frame", frame}})["output"];
}

// Point positions in order (the order of merged inputs shows here).
inline json pointsOf(Session& s, const std::string& node) {
    return run(s, "get_geometry_data", {{"node", node}, {"attributes", json::array({"P"})}, {"limit", 500}})["rows"];
}

// name -> {type, inputs, params, display} of the top level (or of `parent`): the wiring without
// positions and cook status.
inline json wiring(Session& s, const std::string& parent = {}) {
    json w = json::object();
    json args = json::object();
    if (!parent.empty()) args["parent"] = parent;
    for (const json& n : run(s, "get_graph", args)["nodes"]) {
        json e = {{"type", n["type"]}};
        for (const char* key : {"inputs", "params", "display", "bypass"})
            if (n.contains(key)) e[key] = n[key];
        w[n["name"].get<std::string>()] = std::move(e);
    }
    return w;
}

inline bool isPng(const std::vector<uint8_t>& b) { return b.size() > 8 && b[0] == 0x89 && b[1] == 'P' && b[2] == 'N' && b[3] == 'G'; }

} // namespace sessiontest

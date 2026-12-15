// Subnets, loops and assets through the MCP server: the commands of
// docs/spec/16-subnets-assets-loops.md are plain MCP tools (docs/spec/11-mcp.md REQ-MCP-012).
#include <doctest.h>

#include "core/json.h"
#include "mcp/session_backend.h"
#include "session/session.h"

#include <cstdlib>
#include <filesystem>
#include <set>

using namespace vfx;
namespace fs = std::filesystem;

namespace {

// The asset library reads a user directory: point it at a private one before any Session exists,
// so these tests neither see nor touch the assets of the person running them.
fs::path userDir() {
    static const fs::path dir = [] {
        fs::path d = fs::temp_directory_path() / "vfxtool_mcp_tests" / "user";
        std::error_code ec;
        fs::remove_all(d, ec);
        fs::create_directories(d, ec);
#if defined(_WIN32)
        _putenv_s("VFXTOOL_USER_DIR", d.string().c_str());
        _putenv_s("VFXTOOL_ASSET_PATH", "");
#else
        setenv("VFXTOOL_USER_DIR", d.string().c_str(), 1);
        unsetenv("VFXTOOL_ASSET_PATH");
#endif
        return d;
    }();
    return dir;
}
const fs::path kUserDir = userDir();

json request(const json& id, const std::string& method, json params = json::object()) { return {{"jsonrpc", "2.0"}, {"id", id}, {"method", method}, {"params", std::move(params)}}; }
json call(McpServer& s, const json& msg) {
    const McpReply r = s.handle(msg.dump(), nullptr);
    REQUIRE(r.hasBody);
    return json::parse(r.body);
}

} // namespace

TEST_CASE("REQ-MCP-012: an agent can build subnets, loops and assets through MCP alone") {
    Session session;
    SessionMcpBackend backend(&session);
    McpServer s(&backend);
    int id = 100;
    auto tool = [&](const std::string& name, json args) { return call(s, request(++id, "tools/call", {{"name", name}, {"arguments", std::move(args)}}))["result"]; };

    // The commands are tools, with honest annotations.
    std::set<std::string> names;
    json byName = json::object();
    const json tools = call(s, request(1, "tools/list"))["result"]["tools"];
    for (const json& t : tools) {
        names.insert(t["name"].get<std::string>());
        byName[t["name"].get<std::string>()] = t;
    }
    for (const char* n : {"collapse_nodes", "expand_subnet", "promote_param", "edit_interface", "save_asset", "list_assets", "install_asset", "update_asset", "unlock_asset"}) {
        CAPTURE(std::string(n));
        REQUIRE(names.count(n) == 1);
        CHECK(byName[n]["inputSchema"]["additionalProperties"] == false);
    }
    CHECK(byName["list_assets"]["annotations"]["readOnlyHint"] == true);
    CHECK(byName["collapse_nodes"]["annotations"]["readOnlyHint"] == false);
    CHECK(byName["get_graph"]["inputSchema"]["properties"].contains("parent"));
    CHECK(byName["inspect_node"]["inputSchema"]["properties"].contains("iteration"));
    CHECK(byName["render_preview"]["inputSchema"]["properties"].contains("iteration"));

    // One edit builds a network, wraps part of it and exposes a parameter.
    json r = tool("edit_graph", {{"operations", json::array({
                                                    {{"op", "create"}, {"type", "img.noise"}, {"name", "n"}, {"params", {{"width", 32}, {"height", 32}}}},
                                                    {{"op", "create"}, {"type", "img.blur"}, {"name", "soft"}, {"inputs", {{"image", "n"}}}, {"params", {{"radius", 2}}}},
                                                    {{"op", "collapse"}, {"nodes", json::array({"soft"})}, {"name", "fx"}},
                                                    {{"op", "promote"}, {"node", "fx/soft"}, {"param", "radius"}, {"name", "amount"}},
                                                })},
                         {"inspect", "fx"}});
    CHECK_MESSAGE(r["isError"] == false, r.dump());
    CHECK(r["structuredContent"]["inspect"]["output"]["width"] == 32);
    r = tool("get_graph", {{"parent", "fx"}});
    CHECK(r["isError"] == false);
    CHECK(r["structuredContent"]["nodes"].size() == 3); // input, blur, output
    r = tool("inspect_node", {{"node", "fx/soft"}});
    CHECK(r["structuredContent"]["node"] == "fx/soft");
    r = tool("render_preview", {{"node", "fx/soft"}, {"size", 32}});
    CHECK(r["isError"] == false);
    CHECK(r["content"][1]["type"] == "image");

    // A loop, looked at one iteration at a time.
    r = tool("edit_graph", {{"operations", json::array({
                                                    {{"op", "create"}, {"type", "img.blur"}, {"name", "pass"}, {"inputs", {{"image", "n"}}}, {"params", {{"radius", 1}}}},
                                                    {{"op", "collapse"}, {"nodes", json::array({"pass"})}, {"name", "again"}, {"type", "flow.repeat"}},
                                                    {{"op", "set_params"}, {"node", "again"}, {"params", {{"iterations", 3}}}},
                                                })}});
    CHECK_MESSAGE(r["isError"] == false, r.dump());
    const json first = tool("inspect_node", {{"node", "again/pass"}, {"iteration", 0}})["structuredContent"]["output"];
    const json last = tool("inspect_node", {{"node", "again/pass"}, {"iteration", 2}})["structuredContent"]["output"];
    CHECK(first != last);
    r = tool("inspect_node", {{"node", "again/pass"}, {"iteration", 3}});
    CHECK(r["isError"] == true);
    CHECK(r["content"][0]["text"].get<std::string>().find("does not exist") != std::string::npos);

    // Saved as an asset, the subnet is a node type like any other.
    r = tool("save_asset", {{"node", "fx"}, {"name", "mcp_soften"}, {"description", "Softens an image by a promoted amount."}});
    CHECK_MESSAGE(r["isError"] == false, r.dump());
    CHECK(r["structuredContent"]["type"] == "asset.mcp_soften");
    CHECK(fs::exists(kUserDir / "assets" / "mcp_soften.vfxasset"));
    r = tool("list_node_types", {{"category", "asset"}});
    bool listed = false;
    for (const json& t : r["structuredContent"]["types"]) listed = listed || t["type"] == "asset.mcp_soften";
    CHECK(listed);
    r = tool("create_node", {{"type", "asset.mcp_soften"}, {"name", "second"}, {"inputs", {{"0", "n"}}}, {"params", {{"amount", 4}}}});
    CHECK_MESSAGE(r["isError"] == false, r.dump());
    // Errors are tool errors that say what to do.
    r = tool("set_params", {{"node", "second/soft"}, {"params", {{"radius", 1}}}});
    CHECK(r["isError"] == true);
    CHECK(r["content"][0]["text"].get<std::string>().find("unlock_asset") != std::string::npos);
    r = tool("connect", {{"from", "n"}, {"to", "fx/soft"}});
    CHECK(r["isError"] == true);
    r = tool("list_assets", json::object());
    CHECK(r["structuredContent"]["count"].get<int>() >= 4);

    // The guide and the catalogue resources know about them.
    r = tool("get_guide", {{"topic", "subnets"}});
    CHECK(r["isError"] == false);
    CHECK(r["content"][0]["text"].get<std::string>().find("collapse_nodes") != std::string::npos);
    const json guide = call(s, request(900, "resources/read", {{"uri", "vfxtool://guide/subnets"}}))["result"]["contents"][0];
    CHECK(guide["text"].get<std::string>().find("flow.foreach") != std::string::npos);
    const json catalogue = json::parse(call(s, request(901, "resources/read", {{"uri", "vfxtool://node-types"}}))["result"]["contents"][0]["text"].get<std::string>());
    std::set<std::string> types;
    for (const json& t : catalogue["types"]) types.insert(t.value("type", t.value("name", std::string())));
    CHECK(types.count("asset.wispy_noise") == 1);
    CHECK(types.count("asset.mcp_soften") == 1);
    CHECK(types.count("flow.foreach") == 1);
    CHECK(types.count("img.blur") == 1);
    CHECK(session.activity().back().source == "mcp");
}

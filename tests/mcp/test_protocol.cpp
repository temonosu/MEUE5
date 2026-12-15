// MCP protocol and transport tests. Requirement IDs refer to docs/spec/11-mcp.md.
#include <doctest.h>

#include "mcp/session_backend.h"
#include "mcp/transport.h"
#include "core/json.h"
#include "session/session.h"

#include <httplib.h>

#include <mutex>
#include <regex>
#include <sstream>

using namespace vfx;

namespace {

// A tiny backend so the protocol can be tested without the application.
class FakeBackend : public McpBackend {
public:
    std::string serverName() const override { return "fake"; }
    std::string serverTitle() const override { return "Fake Server"; }
    std::string serverVersion() const override { return "1.2.3"; }
    std::string instructions() const override { return "be nice"; }
    std::vector<McpToolInfo> tools() override {
        McpToolInfo echo{"echo", "Echo", "Returns its arguments.", {{"type", "object"}, {"properties", {{"text", {{"type", "string"}}}}}}, true, false, true};
        McpToolInfo fail{"fail", "Fail", "Always fails.", {{"type", "object"}, {"additionalProperties", false}}, false, true, false};
        McpToolInfo image{"image", "Image", "Returns an image.", {{"type", "object"}}, true, false, true};
        return {echo, fail, image};
    }
    McpToolResult callTool(const std::string& name, const json& arguments) override {
        ++calls;
        McpToolResult r;
        if (name == "echo") r.structured = {{"echo", arguments}};
        else if (name == "fail") { r.isError = true; r.text = "it failed because reasons"; }
        else if (name == "image") { r.structured = {{"ok", true}}; r.images.push_back({"image/png", {1, 2, 3, 4, 5}}); }
        return r;
    }
    std::vector<McpResourceInfo> resources() override { return {{"fake://doc", "doc", "Doc", "A document", "text/plain"}}; }
    bool readResource(const std::string& uri, std::string& text, std::string& mime) override {
        if (uri != "fake://doc") return false;
        text = "hello";
        mime = "text/plain";
        return true;
    }
    std::vector<McpPromptInfo> prompts() override { return {{"greet", "Greet", "Greets.", {{"who", "Name", true}}}}; }
    bool getPrompt(const std::string& name, const json& arguments, json& result) override {
        if (name != "greet") return false;
        result["description"] = "Greets";
        result["messages"] = json::array({{{"role", "user"}, {"content", {{"type", "text"}, {"text", "hi " + arguments.value("who", std::string("you"))}}}}});
        return true;
    }
    int calls = 0;
};

json modernMeta(const std::string& version = "2026-07-28") {
    return {{"io.modelcontextprotocol/protocolVersion", version},
            {"io.modelcontextprotocol/clientInfo", {{"name", "test"}, {"version", "1"}}},
            {"io.modelcontextprotocol/clientCapabilities", json::object()}};
}
json request(const json& id, const std::string& method, json params = json::object()) { return {{"jsonrpc", "2.0"}, {"id", id}, {"method", method}, {"params", std::move(params)}}; }
json modernRequest(const json& id, const std::string& method, json params = json::object()) {
    params["_meta"] = modernMeta();
    return request(id, method, std::move(params));
}
json call(McpServer& s, const json& msg, const McpHttpInfo* http = nullptr, int* status = nullptr) {
    const McpReply r = s.handle(msg.dump(), http);
    REQUIRE(r.hasBody);
    CHECK(r.body.find('\n') == std::string::npos);
    if (status) *status = r.httpStatus;
    return json::parse(r.body);
}

} // namespace

TEST_CASE("REQ-MCP-001: legacy initialize handshake negotiates a version") {
    FakeBackend b;
    McpServer s(&b);
    json r = call(s, request(1, "initialize", {{"protocolVersion", "2025-06-18"}, {"capabilities", json::object()}, {"clientInfo", {{"name", "c"}, {"version", "1"}}}}));
    CHECK(r["id"] == 1);
    CHECK(r["result"]["protocolVersion"] == "2025-06-18");
    CHECK(r["result"]["serverInfo"]["name"] == "fake");
    CHECK(r["result"]["serverInfo"]["version"] == "1.2.3");
    CHECK(r["result"]["instructions"] == "be nice");
    CHECK(r["result"]["capabilities"].contains("tools"));
    CHECK(r["result"]["capabilities"].contains("resources"));
    CHECK(r["result"]["capabilities"].contains("prompts"));
    CHECK(!r["result"].contains("resultType")); // legacy results carry no modern fields
    // Unknown (too new or too old) versions are answered with the newest legacy revision.
    r = call(s, request("a", "initialize", {{"protocolVersion", "1999-01-01"}}));
    CHECK(r["result"]["protocolVersion"] == "2025-11-25");
    CHECK(r["id"] == "a");
    // The initialized notification and other notifications are never answered.
    CHECK(!s.handle(R"({"jsonrpc":"2.0","method":"notifications/initialized"})").hasBody);
    CHECK(!s.handle(R"({"jsonrpc":"2.0","method":"notifications/cancelled","params":{"requestId":1}})").hasBody);
    CHECK(call(s, request(2, "ping"))["result"] == json::object());
}

TEST_CASE("REQ-MCP-002: modern stateless discovery") {
    FakeBackend b;
    McpServer s(&b);
    json r = call(s, modernRequest("d1", "server/discover"));
    const json& res = r["result"];
    CHECK(res["resultType"] == "complete");
    CHECK(res["supportedVersions"][0] == "2026-07-28");
    CHECK(res["supportedVersions"].size() >= 2);
    CHECK(res["capabilities"].contains("tools"));
    CHECK(res["instructions"] == "be nice");
    CHECK(res["ttlMs"].get<int>() > 0);
    CHECK(res["cacheScope"] == "public");
    CHECK(res["_meta"]["io.modelcontextprotocol/serverInfo"]["name"] == "fake");
    // A probe without _meta must be answered (not hang) with invalid params.
    int status = 0;
    r = call(s, request(3, "server/discover"), nullptr, &status);
    CHECK(r["error"]["code"] == -32602);
    CHECK(status == 400);
    // Missing client capabilities.
    json meta = modernMeta();
    meta.erase("io.modelcontextprotocol/clientCapabilities");
    r = call(s, request(4, "server/discover", {{"_meta", meta}}), nullptr, &status);
    CHECK(r["error"]["code"] == -32602);
    // Unsupported version.
    r = call(s, request(5, "tools/list", {{"_meta", modernMeta("1900-01-01")}}), nullptr, &status);
    CHECK(r["error"]["code"] == -32022);
    CHECK(status == 400);
    CHECK(r["error"]["data"]["requested"] == "1900-01-01");
    CHECK(r["error"]["data"]["supported"][0] == "2026-07-28");
    // Requests work without any prior handshake (stateless).
    CHECK(call(s, modernRequest(6, "tools/list"))["result"]["tools"].size() == 3);
}

TEST_CASE("REQ-MCP-003: tools/list describes tools in both eras") {
    FakeBackend b;
    McpServer s(&b);
    json legacy = call(s, request(1, "tools/list"))["result"];
    CHECK(!legacy.contains("resultType"));
    CHECK(!legacy.contains("ttlMs"));
    REQUIRE(legacy["tools"].size() == 3);
    const json& echo = legacy["tools"][0];
    CHECK(echo["name"] == "echo");
    CHECK(echo["title"] == "Echo");
    CHECK(echo["inputSchema"]["type"] == "object");
    CHECK(echo["annotations"]["readOnlyHint"] == true);
    CHECK(echo["annotations"]["idempotentHint"] == true);
    CHECK(echo["annotations"]["openWorldHint"] == false);
    CHECK(legacy["tools"][1]["annotations"]["destructiveHint"] == true);
    json modern = call(s, modernRequest(2, "tools/list"))["result"];
    CHECK(modern["resultType"] == "complete");
    CHECK(modern["ttlMs"].is_number());
    CHECK(modern["cacheScope"] == "public");
    CHECK(modern["tools"] == legacy["tools"]); // deterministic and identical
}

TEST_CASE("REQ-MCP-004: tools/call returns content, structured content and errors") {
    FakeBackend b;
    McpServer s(&b);
    json r = call(s, request(1, "tools/call", {{"name", "echo"}, {"arguments", {{"text", "hi"}}}}))["result"];
    CHECK(r["isError"] == false);
    CHECK(r["structuredContent"]["echo"]["text"] == "hi");
    REQUIRE(r["content"].size() == 1);
    CHECK(r["content"][0]["type"] == "text");
    CHECK(json::parse(r["content"][0]["text"].get<std::string>()) == r["structuredContent"]); // text mirrors the structured result
    // Missing arguments default to {}.
    CHECK(call(s, request(2, "tools/call", {{"name", "echo"}}))["result"]["structuredContent"]["echo"] == json::object());
    // Images are base64 content blocks.
    r = call(s, modernRequest(3, "tools/call", {{"name", "image"}}))["result"];
    CHECK(r["resultType"] == "complete");
    REQUIRE(r["content"].size() == 2);
    CHECK(r["content"][1]["type"] == "image");
    CHECK(r["content"][1]["mimeType"] == "image/png");
    CHECK(r["content"][1]["data"] == "AQIDBAU=");
    // Execution errors are results with isError, not protocol errors.
    r = call(s, request(4, "tools/call", {{"name", "fail"}}));
    CHECK(!r.contains("error"));
    CHECK(r["result"]["isError"] == true);
    CHECK(r["result"]["content"][0]["text"] == "it failed because reasons");
    CHECK(!r["result"].contains("structuredContent"));
    // Non-object arguments are an execution error too.
    r = call(s, request(5, "tools/call", {{"name", "echo"}, {"arguments", 5}}));
    CHECK(r["result"]["isError"] == true);
    // Unknown tools and malformed calls are protocol errors.
    const int before = b.calls;
    r = call(s, request(6, "tools/call", {{"name", "nope"}}));
    CHECK(r["error"]["code"] == -32602);
    CHECK(r["error"]["message"].get<std::string>().find("nope") != std::string::npos);
    CHECK(call(s, request(7, "tools/call", {{"arguments", json::object()}}))["error"]["code"] == -32602);
    CHECK(b.calls == before);
}

TEST_CASE("REQ-MCP-005: JSON-RPC framing errors") {
    FakeBackend b;
    McpServer s(&b);
    int status = 0;
    McpReply r = s.handle("{not json");
    REQUIRE(r.hasBody);
    json j = json::parse(r.body);
    CHECK(j["error"]["code"] == -32700);
    CHECK(j["id"].is_null());
    CHECK(r.httpStatus == 400);
    CHECK(call(s, json::array({request(1, "ping")}))["error"]["code"] == -32600); // batches were removed from MCP
    CHECK(json::parse(s.handle(R"({"id":1,"method":"ping"})").body)["error"]["code"] == -32600); // no jsonrpc member
    CHECK(json::parse(s.handle(R"({"jsonrpc":"2.0","id":1.5,"method":"ping"})").body)["error"]["code"] == -32600);
    CHECK(json::parse(s.handle(R"({"jsonrpc":"2.0","id":1,"method":"ping","params":[1]})").body)["error"]["code"] == -32602);
    j = call(s, request(9, "does/not/exist"), nullptr, &status);
    CHECK(j["error"]["code"] == -32601);
    CHECK(j["id"] == 9);
    CHECK(status == 200);
    call(s, modernRequest(9, "does/not/exist"), nullptr, &status);
    CHECK(status == 404);
    // Unknown notifications are ignored silently; client responses are accepted.
    r = s.handle(R"({"jsonrpc":"2.0","method":"notifications/whatever"})");
    CHECK(!r.hasBody);
    CHECK(r.httpStatus == 202);
    CHECK(!s.handle(R"({"jsonrpc":"2.0","id":3,"result":{}})").hasBody);
}

TEST_CASE("REQ-MCP-006: modern HTTP requests must carry matching headers") {
    FakeBackend b;
    McpServer s(&b);
    McpHttpInfo h;
    int status = 0;
    const json req = modernRequest(1, "tools/call", {{"name", "echo"}});
    // No headers at all.
    CHECK(call(s, req, &h, &status)["error"]["code"] == -32020);
    CHECK(status == 400);
    h.hasProtocolVersion = true;
    h.protocolVersion = "2026-07-28";
    h.hasMethod = true;
    h.method = "tools/call";
    CHECK(call(s, req, &h, &status)["error"]["code"] == -32020); // Mcp-Name missing
    h.hasName = true;
    h.name = "other";
    CHECK(call(s, req, &h, &status)["error"]["code"] == -32020); // Mcp-Name mismatch
    h.name = "echo";
    CHECK(call(s, req, &h, &status)["result"]["isError"] == false);
    CHECK(status == 200);
    h.name = "=?base64?ZWNobw==?="; // encoded form
    CHECK(call(s, req, &h)["result"]["isError"] == false);
    CHECK(mcpDecodeHeaderValue("=?base64?44GC?=") == "\xe3\x81\x82");
    CHECK(mcpEncodeHeaderValue("render_preview") == "render_preview");
    CHECK(mcpEncodeHeaderValue("\xe3\x81\x82") == "=?base64?44GC?=");
    CHECK(mcpDecodeHeaderValue(mcpEncodeHeaderValue("vfx://guide/\xe7\x82\x8e ")) == "vfx://guide/\xe7\x82\x8e ");
    CHECK(mcpDecodeHeaderValue("plain") == "plain");
    h.method = "tools/list";
    CHECK(call(s, req, &h)["error"]["code"] == -32020); // Mcp-Method mismatch
    h.method = "tools/call";
    h.protocolVersion = "2025-11-25";
    CHECK(call(s, req, &h)["error"]["code"] == -32020); // header disagrees with _meta
    // Legacy requests are not subject to the header rules.
    McpHttpInfo none;
    CHECK(call(s, request(2, "tools/list"), &none)["result"]["tools"].size() == 3);
    // resources/read is matched against the uri.
    McpHttpInfo rh;
    rh.hasProtocolVersion = rh.hasMethod = rh.hasName = true;
    rh.protocolVersion = "2026-07-28";
    rh.method = "resources/read";
    rh.name = "fake://doc";
    CHECK(call(s, modernRequest(3, "resources/read", {{"uri", "fake://doc"}}), &rh)["result"]["contents"][0]["text"] == "hello");
}

TEST_CASE("REQ-MCP-007: resources and prompts") {
    FakeBackend b;
    McpServer s(&b);
    json r = call(s, request(1, "resources/list"))["result"];
    REQUIRE(r["resources"].size() == 1);
    CHECK(r["resources"][0]["uri"] == "fake://doc");
    CHECK(r["resources"][0]["mimeType"] == "text/plain");
    r = call(s, request(2, "resources/read", {{"uri", "fake://doc"}}))["result"];
    CHECK(r["contents"][0]["uri"] == "fake://doc");
    CHECK(r["contents"][0]["text"] == "hello");
    CHECK(call(s, request(3, "resources/read", {{"uri", "fake://missing"}}))["error"]["code"] == -32002);        // legacy
    CHECK(call(s, modernRequest(4, "resources/read", {{"uri", "fake://missing"}}))["error"]["code"] == -32602); // modern
    CHECK(call(s, request(5, "resources/templates/list"))["result"]["resourceTemplates"].is_array());
    r = call(s, request(6, "prompts/list"))["result"];
    CHECK(r["prompts"][0]["name"] == "greet");
    CHECK(r["prompts"][0]["arguments"][0]["required"] == true);
    r = call(s, request(7, "prompts/get", {{"name", "greet"}, {"arguments", {{"who", "Ada"}}}}))["result"];
    CHECK(r["messages"][0]["role"] == "user");
    CHECK(r["messages"][0]["content"]["text"] == "hi Ada");
    CHECK(call(s, request(8, "prompts/get", {{"name", "nope"}}))["error"]["code"] == -32602);
}

TEST_CASE("REQ-MCP-008: stdio transport is newline-delimited JSON") {
    FakeBackend b;
    McpServer s(&b);
    std::stringstream in, out;
    in << request(1, "ping").dump() << "\n";
    in << "\n"; // blank lines are skipped
    in << R"({"jsonrpc":"2.0","method":"notifications/initialized"})" << "\r\n"; // no reply
    in << request(2, "tools/call", {{"name", "echo"}, {"arguments", {{"text", "line1\nline2"}}}}).dump() << "\n";
    in << "garbage\n";
    runMcpStdio([&](const std::string& m, const McpHttpInfo* h) { return s.handle(m, h); }, in, out);
    std::vector<json> replies;
    std::string line;
    while (std::getline(out, line)) replies.push_back(json::parse(line)); // every line is one complete message
    REQUIRE(replies.size() == 3);
    CHECK(replies[0]["id"] == 1);
    CHECK(replies[1]["result"]["structuredContent"]["echo"]["text"] == "line1\nline2");
    CHECK(replies[2]["error"]["code"] == -32700);
}

TEST_CASE("REQ-MCP-009: Streamable HTTP transport and REQ-MCP-010: stdio bridge") {
    FakeBackend b;
    McpServer s(&b);
    std::mutex m;
    McpHttpServer http([&](const std::string& msg, const McpHttpInfo* h) {
        std::lock_guard<std::mutex> lock(m);
        return s.handle(msg, h);
    });
    std::string err;
    REQUIRE_MESSAGE(http.start("127.0.0.1", 47801, 40, &err), err);
    CHECK(http.running());
    CHECK(http.url() == "http://127.0.0.1:" + std::to_string(http.port()) + "/mcp");
    {
        // A busy port is never shared: a second server fails on it, or moves on when it may.
        McpHttpServer second([](const std::string&, const McpHttpInfo*) { return McpReply{}; });
        std::string err2;
        CHECK_FALSE(second.start("127.0.0.1", http.port(), 1, &err2));
        CHECK_FALSE(err2.empty());
        REQUIRE(second.start("127.0.0.1", http.port(), 40, &err2));
        CHECK(second.port() > http.port());
        second.stop();
    }
    httplib::Client c("127.0.0.1", http.port());

    auto res = c.Post("/mcp", request(1, "initialize", {{"protocolVersion", "2025-11-25"}}).dump(), "application/json");
    REQUIRE(res);
    CHECK(res->status == 200);
    CHECK(res->get_header_value("Content-Type").find("application/json") == 0);
    CHECK(json::parse(res->body)["result"]["protocolVersion"] == "2025-11-25");
    // Notifications: 202 with no body.
    res = c.Post("/mcp", R"({"jsonrpc":"2.0","method":"notifications/initialized"})", "application/json");
    REQUIRE(res);
    CHECK(res->status == 202);
    CHECK(res->body.empty());
    // Modern request with the required headers.
    httplib::Headers headers = {{"MCP-Protocol-Version", "2026-07-28"}, {"Mcp-Method", "tools/call"}, {"Mcp-Name", "echo"}};
    res = c.Post("/mcp", headers, modernRequest(2, "tools/call", {{"name", "echo"}, {"arguments", {{"text", "x"}}}}).dump(), "application/json");
    REQUIRE(res);
    CHECK(res->status == 200);
    CHECK(json::parse(res->body)["result"]["structuredContent"]["echo"]["text"] == "x");
    // ... and without them.
    res = c.Post("/mcp", modernRequest(3, "tools/list").dump(), "application/json");
    REQUIRE(res);
    CHECK(res->status == 400);
    CHECK(json::parse(res->body)["error"]["code"] == -32020);
    // GET and DELETE are not offered.
    res = c.Get("/mcp");
    REQUIRE(res);
    CHECK(res->status == 405);
    res = c.Delete("/mcp");
    REQUIRE(res);
    CHECK(res->status == 405);
    // DNS-rebinding protection: foreign origins are refused, local ones accepted.
    res = c.Post("/mcp", {{"Origin", "https://evil.example.com"}}, request(4, "ping").dump(), "application/json");
    REQUIRE(res);
    CHECK(res->status == 403);
    res = c.Post("/mcp", {{"Origin", "http://localhost:3000"}}, request(5, "ping").dump(), "application/json");
    REQUIRE(res);
    CHECK(res->status == 200);
    CHECK(mcpOriginAllowed("http://127.0.0.1:8080"));
    CHECK(mcpOriginAllowed("http://[::1]:8080"));
    CHECK(!mcpOriginAllowed("http://localhost.evil.com"));
    CHECK(!mcpOriginAllowed("null"));
    res = c.Get("/health");
    REQUIRE(res);
    CHECK(json::parse(res->body)["status"] == "ok");

    // Bridge: stdio lines are forwarded to the HTTP endpoint (with the headers a modern request needs).
    std::stringstream in, out;
    in << request(10, "ping").dump() << "\n";
    in << R"({"jsonrpc":"2.0","method":"notifications/initialized"})" << "\n";
    in << modernRequest(11, "tools/call", {{"name", "echo"}, {"arguments", {{"text", "bridged"}}}}).dump() << "\n";
    CHECK(runMcpBridge(http.url(), in, out) == 0);
    std::vector<json> replies;
    std::string line;
    while (std::getline(out, line)) replies.push_back(json::parse(line));
    REQUIRE(replies.size() == 2);
    CHECK(replies[0]["id"] == 10);
    CHECK(replies[1]["result"]["structuredContent"]["echo"]["text"] == "bridged");

    const std::string url = http.url();
    http.stop();
    CHECK(!http.running());
    // An unreachable server yields a JSON-RPC error for requests instead of hanging or dying.
    std::stringstream in2, out2;
    in2 << request(12, "ping").dump() << "\n";
    CHECK(runMcpBridge(url, in2, out2) == 0);
    REQUIRE(std::getline(out2, line));
    const json e = json::parse(line);
    CHECK(e["id"] == 12);
    CHECK(e["error"]["code"] == -32603);
}

TEST_CASE("REQ-MCP-011: every session command is a well-formed MCP tool") {
    Session session;
    SessionMcpBackend backend(&session);
    McpServer s(&backend);
    const json tools = call(s, request(1, "tools/list"))["result"]["tools"];
    CHECK(tools.size() == Session::commands().size());
    CHECK(tools.size() >= 20);
    const std::regex nameRe("^[A-Za-z0-9_.-]{1,128}$");
    for (const json& t : tools) {
        CAPTURE(t["name"]);
        CHECK(std::regex_match(t["name"].get<std::string>(), nameRe));
        CHECK(t["inputSchema"]["type"] == "object");
        CHECK(t["description"].get<std::string>().size() >= 30);
        CHECK(!t["title"].get<std::string>().empty());
        if (t["inputSchema"].contains("required"))
            for (const json& req : t["inputSchema"]["required"]) CHECK(t["inputSchema"]["properties"].contains(req.get<std::string>()));
    }
    const json init = call(s, request(2, "initialize", {{"protocolVersion", "2025-11-25"}}))["result"];
    CHECK(init["serverInfo"]["name"] == "vfxtool");
    CHECK(init["instructions"].get<std::string>().size() > 100);
}

TEST_CASE("REQ-MCP-012: an agent can build, inspect and see an effect through MCP alone") {
    Session session;
    SessionMcpBackend backend(&session);
    McpServer s(&backend);
    auto tool = [&](const std::string& name, json args) {
        static int id = 100;
        return call(s, request(++id, "tools/call", {{"name", name}, {"arguments", std::move(args)}}))["result"];
    };
    json r = tool("list_node_types", {{"category", "img"}});
    CHECK(r["isError"] == false);
    CHECK(r["structuredContent"]["count"].get<int>() >= 3);
    r = tool("describe_node_type", {{"type", "img.noise"}});
    CHECK(r["structuredContent"]["types"][0]["params"].size() >= 5);
    r = tool("edit_graph", {{"operations", json::array({{{"op", "create"}, {"type", "img.noise"}, {"name", "n"}, {"params", {{"width", 64}, {"height", 64}, {"offset", json::array({0, 0, "=$F*0.1"})}}}},
                                                       {{"op", "create"}, {"type", "img.wrangle"}, {"name", "tint"}, {"inputs", {{"0", "n"}}}, {"params", {{"code", "@C.g = 0;"}}}, {"display", true}}})},
                         {"inspect", "tint"}});
    CHECK_MESSAGE(r["isError"] == false, r.dump());
    CHECK(r["structuredContent"]["inspect"]["output"]["width"] == 64);
    CHECK(r["structuredContent"]["inspect"]["output"]["max"][1] == 0.0);
    r = tool("render_preview", {{"size", 64}});
    CHECK(r["isError"] == false);
    REQUIRE(r["content"].size() == 2);
    CHECK(r["content"][1]["type"] == "image");
    CHECK(r["content"][1]["data"].get<std::string>().rfind("iVBORw0KGgo", 0) == 0); // PNG signature in base64
    // Errors come back as readable tool errors that say how to recover.
    r = tool("set_params", {{"node", "n"}, {"params", {{"widht", 3}}}});
    CHECK(r["isError"] == true);
    CHECK(r["content"][0]["text"].get<std::string>().find("width") != std::string::npos);
    // Guides are readable as tool output and as resources.
    r = tool("get_guide", {{"topic", "expressions"}});
    CHECK(r["content"][0]["text"].get<std::string>().find("$F") != std::string::npos);
    const json res = call(s, request(900, "resources/list"))["result"]["resources"];
    CHECK(res.size() >= 5);
    const json graph = call(s, request(901, "resources/read", {{"uri", "vfxtool://project/graph"}}))["result"]["contents"][0];
    CHECK(json::parse(graph["text"].get<std::string>())["nodes"].size() == 2);
    CHECK(call(s, request(902, "prompts/get", {{"name", "create_effect"}, {"arguments", {{"description", "fire"}}}}))["result"]["messages"][0]["content"]["text"].get<std::string>().find("fire") !=
          std::string::npos);
    // The activity log records agent actions for the GUI.
    CHECK(session.activity().size() >= 6);
    CHECK(session.activity().back().source == "mcp");
}

TEST_CASE("REQ-MCP-005: wrongly typed members and hostile nesting get protocol errors, never an exception") {
    FakeBackend b;
    McpServer s(&b);
    auto raw = [&](const std::string& text, int* status = nullptr) {
        McpReply r;
        REQUIRE_NOTHROW(r = s.handle(text));
        REQUIRE(r.hasBody);
        if (status) *status = r.httpStatus;
        return json::parse(r.body);
    };
    int status = 0;
    json j = raw(R"({"jsonrpc":2.0,"id":1,"method":"ping"})", &status);
    CHECK(j["error"]["code"] == -32600);
    CHECK(j["id"] == 1); // a usable id is echoed
    CHECK(status == 400);
    CHECK(raw(R"({"jsonrpc":["2.0"],"id":{"a":1},"method":"ping"})")["id"].is_null());
    // initialize with a non-string version negotiates the default instead of failing.
    CHECK(raw(R"({"jsonrpc":"2.0","id":2,"method":"initialize","params":{"protocolVersion":5}})")["result"]["protocolVersion"] == mcpLegacyVersions().front());
    // Non-string names: invalid params in both eras (the modern header check must not throw first).
    McpHttpInfo http;
    http.hasProtocolVersion = http.hasMethod = http.hasName = true;
    http.protocolVersion = kMcpModernVersion;
    http.name = "5";
    for (const auto& [method, key] : std::vector<std::pair<std::string, std::string>>{{"tools/call", "name"}, {"prompts/get", "name"}, {"resources/read", "uri"}}) {
        http.method = method;
        McpReply r;
        REQUIRE_NOTHROW(r = s.handle(modernRequest(3, method, {{key, 5}}).dump(), &http));
        CHECK(json::parse(r.body)["error"]["code"] == -32602);
        CHECK(call(s, request(4, method, {{key, json::array({1})}}))["error"]["code"] == -32602);
    }
    // Prompt arguments are checked against the prompt's declaration.
    CHECK(call(s, request(5, "prompts/get", {{"name", "greet"}}))["error"]["code"] == -32602);                              // required 'who' missing
    CHECK(call(s, request(6, "prompts/get", {{"name", "greet"}, {"arguments", {{"who", 5}}}}))["error"]["code"] == -32602); // not a string
    CHECK(call(s, request(7, "prompts/get", {{"name", "greet"}, {"arguments", {{"who", "Ann"}}}}))["result"]["messages"][0]["content"]["text"] == "hi Ann");
    // Nesting beyond the limit is refused before parsing (copying such a value would overflow the stack).
    const int before = b.calls;
    const std::string deep = R"({"jsonrpc":"2.0","id":8,"method":"tools/call","params":{"name":"echo","arguments":{"text":)" + std::string(100000, '[') + std::string(100000, ']') + "}}}";
    j = raw(deep, &status);
    CHECK(j["error"]["code"] == -32600);
    CHECK(status == 400);
    CHECK(b.calls == before);
    // Brackets inside strings do not count.
    CHECK(call(s, request(9, "tools/call", {{"name", "echo"}, {"arguments", {{"text", std::string(1000, '[') + "\\\"{"}}}}))["result"]["isError"] == false);
    CHECK(jsonNestingExceeds("[[[]]]", 2));
    CHECK(!jsonNestingExceeds("[[[]]]", 3));
    CHECK(!jsonNestingExceeds(R"(["[[[[", "\"[[[["])", 1));
}

TEST_CASE("REQ-MCP-008: a message that makes the dispatcher throw does not end the stdio session") {
    std::stringstream in, out;
    in << R"({"jsonrpc":"2.0","id":1,"method":"boom"})" << "\n" << R"({"jsonrpc":"2.0","id":2,"method":"ping"})" << "\n";
    FakeBackend b;
    McpServer s(&b);
    runMcpStdio(
        [&](const std::string& m, const McpHttpInfo* h) {
            if (m.find("boom") != std::string::npos) throw std::runtime_error("unexpected");
            return s.handle(m, h);
        },
        in, out);
    std::vector<json> replies;
    std::string line;
    while (std::getline(out, line)) replies.push_back(json::parse(line));
    REQUIRE(replies.size() == 2);
    CHECK(replies[0]["error"]["code"] == -32603);
    CHECK(replies[1]["id"] == 2);
}

TEST_CASE("REQ-MCP-009: Origin must be exactly scheme://host[:port]; deep graphs cook on HTTP threads") {
    CHECK(mcpOriginAllowed("http://localhost"));
    CHECK(mcpOriginAllowed("http://localhost:5173"));
    CHECK(mcpOriginAllowed("https://127.0.0.1:8443"));
    CHECK(mcpOriginAllowed("http://[::1]:3000"));
    for (const char* bad : {"http://localhost:80@evil.com", "http://localhost/@evil.com", "http://[::1]evil.com", "http://localhost:", "http://localhost:12ab",
                            "http://localhost.evil.com", "null", "file://", "http://localhost?x"})
        CHECK_MESSAGE(!mcpOriginAllowed(bad), bad);

    // A request handled on a connection thread can recurse as deep as the cook limit allows.
    Session session;
    SessionMcpBackend backend(&session);
    McpServer server(&backend);
    std::mutex mutex;
    McpHttpServer http([&](const std::string& m, const McpHttpInfo* h) {
        std::lock_guard<std::mutex> lock(mutex);
        return server.handle(m, h);
    });
    REQUIRE(http.start("127.0.0.1", 47930, 30));
    httplib::Client cli("127.0.0.1", http.port());
    cli.set_read_timeout(120);
    auto tool = [&](const std::string& name, json args) {
        auto res = cli.Post("/mcp", request(1, "tools/call", {{"name", name}, {"arguments", std::move(args)}}).dump(), "application/json");
        REQUIRE(res);
        REQUIRE(res->status == 200);
        return json::parse(res->body)["result"];
    };
    json ops = json::array({{{"op", "create"}, {"type", "geo.grid"}, {"name", "g"}}});
    const int n = 1900;
    for (int i = 0; i < n; ++i)
        ops.push_back({{"op", "create"}, {"type", "geo.transform"}, {"name", "t" + std::to_string(i)}, {"inputs", {{"0", i == 0 ? std::string("g") : "t" + std::to_string(i - 1)}}}});
    CHECK(tool("edit_graph", {{"operations", ops}})["isError"] == false);
    const json insp = tool("inspect_node", {{"node", "t" + std::to_string(n - 1)}});
    CHECK(insp["isError"] == false);
    CHECK(insp["structuredContent"]["output"]["points"] == 121);
    CHECK(tool("evaluate_expression", {{"expression", std::string(5000, '(') + "1" + std::string(5000, ')')}})["isError"] == true);
    for (const char* method : {"PUT", "PATCH"}) {
        auto res = std::string(method) == "PUT" ? cli.Put("/mcp", "{}", "application/json") : cli.Patch("/mcp", "{}", "application/json");
        REQUIRE(res);
        CHECK(res->status == 405);
        CHECK(res->get_header_value("Allow") == "POST");
    }
    http.stop();
}

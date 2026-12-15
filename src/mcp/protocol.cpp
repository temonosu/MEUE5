#include "mcp/protocol.h"

#include <algorithm>

namespace vfx {

const char* const kMcpModernVersion = "2026-07-28";

const std::vector<std::string>& mcpLegacyVersions() {
    static const std::vector<std::string> v = {"2025-11-25", "2025-06-18", "2025-03-26", "2024-11-05"};
    return v;
}

const std::vector<std::string>& mcpSupportedVersions() {
    static const std::vector<std::string> v = [] {
        std::vector<std::string> all = {kMcpModernVersion};
        for (const std::string& l : mcpLegacyVersions()) all.push_back(l);
        return all;
    }();
    return v;
}

namespace {

const char* kMetaVersion = "io.modelcontextprotocol/protocolVersion";
const char* kMetaClientCaps = "io.modelcontextprotocol/clientCapabilities";
const char* kMetaServerInfo = "io.modelcontextprotocol/serverInfo";

std::string base64Encode(const uint8_t* data, size_t n) {
    static const char* tbl = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((n + 2) / 3 * 4);
    for (size_t i = 0; i < n; i += 3) {
        const uint32_t b0 = data[i], b1 = i + 1 < n ? data[i + 1] : 0, b2 = i + 2 < n ? data[i + 2] : 0;
        const uint32_t v = (b0 << 16) | (b1 << 8) | b2;
        out += tbl[(v >> 18) & 63];
        out += tbl[(v >> 12) & 63];
        out += i + 1 < n ? tbl[(v >> 6) & 63] : '=';
        out += i + 2 < n ? tbl[v & 63] : '=';
    }
    return out;
}

std::string base64Decode(const std::string& in) {
    std::string out;
    uint32_t acc = 0;
    int bits = 0;
    for (char ch : in) {
        int v;
        if (ch >= 'A' && ch <= 'Z') v = ch - 'A';
        else if (ch >= 'a' && ch <= 'z') v = ch - 'a' + 26;
        else if (ch >= '0' && ch <= '9') v = ch - '0' + 52;
        else if (ch == '+' || ch == '-') v = 62;
        else if (ch == '/' || ch == '_') v = 63;
        else continue;
        acc = (acc << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out += (char)((acc >> bits) & 0xff);
        }
    }
    return out;
}

struct RpcError {
    int code;
    std::string message;
    json data;
    int httpStatus;
};

McpReply errorReply(const json& id, int code, const std::string& message, int httpStatus, json data = nullptr) {
    json err = {{"code", code}, {"message", message}};
    if (!data.is_null()) err["data"] = std::move(data);
    json msg = {{"jsonrpc", "2.0"}, {"id", id}, {"error", std::move(err)}};
    McpReply r;
    r.hasBody = true;
    r.body = msg.dump(-1, ' ', false, json::error_handler_t::replace);
    r.httpStatus = httpStatus;
    return r;
}

} // namespace

std::string mcpDecodeHeaderValue(const std::string& value) {
    const std::string prefix = "=?base64?", suffix = "?=";
    if (value.size() >= prefix.size() + suffix.size() && value.compare(0, prefix.size(), prefix) == 0 &&
        value.compare(value.size() - suffix.size(), suffix.size(), suffix) == 0)
        return base64Decode(value.substr(prefix.size(), value.size() - prefix.size() - suffix.size()));
    return value;
}

std::string mcpEncodeHeaderValue(const std::string& value) {
    bool plain = !value.empty() && value.front() != ' ' && value.back() != ' ' && value.rfind("=?base64?", 0) != 0;
    for (unsigned char c : value) plain = plain && c >= 0x20 && c < 0x7f;
    if (plain || value.empty()) return value;
    return "=?base64?" + base64Encode(reinterpret_cast<const uint8_t*>(value.data()), value.size()) + "?=";
}

McpReply McpServer::handle(const std::string& message, const McpHttpInfo* http) {
    json msg;
    if (jsonNestingExceeds(message, kMaxJsonNesting))
        return errorReply(nullptr, kMcpInvalidRequest, "Invalid Request: JSON is nested more than " + std::to_string(kMaxJsonNesting) + " levels deep", 400);
    try {
        msg = json::parse(message);
    } catch (const std::exception& e) {
        return errorReply(nullptr, kMcpParseError, std::string("Parse error: ") + e.what(), 400);
    }
    if (msg.is_array()) return errorReply(nullptr, kMcpInvalidRequest, "Batch requests are not supported: send one JSON-RPC message per line / POST", 400);
    if (!msg.is_object() || !msg.contains("jsonrpc") || !msg["jsonrpc"].is_string() || msg["jsonrpc"].get<std::string>() != "2.0") {
        json badId = nullptr; // echo the id when it is usable, so the client can match the error
        if (msg.is_object() && msg.contains("id") && (msg["id"].is_string() || msg["id"].is_number_integer())) badId = msg["id"];
        return errorReply(badId, kMcpInvalidRequest, "Invalid Request: expected a JSON-RPC 2.0 object (\"jsonrpc\": \"2.0\")", 400);
    }

    McpReply accepted;
    accepted.httpStatus = 202;
    if (!msg.contains("method")) return accepted; // a response from the client: nothing to do
    if (!msg["method"].is_string()) return errorReply(nullptr, kMcpInvalidRequest, "Invalid Request: method must be a string", 400);
    const std::string method = msg["method"].get<std::string>();
    if (!msg.contains("id")) return accepted; // notification (initialized, cancelled, ...): never answered

    const json id = msg["id"];
    if (!id.is_string() && !id.is_number_integer()) return errorReply(nullptr, kMcpInvalidRequest, "Invalid Request: id must be a string or an integer", 400);
    const json params = msg.contains("params") ? msg["params"] : json::object();
    if (!params.is_object()) return errorReply(id, kMcpInvalidParams, "Invalid params: expected an object", 400);

    // ------------------------------------------------------------ protocol era
    const json* meta = params.contains("_meta") && params["_meta"].is_object() ? &params["_meta"] : nullptr;
    const bool modern = meta && meta->contains(kMetaVersion);
    if (modern) {
        const json& v = (*meta)[kMetaVersion];
        const std::string requested = v.is_string() ? v.get<std::string>() : v.dump();
        if (requested != kMcpModernVersion) {
            // A stateless request that names an older revision cannot be served statelessly.
            return errorReply(id, kMcpUnsupportedVersion, "Unsupported protocol version", 400, {{"supported", mcpSupportedVersions()}, {"requested", requested}});
        }
        if (!meta->contains(kMetaClientCaps) || !(*meta)[kMetaClientCaps].is_object())
            return errorReply(id, kMcpInvalidParams, std::string("Invalid params: _meta is missing ") + kMetaClientCaps, 400);
        if (http) {
            if (!http->hasProtocolVersion || http->protocolVersion != requested)
                return errorReply(id, kMcpHeaderMismatch, "MCP-Protocol-Version header is missing or does not match _meta", 400);
            if (!http->hasMethod || http->method != method) return errorReply(id, kMcpHeaderMismatch, "Mcp-Method header is missing or does not match the request method", 400);
            std::string expected;
            bool needsName = false;
            // A missing or non-string name/uri is reported as invalid params by the method itself.
            const char* key = method == "tools/call" || method == "prompts/get" ? "name" : method == "resources/read" ? "uri" : nullptr;
            if (key && params.contains(key) && params[key].is_string()) {
                needsName = true;
                expected = params[key].get<std::string>();
            }
            if (needsName && (!http->hasName || mcpDecodeHeaderValue(http->name) != expected))
                return errorReply(id, kMcpHeaderMismatch, "Mcp-Name header is missing or does not match the request", 400);
        }
    }

    const json serverInfo = {{"name", backend_->serverName()}, {"title", backend_->serverTitle()}, {"version", backend_->serverVersion()}};
    // Wraps a result: modern results carry resultType (and cache hints for list-like results).
    auto reply = [&](json result, int ttlMs = -1) {
        if (modern) {
            result["resultType"] = "complete";
            if (ttlMs >= 0) {
                result["ttlMs"] = ttlMs;
                result["cacheScope"] = "public";
            }
            result["_meta"] = {{kMetaServerInfo, serverInfo}};
        }
        json out = {{"jsonrpc", "2.0"}, {"id", id}, {"result", std::move(result)}};
        McpReply r;
        r.hasBody = true;
        r.body = out.dump(-1, ' ', false, json::error_handler_t::replace);
        return r;
    };

    try {
        if (method == "server/discover") {
            if (!modern) return errorReply(id, kMcpInvalidParams, std::string("Invalid params: _meta is missing ") + kMetaVersion, 400);
            json result;
            result["supportedVersions"] = mcpSupportedVersions();
            result["capabilities"] = {{"tools", json::object()}, {"resources", json::object()}, {"prompts", json::object()}};
            result["instructions"] = backend_->instructions();
            return reply(std::move(result), 3600000);
        }
        if (method == "initialize") {
            const std::string requested = params.contains("protocolVersion") && params["protocolVersion"].is_string() ? params["protocolVersion"].get<std::string>() : std::string();
            const auto& legacy = mcpLegacyVersions();
            const std::string negotiated = std::find(legacy.begin(), legacy.end(), requested) != legacy.end() ? requested : legacy.front();
            json result;
            result["protocolVersion"] = negotiated;
            result["capabilities"] = {{"tools", {{"listChanged", false}}}, {"resources", {{"subscribe", false}, {"listChanged", false}}}, {"prompts", {{"listChanged", false}}}};
            result["serverInfo"] = serverInfo;
            result["instructions"] = backend_->instructions();
            return reply(std::move(result));
        }
        if (method == "ping") return reply(json::object());
        if (method == "logging/setLevel") return reply(json::object());

        if (method == "tools/list") {
            json tools = json::array();
            for (const McpToolInfo& t : backend_->tools()) {
                json e;
                e["name"] = t.name;
                e["title"] = t.title;
                e["description"] = t.description;
                e["inputSchema"] = t.inputSchema;
                e["annotations"] = {{"title", t.title}, {"readOnlyHint", t.readOnly}, {"destructiveHint", t.destructive}, {"idempotentHint", t.idempotent}, {"openWorldHint", false}};
                tools.push_back(std::move(e));
            }
            return reply({{"tools", std::move(tools)}}, 300000);
        }
        if (method == "tools/call") {
            if (!params.contains("name") || !params["name"].is_string()) return errorReply(id, kMcpInvalidParams, "Invalid params: tools/call requires a string 'name'", 400);
            const std::string name = params["name"].get<std::string>();
            const std::vector<McpToolInfo> tools = backend_->tools();
            if (std::none_of(tools.begin(), tools.end(), [&](const McpToolInfo& t) { return t.name == name; }))
                return errorReply(id, kMcpInvalidParams, "Unknown tool: " + name, modern ? 400 : 200);
            json arguments = params.contains("arguments") && !params["arguments"].is_null() ? params["arguments"] : json::object();
            json result;
            json content = json::array();
            if (!arguments.is_object()) {
                content.push_back({{"type", "text"}, {"text", "arguments must be a JSON object"}});
                result["isError"] = true;
            } else {
                McpToolResult r = backend_->callTool(name, arguments);
                std::string text = r.text;
                if (text.empty()) text = r.structured.is_null() ? std::string(r.isError ? "error" : "ok") : r.structured.dump(-1, ' ', false, json::error_handler_t::replace);
                content.push_back({{"type", "text"}, {"text", text}});
                for (const McpImage& img : r.images)
                    content.push_back({{"type", "image"}, {"data", base64Encode(img.bytes.data(), img.bytes.size())}, {"mimeType", img.mimeType}});
                if (!r.isError && r.structured.is_object()) result["structuredContent"] = r.structured;
                result["isError"] = r.isError;
            }
            result["content"] = std::move(content);
            return reply(std::move(result));
        }

        if (method == "resources/list") {
            json list = json::array();
            for (const McpResourceInfo& r : backend_->resources()) {
                json e = {{"uri", r.uri}, {"name", r.name}, {"mimeType", r.mimeType}};
                if (!r.title.empty()) e["title"] = r.title;
                if (!r.description.empty()) e["description"] = r.description;
                list.push_back(std::move(e));
            }
            return reply({{"resources", std::move(list)}}, 300000);
        }
        if (method == "resources/templates/list") return reply({{"resourceTemplates", json::array()}}, 300000);
        if (method == "resources/read") {
            if (!params.contains("uri") || !params["uri"].is_string()) return errorReply(id, kMcpInvalidParams, "Invalid params: resources/read requires a string 'uri'", 400);
            const std::string uri = params["uri"].get<std::string>();
            std::string text, mime;
            if (!backend_->readResource(uri, text, mime))
                return errorReply(id, modern ? kMcpInvalidParams : kMcpResourceNotFound, "Resource not found: " + uri, modern ? 400 : 200, {{"uri", uri}});
            return reply({{"contents", json::array({{{"uri", uri}, {"mimeType", mime}, {"text", text}}})}}, 0);
        }

        if (method == "prompts/list") {
            json list = json::array();
            for (const McpPromptInfo& p : backend_->prompts()) {
                json args = json::array();
                for (const McpPromptArg& a : p.arguments) args.push_back({{"name", a.name}, {"description", a.description}, {"required", a.required}});
                list.push_back({{"name", p.name}, {"title", p.title}, {"description", p.description}, {"arguments", std::move(args)}});
            }
            return reply({{"prompts", std::move(list)}}, 300000);
        }
        if (method == "prompts/get") {
            if (!params.contains("name") || !params["name"].is_string()) return errorReply(id, kMcpInvalidParams, "Invalid params: prompts/get requires a string 'name'", 400);
            json result;
            const json arguments = params.contains("arguments") && params["arguments"].is_object() ? params["arguments"] : json::object();
            for (const McpPromptInfo& p : backend_->prompts()) {
                if (p.name != params["name"].get<std::string>()) continue;
                for (const McpPromptArg& arg : p.arguments) {
                    const bool present = arguments.contains(arg.name);
                    if (present && !arguments[arg.name].is_string())
                        return errorReply(id, kMcpInvalidParams, "Invalid params: prompt argument '" + arg.name + "' must be a string", 400);
                    if (!present && arg.required) return errorReply(id, kMcpInvalidParams, "Invalid params: prompt '" + p.name + "' requires argument '" + arg.name + "'", 400);
                }
            }
            if (!backend_->getPrompt(params["name"].get<std::string>(), arguments, result))
                return errorReply(id, kMcpInvalidParams, "Unknown prompt: " + params["name"].get<std::string>(), modern ? 400 : 200);
            return reply(std::move(result));
        }
    } catch (const std::exception& e) {
        return errorReply(id, kMcpInternalError, std::string("Internal error: ") + e.what(), 500);
    }
    return errorReply(id, kMcpMethodNotFound, "Method not found: " + method, modern ? 404 : 200);
}

} // namespace vfx

// Model Context Protocol server core: JSON-RPC handling for both protocol eras.
//   - modern (2026-07-28): stateless, per-request _meta, server/discover, resultType / ttlMs / cacheScope
//   - legacy (2024-11-05 .. 2025-11-25): initialize handshake, ping
// The era is decided per request (a request carrying _meta protocolVersion is modern), so one endpoint
// serves both kinds of client. Transports are in transport.h. Contract: docs/spec/11-mcp.md.
#pragma once
#include "core/json.h"

#include <cstdint>
#include <string>
#include <vector>

namespace vfx {

struct McpToolInfo {
    std::string name, title, description;
    json inputSchema;
    bool readOnly = false, destructive = false, idempotent = false;
};

struct McpImage {
    std::string mimeType;
    std::vector<uint8_t> bytes;
};

struct McpToolResult {
    bool isError = false;
    std::string text;      // text block; for errors the message. Empty = serialised `structured`
    json structured;       // structuredContent (object), may be null
    std::vector<McpImage> images;
};

struct McpResourceInfo {
    std::string uri, name, title, description, mimeType;
};

struct McpPromptArg {
    std::string name, description;
    bool required = false;
};
struct McpPromptInfo {
    std::string name, title, description;
    std::vector<McpPromptArg> arguments;
};

// What the server exposes. Implemented by SessionMcpBackend (session_backend.h) and by test doubles.
class McpBackend {
public:
    virtual ~McpBackend() = default;
    virtual std::string serverName() const = 0;
    virtual std::string serverTitle() const = 0;
    virtual std::string serverVersion() const = 0;
    virtual std::string instructions() const = 0;
    virtual std::vector<McpToolInfo> tools() = 0;
    // Execution failures are reported through McpToolResult::isError, never by throwing.
    virtual McpToolResult callTool(const std::string& name, const json& arguments) = 0;
    virtual std::vector<McpResourceInfo> resources() = 0;
    virtual bool readResource(const std::string& uri, std::string& text, std::string& mimeType) = 0;
    virtual std::vector<McpPromptInfo> prompts() = 0;
    // Fills `result` with {"description": ..., "messages": [...]}. False when the prompt is unknown.
    virtual bool getPrompt(const std::string& name, const json& arguments, json& result) = 0;
};

// HTTP request headers relevant to MCP (Streamable HTTP transport).
struct McpHttpInfo {
    bool hasProtocolVersion = false, hasMethod = false, hasName = false;
    std::string protocolVersion, method, name;
};

struct McpReply {
    bool hasBody = false; // false: notification / response accepted, nothing to send (HTTP 202)
    std::string body;     // one JSON-RPC message, no newlines
    int httpStatus = 200;
};

extern const char* const kMcpModernVersion;               // "2026-07-28"
const std::vector<std::string>& mcpLegacyVersions();      // newest first
const std::vector<std::string>& mcpSupportedVersions();   // modern + legacy, newest first

// JSON-RPC / MCP error codes.
enum McpErrorCode : int {
    kMcpParseError = -32700,
    kMcpInvalidRequest = -32600,
    kMcpMethodNotFound = -32601,
    kMcpInvalidParams = -32602,
    kMcpInternalError = -32603,
    kMcpResourceNotFound = -32002,    // legacy only
    kMcpHeaderMismatch = -32020,
    kMcpMissingCapability = -32021,
    kMcpUnsupportedVersion = -32022,
};

class McpServer {
public:
    explicit McpServer(McpBackend* backend) : backend_(backend) {}
    // Handles one JSON-RPC message. `http` is null for stdio. Never throws.
    McpReply handle(const std::string& message, const McpHttpInfo* http = nullptr);

private:
    McpBackend* backend_;
};

// Decodes an Mcp-Name header value ("=?base64?...?=" form for non-ASCII names).
std::string mcpDecodeHeaderValue(const std::string& value);
// The inverse: plain for printable ASCII, "=?base64?...?=" for anything an HTTP header cannot carry.
std::string mcpEncodeHeaderValue(const std::string& value);

} // namespace vfx

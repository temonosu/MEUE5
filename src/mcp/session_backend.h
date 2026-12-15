// Exposes a Session through MCP: every session command is a tool, the built-in guides and the current
// graph are resources, and a few prompts describe the intended workflow. See docs/spec/11-mcp.md.
#pragma once
#include "mcp/protocol.h"
#include "session/session.h"

namespace vfx {

class SessionMcpBackend final : public McpBackend {
public:
    explicit SessionMcpBackend(Session* session) : session_(session) {}

    std::string serverName() const override;
    std::string serverTitle() const override;
    std::string serverVersion() const override;
    std::string instructions() const override;
    std::vector<McpToolInfo> tools() override;
    McpToolResult callTool(const std::string& name, const json& arguments) override;
    std::vector<McpResourceInfo> resources() override;
    bool readResource(const std::string& uri, std::string& text, std::string& mimeType) override;
    std::vector<McpPromptInfo> prompts() override;
    bool getPrompt(const std::string& name, const json& arguments, json& result) override;

private:
    Session* session_;
};

} // namespace vfx

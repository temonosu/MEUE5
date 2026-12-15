// MCP transports: stdio (newline-delimited JSON), Streamable HTTP (POST-only, JSON responses) and a
// stdio <-> HTTP bridge so that stdio-only clients can drive a running desktop app.
#pragma once
#include "mcp/protocol.h"

#include <functional>
#include <iosfwd>
#include <memory>
#include <string>

namespace vfx {

// Handles one message. The GUI supplies a dispatcher that hops to its main thread; headless servers
// call McpServer::handle under a mutex.
using McpDispatch = std::function<McpReply(const std::string& message, const McpHttpInfo* http)>;

// Reads one JSON-RPC message per line from `in` until EOF and writes one reply per line to `out`.
void runMcpStdio(const McpDispatch& dispatch, std::istream& in, std::ostream& out);

// Streamable HTTP endpoint on http://<host>:<port>/mcp. Binds to loopback by default and validates
// the Origin header (requests from non-local web origins get 403). GET and DELETE answer 405.
class McpHttpServer {
public:
    explicit McpHttpServer(McpDispatch dispatch);
    ~McpHttpServer();
    McpHttpServer(const McpHttpServer&) = delete;
    McpHttpServer& operator=(const McpHttpServer&) = delete;

    // Binds and starts serving on a background thread. When `port` is busy and portRange > 1 the next
    // ports are tried. Returns false and sets `error` when no port could be bound.
    bool start(const std::string& host, int port, int portRange = 1, std::string* error = nullptr);
    void stop();
    bool running() const;
    int port() const;
    std::string url() const; // "http://127.0.0.1:7801/mcp"

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// True for an Origin header value that names this machine (http://localhost:*, 127.0.0.1, [::1]).
bool mcpOriginAllowed(const std::string& origin);

// Forwards newline-delimited JSON-RPC from `in` to the HTTP endpoint `url` and prints the replies to
// `out`. Returns a process exit code.
int runMcpBridge(const std::string& url, std::istream& in, std::ostream& out);

constexpr int kMcpDefaultPort = 7801;

} // namespace vfx

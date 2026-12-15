// The in-process MCP server of the desktop app. The HTTP server runs on its own threads, but the
// Session belongs to the main thread: each request is queued, the main loop is woken with
// glfwPostEmptyEvent(), and the main thread executes the request at the start of the next frame and
// fulfils the waiting HTTP thread's promise.
#pragma once
#include "mcp/protocol.h"
#include "mcp/session_backend.h"
#include "mcp/transport.h"

#include <atomic>
#include <deque>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <string>

namespace vfx::app {

class McpHost {
public:
    explicit McpHost(Session* session);
    ~McpHost(); // stops the server safely
    McpHost(const McpHost&) = delete;
    McpHost& operator=(const McpHost&) = delete;

    // Binds 127.0.0.1:port (trying the next ports up to portRange). False + error when none is free.
    bool start(int port, int portRange, std::string* error);
    // Releases every waiting HTTP thread (they answer "shutting down"), then stops the server.
    void stop();
    bool running() const;
    std::string url() const;
    int port() const;
    const std::string& lastError() const { return error_; }

    // Main thread: executes queued requests. Returns the number handled.
    int pump();
    // Called from HTTP threads after a request has been queued (the GUI posts an empty event).
    std::function<void()> wake;

    uint64_t handledCount() const { return handled_; }
    bool hasPending();

private:
    struct Pending {
        std::string message;
        McpHttpInfo info;
        bool hasInfo = false;
        std::promise<McpReply> promise;
    };
    McpReply dispatch(const std::string& message, const McpHttpInfo* http);
    static McpReply shuttingDown(const std::string& message);

    SessionMcpBackend backend_;
    McpServer server_;
    std::unique_ptr<McpHttpServer> http_;
    std::mutex mutex_;
    std::deque<std::shared_ptr<Pending>> queue_;
    bool closing_ = false;
    std::atomic<uint64_t> handled_{0};
    std::string error_;
};

} // namespace vfx::app

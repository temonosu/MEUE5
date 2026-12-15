#include "app/mcp_host.h"

#include "core/json.h"

namespace vfx::app {

McpHost::McpHost(Session* session) : backend_(session), server_(&backend_) {}

McpHost::~McpHost() { stop(); }

bool McpHost::start(int port, int portRange, std::string* error) {
    stop();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        closing_ = false;
    }
    http_ = std::make_unique<McpHttpServer>([this](const std::string& msg, const McpHttpInfo* http) { return dispatch(msg, http); });
    std::string err;
    // McpHttpServer::start binds exclusively and skips busy ports itself.
    const bool ok = http_->start("127.0.0.1", port, portRange, &err);
    if (!ok) {
        http_.reset();
        error_ = err;
        if (error) *error = err;
        return false;
    }
    error_.clear();
    return true;
}

McpReply McpHost::shuttingDown(const std::string& message) {
    json id = nullptr;
    try {
        const json j = json::parse(message);
        if (j.is_object() && j.contains("id")) id = j["id"];
    } catch (const std::exception&) {
    }
    McpReply r;
    r.hasBody = true;
    r.httpStatus = 503;
    r.body = json{{"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", kMcpInternalError}, {"message", "VFXTool is shutting down"}}}}.dump();
    return r;
}

McpReply McpHost::dispatch(const std::string& message, const McpHttpInfo* http) {
    auto p = std::make_shared<Pending>();
    p->message = message;
    if (http) {
        p->info = *http;
        p->hasInfo = true;
    }
    std::future<McpReply> fut = p->promise.get_future();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closing_) return shuttingDown(message);
        queue_.push_back(p);
    }
    if (wake) wake();
    return fut.get(); // fulfilled by pump() on the main thread, or by stop()
}

bool McpHost::hasPending() {
    std::lock_guard<std::mutex> lock(mutex_);
    return !queue_.empty();
}

int McpHost::pump() {
    std::deque<std::shared_ptr<Pending>> work;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        work.swap(queue_);
    }
    for (auto& p : work) {
        McpReply reply;
        try {
            reply = server_.handle(p->message, p->hasInfo ? &p->info : nullptr);
        } catch (...) { // McpServer::handle never throws, but never leave a waiter behind
            reply = shuttingDown(p->message);
        }
        p->promise.set_value(std::move(reply));
        ++handled_;
    }
    return (int)work.size();
}

void McpHost::stop() {
    std::deque<std::shared_ptr<Pending>> abandoned;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        closing_ = true;
        abandoned.swap(queue_);
    }
    for (auto& p : abandoned) p->promise.set_value(shuttingDown(p->message));
    if (http_) {
        http_->stop(); // joins the listener; handlers that are still running return immediately now
        http_.reset();
    }
}

bool McpHost::running() const { return http_ && http_->running(); }
std::string McpHost::url() const { return http_ ? http_->url() : std::string(); }
int McpHost::port() const { return http_ ? http_->port() : 0; }

} // namespace vfx::app

#include "mcp/transport.h"

#include <httplib.h>

#include <atomic>
#include <exception>
#include <functional>
#include <iostream>
#include <thread>

#ifdef _WIN32
#include <process.h>
#else
#include <pthread.h>
#endif

namespace vfx {

void runMcpStdio(const McpDispatch& dispatch, std::istream& in, std::ostream& out) {
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.find_first_not_of(" \t") == std::string::npos) continue;
        McpReply reply;
        try {
            reply = dispatch(line, nullptr);
        } catch (const std::exception&) {
            // Never let one message end the session: the client would lose every later request.
            reply.hasBody = true;
            reply.body = R"({"jsonrpc":"2.0","id":null,"error":{"code":-32603,"message":"Internal error"}})";
        }
        if (reply.hasBody) {
            out << reply.body << '\n';
            out.flush();
        }
    }
}

bool mcpOriginAllowed(const std::string& origin) {
    if (origin.empty()) return true;
    std::string rest;
    if (origin.rfind("http://", 0) == 0) rest = origin.substr(7);
    else if (origin.rfind("https://", 0) == 0) rest = origin.substr(8);
    else return false; // "null", file:, extension schemes...
    // An Origin is scheme://host[:port] and nothing else (no userinfo, path or query).
    std::string host = rest, tail;
    if (!host.empty() && host[0] == '[') { // IPv6 literal
        const size_t close = host.find(']');
        if (close == std::string::npos) return false;
        tail = host.substr(close + 1);
        host = host.substr(0, close + 1);
    } else if (const size_t colon = host.find(':'); colon != std::string::npos) {
        tail = host.substr(colon);
        host = host.substr(0, colon);
    }
    if (!tail.empty()) {
        if (tail[0] != ':' || tail.size() < 2 || tail.size() > 6) return false;
        for (size_t k = 1; k < tail.size(); ++k)
            if (tail[k] < '0' || tail[k] > '9') return false;
    }
    return host == "localhost" || host == "127.0.0.1" || host == "[::1]";
}

struct McpHttpServer::Impl {
    McpDispatch dispatch;
    httplib::Server server;
    std::thread thread;
    std::string host;
    int port = 0;
    std::atomic<bool> running{false};
};

namespace {

void exclusivePort(socket_t sock) {
    int on = 1;
#ifdef _WIN32
    ::setsockopt(sock, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&on), sizeof on);
#else
    ::setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
#endif
}

// True when every address of host:port can be bound right now. cpp-httplib retires a Server after
// one failed bind, so busy ports are skipped before the server is asked to bind.
bool portAvailable(const std::string& host, int port) {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;
    addrinfo* list = nullptr;
    if (::getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &list) != 0 || !list) return false;
    bool ok = true;
    for (addrinfo* ai = list; ai && ok; ai = ai->ai_next) {
        const socket_t s = ::socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (s == INVALID_SOCKET) { ok = false; break; }
        exclusivePort(s);
        ok = ::bind(s, ai->ai_addr, static_cast<socklen_t>(ai->ai_addrlen)) == 0;
        httplib::detail::close_socket(s);
    }
    ::freeaddrinfo(list);
    return ok;
}

// Runs fn on a fresh thread with a 64 MB stack and waits for it; exceptions are passed on.
void runOnLargeStack(const std::function<void()>& fn) {
    struct Job {
        const std::function<void()>* fn;
        std::exception_ptr error;
    } job{&fn, nullptr};
    constexpr size_t kStack = 64u << 20;
#ifdef _WIN32
    auto entry = [](void* p) -> unsigned {
        Job* j = static_cast<Job*>(p);
        try { (*j->fn)(); } catch (...) { j->error = std::current_exception(); }
        return 0;
    };
    unsigned (__stdcall* start)(void*) = entry;
    const uintptr_t th = _beginthreadex(nullptr, (unsigned)kStack, start, &job, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    if (!th) { fn(); return; }
    WaitForSingleObject(reinterpret_cast<HANDLE>(th), INFINITE);
    CloseHandle(reinterpret_cast<HANDLE>(th));
#else
    auto entry = [](void* p) -> void* {
        Job* j = static_cast<Job*>(p);
        try { (*j->fn)(); } catch (...) { j->error = std::current_exception(); }
        return nullptr;
    };
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, kStack);
    pthread_t th;
    const int rc = pthread_create(&th, &attr, entry, &job);
    pthread_attr_destroy(&attr);
    if (rc != 0) { fn(); return; }
    pthread_join(th, nullptr);
#endif
    if (job.error) std::rethrow_exception(job.error);
}

} // namespace

McpHttpServer::McpHttpServer(McpDispatch dispatch) : impl_(std::make_unique<Impl>()) {
    impl_->dispatch = std::move(dispatch);
    httplib::Server& svr = impl_->server;
    // One process per port. The library default is SO_REUSEPORT, which lets a second server bind a
    // busy port and take a share of the first one's requests instead of failing over to the next port.
    svr.set_socket_options(exclusivePort);
    auto rejectOrigin = [](const httplib::Request& req, httplib::Response& res) {
        if (!req.has_header("Origin") || mcpOriginAllowed(req.get_header_value("Origin"))) return false;
        res.status = 403;
        res.set_content(R"({"jsonrpc":"2.0","id":null,"error":{"code":-32600,"message":"Forbidden: Origin not allowed"}})", "application/json");
        return true;
    };
    svr.Post("/mcp", [this, rejectOrigin](const httplib::Request& req, httplib::Response& res) {
        if (rejectOrigin(req, res)) return;
        McpHttpInfo info;
        if ((info.hasProtocolVersion = req.has_header("MCP-Protocol-Version"))) info.protocolVersion = req.get_header_value("MCP-Protocol-Version");
        if ((info.hasMethod = req.has_header("Mcp-Method"))) info.method = req.get_header_value("Mcp-Method");
        if ((info.hasName = req.has_header("Mcp-Name"))) info.name = req.get_header_value("Mcp-Name");
        McpReply reply;
        try {
            // Connection threads have a small stack; cooking a deep graph recurses once per node.
            runOnLargeStack([&] { reply = impl_->dispatch(req.body, &info); });
        } catch (const std::exception&) {
            res.status = 500;
            res.set_content(std::string(R"({"jsonrpc":"2.0","id":null,"error":{"code":-32603,"message":"Internal error"}})"), "application/json");
            return;
        }
        if (!reply.hasBody) {
            res.status = 202;
            return;
        }
        res.status = reply.httpStatus;
        res.set_content(reply.body, "application/json");
    });
    auto notAllowed = [](const httplib::Request&, httplib::Response& res) {
        res.status = 405;
        res.set_header("Allow", "POST");
        res.set_content(R"({"jsonrpc":"2.0","id":null,"error":{"code":-32600,"message":"Method Not Allowed: this endpoint accepts POST only"}})", "application/json");
    };
    svr.Get("/mcp", notAllowed);
    svr.Delete("/mcp", notAllowed);
    svr.Put("/mcp", notAllowed);
    svr.Patch("/mcp", notAllowed);
    svr.Options("/mcp", notAllowed);
    svr.Get("/health", [](const httplib::Request&, httplib::Response& res) { res.set_content(R"({"status":"ok","server":"vfxtool"})", "application/json"); });
    svr.set_payload_max_length(16 * 1024 * 1024);
}

McpHttpServer::~McpHttpServer() { stop(); }

bool McpHttpServer::start(const std::string& host, int port, int portRange, std::string* error) {
    stop();
    for (int k = 0; k < std::max(1, portRange); ++k) {
        if (!portAvailable(host, port + k)) continue;
        if (impl_->server.bind_to_port(host, port + k)) {
            impl_->host = host;
            impl_->port = port + k;
            impl_->running = true;
            impl_->thread = std::thread([this] {
                impl_->server.listen_after_bind();
                impl_->running = false;
            });
            impl_->server.wait_until_ready();
            return true;
        }
    }
    if (error) *error = "cannot bind " + host + ":" + std::to_string(port) + (portRange > 1 ? " (or the next " + std::to_string(portRange - 1) + " ports)" : "");
    return false;
}

void McpHttpServer::stop() {
    if (impl_->thread.joinable()) {
        impl_->server.stop();
        impl_->thread.join();
    }
    impl_->running = false;
}

bool McpHttpServer::running() const { return impl_->running; }
int McpHttpServer::port() const { return impl_->port; }
std::string McpHttpServer::url() const { return "http://" + impl_->host + ":" + std::to_string(impl_->port) + "/mcp"; }

int runMcpBridge(const std::string& url, std::istream& in, std::ostream& out) {
    // Split "http://host:port/path".
    std::string rest = url;
    if (rest.rfind("http://", 0) == 0) rest = rest.substr(7);
    else {
        std::cerr << "vfxtool: --connect expects an http:// URL (got '" << url << "')\n";
        return 2;
    }
    const size_t slash = rest.find('/');
    const std::string hostPort = rest.substr(0, slash);
    const std::string path = slash == std::string::npos ? "/mcp" : rest.substr(slash);
    const size_t colon = hostPort.rfind(':');
    const std::string host = colon == std::string::npos ? hostPort : hostPort.substr(0, colon);
    const int port = colon == std::string::npos ? 80 : std::atoi(hostPort.substr(colon + 1).c_str());

    httplib::Client client(host, port);
    client.set_read_timeout(600, 0); // cooks and exports can take a while
    client.set_connection_timeout(3, 0);
    client.set_keep_alive(true);

    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.find_first_not_of(" \t") == std::string::npos) continue;
        httplib::Headers headers = {{"Accept", "application/json, text/event-stream"}};
        json id = nullptr;
        bool isRequest = false;
        try {
            const json msg = json::parse(line);
            if (msg.is_object()) {
                isRequest = msg.contains("id") && msg.contains("method");
                if (msg.contains("id")) id = msg["id"];
                if (msg.contains("method") && msg["method"].is_string()) {
                    const std::string method = msg["method"].get<std::string>();
                    headers.emplace("Mcp-Method", method);
                    if (msg.contains("params") && msg["params"].is_object()) {
                        const json& p = msg["params"];
                        if (p.contains("_meta") && p["_meta"].is_object() && p["_meta"].contains("io.modelcontextprotocol/protocolVersion") &&
                            p["_meta"]["io.modelcontextprotocol/protocolVersion"].is_string())
                            headers.emplace("MCP-Protocol-Version", p["_meta"]["io.modelcontextprotocol/protocolVersion"].get<std::string>());
                        const char* key = method == "resources/read" ? "uri" : "name";
                        if ((method == "tools/call" || method == "prompts/get" || method == "resources/read") && p.contains(key) && p[key].is_string())
                            headers.emplace("Mcp-Name", mcpEncodeHeaderValue(p[key].get<std::string>()));
                    }
                }
            }
        } catch (const std::exception&) {
            // Forward unparsable input as is; the server answers with a parse error.
            isRequest = true;
        }
        auto res = client.Post(path, headers, line, "application/json");
        if (!res) {
            if (isRequest) {
                const json err = {{"jsonrpc", "2.0"},
                                  {"id", id},
                                  {"error", {{"code", -32603}, {"message", "Cannot reach VFXTool at " + url + ". Start the VFXTool app (or 'vfxtool-cli mcp --http') and retry."}}}};
                out << err.dump() << '\n';
                out.flush();
            }
            continue;
        }
        if (res->status == 202 || res->body.empty()) continue;
        std::string body = res->body;
        for (char& ch : body)
            if (ch == '\n' || ch == '\r') ch = ' ';
        out << body << '\n';
        out.flush();
    }
    return 0;
}

} // namespace vfx

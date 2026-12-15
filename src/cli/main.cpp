// vfxtool-cli: headless front end. Runs the MCP server (stdio / HTTP / bridge), executes single
// commands, exports projects and dumps the node catalogue. See docs/spec/11-mcp.md §CLI.
#include "core/version.h"
#include "mcp/session_backend.h"
#include "mcp/transport.h"
#include "session/session.h"

#include "render/render.h"

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <sstream>
#include <thread>

using namespace vfx;

namespace {

const char* kUsage = R"(vfxtool-cli )" VFX_VERSION R"( - procedural VFX authoring for Unreal Engine 5 (headless)

Usage:
  vfxtool-cli mcp [--stdio]                 MCP server on stdin/stdout (for Claude Code, Claude Desktop, Cursor, ...)
  vfxtool-cli mcp --http [--port N]         MCP server on http://127.0.0.1:N/mcp (default 7801)
  vfxtool-cli mcp --connect URL             stdio <-> HTTP bridge to a running VFXTool app
  vfxtool-cli call <command> ['<json>']     run one command (same names as the MCP tools) and print the result
  vfxtool-cli batch <script.json|->         run [{"command": ..., "args": {...}}, ...] in one session
  vfxtool-cli export <project> [--dir D]    run the export nodes of a project
  vfxtool-cli render <project> --node N --out file.png [--frame F] [--size S]
  vfxtool-cli nodes [--json|--markdown]     list node types
  vfxtool-cli commands [--json]             list commands / MCP tools
  vfxtool-cli recipes                       list effect recipes
  vfxtool-cli assets [--json]               list reusable assets (asset.<name> node types) and where they come from
  vfxtool-cli version

Common options:
  --project FILE   open a project first (mcp, call, batch); with --save a missing file starts a new project
  --save           save the project after 'call' / 'batch'
  --image FILE     write the first image returned by 'call' to FILE
  --renderer R     cpu (default), gpu or auto; also read from the VFXTOOL_RENDERER environment variable
  --keep-going     batch: continue after a failing command
)";

struct Args {
    std::vector<std::string> positional;
    std::vector<std::pair<std::string, std::string>> options;
    bool has(const std::string& k) const {
        for (const auto& o : options)
            if (o.first == k) return true;
        return false;
    }
    std::string get(const std::string& k, const std::string& def = {}) const {
        for (const auto& o : options)
            if (o.first == k) return o.second;
        return def;
    }
};

Args parseArgs(int argc, char** argv, int first) {
    static const char* flags[] = {"--stdio", "--http", "--json", "--markdown", "--save", "--help", "--keep-going"};
    Args a;
    for (int i = first; i < argc; ++i) {
        const std::string s = argv[i];
        if (s.rfind("--", 0) == 0) {
            bool isFlag = false;
            for (const char* f : flags) isFlag = isFlag || s == f;
            const size_t eq = s.find('=');
            if (eq != std::string::npos) a.options.emplace_back(s.substr(0, eq), s.substr(eq + 1));
            else if (isFlag || i + 1 >= argc) a.options.emplace_back(s, "");
            else a.options.emplace_back(s, argv[++i]);
        } else a.positional.push_back(s);
    }
    return a;
}

std::string readAll(const std::string& path) {
    std::stringstream ss;
    if (path == "-") ss << std::cin.rdbuf();
    else {
        std::ifstream in(path, std::ios::binary);
        if (!in) throw std::runtime_error("cannot read '" + path + "'");
        ss << in.rdbuf();
    }
    return ss.str();
}

// Opens --project when given. With --save a missing file is allowed: the session starts empty and
// is written to that path afterwards. Returns the absolute save path (empty when not saving).
std::string openForEdit(Session& session, const Args& a) {
    if (!a.has("--project")) {
        if (a.has("--save")) throw std::runtime_error("--save needs --project FILE");
        return {};
    }
    const std::filesystem::path path = std::filesystem::absolute(a.get("--project"));
    if (std::filesystem::exists(path)) session.openProject(path.string());
    else if (!a.has("--save")) throw std::runtime_error("project '" + path.string() + "' does not exist");
    return a.has("--save") ? path.string() : std::string();
}

std::atomic<bool> gStop{false};
void onSignal(int) { gStop = true; }

int cmdMcp(const Args& a) {
    if (a.has("--connect")) return runMcpBridge(a.get("--connect"), std::cin, std::cout);
    Session session;
    if (a.has("--project")) session.openProject(a.get("--project"));

    SessionMcpBackend backend(&session);
    McpServer server(&backend);
    std::mutex mutex;
    McpDispatch dispatch = [&](const std::string& msg, const McpHttpInfo* http) {
        std::lock_guard<std::mutex> lock(mutex);
        return server.handle(msg, http);
    };
    if (a.has("--http")) {
        McpHttpServer http(dispatch);
        std::string err;
        int port = kMcpDefaultPort;
        if (a.has("--port")) {
            const std::string text = a.get("--port");
            char* end = nullptr;
            const long v = std::strtol(text.c_str(), &end, 10);
            if (text.empty() || *end != '\0' || v < 1 || v > 65535) {
                std::cerr << "vfxtool-cli: --port must be a number between 1 and 65535 (got '" << text << "')\n";
                return 2;
            }
            port = (int)v;
        }
        if (!http.start(a.get("--host", "127.0.0.1"), port, 1, &err)) {
            std::cerr << "vfxtool-cli: " << err << "\n";
            return 1;
        }
        std::cerr << "VFXTool MCP server listening on " << http.url() << " (Ctrl+C to stop)\n";
        std::signal(SIGINT, onSignal);
        std::signal(SIGTERM, onSignal);
        while (!gStop && http.running()) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        http.stop();
        return 0;
    }
    std::ios::sync_with_stdio(false);
    runMcpStdio(dispatch, std::cin, std::cout);
    return 0;
}

int cmdCall(const Args& a) {
    if (a.positional.empty()) {
        std::cerr << "usage: vfxtool-cli call <command> ['<json arguments>' | @file.json]\n";
        return 2;
    }
    Session session;
    const std::string savePath = openForEdit(session, a);
    json args = json::object();
    if (a.positional.size() > 1) {
        const std::string& text = a.positional[1];
        args = json::parse(!text.empty() && text[0] == '@' ? readAll(text.substr(1)) : text);
    }
    CommandResult res = session.execute(a.positional[0], args, "cli");
    if (!res.text.empty()) std::cout << res.text << "\n";
    else std::cout << res.data.dump(2) << "\n";
    if (a.has("--image") && !res.images.empty()) {
        std::ofstream out(a.get("--image"), std::ios::binary);
        out.write((const char*)res.images[0].bytes.data(), (std::streamsize)res.images[0].bytes.size());
    }
    if (!savePath.empty()) session.saveProject(savePath);
    return 0;
}

// Runs a JSON array of {"command", "args"} in one session and prints one result object per step.
int cmdBatch(const Args& a) {
    if (a.positional.empty()) {
        std::cerr << "usage: vfxtool-cli batch <script.json | -> [--project FILE] [--save] [--keep-going]\n";
        return 2;
    }
    const json script = json::parse(readAll(a.positional[0]));
    if (!script.is_array()) throw std::runtime_error("the batch script must be a JSON array of {\"command\", \"args\"} objects");
    Session session;
    const std::string savePath = openForEdit(session, a);
    json results = json::array();
    bool failed = false;
    for (const json& step : script) {
        const std::string command = step.is_object() ? step.value("command", std::string()) : std::string();
        json entry = {{"command", command}};
        try {
            if (command.empty()) throw CommandError("each step needs a \"command\"");
            CommandResult res = session.execute(command, step.value("args", json::object()), "cli");
            if (!res.text.empty()) entry["text"] = res.text;
            else entry["result"] = std::move(res.data);
        } catch (const std::exception& e) {
            entry["error"] = e.what();
            failed = true;
        }
        results.push_back(std::move(entry));
        if (failed && !a.has("--keep-going")) break;
    }
    std::cout << results.dump(2) << "\n";
    if (!savePath.empty() && (!failed || a.has("--keep-going"))) session.saveProject(savePath);
    return failed ? 1 : 0;
}

int cmdExport(const Args& a) {
    if (a.positional.empty()) {
        std::cerr << "usage: vfxtool-cli export <project> [--dir D] [--frame F]\n";
        return 2;
    }
    Session session;
    session.openProject(a.positional[0]);
    const double frame = a.has("--frame") ? std::atof(a.get("--frame").c_str()) : session.frame();
    const json result = session.exportAssets({}, a.get("--dir"), frame, [](float f, const std::string& msg) { std::cerr << "[" << (int)(f * 100) << "%] " << msg << "\n"; });
    std::cout << result.dump(2) << "\n";
    return 0;
}

int cmdRender(const Args& a) {
    if (a.positional.empty() || !a.has("--out")) {
        std::cerr << "usage: vfxtool-cli render <project> --node N --out file.png [--frame F] [--size S]\n";
        return 2;
    }
    Session session;
    session.openProject(a.positional[0]);
    json args = {{"save_path", a.get("--out")}};
    if (a.has("--node")) args["node"] = a.get("--node");
    if (a.has("--frame")) args["frame"] = std::atof(a.get("--frame").c_str());
    if (a.has("--size")) args["size"] = std::atoi(a.get("--size").c_str());
    const json result = session.execute("render_preview", args, "cli").data;
    std::cout << result.dump(2) << "\n";
    if (result.contains("renderer_note")) std::cerr << "vfxtool-cli: " << result["renderer_note"].get<std::string>() << "\n";
    return 0;
}

// Lists the assets of the asset library (and of --project): name, source, ports and description.
int cmdAssets(const Args& a) {
    Session session;
    if (a.has("--project")) session.openProject(a.get("--project"));
    const json result = session.execute("list_assets", json::object(), "cli").data;
    if (a.has("--json")) {
        std::cout << result.dump(2) << "\n";
        return 0;
    }
    for (const json& e : result["assets"])
        std::cout << e.value("type", std::string()) << "\t" << e.value("source", std::string()) << "\t" << e.value("version", std::string()) << "\t"
                  << e.value("description", std::string()) << "\n";
    for (const json& p : result["problems"]) std::cerr << "vfxtool-cli: " << p.value("path", std::string()) << ": " << p.value("error", std::string()) << "\n";
    std::cerr << result["assets"].size() << " assets\n";
    return 0;
}

int cmdNodes(const Args& a) {
    const auto all = NodeRegistry::instance().all();
    if (a.has("--json")) {
        json types = json::array();
        for (const NodeTypeDef* d : all) types.push_back(d->toJson());
        std::cout << json({{"count", all.size()}, {"types", std::move(types)}}).dump(2) << "\n";
    } else if (a.has("--markdown")) {
        std::string category;
        for (const NodeTypeDef* d : all) {
            std::cout << "### `" << d->name << "` — " << d->label << "\n\n" << d->description << "\n\n";
            if (!d->params.empty()) {
                std::cout << "| parameter | type | default | help |\n|---|---|---|---|\n";
                for (const ParamDef& p : d->params)
                    std::cout << "| `" << p.name << "` | " << paramTypeName(p.type) << " | `" << paramToJson(p, paramDefault(p)).dump() << "` | " << p.help << " |\n";
                std::cout << "\n";
            }
        }
    } else {
        for (const NodeTypeDef* d : all) std::cout << d->name << "\t" << d->category << "\t" << d->description << "\n";
        std::cerr << all.size() << " node types\n";
    }
    return 0;
}

int cmdCommands(const Args& a) {
    if (a.has("--json")) {
        json list = json::array();
        for (const CommandDef& c : Session::commands())
            list.push_back({{"name", c.name}, {"title", c.title}, {"description", c.description}, {"inputSchema", c.inputSchema}, {"readOnly", c.readOnly}});
        std::cout << list.dump(2) << "\n";
    } else {
        for (const CommandDef& c : Session::commands()) std::cout << c.name << "\t" << c.title << "\n";
    }
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::cout << kUsage;
        return 0;
    }
    const std::string cmd = argv[1];
    const Args a = parseArgs(argc, argv, 2);
    // Renderer: --renderer beats VFXTOOL_RENDERER; the default is the CPU renderer.
    {
        std::string choice = a.has("--renderer") ? a.get("--renderer") : std::string();
        if (choice.empty())
            if (const char* env = std::getenv("VFXTOOL_RENDERER")) choice = env;
        if (!choice.empty()) {
            RenderBackend rb;
            if (!parseRenderBackend(choice, rb)) {
                std::cerr << "vfxtool-cli: --renderer must be cpu, gpu or auto (got '" << choice << "')\n";
                return 2;
            }
            setRenderBackend(rb);
        }
    }
    try {
        if (cmd == "mcp") return cmdMcp(a);
        if (cmd == "call") return cmdCall(a);
        if (cmd == "batch") return cmdBatch(a);
        if (cmd == "export") return cmdExport(a);
        if (cmd == "render") return cmdRender(a);
        if (cmd == "nodes") return cmdNodes(a);
        if (cmd == "commands") return cmdCommands(a);
        if (cmd == "assets") return cmdAssets(a);
        if (cmd == "recipes") {
            for (const RecipeInfo& r : Session::recipes()) std::cout << r.name << "\t" << r.title << "\t" << r.description << "\n";
            return 0;
        }
        if (cmd == "version" || cmd == "--version") {
            std::cout << VFX_PRODUCT_NAME << " " << VFX_VERSION << "\n";
            return 0;
        }
        if (cmd == "help" || cmd == "--help" || cmd == "-h") {
            std::cout << kUsage;
            return 0;
        }
        std::cerr << "vfxtool-cli: unknown command '" << cmd << "'\n\n" << kUsage;
        return 2;
    } catch (const std::exception& e) {
        std::cerr << "vfxtool-cli: " << e.what() << "\n";
        return 1;
    }
}

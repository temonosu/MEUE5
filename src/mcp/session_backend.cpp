#include "mcp/session_backend.h"

#include "core/version.h"

namespace vfx {

std::string SessionMcpBackend::serverName() const { return "vfxtool"; }
std::string SessionMcpBackend::serverTitle() const { return VFX_PRODUCT_NAME; }
std::string SessionMcpBackend::serverVersion() const { return VFX_VERSION; }
std::string SessionMcpBackend::instructions() const { return Session::serverInstructions(); }

std::vector<McpToolInfo> SessionMcpBackend::tools() {
    std::vector<McpToolInfo> out;
    for (const CommandDef& c : Session::commands()) {
        McpToolInfo t;
        t.name = c.name;
        t.title = c.title;
        t.description = c.description;
        t.inputSchema = c.inputSchema;
        t.readOnly = c.readOnly;
        t.destructive = c.destructive;
        t.idempotent = c.idempotent;
        out.push_back(std::move(t));
    }
    return out;
}

McpToolResult SessionMcpBackend::callTool(const std::string& name, const json& arguments) {
    McpToolResult r;
    try {
        CommandResult res = session_->execute(name, arguments, "mcp");
        r.structured = std::move(res.data);
        r.text = std::move(res.text);
        for (CommandImage& img : res.images) r.images.push_back({img.mimeType, std::move(img.bytes)});
    } catch (const std::exception& e) {
        r.isError = true;
        r.text = e.what();
    }
    return r;
}

std::vector<McpResourceInfo> SessionMcpBackend::resources() {
    std::vector<McpResourceInfo> out;
    for (const auto& [topic, title] : Session::guideTopics())
        out.push_back({"vfxtool://guide/" + topic, "guide-" + topic, title, "Built-in VFXTool guide: " + title, "text/markdown"});
    out.push_back({"vfxtool://project/graph", "project-graph", "Current node graph", "The node graph of the open project as JSON (same as the get_graph tool).", "application/json"});
    out.push_back({"vfxtool://node-types", "node-types", "Node type catalogue", "Every node type with ports and parameters as JSON.", "application/json"});
    return out;
}

bool SessionMcpBackend::readResource(const std::string& uri, std::string& text, std::string& mimeType) {
    const std::string guidePrefix = "vfxtool://guide/";
    if (uri.compare(0, guidePrefix.size(), guidePrefix) == 0) {
        try {
            text = Session::guide(uri.substr(guidePrefix.size()));
        } catch (const std::exception&) {
            return false;
        }
        mimeType = "text/markdown";
        return true;
    }
    if (uri == "vfxtool://project/graph") {
        try {
            text = session_->execute("get_graph", json::object(), "mcp").data.dump(2);
        } catch (const std::exception& e) {
            text = json({{"error", e.what()}}).dump();
        }
        mimeType = "application/json";
        return true;
    }
    if (uri == "vfxtool://node-types") {
        json types = json::array();
        for (const NodeTypeDef* d : NodeRegistry::instance().all()) types.push_back(d->toJson());
        // Assets are node types too (asset.<name>); they come from the asset library, not the registry.
        try {
            const json listed = session_->execute("list_node_types", {{"category", "asset"}}, "mcp").data;
            json names = json::array();
            for (const json& t : listed["types"]) names.push_back(t["type"]);
            if (!names.empty()) {
                json described = session_->execute("describe_node_type", {{"types", std::move(names)}}, "mcp").data;
                for (json& t : described["types"]) types.push_back(std::move(t));
            }
        } catch (const std::exception&) {
            // the catalogue of built-in types is still useful without them
        }
        text = json({{"types", std::move(types)}}).dump();
        mimeType = "application/json";
        return true;
    }
    return false;
}

std::vector<McpPromptInfo> SessionMcpBackend::prompts() {
    return {
        {"create_effect", "Create a VFX asset", "Guides the assistant through building and exporting a UE5 VFX asset from a description.",
         {{"description", "What effect or asset to create (e.g. 'looping stylised fire flipbook, 8x8').", true}}},
        {"review_graph", "Review the current graph", "Asks the assistant to inspect the open project, explain it and suggest improvements.", {}},
    };
}

bool SessionMcpBackend::getPrompt(const std::string& name, const json& arguments, json& result) {
    auto userMessage = [](const std::string& text) { return json::array({{{"role", "user"}, {"content", {{"type", "text"}, {"text", text}}}}}); };
    if (name == "create_effect") {
        const std::string what = arguments.value("description", std::string("a VFX asset"));
        result["description"] = "Create a UE5 VFX asset with VFXTool";
        result["messages"] = userMessage(
            "Create this VFX asset for Unreal Engine 5 using the VFXTool tools: " + what +
            "\n\nProcess:\n1. Read get_guide (overview, then workflows) and check list_recipes for a close starting point.\n"
            "2. Look up the node types you need with list_node_types / describe_node_type. If the effect needs hand-drawn or ornate motifs "
            "(magic circles, runes, emblems, decals) and you have an image-generation tool, generate and save the image, then bring it in with img.load.\n"
            "3. Build the network with edit_graph, then verify with inspect_node and render_preview "
            "(use frames for a contact sheet when it is animated, tile: 2 for tiling textures).\n"
            "4. Iterate on parameters until it looks right; explain the key parameters I can tweak.\n"
            "5. Add out.* nodes, run export_assets and tell me how to import the result into Unreal.");
        return true;
    }
    if (name == "review_graph") {
        result["description"] = "Review the open VFXTool project";
        result["messages"] = userMessage(
            "Inspect the open VFXTool project with get_project and get_graph, cook the display node and the export nodes with inspect_node, "
            "look at them with render_preview, then explain what the network does, point out errors or wasteful steps, and suggest improvements.");
        return true;
    }
    return false;
}

} // namespace vfx

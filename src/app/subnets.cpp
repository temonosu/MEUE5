// Subnets, loops and assets in the GUI (REQ-GUI-016..018, docs/spec/16-subnets-assets-loops.md):
// navigating into containers, the breadcrumb bar, the loop iteration selector, container editing through
// the session commands, the Assets panel and the Save as Asset dialog.
#include "app/app.h"

#include <imgui.h>
#include <imgui_internal.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <cmath>
#include <map>

namespace vfx::app {

// ---------------------------------------------------------------- the graph being viewed

Graph& App::viewGraph() {
    Graph* g = &session_.graph();
    for (NodeId id : viewPath_) {
        Node* n = g->find(id);
        if (!n || !n->sub) break; // (validateViewPath() trims the path at the start of every frame)
        g = n->sub.get();
    }
    return *g;
}

const Graph& App::viewGraph() const { return const_cast<App*>(this)->viewGraph(); }

std::string App::viewParentPath() const {
    const Graph& g = viewGraph();
    return g.owner() ? Graph::pathOf(*g.owner()) : std::string();
}

void App::validateViewPath() {
    // Containers are kept by id and name: a replaced project (open, new, recipe, undo past the
    // container's creation) may reuse an id for another node.
    Graph* g = &session_.graph();
    size_t keep = 0;
    for (; keep < viewPath_.size(); ++keep) {
        Node* n = g->find(viewPath_[keep]);
        if (!n || !n->sub || (keep < viewNames_.size() && n->name != viewNames_[keep])) break;
        g = n->sub.get();
    }
    if (keep < viewPath_.size()) {
        viewPath_.resize(keep);
        viewNames_.resize(keep);
        clearSelection();
        graph_.fitRequested = 2;
        view_.dirty = true;
        status(keep ? "The container being viewed changed: back to " + Graph::pathOf(*g->owner()) : "The container being viewed no longer exists: back to the top level");
    }
    const size_t loops = (size_t)loopDepth();
    if (iterations_.size() != loops) iterations_.resize(loops, 0);
}

void App::setViewPath(std::vector<NodeId> path) {
    viewPath_.clear();
    viewNames_.clear();
    Graph* g = &session_.graph();
    for (NodeId id : path) {
        Node* n = g->find(id);
        if (!n || !n->sub) break;
        viewPath_.push_back(id);
        viewNames_.push_back(n->name);
        g = n->sub.get();
    }
    iterations_.resize((size_t)loopDepth(), 0);
    clearSelection();
    graph_.fitRequested = 2;
    graph_.mode = GraphView::Mode::None;
    view_.dirty = true;
}

void App::enterContainer(NodeId id) {
    const Node* n = viewGraph().find(id);
    if (!n || !n->sub) return;
    std::vector<NodeId> path = viewPath_;
    path.push_back(id);
    const std::string where = Graph::pathOf(*n);
    setViewPath(std::move(path));
    status("Inside " + where + (viewReadOnly() ? " (locked asset instance: read-only)" : "") + "  -  Backspace or U goes up");
}

void App::leaveContainer() {
    if (viewPath_.empty()) return;
    const NodeId left = viewPath_.back();
    std::vector<NodeId> path = viewPath_;
    path.pop_back();
    setViewPath(std::move(path));
    if (viewGraph().find(left)) select(left);
    status(viewPath_.empty() ? "Top level" : "Inside " + viewParentPath());
}

bool App::viewReadOnly() const { return Session::isReadOnly(viewGraph()); }

Evaluator* App::viewEvaluator() {
    if (viewPath_.empty()) return &session_.evaluator();
    try {
        return session_.evaluator().scopeOf(viewGraph());
    } catch (const std::exception&) {
        return nullptr;
    }
}

int App::loopDepth() const {
    int loops = 0;
    for (const Graph* g = &viewGraph(); g && g->owner(); g = g->parent())
        if (g->owner()->def->container == ContainerKind::Loop) ++loops;
    return loops;
}

void App::setIteration(size_t loop, int value) {
    if (loop >= iterations_.size()) return;
    value = std::max(0, value);
    if (iterations_[loop] == value) return;
    iterations_[loop] = value;
    view_.dirty = true;
}

// The number of iterations the k-th loop on the view path (outermost first) ran in its last cook, or -1.
int App::loopIterationCount(size_t loop) {
    std::vector<const Graph*> loops;
    for (const Graph* g = &viewGraph(); g && g->owner(); g = g->parent())
        if (g->owner()->def->container == ContainerKind::Loop) loops.insert(loops.begin(), g);
    if (loop >= loops.size()) return -1;
    try {
        Evaluator* ev = session_.evaluator().scopeOf(*loops[loop]);
        if (!ev) return -1;
        const double n = ev->evalExpression("$NUMITER", session_.frame());
        return n >= 1 ? (int)std::lround(n) : -1;
    } catch (const std::exception&) {
        return -1;
    }
}

// "iteration [n] of N" for every loop around the viewed graph (Viewport toolbar and Inspector).
void App::drawIterationSelector(const char* keyPrefix) {
    if (iterations_.empty()) return;
    std::vector<const Node*> loops;
    for (const Graph* g = &viewGraph(); g && g->owner(); g = g->parent())
        if (g->owner()->def->container == ContainerKind::Loop) loops.insert(loops.begin(), g->owner());
    for (size_t k = 0; k < iterations_.size() && k < loops.size(); ++k) {
        ImGui::PushID((int)k);
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(ImVec4(0.55f, 0.85f, 0.95f, 1.0f), "%s iteration", loops[k]->name.c_str());
        ImGui::SameLine();
        int v = iterations_[k];
        ImGui::SetNextItemWidth(90);
        if (ImGui::InputInt("##iter", &v, 1, 10)) setIteration(k, v);
        testRecord(std::string(keyPrefix) + ":" + std::to_string(k));
        const int count = loopIterationCount(k);
        ImGui::SameLine();
        if (count > 0) ImGui::TextDisabled("of %d", count);
        else ImGui::TextDisabled("of ?");
        if (count > 0 && iterations_[k] >= count) {
            ImGui::SameLine();
            ImGui::TextColored(kColWarning, "(out of range)");
        }
        testRecordText(std::string(keyPrefix) + ":" + std::to_string(k), std::to_string(iterations_[k]) + "/" + std::to_string(count));
        ImGui::PopID();
        ImGui::SameLine();
    }
    ImGui::NewLine();
}

// ---------------------------------------------------------------- breadcrumb bar (Node Graph)

void App::drawBreadcrumb(ImVec2, ImVec2) {
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(4, 4));
    ImGui::SetCursorPos(ImVec2(ImGui::GetCursorPosX() + 6, ImGui::GetCursorPosY() + 4));
    // the containers from the top level down to the one being viewed
    std::vector<const Node*> chain;
    for (const Graph* g = &viewGraph(); g && g->owner(); g = g->parent()) chain.insert(chain.begin(), g->owner());
    int goTo = -1;
    if (recButton("crumb:0", "Top")) goTo = 0;
    std::string text = "Top";
    for (size_t k = 0; k < chain.size(); ++k) {
        ImGui::SameLine();
        ImGui::TextDisabled(">");
        ImGui::SameLine();
        const Node* c = chain[k];
        const bool last = k + 1 == chain.size();
        std::string label = c->name;
        if (c->def->container == ContainerKind::Loop) label += " (loop)";
        if (!c->asset.empty()) label += c->locked ? " (asset, locked)" : " (asset)";
        ImGui::PushID((int)k);
        if (last) ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.20f, 0.42f, 0.62f, 1.0f));
        if (recButton("crumb:" + std::to_string(k + 1), label.c_str()) && !last) goTo = (int)k + 1;
        if (last) ImGui::PopStyleColor();
        ImGui::PopID();
        text += "/" + c->name;
    }
    testRecordText("graph:breadcrumb", text);
    ImGui::SameLine(0, 16);
    if (recButton("crumb:up", "Up (U)")) goTo = (int)chain.size() - 1;
    // the outermost locked instance on the path is the one to unlock
    const Node* locked = nullptr;
    for (const Node* c : chain)
        if (c->locked) {
            locked = c;
            break;
        }
    NodeId unlock = 0;
    if (locked) {
        ImGui::SameLine(0, 16);
        ImGui::TextColored(kColWarning, "Read-only: %s is a locked instance of asset.%s", locked->name.c_str(), locked->asset.c_str());
        ImGui::SameLine();
        if (recButton("crumb:unlock", "Unlock")) unlock = locked->id;
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Make this instance editable (it stops following the asset definition until reverted / updated)");
    }
    ImGui::PopStyleVar();
    ImGui::Separator();
    if (unlock) unlockAsset(unlock);
    if (goTo >= 0 && goTo < (int)viewPath_.size()) {
        const NodeId left = viewPath_[(size_t)goTo];
        std::vector<NodeId> path(viewPath_.begin(), viewPath_.begin() + goTo);
        setViewPath(std::move(path));
        if (viewGraph().find(left)) select(left);
        status(viewPath_.empty() ? "Top level" : "Inside " + viewParentPath());
    }
}

// ---------------------------------------------------------------- container editing

bool App::collapseSelection() {
    if (selection.empty()) return false;
    if (viewReadOnly()) {
        status("Cannot collapse: this is the inside of a locked asset instance (unlock it first)", true);
        return false;
    }
    json names = json::array();
    for (NodeId id : selection)
        if (const Node* n = viewGraph().find(id)) names.push_back(Session::nodePath(*n));
    CommandResult r;
    if (!run("collapse_nodes", {{"nodes", names}}, &r)) return false;
    const std::string path = r.data.value("node", "");
    clearSelection();
    try {
        const Node& c = session_.resolveNode(path);
        select(c.id);
    } catch (const std::exception&) {
    }
    status("Collapsed " + std::to_string(names.size()) + " node(s) into " + path);
    return true;
}

bool App::expandContainer(NodeId id) {
    const Node* n = session_.graph().findDeep(id);
    if (!n || !n->sub) return false;
    const std::string path = Session::nodePath(*n);
    CommandResult r;
    if (!run("expand_subnet", {{"node", path}}, &r)) return false;
    clearSelection();
    if (r.data.contains("nodes") && r.data["nodes"].is_array())
        for (const auto& nm : r.data["nodes"])
            if (nm.is_string())
                if (const Node* m = viewGraph().findByName(nm.get<std::string>())) select(m->id, true);
    status("Expanded " + path);
    return true;
}

bool App::promoteParam(NodeId nodeId, size_t index) {
    const Node* n = session_.graph().findDeep(nodeId);
    if (!n || index >= n->params.size() || !n->graph || !n->graph->owner()) return false;
    const std::string path = Session::nodePath(*n), param = n->def->params[index].name, owner = n->graph->owner()->name;
    CommandResult r;
    if (!run("promote_param", {{"node", path}, {"param", param}}, &r)) return false;
    status("Promoted " + path + "." + param + " to " + owner + "." + r.data.value("name", param));
    return true;
}

bool App::unlockAsset(NodeId id) {
    const Node* n = session_.graph().findDeep(id);
    if (!n) return false;
    const std::string path = Session::nodePath(*n);
    if (!run("unlock_asset", {{"node", path}})) return false;
    status("Unlocked " + path + ": its inside can be edited now");
    return true;
}

// Container block at the top of the Parameters panel: what it is, go inside, expand, assets.
void App::drawContainerSection(NodeId id) {
    const Node* n = viewGraph().find(id);
    if (!n || !n->sub) return;
    const char* kind = n->def->container == ContainerKind::Loop ? "Loop" : "Subnet";
    if (!n->asset.empty())
        ImGui::TextColored(ImVec4(0.75f, 0.6f, 1.0f, 1.0f), "Asset instance of asset.%s  (%s)", n->asset.c_str(), n->locked ? "locked" : "unlocked: edited");
    else
        ImGui::TextColored(ImVec4(0.55f, 0.85f, 0.95f, 1.0f), "%s container", kind);
    ImGui::SameLine();
    ImGui::TextDisabled("%zu inner nodes, %zu promoted parameter(s)", n->sub->nodes().size(), n->params.size() - std::min(n->params.size(), n->baseParamCount));
    testRecordText("params:container", std::to_string(n->sub->nodes().size()));
    enum class Act { None, Enter, Expand, Save, Unlock, Update, Revert } act = Act::None;
    if (recButton("params:enter", "Go inside")) act = Act::Enter;
    ImGui::SameLine();
    const bool ro = viewReadOnly();
    if (ro) ImGui::BeginDisabled();
    if (recButton("params:expand", "Expand")) act = Act::Expand;
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) ImGui::SetTooltip("Replace the container by its inner nodes (undoable)");
    ImGui::SameLine();
    if (recButton("params:save_asset", "Save as Asset...")) act = Act::Save;
    if (!n->asset.empty()) {
        ImGui::SameLine();
        if (n->locked) {
            if (recButton("params:unlock", "Unlock")) act = Act::Unlock;
        } else if (recButton("params:revert", "Revert")) {
            act = Act::Revert;
        }
        // a newer definition in the library
        if (!assetsLoaded_) refreshAssets(false);
        if (assets_.contains("assets"))
            for (const auto& a : assets_["assets"])
                if (a.value("name", "") == n->asset && a.value("status", "") == "differs_from_library") {
                    ImGui::SameLine();
                    if (recButton("params:update", "Update")) act = Act::Update;
                    if (ImGui::IsItemHovered()) ImGui::SetTooltip("The library has a different definition of asset.%s: bring the instances up to date", n->asset.c_str());
                }
    }
    if (ro) ImGui::EndDisabled();
    const std::string asset = n->asset, path = Session::nodePath(*n);
    switch (act) {
        case Act::Enter: enterContainer(id); break;
        case Act::Expand: expandContainer(id); break;
        case Act::Save: openSaveAsset(id); break;
        case Act::Unlock: unlockAsset(id); break;
        case Act::Update:
            if (run("update_asset", {{"name", asset}})) {
                status("Updated the instances of asset." + asset);
                refreshAssets(false);
            }
            break;
        case Act::Revert:
            if (run("update_asset", {{"node", path}, {"revert", true}})) {
                status("Reverted " + path + " to asset." + asset);
                refreshAssets(false);
            }
            break;
        case Act::None: break;
    }
}

// ---------------------------------------------------------------- Save as Asset

void App::openSaveAsset(NodeId container) {
    const Node* n = session_.graph().findDeep(container);
    if (!n || !n->sub) return;
    saveAsset_ = SaveAssetForm();
    saveAsset_.node = container;
    saveAsset_.nodePath = Session::nodePath(*n);
    saveAsset_.typeName = n->def->name;
    std::string name = n->asset.empty() ? n->name : n->asset;
    for (char& ch : name) ch = (char)std::tolower((unsigned char)ch);
    saveAsset_.name = name;
    saveAsset_.label = n->asset.empty() ? n->name : n->def->label;
    if (!n->asset.empty()) {
        saveAsset_.category = n->def->category;
        saveAsset_.description = n->def->description;
    }
    saveAsset_.open = true;
}

void App::drawSaveAssetPopup() {
    if (saveAsset_.open) {
        ImGui::OpenPopup("Save as Asset");
        saveAsset_.open = false;
    }
    ImGui::SetNextWindowSize(ImVec2(440, 0), ImGuiCond_Always); // (height 0: fits the content, which grows with the replace question)
    if (!ImGui::BeginPopupModal("Save as Asset", nullptr, ImGuiWindowFlags_NoSavedSettings)) return;
    const Node* n = session_.graph().findDeep(saveAsset_.node);
    if (!n || !n->sub || Session::nodePath(*n) != saveAsset_.nodePath || n->def->name != saveAsset_.typeName) {
        // gone, or the id now names another node (an agent replaced the project while the dialog was open)
        status("Save as Asset cancelled: " + saveAsset_.nodePath + " no longer exists", true);
        ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
        return;
    }
    ImGui::TextDisabled("Container %s (%zu inner nodes)", Session::nodePath(*n).c_str(), n->sub->nodes().size());
    auto field = [&](const char* label, const char* key, std::string& v, const char* hint) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(label);
        ImGui::SameLine(100);
        ImGui::SetNextItemWidth(-FLT_MIN);
        ImGui::InputTextWithHint((std::string("##") + key).c_str(), hint, &v);
        testRecord(key);
    };
    field("Name", "sa:name", saveAsset_.name, "lower-case letters, digits, _");
    field("Label", "sa:label", saveAsset_.label, "shown in menus");
    field("Category", "sa:category", saveAsset_.category, "e.g. Image/Generate");
    field("Description", "sa:description", saveAsset_.description, "what it does");
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Save to");
    ImGui::SameLine(100);
    ImGui::RadioButton("user assets", &saveAsset_.scope, 0);
    testRecord("sa:scope:user");
    ImGui::SameLine();
    const bool hasProject = !session_.projectPath().empty();
    if (!hasProject) ImGui::BeginDisabled();
    ImGui::RadioButton("project assets/", &saveAsset_.scope, 1);
    testRecord("sa:scope:project");
    if (!hasProject) ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled) && !hasProject) ImGui::SetTooltip("Save the project first");
    ImGui::TextDisabled("User directory: %s", session_.userDirectory().c_str());
    ImGui::Separator();
    // Saving under the name of another asset replaces its file and rebuilds its instances (not undoable):
    // the first Save never passes overwrite, and a refusal because the name is taken turns into a question.
    if (!saveAsset_.replaceName.empty() && saveAsset_.replaceName != saveAsset_.name) saveAsset_.replaceName.clear(); // name edited
    bool save = false, replace = false;
    if (!saveAsset_.replaceName.empty()) {
        ImGui::PushTextWrapPos(0);
        ImGui::TextColored(kColWarning, "An asset named '%s' already exists (%s).", saveAsset_.replaceName.c_str(), saveAsset_.replaceWhere.c_str());
        ImGui::TextWrapped("Replace it? Its file is overwritten and every instance of asset.%s in this project is rebuilt from this container. This cannot be undone.",
                           saveAsset_.replaceName.c_str());
        ImGui::PopTextWrapPos();
        testRecordText("sa:replace_question", saveAsset_.replaceName);
        replace = recButton("sa:replace", "Replace", ImVec2(100, 0));
        ImGui::SameLine();
        if (recButton("sa:keep", "Don't replace", ImVec2(120, 0))) saveAsset_.replaceName.clear();
        ImGui::SameLine();
    } else {
        save = recButton("sa:save", "Save", ImVec2(100, 0));
        ImGui::SameLine();
    }
    if (recButton("sa:cancel", "Cancel", ImVec2(100, 0)) || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
        ImGui::CloseCurrentPopup();
        saveAsset_.replaceName.clear();
        save = replace = false;
    }
    if (save || replace) {
        json args = {{"node", Session::nodePath(*n)}, {"name", saveAsset_.name}, {"label", saveAsset_.label}, {"category", saveAsset_.category},
                     {"description", saveAsset_.description}, {"scope", saveAsset_.scope == 1 ? "project" : "user"}};
        if (replace) args["overwrite"] = true;
        // (`n` is not used after the command: a failed command rebuilds the nodes)
        try {
            const CommandResult r = session_.execute("save_asset", args, "gui");
            status("Saved asset." + r.data.value("asset", saveAsset_.name) + " to " + r.data.value("path", std::string()));
            saveAsset_.replaceName.clear();
            refreshAssets(true);
            ImGui::CloseCurrentPopup();
        } catch (const std::exception& e) {
            const std::string msg = e.what();
            const size_t open = msg.find(" already exists (");
            const size_t close = msg.find("): pass overwrite");
            if (!replace && open != std::string::npos && close != std::string::npos && close > open) {
                saveAsset_.replaceName = saveAsset_.name;
                saveAsset_.replaceWhere = msg.substr(open + 17, close - open - 17);
                status("asset." + saveAsset_.name + " already exists: Replace it or choose another name");
            } else {
                status(msg, true);
            }
        }
    }
    ImGui::EndPopup();
}

// ---------------------------------------------------------------- Assets panel

void App::refreshAssets(bool rescan) {
    CommandResult r;
    assetsLoaded_ = true;
    if (run("list_assets", {{"rescan", rescan}}, &r)) assets_ = std::move(r.data);
}

namespace {
// Asset instances the user can reach (not inside locked instances), by asset name.
void countInstances(const Graph& g, std::map<std::string, int>& out) {
    for (const auto& n : g.nodes()) {
        if (!n->asset.empty()) ++out[n->asset];
        if (n->sub && !n->locked) countInstances(*n->sub, out);
    }
}
} // namespace

void App::drawAssets() {
    if (!ImGui::Begin("Assets", &showAssets)) {
        ImGui::End();
        return;
    }
    // The list (and the library status of each asset) is read again when the set of assets the project
    // uses changes; the instance counts are taken from the graph every frame.
    std::map<std::string, int> used;
    countInstances(session_.graph(), used);
    std::string usedKey = session_.projectPath() + "|";
    for (const auto& [name, n] : used) usedKey += name + ",";
    if (!assetsLoaded_ || usedKey != assetsKey_) {
        assetsKey_ = usedKey;
        refreshAssets(false);
    }
    if (recButton("assets:rescan", "Rescan")) refreshAssets(true);
    ImGui::SameLine();
    const std::string where = viewParentPath();
    ImGui::TextDisabled("%zu asset(s)  -  instances go into %s", assets_.contains("assets") ? assets_["assets"].size() : (size_t)0, where.empty() ? "the top level" : where.c_str());
    std::string create, update;
    if (ImGui::BeginTable("##assets", 5, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_Resizable | ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("Asset", ImGuiTableColumnFlags_WidthStretch, 2.0f);
        ImGui::TableSetupColumn("Category", ImGuiTableColumnFlags_WidthStretch, 1.4f);
        ImGui::TableSetupColumn("Source", ImGuiTableColumnFlags_WidthStretch, 0.9f);
        ImGui::TableSetupColumn("Used", ImGuiTableColumnFlags_WidthStretch, 0.6f);
        ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, 90.0f);
        ImGui::TableHeadersRow();
        if (assets_.contains("assets"))
            for (const auto& a : assets_["assets"]) {
                const std::string name = a.value("name", ""), label = a.value("label", name), src = a.value("source", ""), st = a.value("status", "");
                ImGui::PushID(name.c_str());
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(label.c_str());
                testRecord("assets:row:" + name);
                if (ImGui::IsItemHovered()) {
                    ImGui::BeginTooltip();
                    ImGui::PushTextWrapPos(ImGui::GetFontSize() * 28);
                    ImGui::Text("asset.%s  v%s", name.c_str(), a.value("version", "").c_str());
                    ImGui::TextDisabled("%s", a.value("description", "").c_str());
                    if (a.contains("path")) ImGui::TextDisabled("%s", a["path"].get<std::string>().c_str());
                    ImGui::PopTextWrapPos();
                    ImGui::EndTooltip();
                }
                if (a.contains("error")) ImGui::TextColored(kColError, "%s", a["error"].get<std::string>().c_str());
                if (a.contains("warning")) {
                    ImGui::PushTextWrapPos(0);
                    ImGui::TextColored(kColWarning, "%s", a["warning"].get<std::string>().c_str());
                    ImGui::PopTextWrapPos();
                }
                ImGui::TableNextColumn();
                ImGui::TextDisabled("%s", a.value("category", "").c_str());
                ImGui::TableNextColumn();
                const ImVec4 srcCol = src == "builtin" ? ImVec4(0.6f, 0.65f, 0.75f, 1) : src == "user" ? ImVec4(0.55f, 0.85f, 0.95f, 1) : ImVec4(0.75f, 0.6f, 1.0f, 1);
                ImGui::TextColored(srcCol, "%s", src == "builtin" ? "built-in" : src.c_str());
                testRecordText("assets:source:" + name, src);
                ImGui::TableNextColumn();
                const auto ui = used.find(name);
                const int inst = ui == used.end() ? 0 : ui->second;
                if (inst) ImGui::Text("%d", inst);
                else ImGui::TextDisabled("-");
                if (st == "differs_from_library") {
                    ImGui::SameLine();
                    ImGui::TextColored(kColWarning, "newer");
                }
                testRecordText("assets:status:" + name, st);
                ImGui::TableNextColumn();
                if (recButton("assets:create:" + name, "Create")) create = name;
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("Create an instance of asset.%s in the graph being viewed", name.c_str());
                if (st == "differs_from_library") {
                    ImGui::SameLine();
                    if (recButton("assets:update:" + name, "Update")) update = name;
                }
                ImGui::PopID();
            }
        ImGui::EndTable();
    }
    if (assets_.contains("problems") && assets_["problems"].is_array() && !assets_["problems"].empty()) {
        ImGui::SeparatorText("Problems");
        ImGui::PushTextWrapPos(0);
        for (const auto& p : assets_["problems"]) ImGui::TextColored(kColWarning, "%s", p.is_string() ? p.get<std::string>().c_str() : p.dump().c_str());
        ImGui::PopTextWrapPos();
        testRecordText("assets:problems", std::to_string(assets_["problems"].size()));
    }
    if (assets_.contains("directories") && ImGui::TreeNode("Asset directories")) {
        for (const auto& d : assets_["directories"]) ImGui::TextDisabled("%s", d.is_string() ? d.get<std::string>().c_str() : d.dump().c_str());
        ImGui::TreePop();
    }
    ImGui::End();
    if (!create.empty()) {
        if (viewReadOnly()) {
            status("Cannot create here: this is the inside of a locked asset instance", true);
        } else {
            const ImVec2 c = graphViewCenter();
            json args = {{"type", "asset." + create}, {"position", json::array({std::round(c.x), std::round(c.y)})}};
            if (!where.empty()) args["parent"] = where;
            CommandResult r;
            if (run("create_node", args, &r)) {
                if (const Node* n = viewGraph().findByName(r.data.value("name", ""))) select(n->id);
                status("Created " + r.data.value("name", "") + " (asset." + create + ")");
                refreshAssets(false);
            }
        }
    }
    if (!update.empty() && run("update_asset", {{"name", update}})) {
        status("Updated the instances of asset." + update);
        refreshAssets(false);
    }
}

} // namespace vfx::app

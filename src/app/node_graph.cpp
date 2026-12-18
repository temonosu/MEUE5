// Node Graph panel (REQ-GUI-002): a custom ImGui widget drawn with ImDrawList. Left-to-right flow,
// inputs on the left edge, outputs on the right; pins, links and frames are coloured by data type.
#include "app/app.h"

#include <imgui.h>
#include <imgui_internal.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <cmath>
#include <map>

namespace vfx::app {

namespace {

constexpr float kNodeW = 172.0f;
constexpr float kHeaderH = 22.0f;
constexpr float kTypeH = 16.0f;
constexpr float kPinSpacing = 18.0f;
constexpr float kPinR = 5.0f;

float nodeHeight(const Node& n) {
    const size_t pins = std::max<size_t>(1, std::max(n.def->inputs.size(), n.def->outputs.size()));
    return kHeaderH + kTypeH + (float)pins * kPinSpacing + 4.0f;
}

float pinY(int index) { return kHeaderH + kTypeH + kPinSpacing * 0.5f + (float)index * kPinSpacing; }

DataType nodeType(const Node& n) {
    if (!n.def->outputs.empty()) return n.def->outputs[0].type;
    if (!n.def->inputs.empty()) return n.def->inputs[0].type;
    return DataType::None;
}

std::string lower(std::string s) {
    for (char& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

ImU32 mix(ImU32 a, ImU32 b, float t) {
    const ImVec4 x = ImGui::ColorConvertU32ToFloat4(a), y = ImGui::ColorConvertU32ToFloat4(b);
    return ImGui::ColorConvertFloat4ToU32(ImVec4(x.x + (y.x - x.x) * t, x.y + (y.y - x.y) * t, x.z + (y.z - x.z) * t, x.w + (y.w - x.w) * t));
}

ImU32 withAlpha(ImU32 c, float a) {
    ImVec4 v = ImGui::ColorConvertU32ToFloat4(c);
    v.w *= a;
    return ImGui::ColorConvertFloat4ToU32(v);
}

void drawClock(ImDrawList* dl, ImVec2 c, float r, ImU32 col) {
    dl->AddCircle(c, r, col, 12, 1.3f);
    dl->AddLine(c, ImVec2(c.x, c.y - r * 0.7f), col, 1.3f);
    dl->AddLine(c, ImVec2(c.x + r * 0.55f, c.y), col, 1.3f);
}

// Score of a node type for an add-node search (0 = no match). Every whitespace-separated token must match.
int searchScore(const NodeTypeDef& d, const std::string& query) {
    const std::string name = lower(d.name), label = lower(d.label), desc = lower(d.description), cat = lower(d.category);
    int score = 0;
    size_t start = 0;
    while (start < query.size()) {
        size_t end = query.find(' ', start);
        if (end == std::string::npos) end = query.size();
        const std::string tok = query.substr(start, end - start);
        start = end + 1;
        if (tok.empty()) continue;
        const std::string tail = name.substr(name.find('.') + 1);
        int s = 0;
        if (tail.rfind(tok, 0) == 0 || label.rfind(tok, 0) == 0) s = 100;
        else if (name.find(tok) != std::string::npos) s = 60;
        else if (label.find(tok) != std::string::npos) s = 50;
        else if (cat.find(tok) != std::string::npos) s = 20;
        else if (desc.find(tok) != std::string::npos) s = 5;
        if (!s) return 0;
        score += s;
    }
    return score;
}

} // namespace

ImVec2 App::graphToScreen(float gx, float gy) const {
    return ImVec2(graph_.canvasMin.x + (gx + graph_.pan.x) * graph_.zoom, graph_.canvasMin.y + (gy + graph_.pan.y) * graph_.zoom);
}

ImVec2 App::screenToGraph(ImVec2 s) const {
    return ImVec2((s.x - graph_.canvasMin.x) / graph_.zoom - graph_.pan.x, (s.y - graph_.canvasMin.y) / graph_.zoom - graph_.pan.y);
}

bool App::graphNodeRect(NodeId id, ImVec2& min, ImVec2& max) const {
    const Node* n = viewGraph().find(id);
    if (!n) return false;
    min = graphToScreen(n->x, n->y);
    max = graphToScreen(n->x + kNodeW, n->y + nodeHeight(*n));
    return true;
}

ImVec2 App::graphPin(NodeId id, int port, bool input) const {
    const Node* n = viewGraph().find(id);
    if (!n) return ImVec2(0, 0);
    return graphToScreen(input ? n->x : n->x + kNodeW, n->y + pinY(port));
}

void App::fitGraph(ImVec2 canvasSize) {
    const auto& nodes = viewGraph().nodes();
    if (nodes.empty()) {
        graph_.zoom = 1.0f;
        graph_.pan = ImVec2(40, 40);
        return;
    }
    float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
    for (const auto& n : nodes) {
        x0 = std::min(x0, n->x);
        y0 = std::min(y0, n->y);
        x1 = std::max(x1, n->x + kNodeW);
        y1 = std::max(y1, n->y + nodeHeight(*n) + 14);
    }
    const float margin = 40.0f;
    const float zx = (canvasSize.x - margin * 2) / std::max(1.0f, x1 - x0), zy = (canvasSize.y - margin * 2) / std::max(1.0f, y1 - y0);
    graph_.zoom = std::clamp(std::min(zx, zy), 0.25f, 1.25f);
    graph_.pan = ImVec2(canvasSize.x / graph_.zoom * 0.5f - (x0 + x1) * 0.5f, canvasSize.y / graph_.zoom * 0.5f - (y0 + y1) * 0.5f);
}

void App::deleteSelection() {
    if (selection.empty()) return;
    json names = json::array();
    if (viewReadOnly()) {
        status("This is the inside of a locked asset instance: unlock it (Unlock in the breadcrumb bar) before deleting nodes", true);
        return;
    }
    for (NodeId id : selection)
        if (const Node* n = viewGraph().find(id)) names.push_back(Session::nodePath(*n));
    if (run("delete_nodes", {{"nodes", names}})) {
        status("Deleted " + std::to_string(names.size()) + " node(s)");
        clearSelection();
    }
}

// Cancels a drag whose nodes are no longer the ones it started on. The project can be replaced under a
// drag (an agent runs new_project / open_project / apply_recipe over MCP at the start of a frame, or an
// undo arrives), and a replaced project reuses node ids: an id that still resolves says nothing about
// the node's ports, so the drag also remembers the node's name and type.
void App::validateGraphDrag() {
    using Mode = GraphView::Mode;
    const Graph& g = viewGraph();
    bool ok = true;
    if (graph_.mode == Mode::LinkFromOutput || graph_.mode == Mode::LinkFromInput) {
        const Node* n = g.find(graph_.linkNode);
        ok = n && n->def == graph_.linkDef && n->name == graph_.linkName && graph_.linkPort >= 0;
        if (ok && graph_.mode == Mode::LinkFromOutput) ok = graph_.linkPort < (int)n->def->outputs.size();
        if (ok && graph_.mode == Mode::LinkFromInput) {
            ok = graph_.linkPort < (int)n->def->inputs.size() && graph_.linkPort < (int)n->inputs.size();
            if (ok && graph_.detachedSrc) { // the link that was picked up must still be there
                const auto& links = n->inputs[(size_t)graph_.linkPort];
                ok = graph_.detachedIndex >= 0 && graph_.detachedIndex < (int)links.size() && links[(size_t)graph_.detachedIndex].node == graph_.detachedSrc &&
                     links[(size_t)graph_.detachedIndex].output == graph_.detachedOut;
                const Node* src = ok ? g.find(graph_.detachedSrc) : nullptr;
                ok = src && graph_.detachedOut >= 0 && graph_.detachedOut < (int)src->def->outputs.size();
            }
        }
    } else if (graph_.mode == Mode::MoveNodes) {
        for (const auto& [id, name] : graph_.moveNames) {
            const Node* n = g.find(id);
            if (!n || n->name != name) ok = false;
        }
    }
    if (ok) return;
    graph_.mode = Mode::None;
    graph_.moveDelta = ImVec2(0, 0);
    graph_.detachedSrc = 0;
    status("The graph changed during the drag: drag cancelled");
}

void App::drawNodeGraph() {
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    const bool visible = ImGui::Begin("Node Graph", &showGraph, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleVar();
    if (!visible) {
        graph_.mode = GraphView::Mode::None; // a hidden panel cannot finish a drag
        ImGui::End();
        return;
    }
    if (!viewPath_.empty()) {
        const ImVec2 bmin = ImGui::GetCursorScreenPos();
        drawBreadcrumb(bmin, ImVec2(bmin.x + ImGui::GetContentRegionAvail().x, bmin.y));
    }
    // Commands run from this panel's input code (connect, display, move, delete, collapse) may rebuild every
    // node: a failed command restores the project snapshot (Session::mutate), which frees the inner graphs
    // of containers. Nothing below holds a Graph / Node / Evaluator across a command: refresh() looks the
    // viewed graph up again by its id path after each one.
    Graph* gp = &viewGraph();
    validateGraphDrag();
    Evaluator* evp = viewEvaluator();
    bool readOnly = viewReadOnly();
    auto refresh = [&]() {
        validateViewPath();
        gp = &viewGraph();
        evp = viewEvaluator();
        readOnly = viewReadOnly();
    };
    ImGuiIO& io = ImGui::GetIO();
    ImDrawList* dl = ImGui::GetWindowDrawList();

    const ImVec2 cmin = ImGui::GetCursorScreenPos();
    ImVec2 csize = ImGui::GetContentRegionAvail();
    csize.x = std::max(csize.x, 50.0f);
    csize.y = std::max(csize.y, 50.0f);
    const ImVec2 cmax(cmin.x + csize.x, cmin.y + csize.y);
    graph_.canvasMin = cmin;
    graph_.canvasMax = cmax;
    if (graph_.fitRequested > 0) {
        fitGraph(csize);
        --graph_.fitRequested;
    }

    ImGui::InvisibleButton("##graph_canvas", csize, ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight | ImGuiButtonFlags_MouseButtonMiddle);
    testRecord("graph:canvas");
    const bool hovered = ImGui::IsItemHovered();
    const bool focused = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
    const float z = graph_.zoom;
    auto toScreen = [&](float gx, float gy) { return ImVec2(cmin.x + (gx + graph_.pan.x) * z, cmin.y + (gy + graph_.pan.y) * z); };
    auto toGraph = [&](ImVec2 s) { return ImVec2((s.x - cmin.x) / z - graph_.pan.x, (s.y - cmin.y) / z - graph_.pan.y); };
    const ImVec2 mouse = io.MousePos;
    const ImVec2 mg = toGraph(mouse);

    dl->PushClipRect(cmin, cmax, true);
    dl->AddRectFilled(cmin, cmax, IM_COL32(22, 23, 27, 255));
    // grid
    {
        const float step = 32.0f * z;
        if (step > 6) {
            const float ox = std::fmod(graph_.pan.x * z, step), oy = std::fmod(graph_.pan.y * z, step);
            for (float x = cmin.x + ox; x < cmax.x; x += step) dl->AddLine(ImVec2(x, cmin.y), ImVec2(x, cmax.y), IM_COL32(255, 255, 255, 10));
            for (float y = cmin.y + oy; y < cmax.y; y += step) dl->AddLine(ImVec2(cmin.x, y), ImVec2(cmax.x, y), IM_COL32(255, 255, 255, 10));
        }
    }

    // ---------------------------------------------------------------- hit testing
    auto nodePos = [&](const Node& n) {
        ImVec2 p(n.x, n.y);
        if (graph_.mode == GraphView::Mode::MoveNodes && selection.count(n.id)) {
            p.x += graph_.moveDelta.x;
            p.y += graph_.moveDelta.y;
        }
        return p;
    };
    NodeId hoverNode = 0;
    NodeId hoverPinNode = 0;
    int hoverPin = -1;
    bool hoverPinIsInput = false;
    if (hovered) {
        const float pr = std::max(8.0f, kPinR * z + 4.0f);
        for (const auto& np : gp->nodes()) {
            const Node& n = *np;
            const ImVec2 p = nodePos(n);
            for (size_t i = 0; i < n.def->inputs.size(); ++i) {
                const ImVec2 s = toScreen(p.x, p.y + pinY((int)i));
                if (std::fabs(s.x - mouse.x) < pr && std::fabs(s.y - mouse.y) < pr) {
                    hoverPinNode = n.id;
                    hoverPin = (int)i;
                    hoverPinIsInput = true;
                }
            }
            for (size_t o = 0; o < n.def->outputs.size(); ++o) {
                const ImVec2 s = toScreen(p.x + kNodeW, p.y + pinY((int)o));
                if (std::fabs(s.x - mouse.x) < pr && std::fabs(s.y - mouse.y) < pr) {
                    hoverPinNode = n.id;
                    hoverPin = (int)o;
                    hoverPinIsInput = false;
                }
            }
            if (mg.x >= p.x && mg.x <= p.x + kNodeW && mg.y >= p.y && mg.y <= p.y + nodeHeight(n)) hoverNode = n.id;
        }
    }

    auto tryConnect = [&](NodeId srcId, int out, NodeId dstId, int in, NodeId detachFrom = 0, int detachPort = 0, int detachIndex = -1) {
        const Node* src = gp->find(srcId);
        const Node* dst = gp->find(dstId);
        if (!src || !dst || out < 0 || out >= (int)src->def->outputs.size() || in < 0 || in >= (int)dst->def->inputs.size()) return;
        const DataType st = src->def->outputs[(size_t)out].type, dt = dst->def->inputs[(size_t)in].type;
        if (st != dt) {
            status(std::string("Cannot connect: ") + src->name + "." + src->def->outputs[(size_t)out].name + " is " + dataTypeName(st) + " but " + dst->name + "." +
                       dst->def->inputs[(size_t)in].name + " expects " + dataTypeName(dt),
                   true);
            return;
        }
        if (readOnly) {
            status("Cannot connect: this is the inside of a locked asset instance (unlock it first)", true);
            return;
        }
        if (srcId == dstId || gp->dependsOn(srcId, dstId)) {
            status("Cannot connect: " + src->name + " -> " + dst->name + " would create a cycle", true);
            return;
        }
        json ops = json::array();
        if (detachFrom) {
            const Node* d = gp->find(detachFrom);
            if (!d) return;
            ops.push_back({{"op", "disconnect"}, {"to", Session::nodePath(*d)}, {"to_input", detachPort}, {"index", detachIndex}});
        }
        ops.push_back({{"op", "connect"}, {"from", Session::nodePath(*src)}, {"from_output", out}, {"to", Session::nodePath(*dst)}, {"to_input", in}});
        const std::string done = "Connected " + src->name + " -> " + dst->name; // (src / dst must not be used after run)
        if (run("edit_graph", {{"operations", ops}})) status(done);
        refresh();
    };

    // ---------------------------------------------------------------- input
    const bool spaceDown = ImGui::IsKeyDown(ImGuiKey_Space) && !io.WantTextInput;
    using Mode = GraphView::Mode;
    if (hovered && io.MouseWheel != 0 && graph_.mode == Mode::None) {
        const float nz = std::clamp(z * std::pow(1.15f, io.MouseWheel), 0.2f, 3.0f);
        graph_.pan = ImVec2((mouse.x - cmin.x) / nz - mg.x, (mouse.y - cmin.y) / nz - mg.y);
        graph_.zoom = nz;
    }
    if (hovered && graph_.mode == Mode::None) {
        if (ImGui::IsMouseClicked(ImGuiMouseButton_Middle) || (ImGui::IsMouseClicked(ImGuiMouseButton_Left) && spaceDown)) {
            graph_.mode = Mode::Pan;
            if (spaceDown) spacePanned_ = true;
        } else if (ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
            graph_.rightDragged = false;
            graph_.dragStart = mouse;
        } else if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
            graph_.dragStart = mouse;
            const Node* pinNode = hoverPin >= 0 && !readOnly ? gp->find(hoverPinNode) : nullptr;
            if (pinNode) {
                graph_.linkNode = hoverPinNode;
                graph_.linkPort = hoverPin;
                graph_.linkName = pinNode->name;
                graph_.linkDef = pinNode->def;
            }
            if (pinNode && !hoverPinIsInput) {
                graph_.mode = Mode::LinkFromOutput;
            } else if (pinNode && hoverPinIsInput) {
                graph_.mode = Mode::LinkFromInput;
                graph_.detachedSrc = 0;
                const Node* n = pinNode;
                if (hoverPin < (int)n->inputs.size() && !n->inputs[(size_t)hoverPin].empty()) {
                    const Link& l = n->inputs[(size_t)hoverPin].back();
                    graph_.detachedSrc = l.node;
                    graph_.detachedOut = l.output;
                    graph_.detachedIndex = (int)n->inputs[(size_t)hoverPin].size() - 1;
                }
            } else if (hoverNode) {
                if (io.KeyShift) select(hoverNode, true);
                else if (!selection.count(hoverNode)) select(hoverNode);
                else primary = hoverNode;
                if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
                    // containers: dive in; other nodes: show in the viewport
                    // (inside a locked asset instance only the inspection part: going inside)
                    if (const Node* n = gp->find(hoverNode)) {
                        if (n->isContainer()) enterContainer(n->id);
                        else if (readOnly) status("This is the inside of a locked asset instance: its display node cannot change (unlock it first)", true);
                        else run("update_node", {{"node", Session::nodePath(*n)}, {"display", true}});
                    }
                    refresh();
                } else if (!readOnly) {
                    graph_.mode = Mode::MoveNodes;
                    graph_.moveDelta = ImVec2(0, 0);
                    graph_.moveNames.clear();
                    for (NodeId id : selection)
                        if (const Node* n = gp->find(id)) graph_.moveNames[id] = n->name;
                }
            } else {
                graph_.mode = Mode::BoxSelect;
                if (!io.KeyShift) clearSelection();
            }
        }
    }
    // right button: drag pans, click opens a menu
    if (ImGui::IsMouseDown(ImGuiMouseButton_Right) && graph_.mode == Mode::None && hovered) {
        const ImVec2 d = ImGui::GetMouseDragDelta(ImGuiMouseButton_Right, 3.0f);
        if (d.x != 0 || d.y != 0) {
            graph_.rightDragged = true;
            graph_.mode = Mode::Pan;
        }
    }
    if (graph_.mode == Mode::Pan) {
        graph_.pan.x += io.MouseDelta.x / z;
        graph_.pan.y += io.MouseDelta.y / z;
        if (!ImGui::IsMouseDown(ImGuiMouseButton_Left) && !ImGui::IsMouseDown(ImGuiMouseButton_Middle) && !ImGui::IsMouseDown(ImGuiMouseButton_Right)) graph_.mode = Mode::None;
    }
    if (hovered && ImGui::IsMouseReleased(ImGuiMouseButton_Right) && !graph_.rightDragged) {
        if (hoverNode) {
            graph_.contextNode = hoverNode;
            if (!selection.count(hoverNode)) select(hoverNode);
            ImGui::OpenPopup("##node_context");
        } else if (!readOnly) {
            graph_.addPopupGraphPos = mg;
            graph_.addLink = GraphView::AddLink::None;
            graph_.search.clear();
            graph_.searchSel = 0;
            graph_.focusSearch = true;
            ImGui::OpenPopup("##add_node");
        }
    }
    if (ImGui::IsMouseReleased(ImGuiMouseButton_Right)) graph_.rightDragged = false;

    if (graph_.mode == Mode::MoveNodes) {
        // Offset from the press position (not accumulated MouseDelta, which also counts a cursor jump
        // that arrives in the press frame).
        graph_.moveDelta = ImVec2((mouse.x - graph_.dragStart.x) / z, (mouse.y - graph_.dragStart.y) / z);
        if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            const ImVec2 d = graph_.moveDelta;
            graph_.mode = Mode::None;
            if (std::fabs(d.x) > 0.5f || std::fabs(d.y) > 0.5f) {
                const std::set<NodeId> ids = selection;
                edit("Move nodes", [&](Graph& gr) {
                    Graph* moved = nullptr;
                    for (NodeId id : ids)
                        if (Node* n = gr.findDeep(id)) { // (the nodes of the graph being viewed, at any depth)
                            n->x = std::round(n->x + d.x);
                            n->y = std::round(n->y + d.y);
                            moved = n->graph;
                        }
                    (moved ? *moved : gr).touch();
                }, {}, false);
                refresh();
            }
            graph_.moveDelta = ImVec2(0, 0);
        }
    }
    if ((graph_.mode == Mode::LinkFromOutput || graph_.mode == Mode::LinkFromInput) && !ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
        const Mode m = graph_.mode;
        graph_.mode = Mode::None;
        // A new wire dropped on the empty canvas: offer the node types that connect to it.
        const auto offerNodes = [&](GraphView::AddLink side) {
            const Node* from = gp->find(graph_.linkNode);
            const bool moved = std::fabs(mouse.x - graph_.dragStart.x) + std::fabs(mouse.y - graph_.dragStart.y) > 4;
            if (!from || !hovered || hoverNode || hoverPin >= 0 || !moved || readOnly) return;
            graph_.addLink = side;
            graph_.addLinkNode = from->name;
            graph_.addLinkPort = graph_.linkPort;
            graph_.addPopupGraphPos = mg;
            graph_.search.clear();
            graph_.searchSel = 0;
            graph_.focusSearch = true;
            ImGui::OpenPopup("##add_node");
        };
        if (m == Mode::LinkFromOutput) {
            if (hoverPin >= 0 && hoverPinIsInput) tryConnect(graph_.linkNode, graph_.linkPort, hoverPinNode, hoverPin);
            else offerNodes(GraphView::AddLink::AfterOutput);
        } else {
            const Node* dst = gp->find(graph_.linkNode);
            if (hoverPin >= 0 && !hoverPinIsInput && !graph_.detachedSrc) {
                tryConnect(hoverPinNode, hoverPin, graph_.linkNode, graph_.linkPort);
            } else if (!graph_.detachedSrc) {
                offerNodes(GraphView::AddLink::BeforeInput);
            } else if (graph_.detachedSrc && dst) {
                const bool sameSpot = hoverPin >= 0 && hoverPinIsInput && hoverPinNode == graph_.linkNode && hoverPin == graph_.linkPort;
                if (sameSpot) {
                    // dropped back where it was: nothing to do
                } else if (hoverPin >= 0 && hoverPinIsInput) {
                    tryConnect(graph_.detachedSrc, graph_.detachedOut, hoverPinNode, hoverPin, graph_.linkNode, graph_.linkPort, graph_.detachedIndex);
                } else if (ImGui::GetMouseDragDelta(ImGuiMouseButton_Left, 0).x != 0 || std::fabs(mouse.x - graph_.dragStart.x) + std::fabs(mouse.y - graph_.dragStart.y) > 4) {
                    if (graph_.linkPort >= 0 && graph_.linkPort < (int)dst->def->inputs.size()) {
                        const std::string done = "Disconnected " + dst->name + "." + dst->def->inputs[(size_t)graph_.linkPort].name; // (dst must not be used after run)
                        if (run("disconnect", {{"to", Session::nodePath(*dst)}, {"to_input", graph_.linkPort}, {"index", graph_.detachedIndex}})) status(done);
                        refresh();
                    }
                }
            }
        }
    }
    if (graph_.mode == Mode::BoxSelect) {
        const ImVec2 a(std::min(graph_.dragStart.x, mouse.x), std::min(graph_.dragStart.y, mouse.y)), b(std::max(graph_.dragStart.x, mouse.x), std::max(graph_.dragStart.y, mouse.y));
        if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            graph_.mode = Mode::None;
            if (b.x - a.x > 3 || b.y - a.y > 3) {
                const ImVec2 ga = toGraph(a), gb = toGraph(b);
                for (const auto& n : gp->nodes())
                    if (n->x < gb.x && n->x + kNodeW > ga.x && n->y < gb.y && n->y + nodeHeight(*n) > ga.y) {
                        selection.insert(n->id);
                        primary = n->id;
                    }
            }
        }
    }

    // keyboard (only when the graph has focus)
    if (focused && !io.WantTextInput && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId)) {
        // Delete goes to the widget under the mouse when that widget claims the key (the ramp editor
        // removes its hovered key and owns Delete / Backspace while hovered), otherwise to the focused panel.
        const bool del = (ImGui::IsKeyPressed(ImGuiKey_Delete) && ImGui::TestKeyOwner(ImGuiKey_Delete, ImGuiKeyOwner_NoOwner)) ||
                         (ImGui::IsKeyPressed(ImGuiKey_Backspace) && ImGui::TestKeyOwner(ImGuiKey_Backspace, ImGuiKeyOwner_NoOwner));
        if (del && !selection.empty()) {
            deleteSelection();
            refresh();
        } else if (ImGui::IsKeyPressed(ImGuiKey_Backspace) && selection.empty() && !viewPath_.empty()) {
            leaveContainer();
            refresh();
        }
        if (ImGui::IsKeyPressed(ImGuiKey_U, false) && !io.KeyCtrl && !io.KeyShift && !viewPath_.empty()) {
            leaveContainer();
            refresh();
        }
        if ((ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false)) && selection.size() == 1)
            if (const Node* n = gp->find(*selection.begin()); n && n->isContainer()) {
                enterContainer(n->id);
                refresh();
            }
        if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiMod_Shift | ImGuiKey_C) && !selection.empty()) {
            collapseSelection();
            refresh();
        }
        if (ImGui::IsKeyPressed(ImGuiKey_F, false) && !io.KeyCtrl) fitGraph(csize);
        if (ImGui::IsKeyPressed(ImGuiKey_A, false) && io.KeyCtrl)
            for (const auto& n : gp->nodes()) selection.insert(n->id);
        if (ImGui::IsKeyPressed(ImGuiKey_Tab, false) && !readOnly) {
            graph_.addPopupGraphPos = hovered ? mg : graphViewCenter();
            graph_.addLink = GraphView::AddLink::None;
            graph_.search.clear();
            graph_.searchSel = 0;
            graph_.focusSearch = true;
            ImGui::OpenPopup("##add_node");
        }
    }

    // ---------------------------------------------------------------- links
    const float lw = std::max(1.2f, 2.4f * z);
    auto bezier = [&](ImVec2 a, ImVec2 b, ImU32 col, float w) {
        const float dx = std::max(30.0f * z, std::fabs(b.x - a.x) * 0.5f);
        dl->AddBezierCubic(a, ImVec2(a.x + dx, a.y), ImVec2(b.x - dx, b.y), b, col, w);
    };
    for (const auto& np : gp->nodes()) {
        const Node& n = *np;
        const ImVec2 p = nodePos(n);
        for (size_t i = 0; i < n.inputs.size(); ++i) {
            for (size_t li = 0; li < n.inputs[i].size(); ++li) {
                const Link& l = n.inputs[i][li];
                if (graph_.mode == Mode::LinkFromInput && graph_.linkNode == n.id && graph_.linkPort == (int)i && graph_.detachedSrc == l.node &&
                    graph_.detachedIndex == (int)li)
                    continue; // being dragged
                const Node* s = gp->find(l.node);
                if (!s || l.output >= (int)s->def->outputs.size()) continue;
                const ImVec2 sp = nodePos(*s);
                const ImVec2 a = toScreen(sp.x + kNodeW, sp.y + pinY(l.output)), b = toScreen(p.x, p.y + pinY((int)i));
                const bool hl = selection.count(n.id) || selection.count(s->id);
                bezier(a, b, dataTypeColor(s->def->outputs[(size_t)l.output].type, hl ? 1.0f : 0.7f), hl ? lw * 1.3f : lw);
            }
        }
    }
    // link being dragged
    // (a command run by the input code above may have changed the graph: ports are checked again)
    if (graph_.mode == Mode::LinkFromOutput) {
        const Node* s = gp->find(graph_.linkNode);
        if (s && graph_.linkPort >= 0 && graph_.linkPort < (int)s->def->outputs.size()) {
            const ImVec2 sp = nodePos(*s);
            bezier(toScreen(sp.x + kNodeW, sp.y + pinY(graph_.linkPort)), mouse, dataTypeColor(s->def->outputs[(size_t)graph_.linkPort].type), lw);
        }
    } else if (graph_.addLink != GraphView::AddLink::None && ImGui::IsPopupOpen("##add_node")) {
        // the wire that was dropped stays while the popup offers what to put at its end
        const bool after = graph_.addLink == GraphView::AddLink::AfterOutput;
        const Node* n = gp->findByName(graph_.addLinkNode);
        const size_t ports = !n ? 0 : after ? n->def->outputs.size() : n->def->inputs.size();
        if (n && graph_.addLinkPort >= 0 && (size_t)graph_.addLinkPort < ports) {
            const ImVec2 np = nodePos(*n);
            const ImVec2 pin = toScreen(np.x + (after ? kNodeW : 0.0f), np.y + pinY(graph_.addLinkPort)), end = toScreen(graph_.addPopupGraphPos.x, graph_.addPopupGraphPos.y);
            const DataType ty = after ? n->def->outputs[(size_t)graph_.addLinkPort].type : n->def->inputs[(size_t)graph_.addLinkPort].type;
            bezier(after ? pin : end, after ? end : pin, dataTypeColor(ty, 0.85f), lw);
        }
    } else if (graph_.mode == Mode::LinkFromInput) {
        const Node* d = gp->find(graph_.linkNode);
        if (d && graph_.linkPort >= 0 && graph_.linkPort < (int)d->def->inputs.size()) {
            const ImVec2 dp = nodePos(*d);
            const ImVec2 b = toScreen(dp.x, dp.y + pinY(graph_.linkPort));
            if (const Node* s = gp->find(graph_.detachedSrc)) {
                const ImVec2 sp = nodePos(*s);
                bezier(toScreen(sp.x + kNodeW, sp.y + pinY(graph_.detachedOut)), mouse, dataTypeColor(d->def->inputs[(size_t)graph_.linkPort].type, 0.85f), lw);
            } else {
                bezier(mouse, b, dataTypeColor(d->def->inputs[(size_t)graph_.linkPort].type, 0.85f), lw);
            }
        }
    }

    // ---------------------------------------------------------------- nodes
    const float baseFont = ImGui::GetFontSize();
    const float titleSize = baseFont * z;
    const float smallSize = baseFont * 0.85f * z;
    ImFont* titleFont = fontForSize(titleSize);
    ImFont* smallFont = fontForSize(smallSize);
    auto snap = [](ImVec2 p) { return ImVec2(std::round(p.x), std::round(p.y)); };
    const bool drawText = z > 0.35f;
    NodeId tooltipNode = 0;
    for (const auto& np : gp->nodes()) {
        const Node& n = *np;
        const ImVec2 p = nodePos(n);
        const float h = nodeHeight(n);
        const ImVec2 a = toScreen(p.x, p.y), b = toScreen(p.x + kNodeW, p.y + h);
        if (b.x < cmin.x - 50 || a.x > cmax.x + 50 || b.y < cmin.y - 50 || a.y > cmax.y + 50) continue;
        const NodeStatus* st = evp ? evp->status(n.id) : nullptr;
        const bool err = st && !st->error.empty();
        const bool warn = st && !st->warnings.empty();
        bool timeDep = false;
        try {
            timeDep = evp && evp->isTimeDependent(n.id);
        } catch (const std::exception&) {
        }
        const InterfaceRole role = n.def->interfaceRole;
        const bool container = n.isContainer();
        const bool sel = selection.count(n.id) > 0;
        const bool disp = gp->displayNode == n.id;
        const float alpha = n.bypass ? 0.45f : 1.0f;
        const DataType dt = nodeType(n);
        const ImU32 typeCol = dataTypeColor(dt);
        const float rounding = 5.0f * z;

        // display ring
        if (disp) dl->AddRect(ImVec2(a.x - 4 * z, a.y - 4 * z), ImVec2(b.x + 4 * z, b.y + 4 * z), IM_COL32(80, 200, 255, 230), rounding + 3 * z, 0, std::max(1.5f, 2.5f * z));
        // body + header
        // containers look like a stack of cards (the inner graph behind the node)
        if (container) {
            const float o = 4.0f * z;
            dl->AddRectFilled(ImVec2(a.x + o * 2, a.y - o * 2), ImVec2(b.x + o * 2, b.y - o * 2), withAlpha(IM_COL32(36, 38, 45, 255), alpha), rounding);
            dl->AddRect(ImVec2(a.x + o * 2, a.y - o * 2), ImVec2(b.x + o * 2, b.y - o * 2), withAlpha(typeCol, 0.35f * alpha), rounding);
            dl->AddRectFilled(ImVec2(a.x + o, a.y - o), ImVec2(b.x + o, b.y - o), withAlpha(IM_COL32(40, 42, 50, 255), alpha), rounding);
            dl->AddRect(ImVec2(a.x + o, a.y - o), ImVec2(b.x + o, b.y - o), withAlpha(typeCol, 0.45f * alpha), rounding);
        }
        dl->AddRectFilled(a, b, withAlpha(IM_COL32(44, 46, 54, 255), alpha), rounding);
        const ImVec2 hb(b.x, a.y + kHeaderH * z);
        // interface nodes (the container's ports) get a striped teal header
        const ImU32 headerCol = role != InterfaceRole::None ? IM_COL32(28, 120, 118, 255) : mix(IM_COL32(44, 46, 54, 255), typeCol, 0.45f);
        dl->AddRectFilled(a, hb, withAlpha(headerCol, alpha), rounding, ImDrawFlags_RoundCornersTop);
        if (role != InterfaceRole::None) {
            dl->PushClipRect(a, hb, true);
            for (float x = a.x; x < b.x + kHeaderH * z; x += 10 * z) dl->AddLine(ImVec2(x, hb.y), ImVec2(x - kHeaderH * z, a.y), IM_COL32(255, 255, 255, 22), 3.0f * z);
            dl->PopClipRect();
            testRecordText("graph:iface:" + n.name, role == InterfaceRole::Input ? "input" : "output");
        }
        // bypass hatching
        if (n.bypass) {
            dl->PushClipRect(a, b, true);
            for (float x = a.x - (b.y - a.y); x < b.x; x += 9 * z) dl->AddLine(ImVec2(x, b.y), ImVec2(x + (b.y - a.y), a.y), IM_COL32(255, 200, 80, 70), 1.5f * z);
            dl->PopClipRect();
        }
        // border
        ImU32 border = withAlpha(typeCol, 0.55f * alpha);
        float bw = 1.0f;
        if (warn) { border = ImGui::ColorConvertFloat4ToU32(kColWarning); bw = 2.0f; }
        if (err) { border = ImGui::ColorConvertFloat4ToU32(kColError); bw = 2.5f; }
        if (sel) { border = err ? border : IM_COL32(255, 196, 70, 255); bw = std::max(bw, 2.0f); }
        dl->AddRect(a, b, border, rounding, 0, bw * std::max(0.75f, z));

        if (drawText) {
            dl->PushClipRect(a, b, true);
            const float tx = a.x + 7 * z;
            dl->AddText(titleFont, titleSize, snap(ImVec2(tx, a.y + (kHeaderH * z - titleSize) * 0.5f)), withAlpha(IM_COL32(240, 242, 247, 255), alpha), n.name.c_str());
            std::string typeLine = n.def->name;
            if (container) {
                typeLine += "  [" + std::to_string(n.sub->nodes().size()) + " nodes";
                if (!n.asset.empty()) typeLine += n.locked ? ", locked" : ", unlocked";
                typeLine += "]";
                testRecordText("graph:container:" + n.name, std::to_string(n.sub->nodes().size()) + " nodes");
            } else if (role == InterfaceRole::Input) {
                typeLine = "port in  ·  " + typeLine;
            } else if (role == InterfaceRole::Output) {
                typeLine = "port out  ·  " + typeLine;
            }
            dl->AddText(smallFont, smallSize, snap(ImVec2(tx, a.y + kHeaderH * z + 1 * z)), withAlpha(IM_COL32(150, 155, 168, 255), alpha), typeLine.c_str());
            if (z > 0.75f) {
                for (size_t i = 0; i < n.def->inputs.size(); ++i) {
                    const std::string lbl = n.def->inputs[i].name + (n.def->inputs[i].multi ? "*" : "") + (n.def->inputs[i].optional ? "?" : "");
                    dl->AddText(smallFont, smallSize, snap(ImVec2(a.x + 9 * z, a.y + pinY((int)i) * z - smallSize * 0.5f)), withAlpha(IM_COL32(185, 188, 198, 255), alpha), lbl.c_str());
                }
                for (size_t o = 0; o < n.def->outputs.size(); ++o) {
                    const char* lbl = n.def->outputs[o].name.c_str();
                    const float w = smallFont->CalcTextSizeA(smallSize, FLT_MAX, 0, lbl).x;
                    dl->AddText(smallFont, smallSize, snap(ImVec2(b.x - 9 * z - w, a.y + pinY((int)o) * z - smallSize * 0.5f)), withAlpha(IM_COL32(185, 188, 198, 255), alpha), lbl);
                }
            }
            dl->PopClipRect();
            // badges in the header (right side)
            float bx = b.x - 9 * z;
            if (timeDep) {
                drawClock(dl, ImVec2(bx, a.y + kHeaderH * z * 0.5f), 5.0f * z, IM_COL32(150, 220, 255, 230));
                bx -= 14 * z;
            }
            if (err || warn) {
                const ImU32 c = ImGui::ColorConvertFloat4ToU32(err ? kColError : kColWarning);
                const ImVec2 cc(bx, a.y + kHeaderH * z * 0.5f);
                dl->AddCircleFilled(cc, 6 * z, c);
                dl->AddText(smallFont, smallSize, ImVec2(cc.x - smallFont->CalcTextSizeA(smallSize, FLT_MAX, 0, "!").x * 0.5f, cc.y - smallSize * 0.5f), IM_COL32(20, 20, 20, 255), "!");
            }
            // cook time under the node
            if (st && st->cooked && z > 0.5f) {
                const std::string t = formatMs(st->cookMs);
                dl->AddText(smallFont, smallSize, snap(ImVec2(a.x + 2 * z, b.y + 2 * z)), IM_COL32(120, 124, 136, 255), t.c_str());
            }
            if (n.bypass && z > 0.5f) dl->AddText(smallFont, smallSize, snap(ImVec2(b.x - smallFont->CalcTextSizeA(smallSize, FLT_MAX, 0, "bypass").x - 2 * z, b.y + 2 * z)), IM_COL32(255, 200, 80, 200), "bypass");
        }
        // pins
        for (size_t i = 0; i < n.def->inputs.size(); ++i) {
            const ImVec2 c = toScreen(p.x, p.y + pinY((int)i));
            const bool connected = i < n.inputs.size() && !n.inputs[i].empty();
            const bool hot = hoverPinNode == n.id && hoverPinIsInput && hoverPin == (int)i;
            const ImU32 pc = dataTypeColor(n.def->inputs[i].type, alpha);
            if (connected || hot) dl->AddCircleFilled(c, kPinR * z * (hot ? 1.35f : 1.0f), pc);
            else dl->AddCircleFilled(c, kPinR * z, IM_COL32(30, 31, 36, 255));
            dl->AddCircle(c, kPinR * z * (hot ? 1.35f : 1.0f), pc, 0, 1.5f);
            if (n.def->inputs[i].multi) dl->AddCircle(c, kPinR * z * 1.6f, withAlpha(pc, 0.5f), 0, 1.0f);
        }
        for (size_t o = 0; o < n.def->outputs.size(); ++o) {
            const ImVec2 c = toScreen(p.x + kNodeW, p.y + pinY((int)o));
            const bool hot = hoverPinNode == n.id && !hoverPinIsInput && hoverPin == (int)o;
            dl->AddCircleFilled(c, kPinR * z * (hot ? 1.35f : 1.0f), dataTypeColor(n.def->outputs[o].type, alpha));
        }
        if (hoverNode == n.id && hoverPin < 0 && graph_.mode == Mode::None) tooltipNode = n.id;
    }

    // box selection rectangle
    if (graph_.mode == Mode::BoxSelect) {
        const ImVec2 a(std::min(graph_.dragStart.x, mouse.x), std::min(graph_.dragStart.y, mouse.y)), b(std::max(graph_.dragStart.x, mouse.x), std::max(graph_.dragStart.y, mouse.y));
        dl->AddRectFilled(a, b, IM_COL32(90, 150, 255, 40));
        dl->AddRect(a, b, IM_COL32(90, 150, 255, 200));
    }

    if (readOnly) {
        const char* ro = "LOCKED ASSET INSTANCE: read-only (Unlock in the bar above to edit)";
        dl->AddText(ImVec2(cmin.x + 10, cmin.y + 8), ImGui::ColorConvertFloat4ToU32(kColWarning), ro);
        dl->AddRect(cmin, cmax, ImGui::ColorConvertFloat4ToU32(ImVec4(kColWarning.x, kColWarning.y, kColWarning.z, 0.6f)), 0, 0, 3.0f);
    }
    // empty-graph hint
    if (gp->nodes().empty()) {
        const char* hint = "Empty graph. Press Tab or right-click to add a node, or pick a recipe from the Recipes menu.";
        const ImVec2 ts = ImGui::CalcTextSize(hint);
        dl->AddText(ImVec2(cmin.x + (csize.x - ts.x) * 0.5f, cmin.y + (csize.y - ts.y) * 0.5f), IM_COL32(140, 144, 156, 255), hint);
    }
    // legend (bottom-left)
    {
        float lx = cmin.x + 10;
        const float ly = cmax.y - ImGui::GetTextLineHeight() - 8;
        std::string legend;
        for (DataType t : kDataTypes) {
            dl->AddCircleFilled(ImVec2(lx + 4, ly + ImGui::GetTextLineHeight() * 0.5f), 4, dataTypeColor(t));
            dl->AddText(ImVec2(lx + 12, ly), IM_COL32(150, 154, 166, 255), dataTypeName(t));
            lx += 22 + ImGui::CalcTextSize(dataTypeName(t)).x;
            legend += std::string(legend.empty() ? "" : " ") + dataTypeName(t);
        }
        testRecordText("graph:legend", legend);
        char zbuf[32];
        std::snprintf(zbuf, sizeof(zbuf), "%d%%", (int)std::lround(z * 100));
        dl->AddText(ImVec2(lx + 6, ly), IM_COL32(110, 114, 126, 255), zbuf);
    }
    dl->PopClipRect();

    // tooltips
    if (hoverPin >= 0 && graph_.mode == Mode::None) {
        if (const Node* n = gp->find(hoverPinNode)) {
            const PortDef& pd = hoverPinIsInput ? n->def->inputs[(size_t)hoverPin] : n->def->outputs[(size_t)hoverPin];
            ImGui::SetTooltip("%s %s '%s' (%s%s%s)%s%s", hoverPinIsInput ? "input" : "output", n->name.c_str(), pd.name.c_str(), dataTypeName(pd.type), pd.multi ? ", many" : "",
                              pd.optional ? ", optional" : "", pd.help.empty() ? "" : "\n", pd.help.c_str());
        }
    } else if (tooltipNode && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
        const Node* n = gp->find(tooltipNode);
        const NodeStatus* st = evp ? evp->status(tooltipNode) : nullptr;
        if (n && st && (!st->error.empty() || !st->warnings.empty())) {
            ImGui::BeginTooltip();
            ImGui::PushTextWrapPos(ImGui::GetFontSize() * 30);
            if (!st->error.empty()) ImGui::TextColored(kColError, "Error: %s", st->error.c_str());
            for (const std::string& w : st->warnings) ImGui::TextColored(kColWarning, "Warning: %s", w.c_str());
            ImGui::PopTextWrapPos();
            ImGui::EndTooltip();
        } else if (n) {
            ImGui::BeginTooltip();
            ImGui::PushTextWrapPos(ImGui::GetFontSize() * 30);
            ImGui::Text("%s  (%s)", n->name.c_str(), n->def->label.c_str());
            ImGui::TextDisabled("%s", n->def->description.c_str());
            if (!n->comment.empty()) ImGui::Text("Comment: %s", n->comment.c_str());
            ImGui::TextDisabled(n->isContainer() ? "Double-click or Enter: go inside" : "Double-click: display in the viewport");
            ImGui::PopTextWrapPos();
            ImGui::EndTooltip();
        }
    }

    graphAddNodePopup();
    graphNodeContextMenu();
    ImGui::End();
}

void App::graphNodeContextMenu() {
    Graph& g = viewGraph();
    if (!ImGui::BeginPopup("##node_context")) return;
    const Node* n = g.find(graph_.contextNode);
    if (!n) {
        ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
        return;
    }
    // The chosen item runs after the menu is drawn: a failed command rebuilds the nodes (App::edit), so
    // `n` must not be used after one.
    const NodeId id = n->id;
    const std::string name = Session::nodePath(*n);
    const std::string shortName = n->name;
    const bool container = n->isContainer();
    const bool readOnly = viewReadOnly();
    json update;
    bool remove = false;
    enum class Act { None, Enter, Collapse, Expand, SaveAsset, Unlock } act = Act::None;
    ImGui::TextDisabled("%s  (%s)", n->name.c_str(), n->def->name.c_str());
    ImGui::Separator();
    if (ImGui::MenuItem("Display", nullptr, g.displayNode == id)) update = {{"node", name}, {"display", true}};
    testRecord("ctx:Display");
    if (ImGui::MenuItem("Bypass", nullptr, n->bypass)) update = {{"node", name}, {"bypass", !n->bypass}};
    testRecord("ctx:Bypass");
    if (container) {
        if (recMenuItem("ctx:Enter", "Go inside", "Enter")) act = Act::Enter;
        if (recMenuItem("ctx:Expand", "Expand subnet", nullptr, false, !readOnly)) act = Act::Expand;
        if (recMenuItem("ctx:SaveAsset", "Save as Asset...", nullptr, false, !readOnly)) act = Act::SaveAsset;
        if (n->locked && recMenuItem("ctx:Unlock", "Unlock asset instance", nullptr, false, !readOnly)) act = Act::Unlock;
    }
    if (recMenuItem("ctx:Collapse", selection.size() > 1 ? "Collapse selection into subnet" : "Collapse into subnet", "Ctrl+Shift+C", false, !readOnly)) act = Act::Collapse;
    ImGui::Separator();
    if (ImGui::BeginMenu("Rename")) {
        if (graph_.renaming != id) {
            graph_.renaming = id;
            graph_.renameBuf = shortName;
            ImGui::SetKeyboardFocusHere();
        }
        if (ImGui::InputText("##rename", &graph_.renameBuf, ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll)) {
            if (graph_.renameBuf != shortName) update = {{"node", name}, {"name", graph_.renameBuf}};
            graph_.renaming = 0;
            ImGui::CloseCurrentPopup();
        }
        ImGui::TextDisabled("Enter to apply");
        ImGui::EndMenu();
    } else if (graph_.renaming == id) {
        graph_.renaming = 0;
    }
    if (ImGui::MenuItem("Copy name")) {
        ImGui::SetClipboardText(shortName.c_str());
        status("Copied '" + shortName + "'");
    }
    ImGui::Separator();
    if (ImGui::MenuItem("Delete", "Del", false, !readOnly)) remove = true;
    ImGui::EndPopup();
    switch (act) {
        case Act::Enter: enterContainer(id); return;
        case Act::Collapse: collapseSelection(); return;
        case Act::Expand: expandContainer(id); return;
        case Act::SaveAsset: openSaveAsset(id); return;
        case Act::Unlock: unlockAsset(id); return;
        case Act::None: break;
    }
    if (!update.is_null()) run("update_node", update);
    if (remove) {
        if (!selection.count(id)) select(id);
        deleteSelection();
    }
}

void App::graphAddNodePopup() {
    ImGui::SetNextWindowSizeConstraints(ImVec2(graph_.addLink == GraphView::AddLink::None ? 320.0f : 440.0f, 0), ImVec2(520, 520)); // room for the port names
    if (!ImGui::BeginPopup("##add_node")) return;
    Graph& g = viewGraph();
    using AddLink = GraphView::AddLink;
    // The pin a dropped wire came from. It can be gone by now (MCP edits, undo): then this is a plain add-node popup.
    const Node* linkNode = graph_.addLink == AddLink::None ? nullptr : g.findByName(graph_.addLinkNode);
    const bool after = graph_.addLink == AddLink::AfterOutput;
    if (linkNode && (graph_.addLinkPort < 0 || graph_.addLinkPort >= (int)(after ? linkNode->def->outputs.size() : linkNode->def->inputs.size()))) linkNode = nullptr;
    if (!linkNode) graph_.addLink = AddLink::None;
    const DataType linkType = !linkNode ? DataType::None : after ? linkNode->def->outputs[(size_t)graph_.addLinkPort].type : linkNode->def->inputs[(size_t)graph_.addLinkPort].type;
    // The port of a node type the wire would go to: its first input (after an output) or output (before an input) of that type.
    const auto linkPort = [&](const NodeTypeDef& d) {
        const auto& ports = after ? d.inputs : d.outputs;
        for (size_t k = 0; k < ports.size(); ++k)
            if (ports[k].type == linkType) return (int)k;
        return -1;
    };
    auto create = [&](const NodeTypeDef* d) {
        const std::string parent = viewParentPath();
        if (linkNode) {
            // One edit (one undo step): the node, placed so that its pin is where the wire was dropped, and the wire.
            const int port = linkPort(*d);
            if (port < 0) return;
            const float x = graph_.addPopupGraphPos.x - (after ? 0.0f : kNodeW), y = graph_.addPopupGraphPos.y - pinY(port);
            // The wire names the new node, so the name is chosen here (as the graph would: the type's short name and a number).
            const std::string stem = d->name.substr(d->name.find('.') == std::string::npos ? 0 : d->name.find('.') + 1);
            std::string name;
            for (int k = 1; name.empty() || g.findByName(name); ++k) name = stem + std::to_string(k);
            json make = {{"op", "create"}, {"type", d->name}, {"name", name}, {"position", json::array({std::round(x), std::round(y)})}};
            json wire = {{"op", "connect"}};
            if (after) wire.update({{"from", Session::nodePath(*linkNode)}, {"from_output", graph_.addLinkPort}, {"to", name}, {"to_input", port}});
            else wire.update({{"from", name}, {"from_output", port}, {"to", Session::nodePath(*linkNode)}, {"to_input", graph_.addLinkPort}});
            if (!parent.empty()) make["parent"] = wire["parent"] = parent;
            const std::string other = linkNode->name; // (linkNode must not be used after run)
            CommandResult r;
            if (run("edit_graph", {{"operations", json::array({make, wire})}}, &r)) {
                if (const Node* n = viewGraph().findByName(name)) {
                    select(n->id);
                    status(after ? "Created " + n->name + " after " + other : "Created " + n->name + " before " + other);
                }
            }
            graph_.addLink = AddLink::None;
            ImGui::CloseCurrentPopup();
            return;
        }
        json args = {{"type", d->name}, {"position", json::array({std::round(graph_.addPopupGraphPos.x), std::round(graph_.addPopupGraphPos.y)})}};
        if (!parent.empty()) args["parent"] = parent;
        // Houdini-style: wire the single selected node into the new node's first matching input.
        if (selection.size() == 1 && !d->inputs.empty()) {
            const Node* src = g.find(*selection.begin());
            if (src && !src->def->outputs.empty() && src->def->outputs[0].type == d->inputs[0].type) args["inputs"] = {{d->inputs[0].name, src->name}};
        }
        CommandResult r;
        if (run("create_node", args, &r)) {
            if (const Node* n = viewGraph().findByName(r.data.value("name", ""))) { // (`g` is not used after a command)
                select(n->id);
                status("Created " + n->name);
            }
        }
        ImGui::CloseCurrentPopup();
    };
    if (linkNode) {
        const PortDef& pd = after ? linkNode->def->outputs[(size_t)graph_.addLinkPort] : linkNode->def->inputs[(size_t)graph_.addLinkPort];
        ImGui::TextDisabled("Add node %s %s.%s", after ? "after" : "before", linkNode->name.c_str(), pd.name.c_str());
        ImGui::SameLine();
        ImGui::TextColored(dataTypeColorV(linkType), "(%s)", dataTypeName(linkType));
    } else {
        ImGui::TextDisabled("Add node");
    }
    testRecord(linkNode ? (after ? "add:after" : "add:before") : "add:plain");
    if (graph_.focusSearch) {
        ImGui::SetKeyboardFocusHere();
        graph_.focusSearch = false;
    }
    ImGui::SetNextItemWidth(-1);
    if (ImGui::InputTextWithHint("##search", "search name, label or description", &graph_.search)) graph_.searchSel = 0;
    testRecord("add:search");
    const std::string q = lower(graph_.search);
    auto all = NodeRegistry::instance().all();
    if (linkNode) {
        all.erase(std::remove_if(all.begin(), all.end(), [&](const NodeTypeDef* d) { return linkPort(*d) < 0; }), all.end());
        if (all.empty()) ImGui::TextDisabled("No node type connects to %s", dataTypeName(linkType));
    }
    // What a row adds when the popup wires the node: the port the wire goes to.
    const auto portNote = [&](const NodeTypeDef& d) {
        if (!linkNode) return d.name;
        const int k = linkPort(d);
        return d.name + (after ? "  > " + d.inputs[(size_t)k].name : "  " + d.outputs[(size_t)k].name + " >");
    };
    if (!q.empty()) {
        std::vector<std::pair<int, const NodeTypeDef*>> hits;
        for (const NodeTypeDef* d : all)
            if (int s = searchScore(*d, q)) hits.push_back({s, d});
        std::stable_sort(hits.begin(), hits.end(), [](const auto& x, const auto& y) { return x.first > y.first; });
        if (ImGui::IsKeyPressed(ImGuiKey_DownArrow)) graph_.searchSel = std::min(graph_.searchSel + 1, (int)hits.size() - 1);
        if (ImGui::IsKeyPressed(ImGuiKey_UpArrow)) graph_.searchSel = std::max(graph_.searchSel - 1, 0);
        const bool enter = ImGui::IsKeyPressed(ImGuiKey_Enter) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter);
        if (hits.empty()) ImGui::TextDisabled("No node type matches '%s'", graph_.search.c_str());
        if (ImGui::BeginChild("##hits", ImVec2(0, std::min(360.0f, (float)hits.size() * ImGui::GetTextLineHeightWithSpacing() + 8)), ImGuiChildFlags_None)) {
            for (int k = 0; k < (int)hits.size(); ++k) {
                const NodeTypeDef* d = hits[(size_t)k].second;
                ImGui::PushID(d->name.c_str());
                const bool selected = k == graph_.searchSel;
                ImGui::PushStyleColor(ImGuiCol_Text, dataTypeColorV(d->outputs.empty() ? (d->inputs.empty() ? DataType::None : d->inputs[0].type) : d->outputs[0].type));
                ImGui::Bullet();
                ImGui::PopStyleColor();
                ImGui::SameLine();
                if (ImGui::Selectable(d->label.c_str(), selected)) create(d);
                if (selected && (ImGui::IsKeyPressed(ImGuiKey_DownArrow) || ImGui::IsKeyPressed(ImGuiKey_UpArrow))) ImGui::SetScrollHereY(0.5f);
                ImGui::SameLine(ImGui::GetContentRegionAvail().x * 0.5f + 20);
                ImGui::TextDisabled("%s", portNote(*d).c_str());
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", d->description.c_str());
                ImGui::PopID();
            }
        }
        ImGui::EndChild();
        if (enter && !hits.empty()) create(hits[(size_t)std::clamp(graph_.searchSel, 0, (int)hits.size() - 1)].second);
        if (!hits.empty()) {
            const NodeTypeDef* d = hits[(size_t)std::clamp(graph_.searchSel, 0, (int)hits.size() - 1)].second;
            ImGui::Separator();
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + 420);
            ImGui::TextDisabled("%s", d->description.c_str());
            ImGui::PopTextWrapPos();
        }
    } else {
        // category tree: "Geometry/Primitive" -> Geometry > Primitive > items
        std::map<std::string, std::map<std::string, std::vector<const NodeTypeDef*>>> tree;
        for (const NodeTypeDef* d : all) {
            const size_t slash = d->category.find('/');
            const std::string top = slash == std::string::npos ? d->category : d->category.substr(0, slash);
            const std::string sub = slash == std::string::npos ? std::string() : d->category.substr(slash + 1);
            tree[top.empty() ? "Other" : top][sub].push_back(d);
        }
        for (auto& [top, subs] : tree) {
            if (!ImGui::BeginMenu(top.c_str())) continue;
            for (auto& [sub, defs] : subs) {
                const bool flat = sub.empty();
                if (!flat && !ImGui::BeginMenu(sub.c_str())) continue;
                for (const NodeTypeDef* d : defs) {
                    if (ImGui::MenuItem(d->label.c_str(), portNote(*d).c_str())) create(d);
                    if (ImGui::IsItemHovered()) {
                        ImGui::BeginTooltip();
                        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 28);
                        ImGui::TextUnformatted(d->description.c_str());
                        ImGui::PopTextWrapPos();
                        ImGui::EndTooltip();
                    }
                }
                if (!flat) ImGui::EndMenu();
            }
            ImGui::EndMenu();
        }
    }
    if (ImGui::IsKeyPressed(ImGuiKey_Escape)) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

} // namespace vfx::app

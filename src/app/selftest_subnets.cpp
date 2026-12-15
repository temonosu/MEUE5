// Self-test step 6d (docs/spec/12-gui.md §5): subnets, loops and assets in the GUI (REQ-GUI-016..018).
//   - collapse a selection (Ctrl+Shift+C) and expand it again (context menu), each undone and redone
//   - dive into a container (double-click / Enter) and out again (U / Backspace / breadcrumb)
//   - the Node Graph, Parameters and Viewport follow the graph being viewed; interface nodes and
//     containers look distinct
//   - promote an inner parameter from its context menu and edit it on the container
//   - Save as Asset into a user directory inside the self-test directory, the Assets panel lists it as a
//     user asset, Create makes an instance
//   - a locked asset instance is read-only inside; Unlock makes it editable
//   - foreach_shatter_pieces: the iteration selector of the viewport / inspector picks the loop pass
#include "app/selftest_util.h"

#include <imgui_internal.h>

#include <cmath>
#include <cstdlib>
#include <filesystem>

namespace vfx::app {

namespace fs = std::filesystem;

void runSubnetPass(App& app, GLFWwindow* window, Offscreen& off, const std::string& dir, Checker& c) {
    InputDriver d(app, window, off);
    Session& s = app.session();
    Graph& g = s.graph();
    std::string err;
    auto shot = [&](const char* name, const std::string& what) { c.ok(off.writePng((fs::path(dir) / name).string(), &err), std::string(name) + " (" + what + ")"); };
    auto R = [&](const std::string& key) { return testRect(key, 3); };
    auto clickKey = [&](const std::string& key) {
        const TestRect* r = R(key);
        if (!r) {
            std::printf("  (widget '%s' not found)\n", key.c_str());
            return false;
        }
        d.click(r->center());
        return true;
    };
    auto vg = [&]() -> Graph& { return app.viewGraph(); };
    auto vid = [&](const char* n) -> NodeId {
        const Node* x = vg().findByName(n);
        return x ? x->id : 0;
    };
    auto header = [&](NodeId i) {
        TestRect r;
        app.graphNodeRect(i, r.min, r.max);
        return ImVec2((r.min.x + r.max.x) * 0.5f, r.min.y + 9.0f * app.graphZoom());
    };
    auto settle = [&](int minFrames, int maxFrames) {
        const uint64_t before = app.viewportInfo().renders;
        for (int k = 0; k < maxFrames; ++k) {
            d.frame();
            if (k + 1 >= minFrames && app.viewportInfo().renders != before) {
                d.frame(2);
                return;
            }
        }
    };
    auto countType = [&](const Graph& gr, const char* prefix) {
        int n = 0;
        for (const auto& x : gr.nodes())
            if (x->def->name.rfind(prefix, 0) == 0) ++n;
        return n;
    };

    // The user's asset directory for this run: inside the self-test directory (the real one is not touched).
    const fs::path userDir = fs::absolute(fs::path(dir) / "user dir");
    std::error_code ec;
    // Start empty: assets saved by an earlier run in the same directory would turn "save" into "replace".
    fs::remove_all(userDir, ec);
    fs::create_directories(userDir, ec);
    const char* oldUser = std::getenv("VFXTOOL_USER_DIR");
    const std::string oldUserValue = oldUser ? oldUser : "";
    setenv("VFXTOOL_USER_DIR", userDir.string().c_str(), 1);
    s.rescanAssets();
    c.ok(Session::userDirectory() == userDir.string(), "assets: VFXTOOL_USER_DIR points the user asset directory into the self-test directory (" + Session::userDirectory() + ")");

    // ------------------------------------------------------------ collapse / expand
    s.newProject();
    app.setViewPath({});
    app.clearSelection();
    s.execute("edit_graph",
              {{"operations", json::array({{{"op", "create"}, {"type", "img.noise"}, {"name", "noise1"}, {"position", {0, 0}}, {"params", {{"width", 128}, {"height", 128}, {"scale", 4.0}}}},
                                           {{"op", "create"}, {"type", "img.levels"}, {"name", "levels1"}, {"position", {230, 0}}, {"inputs", {{"image", "noise1"}}}},
                                           {{"op", "create"}, {"type", "img.ramp"}, {"name", "colour"}, {"position", {460, 0}}, {"inputs", {{"image", "levels1"}}}, {"display", true}}})}},
              "gui");
    app.frameGraph();
    d.focus();
    d.frame(4);
    app.select(vid("noise1"));
    app.select(vid("levels1"), true);
    d.click(header(vid("levels1"))); // focus the graph (a click on a selected node keeps the selection)
    d.frame();
    const size_t undo0 = s.undoCount();
    d.chord(ImGuiKey_C, true, true);
    d.frame(3);
    const Node* sub = nullptr;
    for (const auto& x : g.nodes())
        if (x->isContainer()) sub = x.get();
    c.ok(sub && sub->def->name == "flow.subnet" && !g.findByName("noise1") && !g.findByName("levels1") && g.findByName("colour") && s.undoCount() == undo0 + 1,
         "subnets: Ctrl+Shift+C collapses the selected nodes into a subnet (one undo step)");
    const std::string subName = sub ? sub->name : "";
    const NodeId subId = sub ? sub->id : 0;
    c.ok(sub && sub->sub->findByName("noise1") && sub->sub->findByName("levels1") && countType(*sub->sub, "flow.output_") == 1,
         "subnets: the subnet holds the two nodes and an output interface node");
    {
        const Node* colour = g.findByName("colour");
        c.ok(colour && !colour->inputs.empty() && !colour->inputs[0].empty() && colour->inputs[0][0].node == subId, "subnets: the downstream node is wired to the subnet's output");
    }
    d.frame(2);
    c.ok(!testText("graph:container:" + subName).empty(), "subnets: the container shows its inner node count (\"" + testText("graph:container:" + subName) + "\")");
    app.run("undo", json::object());
    d.frame(2);
    c.ok(g.findByName("noise1") && g.findByName("levels1") && countType(g, "flow.subnet") == 0, "subnets: undo restores the nodes that were collapsed");
    app.run("redo", json::object());
    d.frame(2);
    sub = g.findByName(subName);
    c.ok(sub && sub->isContainer() && !g.findByName("noise1"), "subnets: redo collapses again");

    // ------------------------------------------------------------ dive in / out
    sub = g.findByName(subName);
    if (sub) d.doubleClick(header(sub->id));
    d.frame(3);
    c.ok(app.viewPath().size() == 1 && vg().owner() && vg().owner()->name == subName && vg().findByName("noise1"),
         "subnets: double-clicking a container goes inside (the Node Graph shows its nodes)");
    c.ok(testText("graph:breadcrumb") == "Top/" + subName, "subnets: the breadcrumb bar shows the path (\"" + testText("graph:breadcrumb") + "\")");
    std::string ifaceName;
    for (const auto& x : vg().nodes())
        if (x->def->interfaceRole != InterfaceRole::None) ifaceName = x->name;
    c.ok(!ifaceName.empty() && testText("graph:iface:" + ifaceName) == "output", "subnets: the interface node is drawn as a port (" + ifaceName + ")");
    // the viewport follows the inner graph: display levels1 inside
    if (NodeId lv = vid("levels1")) d.doubleClick(header(lv));
    app.forceViewportRender();
    settle(2, 30);
    {
        const auto vi = app.viewportInfo();
        c.ok(vg().displayNode == vid("levels1") && vi.hasTexture && vi.error.empty() && vi.type == DataType::Image,
             "subnets: double-clicking an inner node shows it in the viewport (cooked inside the subnet)" + (vi.error.empty() ? std::string() : ": " + vi.error));
    }
    shot("subnet_inside.png", "inside a subnet: breadcrumb, interface node, inner display");
    if (const Node* nz = vg().findByName("noise1")) {
        const float x0 = nz->x;
        const NodeId nzId = nz->id;
        app.clearSelection();
        const ImVec2 h = header(nzId);
        d.drag(h, ImVec2(h.x + 60, h.y + 30), 0, 6);
        d.frame(2);
        const Node* moved = vg().find(nzId);
        c.ok(moved && moved->x > x0 + 20, "subnets: dragging an inner node moves it (x " + std::to_string((int)x0) + " -> " + std::to_string(moved ? (int)moved->x : -1) + ")");
    }
    // promote noise1.scale from the parameter context menu
    app.select(vid("noise1"));
    d.frame(3);
    {
        const TestRect* r = R("paraml:scale");
        if (r) d.click(r->center(), 1);
        d.frame(2);
        const bool clicked = clickKey("pctx:Promote");
        d.frame(3);
        const Node* cont = g.findByName(subName);
        const Node* inner = cont ? cont->sub->findByName("noise1") : nullptr;
        size_t k = inner ? inner->def->params.size() : 0;
        if (inner)
            for (size_t i = 0; i < inner->def->params.size(); ++i)
                if (inner->def->params[i].name == "scale") k = i;
        c.ok(clicked && cont && cont->params.size() > cont->baseParamCount && inner && k < inner->params.size() && inner->params[k].expr[0].find("../scale") != std::string::npos,
             "promote: the parameter context menu promotes noise1.scale to the subnet (the inner value reads ch(\"../scale\"))");
        d.frame(2);
        c.ok(R("expr:scale:0") != nullptr, "promote: the inner parameter now shows the expression that follows the container");
    }
    // U goes up and selects the container
    d.click(header(vid("noise1")));
    d.key(ImGuiKey_U);
    d.frame(2);
    c.ok(app.viewPath().empty() && app.primary == subId, "subnets: U goes back up to the top level and selects the container");
    // Enter goes in, Backspace (nothing selected) comes out
    d.click(header(subId));
    d.key(ImGuiKey_Enter);
    d.frame(2);
    const bool enterIn = app.viewPath().size() == 1;
    app.clearSelection();
    d.frame();
    d.key(ImGuiKey_Backspace);
    d.frame(2);
    c.ok(enterIn && app.viewPath().empty() && g.findByName(subName), "subnets: Enter on a selected container goes in, Backspace with nothing selected comes out");
    // edit the promoted parameter on the container
    app.select(subId);
    d.frame(3);
    {
        c.ok(R("params:promoted") != nullptr && testText("params:container") == "3", "promote: the container's Parameters show a Promoted section (3 inner nodes)");
        const TestRect* r = R("paramw:scale");
        if (r) {
            // Cmd/Ctrl+click turns the slider into a text field
            ImGui::GetIO().AddKeyEvent(InputDriver::shortcutMod(), true);
            d.click(r->center());
            ImGui::GetIO().AddKeyEvent(InputDriver::shortcutMod(), false);
            d.frame();
            d.replaceText("9.5");
            d.key(ImGuiKey_Enter);
            d.frame(2);
        }
        const Node* cont = g.findByName(subName);
        const Node* inner = cont ? cont->sub->findByName("noise1") : nullptr;
        double v = -1;
        if (inner)
            if (Evaluator* ev = s.evaluatorFor(*inner)) try {
                    const EvalParams ep = ev->evalParams(*inner, s.frame());
                    for (size_t i = 0; i < inner->def->params.size(); ++i)
                        if (inner->def->params[i].name == "scale") v = ep.entries[i].v[0];
                } catch (const std::exception&) {
                }
        if (cont && std::fabs(v - 9.5) >= 1e-6) std::printf("  (container scale = %g, rect %s, status: %s)\n", cont->param("scale").v[0], r ? "found" : "missing", app.statusMessage().c_str());
        c.ok(r && std::fabs(v - 9.5) < 1e-6, "promote: typing 9.5 into the container's promoted 'scale' drives noise1.scale inside (" + std::to_string(v) + ")");
    }
    // expand through the context menu, undo, redo
    {
        d.click(header(subId), 1);
        d.frame(2);
        const bool clicked = clickKey("ctx:Expand");
        d.frame(3);
        c.ok(clicked && !g.findByName(subName) && g.findByName("noise1") && g.findByName("levels1") && countType(g, "flow.") == 0,
             "subnets: Expand subnet (context menu) puts the inner nodes back at the top level");
        app.run("undo", json::object());
        d.frame(2);
        c.ok(g.findByName(subName) && !g.findByName("noise1"), "subnets: undo of the expand restores the subnet");
    }

    // ------------------------------------------------------------ Save as Asset, Assets panel, Create
    app.select(subId);
    d.frame(3);
    {
        const bool opened = clickKey("params:save_asset");
        d.frame(3);
        const TestRect* nm = R("sa:name");
        if (nm) {
            d.click(nm->center());
            d.replaceText("gui_selftest_asset");
            d.key(ImGuiKey_Tab);
        }
        if (const TestRect* lb = R("sa:label")) {
            d.click(lb->center());
            d.replaceText("GUI Self-test Asset");
            d.key(ImGuiKey_Tab);
        }
        d.frame();
        const bool saved = clickKey("sa:save");
        d.frame(3);
        bool file = false;
        for (const auto& e : fs::recursive_directory_iterator(userDir, ec))
            if (e.path().extension() == ".vfxasset" && e.path().stem().string().find("gui_selftest_asset") != std::string::npos) file = true;
        c.ok(opened && nm && saved && file, "assets: Save as Asset... writes gui_selftest_asset.vfxasset into the user asset directory");
        const Node* cont = g.findByName(subName);
        c.ok(cont && cont->asset == "gui_selftest_asset", "assets: the saved container becomes an instance of the new asset");
    }
    app.focusPanel("Assets");
    d.frame(4);
    c.ok(testText("assets:source:gui_selftest_asset") == "user" && testText("assets:source:wispy_noise") == "builtin",
         "assets: the Assets panel lists the new asset as a user asset and the built-in ones as built-in");
    shot("assets_panel.png", "Assets panel with built-in and user assets");
    {
        const size_t before = g.nodes().size();
        const bool clicked = clickKey("assets:create:gui_selftest_asset");
        d.frame(3);
        const Node* inst = nullptr;
        for (const auto& x : g.nodes())
            if (x->asset == "gui_selftest_asset" && x->name != subName) inst = x.get();
        c.ok(clicked && g.nodes().size() == before + 1 && inst && inst->locked && inst->sub && inst->sub->findByName("noise1"),
             "assets: Create in the Assets panel makes a (locked) instance of the user asset");
    }

    // ------------------------------------------------------------ locked asset instance: read-only inside
    s.newProject();
    app.setViewPath({});
    app.clearSelection();
    s.execute("apply_recipe", {{"name", "asset_magic_ring"}, {"mode", "replace"}}, "gui");
    app.frameGraph();
    d.frame(4);
    if (const Node* ring = g.findByName("ring")) {
        const NodeId ringId = ring->id;
        c.ok(ring->locked && !ring->asset.empty(), "locked: the recipe's ring is a locked instance of asset." + ring->asset);
        d.doubleClick(header(ringId));
        d.frame(3);
        const size_t inner = vg().nodes().size();
        c.ok(app.viewPath().size() == 1 && app.viewReadOnly() && R("crumb:unlock") != nullptr, "locked: inside a locked instance the view is read-only and the breadcrumb offers Unlock");
        shot("locked_asset.png", "inside a locked asset instance (read-only)");
        // select an inner node, try to delete it and to edit a parameter
        NodeId victim = 0;
        size_t pk = 0;
        for (const auto& x : vg().nodes()) {
            if (x->def->interfaceRole != InterfaceRole::None) continue;
            for (size_t i = 0; i < x->def->params.size(); ++i)
                if (x->def->params[i].type == ParamType::Float && x->params[i].link.empty() && !x->params[i].hasExpr()) {
                    victim = x->id;
                    pk = i;
                    break;
                }
        }
        double before = 0, after = 0;
        if (victim) {
            d.click(header(victim));
            d.frame(2);
            d.key(ImGuiKey_Delete);
            d.frame(2);
            before = vg().find(victim) ? vg().find(victim)->params[pk].v[0] : 0;
            const std::string pname = vg().find(victim) ? vg().find(victim)->def->params[pk].name : "";
            if (const TestRect* r = R("paramw:" + pname)) {
                ImGui::GetIO().AddKeyEvent(InputDriver::shortcutMod(), true);
                d.click(r->center());
                ImGui::GetIO().AddKeyEvent(InputDriver::shortcutMod(), false);
                d.frame();
                d.replaceText("0.123");
                d.key(ImGuiKey_Enter);
                d.frame(2);
            }
            else std::printf("  (no widget for %s)\n", pname.c_str());
            after = vg().find(victim) ? vg().find(victim)->params[pk].v[0] : -1;
        }
        c.ok(victim && vg().nodes().size() == inner && vg().find(victim) && before == after && testText("params:readonly") == "1",
             "locked: Delete and parameter edits are refused inside, the Parameters panel says read-only");
        const bool clicked = clickKey("crumb:unlock");
        d.frame(3);
        const Node* r2 = g.findByName("ring");
        c.ok(clicked && r2 && !r2->locked && !app.viewReadOnly(), "locked: Unlock (unlock_asset) makes the instance editable");
        app.run("undo", json::object());
        d.frame(2);
        r2 = g.findByName("ring");
        c.ok(r2 && r2->locked && app.viewReadOnly(), "locked: undo locks it again");
        app.setViewPath({});
    } else {
        c.ok(false, "locked: the asset_magic_ring recipe has a 'ring' asset instance");
    }

    // ------------------------------------------------------------ foreach: the iteration selector
    s.newProject();
    app.setViewPath({});
    app.clearSelection();
    s.execute("apply_recipe", {{"name", "foreach_shatter_pieces"}, {"mode", "replace"}}, "gui");
    app.frameGraph();
    d.frame(4);
    if (const Node* loop = g.findByName("pieces")) {
        d.doubleClick(header(loop->id));
        d.frame(3);
        const NodeId tint = vid("piece_tint");
        if (tint) d.doubleClick(header(tint));
        app.forceViewportRender();
        settle(2, 40);
        const DataPtr d0 = app.viewData();
        const std::string sum0 = Session::summarize(d0).dump();
        const auto vi0 = app.viewportInfo();
        c.ok(app.viewPath().size() == 1 && app.iterations().size() == 1 && vi0.hasTexture && vi0.error.empty(),
             "loops: inside the foreach the viewport shows piece_tint for iteration 0" + (vi0.error.empty() ? std::string() : ": " + vi0.error));
        const std::string t0 = testText("vp:iter:0");
        const int count = t0.find('/') != std::string::npos ? std::atoi(t0.substr(t0.find('/') + 1).c_str()) : -1;
        c.ok(count > 2, "loops: the iteration selector knows how many passes the loop ran (\"" + t0 + "\")");
        if (const TestRect* r = R("vp:iter:0")) {
            d.doubleClick(ImVec2(r->min.x + 20, r->center().y));
            d.replaceText("2");
            d.key(ImGuiKey_Enter);
        }
        settle(2, 40);
        const DataPtr d2 = app.viewData();
        c.ok(app.iterations().size() == 1 && app.iterations()[0] == 2 && d2 && d2 != d0 && Session::summarize(d2).dump() != sum0 && app.viewportInfo().error.empty(),
             "loops: typing 2 into the viewport's iteration field shows that pass (other piece, other data)");
        shot("foreach_iteration.png", "foreach loop: piece_tint at iteration 2");
        app.focusPanel("Inspector");
        d.frame(3);
        c.ok(R("insp:iter:0") != nullptr && testText("insp:iter:0").rfind("2/", 0) == 0, "loops: the Inspector shows the same iteration selector (\"" + testText("insp:iter:0") + "\")");
        // a playblast inside the loop renders that pass
        App::PlayblastSettings ps;
        ps.start = ps.end = 0;
        ps.size = 96;
        ps.directory = (fs::path(dir) / "playblast loop").string();
        const std::vector<std::string> files = app.playblast(ps, &err);
        c.ok(files.size() == 1 && fs::exists(files.empty() ? fs::path() : fs::path(files[0])), "loops: a playblast inside the loop renders the inner display node (" + std::to_string(files.size()) + " file)");
        app.setViewPath({});
    } else {
        c.ok(false, "loops: the foreach_shatter_pieces recipe has the 'pieces' loop");
    }

    // ------------------------------------------------------------ rejected commands inside containers
    // A failed command restores the project snapshot, which rebuilds every node and frees the inner graphs
    // of containers (and a container's own type). The panels must look the graph / node / type up again
    // after each command (run these under ASan: a stale reference is a heap-use-after-free).
    s.newProject();
    app.setViewPath({});
    app.clearSelection();
    s.execute("edit_graph",
              {{"operations", json::array({{{"op", "create"}, {"type", "img.noise"}, {"name", "noise1"}, {"position", {0, 0}}, {"params", {{"width", 64}, {"height", 64}}}},
                                           {{"op", "create"}, {"type", "img.levels"}, {"name", "levels1"}, {"position", {230, 0}}, {"inputs", {{"image", "noise1"}}}},
                                           {{"op", "create"}, {"type", "img.noise"}, {"name", "other"}, {"position", {0, 200}}, {"params", {{"width", 64}, {"height", 64}}}},
                                           {{"op", "create"}, {"type", "img.ramp"}, {"name", "colour"}, {"position", {460, 0}}, {"inputs", {{"image", "levels1"}}}, {"display", true}}})}},
              "gui");
    const std::string fxPath = s.execute("collapse_nodes", {{"nodes", json::array({"noise1", "levels1"})}, {"name", "fx"}}, "gui").data.value("node", "");
    app.frameGraph();
    d.frame(4);
    const Node* fx = fxPath.empty() ? nullptr : &s.resolveNode(fxPath);
    const NodeId fxId = fx ? fx->id : 0;
    c.ok(fx && fx->sub && fx->sub->findByName("noise1") && fx->sub->findByName("levels1"), "rejected: setup, subnet " + fxPath + " holds noise1 and levels1");
    if (fx) {
        // (1) Ctrl+A inside the subnet selects the interface node too: Ctrl+Shift+C is refused and the
        // Node Graph goes on drawing the (rebuilt) inner graph in the same frame.
        app.setViewPath({fxId});
        app.frameGraph();
        d.frame(3);
        const size_t innerBefore = vg().nodes().size();
        for (const auto& x : vg().nodes()) app.select(x->id, true);
        d.click(header(vid("noise1"))); // focus the graph (the node is selected: the selection stays)
        d.frame();
        for (const auto& x : vg().nodes()) app.selection.insert(x->id); // (Ctrl+A)
        const size_t undoBefore = s.undoCount();
        d.chord(ImGuiKey_C, true, true);
        d.frame(3);
        c.ok(app.viewPath().size() == 1 && vg().nodes().size() == innerBefore && s.undoCount() == undoBefore && app.statusIsError() &&
                 testText("graph:breadcrumb") == "Top/" + fxPath,
             "rejected: Ctrl+Shift+C on a selection with the interface node inside a subnet is refused, the Node Graph keeps drawing the subnet (\"" + app.statusMessage() + "\")");
        // (2) the Parameters name field inside the subnet: the sibling's name is refused, the panel goes
        // on drawing the same node
        app.clearSelection();
        const NodeId lvId = vid("levels1");
        app.select(lvId);
        d.frame(3);
        if (const TestRect* r = R("params:name")) {
            d.click(r->center());
            d.replaceText("noise1");
            d.key(ImGuiKey_Enter);
            d.frame(3);
        }
        const Node* lv = vg().find(lvId);
        c.ok(lv && lv->name == "levels1" && app.statusIsError() && R("params:name") != nullptr && app.paramWidgetsDrawn() > 0,
             "rejected: renaming an inner node to its sibling's name in the Parameters panel is refused and the panel keeps showing it (\"" + app.statusMessage() + "\")");
        app.setViewPath({});
        d.frame(2);
        // (3) a container renamed to a taken name: its own type is rebuilt, the panel draws the new one
        app.select(fxId);
        d.frame(3);
        if (const TestRect* r = R("params:name")) {
            d.click(r->center());
            d.replaceText("other");
            d.key(ImGuiKey_Enter);
            d.frame(3);
        }
        const Node* fx2 = g.find(fxId);
        c.ok(fx2 && fx2->name == fxPath && app.statusIsError() && R("params:name") != nullptr && testText("params:container") == "3",
             "rejected: renaming a subnet to a taken name in the Parameters panel is refused and the panel keeps showing the subnet (\"" + app.statusMessage() + "\")");
    }
    // (4) Revert on an unlocked asset instance replaces the instance's type: the panel draws the new one
    {
        app.setViewPath({});
        app.clearSelection();
        bool saved = false;
        try {
            s.execute("save_asset", {{"node", fxPath}, {"name", "gui_selftest_revert"}, {"scope", "user"}}, "gui");
            s.execute("unlock_asset", {{"node", fxPath}}, "gui");
            saved = true;
        } catch (const std::exception& e) {
            std::printf("  (save / unlock: %s)\n", e.what());
        }
        app.select(fxId);
        d.frame(3);
        const bool clicked = saved && clickKey("params:revert");
        d.frame(3);
        const Node* fx3 = g.find(fxId);
        c.ok(clicked && fx3 && fx3->locked && fx3->asset == "gui_selftest_revert" && R("params:name") != nullptr && testText("params:container") == "3",
             "rejected: Revert on an unlocked asset instance (its type is rebuilt) and the Parameters panel draws the reverted instance");
    }
    // (5) inside a locked instance: double-click sends no display change, name and comment are read-only
    s.newProject();
    app.setViewPath({});
    app.clearSelection();
    s.execute("apply_recipe", {{"name", "asset_magic_ring"}, {"mode", "replace"}}, "gui");
    app.frameGraph();
    d.frame(4);
    if (const Node* ring = g.findByName("ring")) {
        app.setViewPath({ring->id});
        app.frameGraph();
        d.frame(3);
        NodeId inner = 0;
        for (const auto& x : vg().nodes())
            if (x->def->interfaceRole == InterfaceRole::None && x->id != vg().displayNode) inner = x->id;
        const NodeId dispBefore = vg().displayNode;
        const size_t undoBefore = s.undoCount(), actBefore = s.activity().size();
        if (inner) d.doubleClick(header(inner));
        d.frame(3);
        bool sent = false;
        for (size_t k = actBefore; k < s.activity().size(); ++k) sent = sent || s.activity()[k].command == "update_node";
        c.ok(inner && app.viewReadOnly() && vg().displayNode == dispBefore && !sent && s.undoCount() == undoBefore && testText("graph:breadcrumb").rfind("Top/ring", 0) == 0,
             "locked: double-clicking an inner node of a locked instance sends no update_node and the Node Graph keeps drawing (\"" + app.statusMessage() + "\")");
        app.clearSelection();
        if (inner) app.select(inner);
        d.frame(3);
        const std::string nameBefore = vg().find(inner) ? vg().find(inner)->name : "";
        if (const TestRect* r = R("params:name")) {
            d.click(r->center());
            d.replaceText("renamed_inside");
            d.key(ImGuiKey_Enter);
            d.frame(2);
        }
        if (const TestRect* r = R("params:comment")) {
            d.click(r->center());
            d.type("a comment");
            d.key(ImGuiKey_Enter);
            d.frame(2);
        }
        const Node* x = vg().find(inner);
        sent = false;
        for (size_t k = actBefore; k < s.activity().size(); ++k) sent = sent || s.activity()[k].command == "update_node";
        c.ok(x && x->name == nameBefore && x->comment.empty() && !sent && R("params:name") != nullptr,
             "locked: the Parameters name and comment fields are read-only inside a locked instance (no update_node sent)");
        app.setViewPath({});
    } else {
        c.ok(false, "locked: the asset_magic_ring recipe has a 'ring' asset instance");
    }

    // ------------------------------------------------------------ Save as Asset never replaces silently
    s.newProject();
    app.setViewPath({});
    app.clearSelection();
    s.execute("create_node", {{"type", "geo.box"}, {"name", "box1"}}, "gui");
    const std::string otherPath = s.execute("collapse_nodes", {{"nodes", json::array({"box1"})}, {"name", "boxes"}}, "gui").data.value("node", "");
    d.frame(3);
    {
        fs::path existing;
        for (const auto& e : fs::recursive_directory_iterator(userDir, ec))
            if (e.path().extension() == ".vfxasset" && e.path().stem().string() == "gui_selftest_asset") existing = e.path();
        auto readAll = [](const fs::path& p) {
            std::string t;
            if (FILE* f = std::fopen(p.string().c_str(), "rb")) {
                char buf[4096];
                size_t n;
                while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) t.append(buf, n);
                std::fclose(f);
            }
            return t;
        };
        const std::string before = readAll(existing);
        const Node* boxes = otherPath.empty() ? nullptr : &s.resolveNode(otherPath);
        if (boxes) app.select(boxes->id);
        d.frame(3);
        const bool opened = clickKey("params:save_asset");
        d.frame(3);
        if (const TestRect* nm = R("sa:name")) {
            d.click(nm->center());
            d.replaceText("gui_selftest_asset");
            d.key(ImGuiKey_Tab);
        }
        d.frame();
        const bool saved = clickKey("sa:save");
        d.frame(3);
        const bool asked = testText("sa:replace_question") == "gui_selftest_asset" && R("sa:replace") != nullptr;
        c.ok(!existing.empty() && opened && saved && asked && readAll(existing) == before && boxes && g.findByName("boxes") && g.findByName("boxes")->asset.empty(),
             "assets: Save as Asset under a taken name asks before replacing (the asset file is untouched until confirmed)");
        const bool kept = clickKey("sa:keep");
        d.frame(2);
        c.ok(kept && R("sa:save") != nullptr && readAll(existing) == before, "assets: \"Don't replace\" goes back to the form and leaves the existing asset alone");
        clickKey("sa:save");
        d.frame(3);
        const bool askedAgain = testText("sa:replace_question") == "gui_selftest_asset";
        const bool replaced = askedAgain && clickKey("sa:replace");
        d.frame(6); // (until the dialog's last widget rects are older than testRect's limit)
        const Node* b2 = g.findByName("boxes");
        c.ok(replaced && readAll(existing) != before && b2 && b2->asset == "gui_selftest_asset" && R("sa:name") == nullptr,
             "assets: Replace (after the question) overwrites the asset and the container becomes its instance (\"" + app.statusMessage() + "\")");
    }
    // the dialog was opened for one container; an agent replaces the project and the id names another
    {
        s.newProject();
        app.clearSelection();
        const std::string p1 = s.execute("create_node", {{"type", "flow.subnet"}, {"name", "mine"}}, "gui").data.value("name", "mine");
        const Node* mine = g.findByName(p1);
        const NodeId mineId = mine ? mine->id : 0;
        if (mine) app.select(mineId);
        d.frame(3);
        const bool opened = clickKey("params:save_asset");
        d.frame(2);
        s.execute("new_project", json::object(), "mcp");
        const std::string p2 = s.execute("create_node", {{"type", "flow.subnet"}, {"name", "theirs"}}, "mcp").data.value("name", "theirs");
        const Node* theirs = g.findByName(p2);
        d.frame(6);
        const bool reused = theirs && theirs->id == mineId;
        if (!reused) std::printf("  (ids: mine %d, theirs %d)\n", (int)mineId, theirs ? (int)theirs->id : -1);
        bool userFile = false;
        for (const auto& e : fs::recursive_directory_iterator(userDir, ec))
            if (e.path().stem().string() == "theirs" || e.path().stem().string() == "mine") userFile = true;
        c.ok(opened && reused && R("sa:save") == nullptr && !userFile && g.findByName(p2)->asset.empty(),
             "assets: the Save as Asset dialog closes when its container is replaced by another node with the same id (\"" + app.statusMessage() + "\")");
    }

    // restore
    if (oldUser) setenv("VFXTOOL_USER_DIR", oldUserValue.c_str(), 1);
    else unsetenv("VFXTOOL_USER_DIR");
    s.rescanAssets();
    s.newProject();
    app.setViewPath({});
    app.clearSelection();
    d.frame(2);
}

} // namespace vfx::app

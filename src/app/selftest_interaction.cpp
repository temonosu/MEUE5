// Self-test step 6: simulated user input. Every gesture is fed through Dear ImGui's input event queue
// (the hidden, unfocused GLFW window never overrides injected positions) and the result is checked on
// the Session / graph / App state. Widget positions come from the test-only rectangles the panels
// record (test_hooks.h) and from the node-graph geometry queries, never from hard-coded coordinates.
#include "app/selftest_util.h"

#include <imgui_internal.h>

#include <chrono>
#include <climits>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <thread>

namespace vfx::app {

namespace fs = std::filesystem;

void runInteractionPass(App& app, GLFWwindow* window, Offscreen& off, const std::string& dir, Checker& c) {
    InputDriver d(app, window, off);
    Session& s = app.session();
    Graph& g = s.graph();
    std::string err;
    auto shot = [&](const char* name, const std::string& what) { c.ok(off.writePng((fs::path(dir) / name).string(), &err), std::string(name) + " (" + what + ")"); };
    auto id = [&](const char* n) -> NodeId {
        const Node* x = g.findByName(n);
        return x ? x->id : 0;
    };
    auto node = [&](const char* n) { return g.findByName(n); };
    auto nodeRect = [&](NodeId i) {
        TestRect r;
        app.graphNodeRect(i, r.min, r.max);
        return r;
    };
    auto header = [&](NodeId i) {
        const TestRect r = nodeRect(i);
        return ImVec2((r.min.x + r.max.x) * 0.5f, r.min.y + 9.0f * app.graphZoom());
    };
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
    auto escape = [&]() {
        d.key(ImGuiKey_Escape);
        d.frame(2);
    };

    // ------------------------------------------------------------ setup
    s.newProject();
    buildDemoGraph(app);
    s.execute("edit_graph", {{"operations", json::array({{{"op", "create"}, {"type", "img.blur"}, {"name", "blur1"}, {"position", {690, 0}}},
                                                         {{"op", "create"}, {"type", "geo.transform"}, {"name", "xform1"}, {"position", {690, 150}}}})}},
              "gui");
    app.clearSelection();
    app.frameGraph();
    d.focus();
    d.frame(5);
    // an empty spot of the canvas: between the two rows and columns of nodes
    auto empty = [&]() { return app.graphToScreen(345, 105); };
    d.move(empty());
    // (ImGui floors mouse positions to whole pixels)
    c.ok(ImGui::GetIO().MousePos.x == std::floor(empty().x) && ImGui::GetIO().MousePos.y == std::floor(empty().y) && glfwGetWindowAttrib(window, GLFW_FOCUSED) == 0,
         "injected mouse position is not overwritten by the GLFW backend (hidden, unfocused window)");

    // ============================================================ node graph
    // click selects, Parameters follows
    d.click(header(id("levels1")));
    c.ok(app.selection.size() == 1 && app.selection.count(id("levels1")) && app.primary == id("levels1"), "graph: click selects levels1");
    d.frame();
    c.ok(R("paraml:gamma") != nullptr, "graph: Parameters panel follows the selection (levels1.gamma row drawn)");

    // drag moves, one undo step
    {
        const Node* n = node("levels1");
        const float x0 = n->x, y0 = n->y, z = app.graphZoom();
        const ImVec2 h = header(n->id);
        d.drag(h, ImVec2(h.x + 60, h.y + 40));
        n = node("levels1");
        const bool moved = std::fabs(n->x - (x0 + std::round(60 / z))) <= 1.5f && std::fabs(n->y - (y0 + std::round(40 / z))) <= 1.5f;
        c.ok(moved, "graph: dragging levels1 by (60,40) px moved it by (" + std::to_string((int)(n->x - x0)) + "," + std::to_string((int)(n->y - y0)) + ") graph units");
        app.run("undo", json::object());
        d.frame();
        n = node("levels1");
        c.ok(n->x == x0 && n->y == y0, "graph: one undo restores the position (the drag is a single undo step)");
    }

    // shift-click and box selection
    d.click(header(id("noise1")));
    d.keyDown(ImGuiMod_Shift, true);
    d.click(header(id("sphere1")));
    d.keyDown(ImGuiMod_Shift, false);
    c.ok(app.selection.size() == 2 && app.selection.count(id("noise1")) && app.selection.count(id("sphere1")) && node("noise1")->y == 0 && node("sphere1")->y == 150,
         "graph: shift-click adds to the selection (and moves nothing)");
    d.drag(app.graphToScreen(300, 120), app.graphToScreen(10, 40)); // from the empty gap between the rows, up-left
    c.ok(app.selection.size() == 2 && app.selection.count(id("noise1")) && app.selection.count(id("levels1")), "graph: box selection selects noise1 + levels1");

    // MMB pan, space+drag pan, wheel zoom
    {
        const ImVec2 pan0 = app.graphPan();
        const TestRect r0 = nodeRect(id("noise1"));
        d.drag(empty(), ImVec2(empty().x + 50, empty().y + 30), 2);
        const TestRect r1 = nodeRect(id("noise1"));
        c.ok(app.graphPan().x != pan0.x && std::fabs(r1.min.x - r0.min.x - 50) < 1.0f && std::fabs(r1.min.y - r0.min.y - 30) < 1.0f,
             "graph: middle-drag pans (node rect moved by the drag)");
        const ImVec2 pan1 = app.graphPan();
        const bool wasPlaying = app.playing();
        d.keyDown(ImGuiKey_Space, true);
        d.drag(empty(), ImVec2(empty().x - 40, empty().y), 0);
        d.keyDown(ImGuiKey_Space, false);
        d.frame();
        c.ok(app.graphPan().x < pan1.x && app.playing() == wasPlaying, "graph: space+drag pans and does not toggle playback");
        const float z0 = app.graphZoom();
        const ImVec2 at = empty();
        const ImVec2 g0 = app.screenToGraph(at);
        d.wheel(at, 2);
        const ImVec2 g1 = app.screenToGraph(at);
        c.ok(app.graphZoom() > z0 && std::fabs(g0.x - g1.x) < 0.5f && std::fabs(g0.y - g1.y) < 0.5f, "graph: wheel zooms around the cursor");
        d.wheel(empty(), -2);
        app.frameGraph();
        d.frame(4);
    }

    // connect output -> input (and screenshot while the link is dragged)
    {
        const ImVec2 from = app.graphPin(id("levels1"), 0, false), to = app.graphPin(id("blur1"), 0, true);
        d.drag(from, ImVec2((from.x + to.x) * 0.5f, to.y + 40), 0, 6, true);
        shot("link_drag.png", "a link being dragged from levels1");
        for (int k = 1; k <= 4; ++k) d.move(ImVec2((from.x + to.x) * 0.5f + (to.x - (from.x + to.x) * 0.5f) * k / 4.0f, to.y + 40 - 40 * k / 4.0f));
        d.button(0, false);
        const Node* b = node("blur1");
        c.ok(b && !b->inputs[0].empty() && b->inputs[0][0].node == id("levels1"), "graph: dragging levels1.image -> blur1.image connects them");
    }
    // incompatible type and cycle are rejected without changing the graph
    {
        const std::string before = g.toJson().dump();
        d.drag(app.graphPin(id("noise1"), 0, false), app.graphPin(id("xform1"), 0, true));
        c.ok(g.toJson().dump() == before && app.statusIsError() && app.statusMessage().find("Cannot connect") != std::string::npos,
             "graph: image -> geometry input is rejected (\"" + app.statusMessage().substr(0, 60) + "...\")");
        d.drag(app.graphPin(id("twist1"), 0, false), app.graphPin(id("wobble"), 0, true));
        c.ok(g.toJson().dump() == before && app.statusMessage().find("cycle") != std::string::npos, "graph: twist1 -> wobble (a cycle) is rejected");
    }
    // detach a link by dragging its input end off the pin
    d.drag(app.graphPin(id("blur1"), 0, true), app.graphToScreen(560, 110));
    c.ok(node("blur1") && node("blur1")->inputs[0].empty(), "graph: dragging blur1's input end into empty space disconnects it");
    // Delete removes the selection
    d.click(header(id("blur1")));
    d.key(ImGuiKey_Delete);
    c.ok(!node("blur1"), "graph: Delete removes the selected node");
    // double-click sets the display node
    d.doubleClick(header(id("fire_ramp")));
    c.ok(g.displayNode == id("fire_ramp"), "graph: double-click makes fire_ramp the display node");
    // F frames everything
    {
        d.drag(empty(), ImVec2(empty().x + 600, empty().y + 300), 2);
        d.move(app.graphToScreen(345, 105));
        d.key(ImGuiKey_F);
        const TestRect* canvas = R("graph:canvas");
        bool inside = canvas != nullptr;
        for (const auto& n : g.nodes()) {
            const TestRect r = nodeRect(n->id);
            if (canvas && (r.min.x < canvas->min.x || r.min.y < canvas->min.y || r.max.x > canvas->max.x || r.max.y > canvas->max.y)) inside = false;
        }
        c.ok(inside, "graph: F frames all nodes inside the canvas");
    }
    // Tab opens the add-node popup; typing filters; Enter creates at the cursor
    {
        const ImVec2 at = app.graphToScreen(600, 290);
        d.move(at);
        d.key(ImGuiKey_Tab);
        d.frame();
        const bool open = R("add:search") != nullptr;
        c.ok(open, "graph: Tab opens the add-node popup");
        d.type("gaussian blur");
        shot("add_node_popup.png", "Tab popup filtered by 'gaussian blur'");
        const size_t before = g.nodes().size();
        const ImVec2 want = app.screenToGraph(at);
        d.key(ImGuiKey_Enter);
        d.frame();
        const Node* created = g.nodes().size() == before + 1 ? g.nodes().back().get() : nullptr;
        c.ok(created && created->def->name == "img.blur" && std::fabs(created->x - std::round(want.x)) < 1.5f && std::fabs(created->y - std::round(want.y)) < 1.5f,
             "graph: typing + Enter creates " + std::string(created ? created->def->name : "nothing") + " at the cursor");
        d.move(empty());
    }
    // A wire dropped on the empty canvas offers the node types that connect to it (REQ-GUI-019)
    {
        app.run("create_node", {{"type", "img.noise"}, {"name", "wire_src"}, {"position", json::array({0, 600})}});
        app.run("create_node", {{"type", "geo.transform"}, {"name", "wire_dst"}, {"position", json::array({700, 600})}});
        app.frameGraph();
        d.frame(4);
        const size_t before = g.nodes().size();
        // after an output
        const ImVec2 dropA = app.graphToScreen(300, 660);
        d.drag(app.graphPin(id("wire_src"), 0, false), dropA);
        d.frame();
        c.ok(R("add:after") != nullptr && R("add:search") != nullptr, "graph: dropping wire_src's output on the canvas opens the add-node popup for it");
        d.type("blur");
        shot("add_node_after_wire.png", "popup after dropping an image wire, filtered by 'blur'");
        for (int k = 0; k < 4; ++k) d.key(ImGuiKey_Backspace);
        d.type("sphere primitive"); // a geometry generator: nothing an image wire connects to
        d.key(ImGuiKey_Enter);
        d.frame();
        c.ok(g.nodes().size() == before, "graph: node types without an image input are not offered");
        d.key(ImGuiKey_Escape);
        d.frame(5); // (a recorded widget stays known for a few frames)
        c.ok(R("add:search") == nullptr && g.nodes().size() == before && node("wire_src"), "graph: Esc closes the popup and changes nothing");
        d.drag(app.graphPin(id("wire_src"), 0, false), dropA);
        d.frame();
        d.type("gaussian blur");
        const size_t undoBefore = app.session().undoCount();
        d.key(ImGuiKey_Enter);
        d.frame();
        const Node* made = g.nodes().size() == before + 1 ? g.nodes().back().get() : nullptr;
        const ImVec2 pinA = made ? app.graphPin(made->id, 0, true) : ImVec2(0, 0);
        c.ok(made && made->def->name == "img.blur" && !made->inputs[0].empty() && made->inputs[0][0].node == id("wire_src"),
             "graph: choosing a type creates " + std::string(made ? made->def->name : "nothing") + " wired to wire_src");
        c.ok(made && std::fabs(pinA.x - dropA.x) < 2.5f && std::fabs(pinA.y - dropA.y) < 2.5f, "graph: its input pin is where the wire was dropped");
        c.ok(app.session().undoCount() == undoBefore + 1, "graph: node and wire are one undo step");
        app.run("undo", json::object());
        c.ok(g.nodes().size() == before, "graph: one undo removes the node and the wire");
        // before an input
        const ImVec2 dropB = app.graphToScreen(450, 700);
        d.drag(app.graphPin(id("wire_dst"), 0, true), dropB);
        d.frame();
        c.ok(R("add:before") != nullptr, "graph: dropping wire_dst's input on the canvas opens the popup for it");
        d.type("gaussian blur"); // an image filter: no geometry output
        d.key(ImGuiKey_Enter);
        d.frame();
        c.ok(g.nodes().size() == before, "graph: node types without a geometry output are not offered");
        d.key(ImGuiKey_Escape);
        d.frame();
        d.drag(app.graphPin(id("wire_dst"), 0, true), dropB);
        d.frame();
        d.type("sphere");
        d.key(ImGuiKey_Enter);
        d.frame();
        const Node* up = g.nodes().size() == before + 1 ? g.nodes().back().get() : nullptr;
        const Node* dst = node("wire_dst");
        const ImVec2 pinB = up ? app.graphPin(up->id, 0, false) : ImVec2(0, 0);
        c.ok(up && dst && !dst->inputs[0].empty() && dst->inputs[0][0].node == up->id && up->def->outputs[0].type == DataType::Geometry,
             "graph: choosing a type creates " + std::string(up ? up->def->name : "nothing") + " wired into wire_dst");
        c.ok(up && std::fabs(pinB.x - dropB.x) < 2.5f && std::fabs(pinB.y - dropB.y) < 2.5f, "graph: its output pin is where the wire was dropped");
        app.run("undo", json::object());
        c.ok(g.nodes().size() == before && node("wire_dst") && node("wire_dst")->inputs[0].empty(), "graph: one undo removes it and the wire");
        // a plain Tab popup afterwards offers everything again
        d.move(dropA);
        d.key(ImGuiKey_Tab);
        d.frame();
        c.ok(R("add:plain") != nullptr, "graph: Tab still opens the unfiltered popup");
        d.key(ImGuiKey_Escape);
        d.frame();
        app.run("delete_nodes", {{"nodes", json::array({"wire_src", "wire_dst"})}});
        app.frameGraph();
        d.frame(4);
        d.move(empty());
    }
    // node context menu: Bypass
    {
        d.click(header(id("sphere1")), 1);
        d.frame();
        const bool menu = clickKey("ctx:Bypass");
        d.frame();
        c.ok(menu && node("sphere1")->bypass, "graph: right-click menu > Bypass bypasses sphere1");
        app.run("update_node", {{"node", "sphere1"}, {"bypass", false}});
    }

    // ============================================================ parameters
    // float slider drag = one undo step
    d.click(header(id("levels1")));
    d.frame();
    {
        const double g0 = node("levels1")->param("gamma").v[0];
        const TestRect* r = R("paramw:gamma");
        if (r) d.drag(r->at(0.5f, 0.5f), r->at(0.8f, 0.5f), 0, 10);
        const double g1 = node("levels1")->param("gamma").v[0];
        c.ok(r && g1 != g0, "params: dragging the gamma slider changes it (" + std::to_string(g0) + " -> " + std::to_string(g1) + ")");
        app.run("undo", json::object());
        d.frame();
        c.ok(node("levels1")->param("gamma").v[0] == g0, "params: one undo restores gamma (the drag merged into one undo step)");
    }
    // typing a value into a field
    d.click(header(id("noise1")));
    d.frame();
    {
        const TestRect* r = R("paramc:stretch:0");
        if (r) {
            d.doubleClick(r->center());
            d.replaceText("2.5");
            d.key(ImGuiKey_Enter);
        }
        c.ok(r && std::fabs(node("noise1")->param("stretch").v[0] - 2.5) < 1e-6, "params: double-click + typing 2.5 + Enter sets noise1.stretch.x");
    }
    // expression via the context menu, then typed
    {
        const TestRect* r = R("paramw:scale");
        if (r) d.click(r->center(), 1);
        d.frame();
        const bool menu = clickKey("pctx:Edit expression");
        d.frame();
        const TestRect* e = R("expr:scale:0");
        if (e) {
            d.click(e->center());
            d.replaceText("$F*0.1");
            d.key(ImGuiKey_Enter);
        }
        s.setFrame(20);
        d.frame(2);
        double v = 0;
        try {
            v = s.evaluator().evalParams(*node("noise1"), 20).entries[(size_t)node("noise1")->def->paramIndex("scale")].v[0];
        } catch (const std::exception&) {
        }
        c.ok(menu && e && node("noise1")->param("scale").expr[0] == "$F*0.1" && std::fabs(v - 2.0) < 1e-6 && R("expr:scale:0"),
             "params: Edit expression + typing $F*0.1 makes scale an expression (green field, = " + std::to_string(v) + " at frame 20)");
        s.setFrame(0);
    }
    // reset to default
    {
        const TestRect* r = R("paramw:scale");
        if (r) d.click(r->center(), 1);
        d.frame();
        const bool menu = clickKey("pctx:Reset to default");
        const ParamDef* pd = node("noise1")->def->findParam("scale");
        c.ok(menu && node("noise1")->param("scale").expr[0].empty() && node("noise1")->param("scale").v[0] == pd->def[0], "params: Reset to default clears the expression");
    }
    // menu combo
    {
        const bool opened = clickKey("paramw:basis");
        d.frame();
        const bool picked = clickKey("combo:basis:worley_f1");
        c.ok(opened && picked && node("noise1")->param("basis").s == "worley_f1", "params: menu combo selects basis = worley_f1");
    }
    // bool checkbox
    {
        const double before = node("noise1")->param("invert").v[0];
        clickKey("paramw:invert");
        c.ok(node("noise1")->param("invert").v[0] != before, "params: clicking the invert checkbox toggles it");
    }
    // Code editor commit recooks (twist1, downstream of wobble, is displayed)
    app.run("update_node", {{"node", "twist1"}, {"display", true}});
    d.frame(3);
    d.click(header(id("wobble")));
    d.frame();
    {
        const TestRect* r = R("code:code");
        const uint64_t cooks0 = s.evaluator().cookCount();
        const std::string code = "@P *= 1.0 + 0.2 * sin(@P.y * 8.0);";
        if (r) {
            d.click(r->center());
            d.replaceText(code.c_str());
            d.chord(ImGuiKey_Enter, true);
        }
        d.frame(3);
        const NodeStatus* st = s.evaluator().status(id("wobble"));
        c.ok(r && node("wobble")->param("code").s == code && s.evaluator().cookCount() > cooks0 && st && st->error.empty(),
             "params: editing the wrangle code + Cmd+Enter commits it and recooks");
        d.click(empty()); // leave the text field
    }

    // ============================================================ ramp editor (wobble.ramp, float)
    d.click(header(id("wobble")));
    d.frame(2);
    {
        const Ramp r0 = node("wobble")->param("ramp").ramp;
        const TestRect* k1 = R("rampkey:ramp:1");
        if (k1) d.drag(k1->center(), ImVec2(k1->center().x - 30, k1->center().y + 20), 0, 6);
        const Ramp r1 = node("wobble")->param("ramp").ramp;
        const bool moved = k1 && r1.keys.size() == r0.keys.size() && (r1.keys[1].pos != r0.keys[1].pos || r1.keys[1].value.x != r0.keys[1].value.x);
        c.ok(moved, "ramp: dragging key 1 changes its pos/value (" + std::to_string(r0.keys[1].pos) + "," + std::to_string(r0.keys[1].value.x) + " -> " +
                        std::to_string(r1.keys.size() > 1 ? r1.keys[1].pos : 0) + "," + std::to_string(r1.keys.size() > 1 ? r1.keys[1].value.x : 0) + ")");
        const TestRect* area = R("ramp:ramp");
        if (area) d.doubleClick(area->at(0.85f, 0.85f));
        const size_t n2 = node("wobble")->param("ramp").ramp.keys.size();
        c.ok(area && n2 == r0.keys.size() + 1, "ramp: double-click on empty space adds a key (" + std::to_string(n2) + " keys)");
        const TestRect* k0 = R("rampkey:ramp:0");
        if (k0) {
            d.click(k0->center());
            d.key(ImGuiKey_Delete);
        }
        const size_t n3 = node("wobble")->param("ramp").ramp.keys.size();
        c.ok(k0 && n3 == n2 - 1, "ramp: selecting a key + Delete removes it (" + std::to_string(n3) + " keys)");
        const bool opened = clickKey("rampinterp:ramp");
        d.frame();
        const bool picked = clickKey("rampinterp:ramp:constant");
        c.ok(opened && picked && node("wobble")->param("ramp").ramp.interp == Ramp::Interp::Constant, "ramp: interpolation combo selects constant");
    }

    // ============================================================ viewport
    app.run("update_node", {{"node", "twist1"}, {"display", true}});
    d.frame(3);
    {
        const TestRect* vp = R("vp:canvas");
        const float yaw0 = app.viewOptions().yaw, pitch0 = app.viewOptions().pitch;
        if (vp) d.drag(vp->at(0.5f, 0.5f), vp->at(0.6f, 0.4f), 0, 6);
        d.frame(3);
        c.ok(vp && app.viewOptions().yaw != yaw0 && app.viewOptions().pitch != pitch0, "viewport: LMB drag orbits (yaw " + std::to_string((int)yaw0) + " -> " +
                                                                                           std::to_string((int)app.viewOptions().yaw) + ")");
        if (vp) d.wheel(vp->center(), 2);
        d.frame(2);
        const float dist1 = app.viewOptions().distance;
        if (vp) d.wheel(vp->center(), 2);
        d.frame(2);
        c.ok(app.viewManualCamera() && app.viewOptions().distance < dist1, "viewport: wheel zooms (distance " + std::to_string(dist1) + " -> " + std::to_string(app.viewOptions().distance) + ")");
    }
    app.run("update_node", {{"node", "fire_ramp"}, {"display", true}});
    d.frame(3);
    {
        const TestRect* vp = R("vp:canvas");
        const float z0 = app.imageZoom();
        if (vp) d.wheel(vp->at(0.5f, 0.5f), 2);
        c.ok(app.imageZoom() > 0 && app.imageZoom() != z0, "viewport: wheel zooms the image");
        const ImVec2 pan0 = app.imagePan();
        if (vp) d.drag(vp->at(0.5f, 0.5f), vp->at(0.45f, 0.45f), 0, 4);
        c.ok(app.imagePan().x != pan0.x, "viewport: dragging pans the image");
        if (vp) d.move(vp->at(0.42f, 0.47f), 2);
        const std::string readout = testText("vp:readout");
        int px = -1, py = -1;
        float u, v, rr, gg, bb, aa;
        bool match = false;
        if (std::sscanf(readout.c_str(), "x %d  y %d   uv %f %f   rgba %f %f %f %f", &px, &py, &u, &v, &rr, &gg, &bb, &aa) == 8)
            if (auto img = std::dynamic_pointer_cast<const Image>(app.viewData()); img && px >= 0 && py >= 0 && px < img->width && py < img->height) {
                const Vec4 p = img->at(px, py);
                match = std::fabs(p.x - rr) < 1e-3f && std::fabs(p.y - gg) < 1e-3f && std::fabs(p.z - bb) < 1e-3f;
            }
        c.ok(match, "viewport: pixel readout under the cursor matches the image (" + readout + ")");
    }

    // ============================================================ timeline
    {
        const TestRect* sl = R("tl:slider");
        const int f0 = g.settings.frameStart, f1 = g.settings.frameEnd;
        if (sl) d.click(sl->at(0.75f, 0.5f));
        const double want = f0 + (f1 - f0) * 0.75;
        c.ok(sl && std::fabs(s.frame() - want) <= 3, "timeline: clicking the strip at 75% sets frame " + std::to_string((int)s.frame()));
        if (sl) d.drag(sl->at(0.25f, 0.5f), sl->at(0.5f, 0.5f), 0, 6);
        c.ok(sl && std::fabs(s.frame() - (f0 + (f1 - f0) * 0.5)) <= 3, "timeline: dragging the strip scrubs to frame " + std::to_string((int)s.frame()));
        s.setFrame(f1 - 2);
        app.setLoop(true);
        d.frame();
        clickKey("tl:play");
        bool sawEnd = false, wrapped = false;
        for (int k = 0; k < 10; ++k) {
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
            d.frame();
            if (s.frame() == f1) sawEnd = true;
            if (sawEnd && s.frame() < f1 - 2) wrapped = true;
        }
        c.ok(app.playing() && sawEnd && wrapped, "timeline: Play advances frames in real time and loops to the start (now at " + std::to_string((int)s.frame()) + ")");
        clickKey("tl:play");
        c.ok(!app.playing(), "timeline: the Play button stops playback");
    }

    // ============================================================ menus and dialogs
    d.click(empty());
    {
        const std::string saved = (fs::absolute(fs::path(dir)) / "interaction.vfxproj").string();
        const std::string savedAs = (fs::absolute(fs::path(dir)) / "interaction_saveas.vfxproj").string();
        std::error_code ec;
        fs::remove(saved, ec);
        fs::remove(savedAs, ec);
        const size_t count = g.nodes().size();
        c.ok(s.dirty(), "menus: project is modified before File > New");
        // New -> Cancel
        clickKey("menu:File");
        clickKey("File/New");
        d.frame();
        const bool dialog = R("unsaved:Cancel") != nullptr;
        c.ok(dialog, "menus: File > New on a modified project opens the Save / Discard / Cancel dialog");
        shot("unsaved_dialog.png", "unsaved-changes dialog");
        clickKey("unsaved:Cancel");
        d.frame(4);
        c.ok(g.nodes().size() == count && !R("unsaved:Cancel"), "menus: Cancel keeps the project");
        // New -> Save -> file dialog -> saved, then New
        clickKey("menu:File");
        clickKey("File/New");
        d.frame();
        clickKey("unsaved:Save");
        d.frame(2);
        const bool fdOpen = R("fd:file") != nullptr;
        c.ok(fdOpen, "menus: Save on an untitled project opens the built-in file dialog");
        if (fdOpen) {
            clickKey("fd:file");
            d.replaceText(saved.c_str());
            shot("file_dialog.png", "Save As dialog with a typed path");
            clickKey("fd:ok");
            d.frame(2);
        }
        c.ok(fs::exists(saved, ec) && g.nodes().empty(), "menus: Save wrote " + fs::path(saved).filename().string() + " and New then emptied the project");
        // Discard path
        app.run("create_node", {{"type", "geo.box"}});
        clickKey("menu:File");
        clickKey("File/New");
        d.frame();
        clickKey("unsaved:Discard");
        d.frame();
        c.ok(g.nodes().empty(), "menus: Discard starts a new project without saving");
        // Open it back
        clickKey("menu:File");
        clickKey("File/Open...");
        d.frame(2);
        if (R("fd:file")) {
            clickKey("fd:file");
            d.replaceText(saved.c_str());
            clickKey("fd:ok");
            d.frame(2);
        }
        c.ok(g.nodes().size() == count && s.projectPath() == fs::path(saved).lexically_normal().string(),
             "menus: File > Open loads it back (" + std::to_string(g.nodes().size()) + " of " + std::to_string(count) + " nodes)");
        // Save As explicitly
        clickKey("menu:File");
        clickKey("File/Save As...");
        d.frame(2);
        if (R("fd:file")) {
            clickKey("fd:file");
            d.replaceText(savedAs.c_str());
            clickKey("fd:ok");
            d.frame(2);
        }
        c.ok(fs::exists(savedAs, ec) && s.projectPath() == fs::path(savedAs).lexically_normal().string() && !s.dirty(), "menus: File > Save As writes " + fs::path(savedAs).filename().string());
        // Undo / Redo: menu and shortcuts
        app.run("create_node", {{"type", "geo.box"}, {"name", "undo_probe"}});
        d.frame();
        clickKey("menu:Edit");
        clickKey("Edit/Undo");
        c.ok(!node("undo_probe"), "menus: Edit > Undo removes the new node");
        clickKey("menu:Edit");
        clickKey("Edit/Redo");
        c.ok(node("undo_probe") != nullptr, "menus: Edit > Redo restores it");
        d.click(empty());
        d.chord(ImGuiKey_Z, true);
        c.ok(!node("undo_probe"), "menus: Cmd+Z undoes");
        d.chord(ImGuiKey_Z, true, true);
        c.ok(node("undo_probe") != nullptr, "menus: Cmd+Shift+Z redoes");
        // Recipes menu (graph not empty: merge)
        const auto& recipes = Session::recipes();
        if (!recipes.empty()) {
            const size_t before = g.nodes().size();
            clickKey("menu:Recipes");
            const RecipeInfo& r = recipes.front();
            const bool picked = clickKey("Recipes/" + (r.title.empty() ? r.name : r.title));
            d.frame(2);
            c.ok(picked && g.nodes().size() > before, "menus: Recipes > " + (r.title.empty() ? r.name : r.title) + " merges the recipe (" + std::to_string(before) + " -> " +
                                                          std::to_string(g.nodes().size()) + " nodes)");
        }
        // View: hide a panel, then Reset Layout
        clickKey("menu:View");
        clickKey("View/Inspector");
        d.frame(2);
        const bool hidden = !app.showInspector;
        clickKey("menu:View");
        clickKey("View/Reset Layout");
        d.frame(3);
        ImGuiWindow* insp = ImGui::FindWindowByName("Inspector");
        c.ok(hidden && app.showInspector && insp && insp->Active, "menus: View > Inspector hides the panel and View > Reset Layout brings the default layout back");
    }

    // ============================================================ zoomed-out graph (underscore legibility)
    s.newProject();
    s.execute("apply_recipe", {{"name", Session::recipes().empty() ? std::string() : Session::recipes().front().name}, {"mode", "replace"}}, "gui");
    if (g.nodes().empty()) buildDemoGraph(app);
    app.clearSelection();
    app.frameGraph();
    d.frame(4);
    d.wheel(app.graphToScreen(300, 100), -3);
    d.frame(2);
    shot("graph_zoomed_out.png", "graph at " + std::to_string((int)std::lround(app.graphZoom() * 100)) + "% zoom, names with underscores");
    escape();
}

namespace {

// Number of steps on the session's undo stack (undoes everything, then redoes it).
int undoDepth(Session& s) {
    int n = 0;
    while (s.canUndo()) {
        s.undo();
        ++n;
    }
    for (int k = 0; k < n; ++k) s.redo();
    return n;
}

std::string slurp(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

// Regular files in `dir` (`deep`: and below it).
int fileCount(const fs::path& dir, bool deep) {
    std::error_code ec;
    int n = 0;
    if (deep) {
        for (fs::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) n += it->is_regular_file(ec) ? 1 : 0;
    } else {
        for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) n += it->is_regular_file(ec) ? 1 : 0;
    }
    return n;
}

} // namespace

void runEditSafetyPass(App& app, GLFWwindow* window, Offscreen& off, const std::string& dir, Checker& c) {
    InputDriver d(app, window, off);
    Session& s = app.session();
    Graph& g = s.graph();
    const fs::path out(dir);
    std::error_code ec;
    std::string err;
    auto id = [&](const char* n) -> NodeId {
        const Node* x = g.findByName(n);
        return x ? x->id : 0;
    };
    auto node = [&](const char* n) { return g.findByName(n); };
    auto header = [&](NodeId i) {
        ImVec2 a, b;
        app.graphNodeRect(i, a, b);
        return ImVec2((a.x + b.x) * 0.5f, a.y + 9.0f * app.graphZoom());
    };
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
    auto empty = [&]() { return app.graphToScreen(345, 105); }; // between the rows of the demo graph
    auto code = [&](const char* n) { return node(n) ? node(n)->param("code").s : std::string(); };
    auto has = [](const std::string& text, const char* what) { return text.find(what) != std::string::npos; };
    auto demo = [&]() {
        s.newProject();
        buildDemoGraph(app);
        app.clearSelection();
        app.frameGraph();
        d.frame(5);
    };

    s.newProject();
    buildDemoGraph(app);
    s.execute("create_node", {{"type", "geo.wrangle"}, {"name", "wobble2"}, {"position", {230, 300}}, {"params", {{"code", "@P.y += 0.1;"}}}}, "gui");
    app.clearSelection();
    app.frameGraph();
    d.focus();
    d.frame(5);

    // ============================================================ a text field is being edited, another node is clicked
    {
        d.click(header(id("wobble")));
        d.frame(2);
        const TestRect* r = R("code:code");
        if (r) {
            d.click(r->center());
            d.type("ZZZ");
        }
        d.click(header(id("levels1"))); // no Cmd+Enter, no click on empty space first
        d.frame(2);
        c.ok(r && has(code("wobble"), "ZZZ") && app.primary == id("levels1") && R("paraml:gamma"), "edit: code typed into wobble is applied when another node is clicked (not discarded)");
        // the same field of another node of the same type must not receive it
        const std::string other = code("wobble2");
        d.click(header(id("wobble")));
        d.frame(2);
        r = R("code:code");
        if (r) {
            d.click(r->center());
            d.type("QQQ");
        }
        d.click(header(id("wobble2")));
        d.frame(2);
        c.ok(r && has(code("wobble"), "QQQ") && code("wobble2") == other && app.primary == id("wobble2"), "edit: clicking a node of the same type applies the code to the node it was typed for");
    }
    {
        const NodeId wid = id("wobble"), lid = id("levels1");
        d.click(header(wid));
        d.frame(2);
        const bool nameField = clickKey("params:name");
        d.replaceText("renamed1");
        d.click(header(lid)); // instead of Enter
        d.frame(2);
        const Node* w = g.find(wid);
        const Node* l = g.find(lid);
        c.ok(nameField && w && w->name == "renamed1" && l && l->name == "levels1", "edit: a name typed in the Parameters header renames the node it was typed for (" + std::string(w ? w->name : "?") + "), not the node clicked next (" +
                                                                                      std::string(l ? l->name : "?") + ")");
        const bool commentField = clickKey("params:comment"); // the panel now shows levels1
        d.type("glow pass");
        d.click(header(id("noise1")));
        d.frame(2);
        c.ok(commentField && node("levels1") && node("levels1")->comment == "glow pass" && node("noise1")->comment.empty(), "edit: a comment typed for levels1 stays on levels1 when noise1 is clicked");
    }
    // a rejected rename: the command fails, which rebuilds every Node (the panel must not touch the old one)
    {
        const std::string before = g.toJson().dump();
        const bool f1 = clickKey("params:name"); // noise1
        d.replaceText("levels1");
        d.key(ImGuiKey_Enter);
        d.frame(2);
        const std::string msg = app.statusMessage();
        const bool rejected = f1 && g.toJson().dump() == before && app.statusIsError() && R("paraml:scale");
        const bool f2 = clickKey("params:name");
        d.replaceText("noise_a");
        d.key(ImGuiKey_Enter);
        d.frame(2);
        c.ok(rejected && f2 && node("noise_a") && !node("noise1"), "edit: renaming to a taken name is rejected (\"" + msg + "\"), the panel keeps working and the next rename applies");
    }
    // numbers typed into drag fields
    {
        const TestRect* r = R("paramc:stretch:0");
        if (r) {
            d.doubleClick(r->center());
            d.replaceText("0.1");
            d.key(ImGuiKey_Enter);
        }
        const Node* n = node("noise_a");
        c.ok(r && n && n->param("stretch").v[0] == 0.1, "edit: typing 0.1 stores 0.1, not the float's digits (" + (n ? paramToJson(*n->def->findParam("stretch"), n->param("stretch")).dump() : std::string("?")) + ")");
        r = R("paramc:stretch:0");
        if (r) {
            d.doubleClick(r->center());
            d.replaceText("0.7");
        }
        d.click(header(id("sphere1")));
        d.frame(2);
        const double typed1 = node("noise_a") ? node("noise_a")->param("stretch").v[0] : 0;
        d.click(header(id("noise_a")));
        d.frame(2);
        r = R("paramc:stretch:0");
        const TestRect* vp = R("vp:canvas");
        if (r && vp) {
            d.doubleClick(r->center());
            d.replaceText("0.9");
            d.click(vp->center()); // a panel that is drawn before Parameters takes the click
            d.frame(2);
        }
        const double typed2 = node("noise_a") ? node("noise_a")->param("stretch").v[0] : 0;
        c.ok(r && vp && typed1 == 0.7 && typed2 == 0.9, "edit: a number typed into a field is applied by a click on another node (" + std::to_string(typed1) + ") or another panel (" + std::to_string(typed2) + ")");
    }

    // ============================================================ save / new while a field is being edited
    {
        const fs::path proj = out / "pending.vfxproj", dotted = out / "fire_v1.2.vfxproj";
        fs::remove(proj, ec);
        fs::remove(dotted, ec);
        fs::remove(out / "fire_v1.2", ec);
        s.saveProject(proj.string());
        d.frame(2);
        d.click(header(id("renamed1")));
        d.frame(2);
        const TestRect* r = R("code:code");
        if (r) {
            d.click(r->center());
            d.type("// PENDING ");
        }
        d.chord(ImGuiKey_S, true);
        d.frame(2);
        c.ok(r && has(slurp(proj), "PENDING") && has(code("renamed1"), "PENDING") && !s.dirty(), "save: Cmd+S while typing code saves the typed text (the file contains it)");
        d.type("// MORE "); // the field is still active
        const size_t count = g.nodes().size();
        d.chord(ImGuiKey_N, true);
        d.frame(2);
        const bool asked = R("unsaved:Cancel") != nullptr;
        c.ok(asked && g.nodes().size() == count && has(code("renamed1"), "MORE"), "save: Cmd+N while typing counts the typed text as an unsaved change (Save / Discard / Cancel is shown)");
        clickKey("unsaved:Cancel");
        d.frame(3);
        // Save As with a dotted name still gets the project extension
        d.chord(ImGuiKey_S, true, true);
        d.frame(3);
        if (R("fd:file")) {
            clickKey("fd:file");
            d.replaceText("fire_v1.2");
            clickKey("fd:ok");
            d.frame(3);
        }
        c.ok(fs::exists(dotted, ec) && s.projectPath() == dotted.lexically_normal().string(), "save: Save As 'fire_v1.2' writes " + fs::path(s.projectPath()).filename().string());
        d.click(empty());
    }

    // ============================================================ ramp: one gesture = one undo step
    {
        d.click(header(id("renamed1")));
        d.frame(3);
        auto ramp = [&]() { return node("renamed1")->param("ramp").ramp; };
        const int base = undoDepth(s);
        d.frame(2);
        const Ramp r0 = ramp();
        const TestRect* v = R("rampval:ramp");
        if (v) d.drag(v->center(), ImVec2(v->center().x + 40, v->center().y), 0, 12);
        d.frame(2);
        const Ramp r1 = ramp();
        bool valueMoved = false;
        for (size_t k = 0; k < r0.keys.size() && k < r1.keys.size(); ++k) valueMoved = valueMoved || r0.keys[k].value.x != r1.keys[k].value.x;
        const int afterValue = undoDepth(s);
        d.frame(2);
        c.ok(v && valueMoved && afterValue - base == 1, "ramp: dragging the key's value field over 12 mouse moves is " + std::to_string(afterValue - base) + " undo step(s)");
        const TestRect* p = R("ramppos:ramp");
        if (p) d.drag(p->center(), ImVec2(p->center().x + 30, p->center().y), 0, 10);
        d.frame(2);
        const int afterPos = undoDepth(s);
        d.frame(2);
        c.ok(p && afterPos - afterValue == 1, "ramp: dragging the key's pos field over 10 mouse moves is " + std::to_string(afterPos - afterValue) + " undo step(s)");
        const TestRect* k1 = R("rampkey:ramp:1");
        if (k1) d.drag(k1->center(), ImVec2(k1->center().x - 20, k1->center().y + 15), 0, 6);
        d.frame(2);
        const TestRect* k2 = R("rampkey:ramp:2");
        if (k2) d.drag(k2->center(), ImVec2(k2->center().x - 15, k2->center().y - 10), 0, 6);
        d.frame(2);
        const int afterKeys = undoDepth(s);
        d.frame(2);
        c.ok(k1 && k2 && afterKeys - afterPos == 2, "ramp: two separate key drags are " + std::to_string(afterKeys - afterPos) + " undo steps (each one undoes on its own)");
    }

    // ============================================================ Delete: the ramp under the mouse, else the focused graph
    {
        d.click(header(id("renamed1"))); // the node graph has the focus and renamed1 is selected
        d.frame(2);
        const Ramp r0 = node("renamed1")->param("ramp").ramp;
        const size_t nodes0 = g.nodes().size();
        const TestRect* k0 = R("rampkey:ramp:0"); // (the selected key is the one dragged last: key 2)
        if (k0) {
            d.move(k0->center(), 3);
            d.key(ImGuiKey_Delete);
        }
        d.frame(2);
        const Node* w = node("renamed1");
        const bool hoveredKeyRemoved = w && r0.keys.size() == 3 && w->param("ramp").ramp.keys.size() == 2 && w->param("ramp").ramp.keys[0].pos == r0.keys[1].pos &&
                                       w->param("ramp").ramp.keys[1].pos == r0.keys[2].pos;
        c.ok(k0 && g.nodes().size() == nodes0 && hoveredKeyRemoved, "delete: Delete over a ramp key removes that key and not the selected node (the graph keeps " + std::to_string(g.nodes().size()) + " nodes)");
        d.move(empty(), 3);
        d.key(ImGuiKey_Delete);
        d.frame();
        c.ok(!node("renamed1"), "delete: Delete with the mouse back over the focused graph removes the selected node");
        app.run("undo", json::object());
        d.frame(2);
    }

    // ============================================================ the project is replaced while a link is dragged
    {
        bool dragging = false, cancelled = false, survived = false;
        try {
            s.newProject();
            s.execute("create_node", {{"type", "img.noise"}, {"name", "n1"}, {"position", {0, 0}}}, "gui");
            s.execute("create_node", {{"type", "img.blend"}, {"name", "blend1"}, {"position", {260, 0}}}, "gui");
            app.clearSelection();
            app.frameGraph();
            d.frame(5);
            const ImVec2 pin = app.graphPin(id("blend1"), 1, true);
            d.drag(pin, ImVec2(pin.x - 60, pin.y + 50), 0, 4, true); // hold: a link from blend1's second input
            dragging = app.graphDragging();
            // What an agent's new_project + create_node do at the start of a frame: the same node id now
            // belongs to a node without any input.
            s.execute("new_project", json::object(), "mcp");
            s.execute("create_node", {{"type", "img.noise"}, {"name", "a"}}, "mcp");
            s.execute("create_node", {{"type", "img.noise"}, {"name", "b"}}, "mcp");
            d.frame(2);
            cancelled = !app.graphDragging();
            d.button(0, false);
            d.frame(2);
            survived = g.nodes().size() == 2;
        } catch (const std::exception& e) {
            std::printf("  (exception: %s)\n", e.what());
        }
        c.ok(dragging && cancelled && survived, "graph: replacing the project (MCP new_project) during a link drag cancels the drag instead of crashing");
        dragging = cancelled = survived = false;
        try {
            s.newProject();
            s.execute("create_node", {{"type", "img.noise"}, {"name", "n1"}, {"position", {0, 0}}}, "gui");
            app.frameGraph();
            d.frame(5);
            const ImVec2 pin = app.graphPin(id("n1"), 0, false);
            d.drag(pin, ImVec2(pin.x + 80, pin.y + 40), 0, 4, true); // hold: a link from n1's output
            dragging = app.graphDragging();
            s.execute("new_project", json::object(), "mcp");
            s.execute("create_node", {{"type", "geo.box"}, {"name", "box1"}}, "mcp"); // same id, another node
            d.frame(2);
            cancelled = !app.graphDragging();
            d.button(0, false);
            d.frame(2);
            survived = g.nodes().size() == 1;
        } catch (const std::exception& e) {
            std::printf("  (exception: %s)\n", e.what());
        }
        c.ok(dragging && cancelled && survived, "graph: a link drag does not carry over to another node that reuses the id");
    }

    // ============================================================ timeline with extreme frame ranges
    {
        demo();
        // (set directly, as a project file or an agent could: the Timeline must draw whatever the range is)
        g.settings.frameStart = 0;
        g.settings.frameEnd = INT_MAX;
        g.touch();
        d.frame(3);
        g.settings.frameStart = INT_MIN;
        g.touch();
        d.frame(3);
        c.ok(R("tl:slider") != nullptr, "timeline: frame_end = 2147483647 (and the whole int range) draws: no overflow, no endless tick loop");
        g.settings.frameStart = 0;
        g.settings.frameEnd = 63;
        g.touch();
        d.frame(2);
        const bool field = clickKey("tl:end");
        d.replaceText("2147483647");
        d.key(ImGuiKey_Enter);
        d.frame(2);
        c.ok(field && g.settings.frameEnd >= 63 && g.settings.frameEnd <= 1000000 && (g.settings.frameEnd == 1000000 || app.statusIsError()),
             "timeline: the range field clamps what can be typed (2147483647 -> " + std::to_string(g.settings.frameEnd) + ")");
        try {
            s.execute("set_project_settings", {{"frame_start", 0}, {"frame_end", 63}}, "gui");
        } catch (const std::exception&) {
        }
        s.setFrame(0);
        d.frame(2);
    }

    // ============================================================ redraw requests, viewport re-render, inspector
    {
        d.click(header(id("sphere1")), 1); // right-click: the release opens the context menu, hidden for its first frame
        const bool redraw = app.wantsRedraw();
        d.frame(2);
        const bool menu = R("ctx:Bypass") != nullptr;
        d.key(ImGuiKey_Escape);
        d.frame(2);
        c.ok(redraw && menu, "redraw: the frame that opens a popup asks for more frames (the menu appears without waiting for another event)");

        d.frame(4);
        const uint64_t r0 = app.viewportInfo().renders;
        const ImVec2 h = header(id("noise1")); // not upstream of the displayed twist1
        d.drag(h, ImVec2(h.x - 30, h.y - 20), 0, 6);
        d.frame(4);
        app.run("update_node", {{"node", "wobble"}, {"comment", "layout only"}}); // upstream, but not content
        d.frame(4);
        const uint64_t r1 = app.viewportInfo().renders;
        app.run("set_params", {{"node", "sphere1"}, {"params", {{"rows", 12}}}});
        d.frame(4);
        const uint64_t r2 = app.viewportInfo().renders;
        c.ok(r1 == r0 && r2 > r1, "viewport: moving a node or editing a comment does not re-render (" + std::to_string(r0) + " -> " + std::to_string(r1) + " renders), an upstream parameter does (-> " +
                                      std::to_string(r2) + ")");

        ImGui::SetWindowFocus("Inspector"); // (it shares a dock node with Activity)
        d.frame(2);
        app.showViewport = false;
        app.run("update_node", {{"node", "fire_ramp"}, {"display", true}});
        d.frame(4);
        const DataPtr data = app.viewData();
        const bool fresh = data && data->type() == DataType::Image;
        app.showViewport = true;
        d.frame(4);
        const auto vi = app.viewportInfo();
        c.ok(fresh && vi.hasTexture && vi.type == DataType::Image, "inspector: with the Viewport panel closed the Inspector still follows the display node; the picture comes back with the panel");
        ImGui::SetWindowFocus("Activity");
        d.frame(2);
    }

    // ============================================================ File > Export Assets: a directory that does not exist yet
    {
        std::string recipe;
        for (const RecipeInfo& r : Session::recipes())
            if (r.name == "dissolve_noise_pack") recipe = r.name;
        for (const RecipeInfo& r : Session::recipes())
            if (recipe.empty() && r.json.find("\"out.") != std::string::npos) recipe = r.name;
        if (recipe.empty()) std::printf("  (no recipe with an export node in this build: export dialog checks skipped)\n");
        else {
            const fs::path pdir = out / "export_test";
            fs::remove_all(pdir, ec);
            bool ready = true;
            try {
                s.newProject();
                s.execute("apply_recipe", {{"name", recipe}, {"mode", "replace"}}, "gui");
                s.saveProject((pdir / "proj.vfxproj").string());
            } catch (const std::exception& e) {
                ready = false;
                std::printf("  (exception: %s)\n", e.what());
            }
            app.clearSelection();
            app.frameGraph();
            d.frame(4);
            const fs::path want = (pdir / g.settings.exportDir).lexically_normal();
            d.chord(ImGuiKey_E, true);
            d.frame(3);
            const bool proposed = app.fileDialog.isOpen() && fs::path(testText("fd:target")) == want && !fs::exists(want, ec);
            c.ok(off.writePng((out / "export_dialog.png").string(), &err), "export_dialog.png (Export Assets proposing a directory that does not exist yet)");
            clickKey("fd:ok");
            d.frame(3);
            c.ok(ready && proposed && fs::is_directory(want, ec) && fileCount(want, true) > 0 && fileCount(pdir, false) == 1,
                 "export: Export Assets proposes <project>/" + g.settings.exportDir + ", creates it on confirm and writes " + std::to_string(fileCount(want, true)) + " file(s) there (" + std::to_string(fileCount(pdir, false)) +
                     " file next to the project: the project itself)");
            const fs::path typed = want / "v2" / "textures";
            d.chord(ImGuiKey_E, true);
            d.frame(3);
            if (R("fd:file")) {
                clickKey("fd:file");
                d.replaceText("v2/textures");
                clickKey("fd:ok");
                d.frame(3);
            }
            c.ok(fs::is_directory(typed, ec) && fileCount(typed, true) > 0, "export: a new directory typed into the Folder field (v2/textures) is created and used");
        }
    }
    d.key(ImGuiKey_Escape);
    d.frame(2);
}

} // namespace vfx::app

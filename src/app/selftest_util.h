// Shared helpers of the GUI self-test: the check counter and an input driver that feeds Dear ImGui's
// event queue (mouse, wheel, keys, text) and renders one frame per event into the offscreen target.
#pragma once
#include "app/frontend.h"

#include <GLFW/glfw3.h>
#include <imgui.h>

#include <cstdio>
#include <string>

namespace vfx::app {

struct Checker {
    int failures = 0;
    int checks = 0;
    bool ok(bool cond, const std::string& what) {
        ++checks;
        if (cond) std::printf("  [ok]   %s\n", what.c_str());
        else {
            ++failures;
            std::fprintf(stderr, "  [FAIL] %s\n", what.c_str());
            std::printf("  [FAIL] %s\n", what.c_str());
        }
        std::fflush(stdout);
        return cond;
    }
};

class InputDriver {
public:
    InputDriver(App& app, GLFWwindow* window, Offscreen& off) : app_(app), window_(window), off_(off) {}

    void frame(int n = 1) {
        for (int k = 0; k < n; ++k) {
            glfwPollEvents();
            renderAppFrame(app_, window_, &off_);
        }
    }
    void focus() {
        ImGui::GetIO().MouseDoubleClickTime = 0.0f;
        ImGui::GetIO().AddFocusEvent(true);
        frame();
    }
    void move(ImVec2 p, int frames = 1) {
        ImGui::GetIO().AddMousePosEvent(p.x, p.y);
        frame(frames);
    }
    void button(int b, bool down) {
        ImGui::GetIO().AddMouseButtonEvent(b, down);
        frame();
    }
    void click(ImVec2 p, int b = 0) {
        move(p);
        button(b, true);
        button(b, false);
    }
    // Events arrive within milliseconds of each other, so two clicks on the same spot would read as a
    // double-click. The driver keeps double-clicks off (io.MouseDoubleClickTime = 0) except here.
    void doubleClick(ImVec2 p) {
        ImGuiIO& io = ImGui::GetIO();
        io.MouseDoubleClickTime = 0.30f;
        io.MouseClickedTime[0] = -1e9; // start a new click sequence: a recent click here would make this a triple-click
        click(p);
        click(p);
        io.MouseDoubleClickTime = 0.0f;
    }
    // Press at `a`, move in steps to `b`; release unless `hold`.
    void drag(ImVec2 a, ImVec2 b, int btn = 0, int steps = 8, bool hold = false) {
        move(a);
        button(btn, true);
        for (int k = 1; k <= steps; ++k) move(ImVec2(a.x + (b.x - a.x) * (float)k / (float)steps, a.y + (b.y - a.y) * (float)k / (float)steps));
        if (!hold) button(btn, false);
    }
    void wheel(ImVec2 p, float dy) {
        move(p);
        ImGui::GetIO().AddMouseWheelEvent(0, dy);
        frame();
    }
    void keyDown(ImGuiKey k, bool down) {
        ImGui::GetIO().AddKeyEvent(k, down);
        frame();
    }
    void key(ImGuiKey k) {
        keyDown(k, true);
        keyDown(k, false);
    }
    // The platform shortcut modifier (Cmd on macOS, Ctrl elsewhere). ImGui swaps Super/Ctrl on macOS.
    static ImGuiKey shortcutMod() { return ImGui::GetIO().ConfigMacOSXBehaviors ? ImGuiMod_Super : ImGuiMod_Ctrl; }
    void chord(ImGuiKey k, bool cmd, bool shift = false) {
        ImGuiIO& io = ImGui::GetIO();
        if (cmd) io.AddKeyEvent(shortcutMod(), true);
        if (shift) io.AddKeyEvent(ImGuiMod_Shift, true);
        frame();
        key(k);
        if (cmd) io.AddKeyEvent(shortcutMod(), false);
        if (shift) io.AddKeyEvent(ImGuiMod_Shift, false);
        frame();
    }
    void type(const char* text) {
        ImGui::GetIO().AddInputCharactersUTF8(text);
        frame(2);
    }
    // Cmd+A then type: replaces the text of the active field.
    void replaceText(const char* text) {
        chord(ImGuiKey_A, true);
        type(text);
    }

private:
    App& app_;
    GLFWwindow* window_;
    Offscreen& off_;
};

void runInteractionPass(App& app, GLFWwindow* window, Offscreen& off, const std::string& dir, Checker& c);
// Second part of step 6: edits in progress when something else happens (selection change, save, quit,
// project replaced by an agent), undo grouping, key routing, dialogs that create directories.
void runEditSafetyPass(App& app, GLFWwindow* window, Offscreen& off, const std::string& dir, Checker& c);
// Step 2b: scenes in the viewport / inspector / graph (registers the self-test-only "selftest.scene" type).
void runScenePass(App& app, GLFWwindow* window, Offscreen& off, const std::string& dir, Checker& c);
// Step 6c: renderer choice, playback modes and speed, exposure, playblast, File parameters.
void runViewerToolsPass(App& app, GLFWwindow* window, Offscreen& off, const std::string& dir, Checker& c);
// Step 6d: subnets, loops and assets (navigation, collapse / expand, promote, Save as Asset, Assets panel,
// locked instances, the loop iteration selector).
void runSubnetPass(App& app, GLFWwindow* window, Offscreen& off, const std::string& dir, Checker& c);

} // namespace vfx::app

// Frame driver shared by the interactive loop, --screenshot and --selftest.
#pragma once
#include "app/app.h"

struct GLFWwindow;

namespace vfx::app {

// Runs one ImGui frame of `app` and renders it into `target` (offscreen) or the window's back buffer.
void renderAppFrame(App& app, GLFWwindow* window, Offscreen* target);
// Renders `frames` frames offscreen and writes the last one as a PNG.
bool captureScreenshot(App& app, GLFWwindow* window, Offscreen& target, const std::string& path, int frames, std::string* error);
// Builds a small demo graph through Session::execute("edit_graph") when the project is empty: an animated
// image chain (noise -> levels -> colour ramp) and a deformed, textured sphere (geo.sphere -> geo.wrangle
// with Code / Ramp / ColorRamp parameters). Returns false when the graph was not empty.
bool buildDemoGraph(App& app);

int runSelfTest(App& app, GLFWwindow* window, const std::string& dir);

} // namespace vfx::app

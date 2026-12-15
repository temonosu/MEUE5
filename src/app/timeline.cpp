// Timeline strip (REQ-GUI-005): play / stop (Space), first / last, step (Left / Right), frame slider over
// the project range, current frame field, range + fps editing, loop. Playback is real-time based but
// never skips frames: when cooking is slower than the fps, frames are shown one after another.
#include "app/app.h"

#include <imgui.h>

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdint>

namespace vfx::app {

namespace {
// Frames the Timeline fields accept. The project range is an int and the session frame a double; every
// loop and difference below is computed in 64 bits / doubles so that no range can overflow.
constexpr int kFrameLimit = 1000000;
} // namespace

void App::tickPlayback() {
    if (!playing_) return;
    const ProjectSettings& st = session_.graph().settings;
    const double now = nowSeconds();
    if (now < nextFrameTime_) return;
    const double fps = st.fps > 0 ? st.fps : 30.0;
    double f = std::floor(session_.frame()) + 1;
    if (f > st.frameEnd) {
        if (loop_) f = st.frameStart;
        else {
            f = st.frameEnd;
            playing_ = false;
        }
    }
    session_.setFrame(f);
    nextFrameTime_ += 1.0 / fps;
    if (nextFrameTime_ < now) nextFrameTime_ = now; // slow cook: continue from now, frame by frame
}

void App::drawTimeline() {
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8, 6));
    const bool visible = ImGui::Begin("Timeline", &showTimeline, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleVar();
    if (!visible) {
        ImGui::End();
        return;
    }
    ProjectSettings& st = session_.graph().settings;
    const int f0 = st.frameStart, f1 = st.frameEnd;
    const double frame = session_.frame();
    const float bw = ImGui::GetFrameHeight() * 1.25f;

    ImGui::AlignTextToFramePadding();
    if (ImGui::Button("|<", ImVec2(bw, 0))) session_.setFrame(f0);
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("First frame (Home)");
    ImGui::SameLine(0, 3);
    if (ImGui::Button("<", ImVec2(bw, 0))) session_.setFrame(std::max<double>(f0, std::ceil(frame) - 1));
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Previous frame (Left)");
    ImGui::SameLine(0, 3);
    ImGui::PushStyleColor(ImGuiCol_Button, playing_ ? ImVec4(0.55f, 0.32f, 0.20f, 1) : ImVec4(0.20f, 0.42f, 0.28f, 1));
    if (recButton("tl:play", playing_ ? "Stop" : "Play", ImVec2(bw * 2.2f, 0))) {
        playing_ = !playing_;
        nextFrameTime_ = nowSeconds();
    }
    ImGui::PopStyleColor();
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Play / stop (Space)");
    ImGui::SameLine(0, 3);
    if (ImGui::Button(">", ImVec2(bw, 0))) session_.setFrame(std::min<double>(f1, std::floor(frame) + 1));
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Next frame (Right)");
    ImGui::SameLine(0, 3);
    if (ImGui::Button(">|", ImVec2(bw, 0))) session_.setFrame(f1);
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Last frame (End)");
    ImGui::SameLine();
    ImGui::Checkbox("Loop", &loop_);

    // right-hand controls: frame field, range, fps
    const float fieldW = 58.0f;
    const float rightW = fieldW * 4 + ImGui::CalcTextSize("frame").x + ImGui::CalcTextSize("range").x + ImGui::CalcTextSize("fps").x + 70;
    ImGui::SameLine();
    const float sliderW = std::max(80.0f, ImGui::GetContentRegionAvail().x - rightW);
    ImGui::SetNextItemWidth(sliderW);
    // ImGui's integer slider supports half of the int range.
    const int s0 = std::clamp(f0, INT_MIN / 2, INT_MAX / 2 - 1), s1 = std::clamp(f1, s0 + 1, INT_MAX / 2);
    int fi = (int)std::clamp(std::isfinite(frame) ? std::round(frame) : 0.0, (double)s0, (double)s1);
    if (ImGui::SliderInt("##frame_slider", &fi, s0, s1, "%d")) session_.setFrame(fi);
    testRecord("tl:slider");
    // time ruler ticks under the slider: at most one per 6 px, counted by tick index (a frame counter
    // would overflow at the end of a range that reaches INT_MAX)
    {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
        const double width = (double)(b.x - a.x) - 12.0;
        const int64_t span = std::max<int64_t>(1, (int64_t)f1 - (int64_t)f0);
        const int64_t maxTicks = std::max<int64_t>(1, (int64_t)(width / 6.0));
        int64_t step = 1;
        while (span / step > maxTicks) step *= 2;
        const int64_t ticks = width > 0 ? span / step : -1;
        for (int64_t k = 0; k <= ticks; ++k) {
            const float x = a.x + 6 + (float)(width * (double)(k * step) / (double)span);
            const bool major = k % 5 == 0;
            dl->AddLine(ImVec2(x, b.y - (major ? 5.0f : 3.0f)), ImVec2(x, b.y), IM_COL32(255, 255, 255, major ? 60 : 30));
        }
    }
    ImGui::SameLine();
    ImGui::TextDisabled("frame");
    ImGui::SameLine(0, 4);
    ImGui::SetNextItemWidth(fieldW);
    double fd = frame;
    if (ImGui::InputDouble("##frame", &fd, 0, 0, "%g", ImGuiInputTextFlags_EnterReturnsTrue) && std::isfinite(fd))
        session_.setFrame(std::clamp(fd, (double)-kFrameLimit, (double)kFrameLimit));
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("time %.3f s", frame / (st.fps > 0 ? st.fps : 30.0));
    ImGui::SameLine();
    ImGui::TextDisabled("range");
    ImGui::SameLine(0, 4);
    int r0 = f0, r1 = f1;
    ImGui::SetNextItemWidth(fieldW);
    ImGui::InputInt("##start", &r0, 0, 0);
    testRecord("tl:start");
    const bool r0Done = ImGui::IsItemDeactivatedAfterEdit();
    ImGui::SameLine(0, 3);
    ImGui::SetNextItemWidth(fieldW);
    ImGui::InputInt("##end", &r1, 0, 0);
    testRecord("tl:end");
    const bool r1Done = ImGui::IsItemDeactivatedAfterEdit();
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Frame range (%d .. %d at most)", -kFrameLimit, kFrameLimit);
    if ((r0Done && r0 != f0) || (r1Done && r1 != f1)) {
        r0 = std::clamp(r0, -kFrameLimit, kFrameLimit);
        r1 = std::clamp(r1, -kFrameLimit, kFrameLimit);
        run("set_project_settings", {{"frame_start", r0}, {"frame_end", std::max(r0, r1)}});
    }
    ImGui::SameLine();
    ImGui::TextDisabled("fps");
    ImGui::SameLine(0, 4);
    double fps = st.fps;
    ImGui::SetNextItemWidth(fieldW);
    ImGui::InputDouble("##fps", &fps, 0, 0, "%g");
    if (ImGui::IsItemDeactivatedAfterEdit() && fps != st.fps) run("set_project_settings", {{"fps", fps}});
    ImGui::End();
}

} // namespace vfx::app

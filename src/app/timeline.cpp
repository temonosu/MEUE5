// Timeline strip (REQ-GUI-005): play / stop (Space), first / last, step (Left / Right), frame slider over
// the project range, current frame field, range + fps editing, play mode (loop / once / ping-pong) and
// speed (REQ-GUI-014). Playback is real-time based but never skips frames: when cooking is slower than
// the fps, frames are shown one after another.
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
constexpr float kSpeeds[] = {0.25f, 0.5f, 1.0f, 1.5f, 2.0f};
} // namespace

double App::playInterval() const {
    const double fps = session_.graph().settings.fps > 0 ? session_.graph().settings.fps : 30.0;
    return 1.0 / (fps * std::clamp((double)playSpeed_, 0.05, 16.0));
}

void App::setPlaying(bool on) {
    if (on && !playing_) {
        // Once / ping-pong started on the last frame: start over / head back instead of stopping at once.
        const ProjectSettings& st = session_.graph().settings;
        if (playMode_ == PlayMode::Once && session_.frame() >= st.frameEnd) session_.setFrame(st.frameStart);
        if (playMode_ != PlayMode::PingPong) playDir_ = 1;
    }
    playing_ = on;
    nextFrameTime_ = nowSeconds();
}

void App::tickPlayback() {
    if (!playing_) return;
    const ProjectSettings& st = session_.graph().settings;
    const double now = nowSeconds();
    if (now < nextFrameTime_) return;
    if (playMode_ != PlayMode::PingPong) playDir_ = 1;
    double f = playDir_ > 0 ? std::floor(session_.frame()) + 1 : std::ceil(session_.frame()) - 1;
    if (st.frameEnd <= st.frameStart) f = st.frameStart;
    else if (f > st.frameEnd) {
        switch (playMode_) {
            case PlayMode::Loop: f = st.frameStart; break;
            case PlayMode::Once:
                f = st.frameEnd;
                playing_ = false;
                break;
            case PlayMode::PingPong:
                playDir_ = -1;
                f = std::max<double>(st.frameStart, (double)st.frameEnd - 1);
                break;
        }
    } else if (f < st.frameStart) { // (ping-pong heading back)
        playDir_ = 1;
        f = std::min<double>(st.frameEnd, (double)st.frameStart + 1);
    }
    session_.setFrame(f);
    nextFrameTime_ += playInterval();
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
    if (recButton("tl:play", playing_ ? "Stop" : "Play", ImVec2(bw * 2.2f, 0))) setPlaying(!playing_);
    ImGui::PopStyleColor();
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Play / stop (Space)");
    ImGui::SameLine(0, 3);
    if (ImGui::Button(">", ImVec2(bw, 0))) session_.setFrame(std::min<double>(f1, std::floor(frame) + 1));
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Next frame (Right)");
    ImGui::SameLine(0, 3);
    if (ImGui::Button(">|", ImVec2(bw, 0))) session_.setFrame(f1);
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Last frame (End)");
    ImGui::SameLine();
    {
        const char* modes[] = {"Loop", "Once", "Ping-pong"};
        int m = (int)playMode_;
        ImGui::SetNextItemWidth(ImGui::CalcTextSize("Ping-pong").x + ImGui::GetFrameHeight() + 12);
        if (ImGui::BeginCombo("##playmode", modes[m])) {
            for (int k = 0; k < 3; ++k)
                if (recSelectable(std::string("tl:mode:") + modes[k], modes[k], k == m)) playMode_ = (PlayMode)k;
            ImGui::EndCombo();
        }
        testRecord("tl:mode");
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Play mode: loop, stop at the end, or play back and forth");
        ImGui::SameLine(0, 3);
        char cur[16];
        std::snprintf(cur, sizeof(cur), "%gx", playSpeed_);
        ImGui::SetNextItemWidth(ImGui::CalcTextSize("0.25x").x + ImGui::GetFrameHeight() + 12);
        if (ImGui::BeginCombo("##speed", cur)) {
            for (float sp : kSpeeds) {
                char lb[16];
                std::snprintf(lb, sizeof(lb), "%gx", sp);
                if (recSelectable(std::string("tl:speed:") + lb, lb, sp == playSpeed_)) {
                    playSpeed_ = sp;
                    nextFrameTime_ = std::min(nextFrameTime_, nowSeconds() + playInterval());
                }
            }
            ImGui::EndCombo();
        }
        testRecord("tl:speed");
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Playback speed (%.1f fps)", 1.0 / playInterval());
    }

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
        // fx.marker marks of the displayed scene (docs/spec/28-timeline.md REQ-TL-004); hovering one shows its name
        if (view_.data && view_.data->type() == DataType::Scene && width > 0) {
            const bool hovered = ImGui::IsItemHovered() && !ImGui::IsItemActive();
            const float mx = ImGui::GetIO().MousePos.x;
            std::string tip;
            for (const SceneMarker& m : static_cast<const Scene&>(*view_.data).markers) {
                if (!(m.frame >= f0 && m.frame <= f1)) continue;
                const float x = a.x + 6 + (float)(width * (m.frame - f0) / (double)span);
                const ImU32 col = ImGui::ColorConvertFloat4ToU32(ImVec4(saturate(m.color.x), saturate(m.color.y), saturate(m.color.z), 1));
                dl->AddLine(ImVec2(x, a.y), ImVec2(x, b.y), col, 1.5f);
                dl->AddTriangleFilled(ImVec2(x - 4, a.y), ImVec2(x + 4, a.y), ImVec2(x, a.y + 5), col);
                if (hovered && std::abs(mx - x) <= 4.0f) {
                    char line[64];
                    std::snprintf(line, sizeof(line), "  frame %g", m.frame);
                    tip += (tip.empty() ? "" : "\n") + m.name + line + (m.comment.empty() ? "" : "\n  " + m.comment);
                }
            }
            if (!tip.empty()) ImGui::SetTooltip("%s", tip.c_str());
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

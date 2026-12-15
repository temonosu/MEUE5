// Dark theme, data-type colours and font loading.
#include "app/app.h"

#include <imgui.h>

#include <filesystem>
#include <string>
#include <vector>

namespace vfx::app {

namespace {
ImFont* gMono = nullptr;
// UI font rasterised at several point sizes (Latin only) for the zoomable node graph: scaling one atlas
// font far below its size thins 1-px strokes (underscores vanished below ~80% zoom).
std::vector<std::pair<float, ImFont*>> gSized;
}

ImVec4 dataTypeColorV(DataType t) {
    switch (t) {
        case DataType::Geometry: return ImVec4(0.36f, 0.78f, 0.45f, 1.0f); // green
        case DataType::Image: return ImVec4(0.38f, 0.62f, 1.00f, 1.0f);    // blue
        case DataType::Volume: return ImVec4(0.80f, 0.50f, 0.98f, 1.0f);   // purple
        case DataType::Scene: return ImVec4(1.00f, 0.60f, 0.22f, 1.0f);    // orange (complete effects)
        default: return ImVec4(0.6f, 0.6f, 0.6f, 1.0f);
    }
}

ImU32 dataTypeColor(DataType t, float alpha) {
    ImVec4 c = dataTypeColorV(t);
    c.w = alpha;
    return ImGui::ColorConvertFloat4ToU32(c);
}

void applyTheme() {
    ImGui::StyleColorsDark();
    ImGuiStyle& s = ImGui::GetStyle();
    s.WindowRounding = 4;
    s.ChildRounding = 3;
    s.FrameRounding = 3;
    s.PopupRounding = 4;
    s.GrabRounding = 3;
    s.TabRounding = 3;
    s.ScrollbarRounding = 6;
    s.WindowPadding = ImVec2(8, 7);
    s.FramePadding = ImVec2(6, 3);
    s.ItemSpacing = ImVec2(7, 5);
    s.ItemInnerSpacing = ImVec2(5, 4);
    s.IndentSpacing = 16;
    s.ScrollbarSize = 13;
    s.WindowBorderSize = 1;
    s.FrameBorderSize = 0;
    s.TabBarBorderSize = 1;
    s.DockingSeparatorSize = 3;
    s.SeparatorTextBorderSize = 2;

    ImVec4* c = s.Colors;
    const ImVec4 bg(0.105f, 0.110f, 0.125f, 1.0f), bg2(0.135f, 0.140f, 0.160f, 1.0f), bg3(0.18f, 0.19f, 0.215f, 1.0f);
    const ImVec4 accent(0.26f, 0.50f, 0.86f, 1.0f), accentHi(0.34f, 0.60f, 0.96f, 1.0f);
    c[ImGuiCol_Text] = ImVec4(0.88f, 0.89f, 0.92f, 1.0f);
    c[ImGuiCol_TextDisabled] = ImVec4(0.52f, 0.54f, 0.60f, 1.0f);
    c[ImGuiCol_WindowBg] = bg;
    c[ImGuiCol_ChildBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_PopupBg] = ImVec4(0.12f, 0.125f, 0.145f, 0.98f);
    c[ImGuiCol_Border] = ImVec4(0.24f, 0.25f, 0.29f, 1.0f);
    c[ImGuiCol_FrameBg] = bg3;
    c[ImGuiCol_FrameBgHovered] = ImVec4(0.23f, 0.24f, 0.28f, 1.0f);
    c[ImGuiCol_FrameBgActive] = ImVec4(0.27f, 0.29f, 0.34f, 1.0f);
    c[ImGuiCol_TitleBg] = bg2;
    c[ImGuiCol_TitleBgActive] = bg2;
    c[ImGuiCol_TitleBgCollapsed] = bg2;
    c[ImGuiCol_MenuBarBg] = ImVec4(0.125f, 0.13f, 0.15f, 1.0f);
    c[ImGuiCol_ScrollbarBg] = ImVec4(0, 0, 0, 0.15f);
    c[ImGuiCol_CheckMark] = accentHi;
    c[ImGuiCol_SliderGrab] = accent;
    c[ImGuiCol_SliderGrabActive] = accentHi;
    c[ImGuiCol_Button] = ImVec4(0.21f, 0.22f, 0.26f, 1.0f);
    c[ImGuiCol_ButtonHovered] = ImVec4(0.27f, 0.30f, 0.37f, 1.0f);
    c[ImGuiCol_ButtonActive] = accent;
    c[ImGuiCol_Header] = ImVec4(0.22f, 0.27f, 0.36f, 1.0f);
    c[ImGuiCol_HeaderHovered] = ImVec4(0.26f, 0.34f, 0.47f, 1.0f);
    c[ImGuiCol_HeaderActive] = accent;
    c[ImGuiCol_Separator] = c[ImGuiCol_Border];
    c[ImGuiCol_Tab] = bg2;
    c[ImGuiCol_TabHovered] = ImVec4(0.26f, 0.34f, 0.47f, 1.0f);
    c[ImGuiCol_TabSelected] = ImVec4(0.19f, 0.21f, 0.26f, 1.0f);
    c[ImGuiCol_TabSelectedOverline] = accentHi;
    c[ImGuiCol_TabDimmed] = bg2;
    c[ImGuiCol_TabDimmedSelected] = ImVec4(0.16f, 0.17f, 0.20f, 1.0f);
    c[ImGuiCol_TabDimmedSelectedOverline] = ImVec4(0.40f, 0.42f, 0.48f, 1.0f);
    c[ImGuiCol_DockingPreview] = ImVec4(accent.x, accent.y, accent.z, 0.6f);
    c[ImGuiCol_DockingEmptyBg] = bg;
    c[ImGuiCol_TableHeaderBg] = bg3;
    c[ImGuiCol_TableRowBgAlt] = ImVec4(1, 1, 1, 0.025f);
    c[ImGuiCol_TextSelectedBg] = ImVec4(accent.x, accent.y, accent.z, 0.45f);
    c[ImGuiCol_NavCursor] = accentHi;
}

void loadFonts(float scale) {
    ImGuiIO& io = ImGui::GetIO();
    io.Fonts->Clear();
    const float size = 14.0f;
    namespace fs = std::filesystem;
    std::error_code ec;
    ImFont* main = nullptr;
    const char* uiCandidates[] = {"/System/Library/Fonts/ヒラギノ角ゴシック W3.ttc", "/System/Library/Fonts/Hiragino Sans GB.ttc"};
    for (const char* path : uiCandidates) {
        if (!fs::exists(fs::path(path), ec)) continue; // narrow paths are UTF-8 on macOS
        ImFontConfig cfg;
        cfg.OversampleH = 2;
        cfg.OversampleV = 1;
        main = io.Fonts->AddFontFromFileTTF(path, size * scale, &cfg, io.Fonts->GetGlyphRangesJapanese());
        if (main) break;
    }
    if (!main) {
        ImFontConfig cfg;
        cfg.SizePixels = 13.0f * scale;
        main = io.Fonts->AddFontDefault(&cfg);
    }
    gMono = nullptr;
    const char* monoCandidates[] = {"/System/Library/Fonts/Menlo.ttc", "/System/Library/Fonts/SFNSMono.ttf"};
    for (const char* path : monoCandidates) {
        if (!fs::exists(path, ec)) continue;
        ImFontConfig cfg;
        cfg.OversampleH = 2;
        gMono = io.Fonts->AddFontFromFileTTF(path, 13.0f * scale, &cfg, io.Fonts->GetGlyphRangesDefault());
        if (gMono) break;
    }
    if (!gMono) {
        ImFontConfig cfg;
        cfg.SizePixels = 13.0f * scale;
        gMono = io.Fonts->AddFontDefault(&cfg);
    }
    // Graph text sizes (points). The main font (14 pt) covers larger sizes by scaling up slightly.
    gSized.clear();
    std::string uiPath;
    for (const char* path : uiCandidates)
        if (fs::exists(fs::path(path), ec)) { uiPath = path; break; }
    for (float pt : {7.0f, 8.0f, 9.0f, 10.0f, 11.0f, 12.0f, 13.0f}) {
        ImFontConfig cfg;
        cfg.OversampleH = 2;
        cfg.OversampleV = 2;
        cfg.PixelSnapH = false;
        ImFont* f = nullptr;
        if (!uiPath.empty()) f = io.Fonts->AddFontFromFileTTF(uiPath.c_str(), pt * scale, &cfg, io.Fonts->GetGlyphRangesDefault());
        if (f) gSized.push_back({pt, f});
    }
    gSized.push_back({size, main});
    io.FontDefault = main;
    io.FontGlobalScale = 1.0f / scale;
}

ImFont* monoFont() { return gMono ? gMono : ImGui::GetFont(); }

ImFont* fontForSize(float points) {
    for (const auto& [pt, f] : gSized)
        if (pt >= points - 0.25f) return f;
    return gSized.empty() ? ImGui::GetFont() : gSized.back().second;
}

} // namespace vfx::app

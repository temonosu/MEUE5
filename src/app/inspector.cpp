// Inspector (REQ-GUI-006): Session::summarize of the display node's output and, for geometry, a
// spreadsheet of point / vertex / primitive / detail attributes (ImGuiListClipper: every row scrolls).
#include "app/app.h"

#include <imgui.h>

#include <algorithm>
#include <cstdio>

namespace vfx::app {

namespace {

std::string scalarText(const json& v) {
    if (v.is_string()) return v.get<std::string>();
    if (v.is_number_float()) {
        char buf[48];
        std::snprintf(buf, sizeof(buf), "%.6g", v.get<double>());
        return buf;
    }
    return v.dump();
}

bool isSmallArray(const json& v) {
    if (!v.is_array() || v.size() > 6) return false;
    for (const json& e : v)
        if (e.is_structured()) return false;
    return true;
}

std::string inlineText(const json& v) {
    if (!v.is_array()) return scalarText(v);
    std::string s = "(";
    for (size_t k = 0; k < v.size(); ++k) s += (k ? ", " : "") + scalarText(v[k]);
    return s + ")";
}

void jsonTree(const char* key, const json& v) {
    if (v.is_object() || (v.is_array() && !isSmallArray(v))) {
        // attribute lists: one line per attribute
        if (v.is_array() && !v.empty() && v[0].is_object() && v[0].contains("name")) {
            if (ImGui::TreeNodeEx(key, ImGuiTreeNodeFlags_DefaultOpen, "%s (%zu)", key, v.size())) {
                for (const json& a : v) {
                    std::string line = a.value("name", "?") + "  " + a.value("type", "");
                    if (a.contains("min")) line += "   " + inlineText(a["min"]) + " .. " + inlineText(a["max"]);
                    ImGui::BulletText("%s", line.c_str());
                }
                ImGui::TreePop();
            }
            return;
        }
        if (ImGui::TreeNodeEx(key, ImGuiTreeNodeFlags_DefaultOpen)) {
            if (v.is_object())
                for (auto it = v.begin(); it != v.end(); ++it) jsonTree(it.key().c_str(), it.value());
            else
                for (size_t k = 0; k < v.size(); ++k) jsonTree(std::to_string(k).c_str(), v[k]);
            ImGui::TreePop();
        }
        return;
    }
    ImGui::TextDisabled("%s", key);
    ImGui::SameLine(150);
    ImGui::TextUnformatted(inlineText(v).c_str());
}

std::string cellText(const Attribute& a, size_t row, int comp) {
    char buf[64];
    switch (a.type) {
        case AttribType::Float: std::snprintf(buf, sizeof(buf), "%.4f", a.f[row * (size_t)a.tupleSize + (size_t)comp]); return buf;
        case AttribType::Int: std::snprintf(buf, sizeof(buf), "%d", a.i[row]); return buf;
        default: return row < a.s.size() ? a.s[row] : std::string();
    }
}

} // namespace

void App::drawInspector() {
    if (!ImGui::Begin("Inspector", &showInspector)) {
        ImGui::End();
        return;
    }
    // The Viewport panel keeps the cooked output current; when it is hidden (closed, or behind another
    // tab) nothing did this frame, and the Inspector refreshes the data itself (without the picture).
    if (view_.updatedFrame != ImGui::GetFrameCount()) renderViewportIfNeeded(view_.panelPixels, false, true);
    const Node* node = session_.graph().find(session_.graph().displayNode);
    if (!node) {
        ImGui::TextDisabled("No display node.");
        ImGui::End();
        return;
    }
    ImGui::TextColored(dataTypeColorV(view_.type), "%s", node->name.c_str());
    ImGui::SameLine();
    ImGui::TextDisabled("%s  output %d", node->def->name.c_str(), view_.output);
    if (!view_.error.empty()) {
        ImGui::PushTextWrapPos(0);
        ImGui::TextColored(kColError, "%s", view_.error.c_str());
        ImGui::PopTextWrapPos();
        ImGui::End();
        return;
    }
    if (ImGui::BeginTabBar("##inspector_tabs")) {
        if (ImGui::BeginTabItem("Summary")) {
            if (ImGui::BeginChild("##summary")) {
                if (view_.summary.is_object())
                    for (auto it = view_.summary.begin(); it != view_.summary.end(); ++it) jsonTree(it.key().c_str(), it.value());
            }
            ImGui::EndChild();
            ImGui::EndTabItem();
        }
        auto geo = std::dynamic_pointer_cast<const Geometry>(view_.data);
        if (geo && ImGui::BeginTabItem("Spreadsheet")) {
            const char* classes[] = {"point", "vertex", "primitive", "detail"};
            for (int k = 0; k < 4; ++k) {
                if (k) ImGui::SameLine();
                if (ImGui::RadioButton(classes[k], sheetClass_ == k)) sheetClass_ = k;
            }
            const AttributeSet& set = geo->attribs((AttribOwner)sheetClass_);
            const size_t rows = sheetClass_ == 3 ? 1 : set.size();
            ImGui::SameLine();
            ImGui::TextDisabled("%zu rows", rows);
            // columns: index, [point for vertices / vertex range for prims], each attribute component
            struct Col {
                const Attribute* a;
                int comp;
                std::string title;
            };
            std::vector<Col> cols;
            for (const Attribute& a : set.all()) {
                const int n = a.type == AttribType::Float ? a.tupleSize : 1;
                for (int c = 0; c < n; ++c) {
                    std::string t = a.name;
                    if (n > 1) t += std::string(".") + "xyzw"[c];
                    cols.push_back({&a, c, t});
                }
            }
            const int extra = sheetClass_ == 1 || sheetClass_ == 2 ? 1 : 0;
            const int ncols = std::min<int>(63, 1 + extra + (int)cols.size());
            const ImGuiTableFlags tf = ImGuiTableFlags_ScrollX | ImGuiTableFlags_ScrollY | ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV |
                                       ImGuiTableFlags_Resizable | ImGuiTableFlags_SizingFixedFit;
            if (ImGui::BeginTable("##sheet", ncols, tf)) {
                ImGui::TableSetupScrollFreeze(1, 1);
                ImGui::TableSetupColumn("#");
                if (sheetClass_ == 1) ImGui::TableSetupColumn("point");
                if (sheetClass_ == 2) ImGui::TableSetupColumn("vertices");
                for (int c = 0; c < ncols - 1 - extra; ++c) ImGui::TableSetupColumn(cols[(size_t)c].title.c_str());
                ImGui::TableHeadersRow();
                ImGuiListClipper clip;
                clip.Begin((int)rows);
                while (clip.Step())
                    for (int r = clip.DisplayStart; r < clip.DisplayEnd; ++r) {
                        ImGui::TableNextRow();
                        ImGui::TableNextColumn();
                        ImGui::TextDisabled("%d", r);
                        if (sheetClass_ == 1) {
                            ImGui::TableNextColumn();
                            ImGui::Text("%d", geo->vertexPoint[(size_t)r]);
                        } else if (sheetClass_ == 2) {
                            ImGui::TableNextColumn();
                            ImGui::Text("%d%s", geo->primVertexCount((size_t)r), geo->primClosed[(size_t)r] ? "" : " open");
                        }
                        for (int c = 0; c < ncols - 1 - extra; ++c) {
                            ImGui::TableNextColumn();
                            const Col& col = cols[(size_t)c];
                            if ((size_t)r < col.a->size()) ImGui::TextUnformatted(cellText(*col.a, (size_t)r, col.comp).c_str());
                        }
                    }
                ImGui::EndTable();
            }
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }
    ImGui::End();
}

void App::drawActivity() {
    if (!ImGui::Begin("Activity", &showActivity)) {
        ImGui::End();
        return;
    }
    const bool up = mcp_ && mcp_->running();
    ImGui::TextColored(up ? ImVec4(0.4f, 0.9f, 0.5f, 1) : kColMuted, up ? "MCP running" : "MCP stopped");
    ImGui::SameLine();
    if (up) {
        ImGui::TextUnformatted(mcp_->url().c_str());
        ImGui::SameLine();
        if (ImGui::SmallButton("Copy URL")) {
            ImGui::SetClipboardText(mcp_->url().c_str());
            status("Copied " + mcp_->url());
        }
        ImGui::SameLine();
        ImGui::TextDisabled("%llu request(s)", (unsigned long long)mcp_->handledCount());
    } else if (mcp_ && !mcp_->lastError().empty()) {
        ImGui::TextColored(kColError, "%s", mcp_->lastError().c_str());
    }
    const auto& log = session_.activity();
    const bool grew = log.size() != lastActivityCount_;
    lastActivityCount_ = log.size();
    const ImGuiTableFlags tf = ImGuiTableFlags_ScrollY | ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_Resizable;
    if (ImGui::BeginTable("##activity", 4, tf)) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("time", ImGuiTableColumnFlags_WidthFixed, 58);
        ImGui::TableSetupColumn("source", ImGuiTableColumnFlags_WidthFixed, 46);
        ImGui::TableSetupColumn("command", ImGuiTableColumnFlags_WidthFixed, 120);
        ImGui::TableSetupColumn("summary", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableHeadersRow();
        const bool atBottom = ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 4;
        ImGuiListClipper clip;
        clip.Begin((int)log.size());
        while (clip.Step())
            for (int r = clip.DisplayStart; r < clip.DisplayEnd; ++r) {
                const Activity& a = log[(size_t)r];
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                const int mins = (int)(a.time / 60);
                ImGui::TextDisabled("%02d:%04.1f", mins, a.time - mins * 60);
                ImGui::TableNextColumn();
                const ImVec4 sc = a.source == "mcp" ? ImVec4(0.85f, 0.55f, 1.0f, 1) : a.source == "cli" ? ImVec4(1.0f, 0.75f, 0.4f, 1) : ImVec4(0.5f, 0.75f, 1.0f, 1);
                ImGui::TextColored(sc, "%s", a.source.c_str());
                ImGui::TableNextColumn();
                if (a.error) ImGui::TextColored(kColError, "%s", a.command.c_str());
                else ImGui::TextUnformatted(a.command.c_str());
                ImGui::TableNextColumn();
                if (a.error) ImGui::TextColored(kColError, "%s", a.summary.c_str());
                else ImGui::TextDisabled("%s", a.summary.c_str());
                if (ImGui::IsItemHovered() && a.summary.size() > 40) {
                    ImGui::BeginTooltip();
                    ImGui::PushTextWrapPos(ImGui::GetFontSize() * 36);
                    ImGui::TextUnformatted(a.summary.c_str());
                    ImGui::PopTextWrapPos();
                    ImGui::EndTooltip();
                }
            }
        if (grew && (atBottom || screenshotMode)) ImGui::SetScrollHereY(1.0f);
        ImGui::EndTable();
    }
    ImGui::End();
}

} // namespace vfx::app

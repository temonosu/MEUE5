// Inspector (REQ-GUI-006): Session::summarize of the display node's output and, for geometry, a
// spreadsheet of point / vertex / primitive / detail attributes (ImGuiListClipper: every row scrolls).
// Scenes (REQ-GUI-012) get a "Scene" tab: items with their materials, lights, environment and post.
#include "app/app.h"

#include "core/scene.h"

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

const char* sceneBlendName(SceneBlend b) {
    switch (b) {
        case SceneBlend::Opaque: return "opaque";
        case SceneBlend::Alpha: return "alpha";
        case SceneBlend::Additive: return "additive";
        case SceneBlend::Premultiplied: return "premultiplied";
    }
    return "?";
}

void sceneTab(const Scene& sc) {
    char line[160];
    std::snprintf(line, sizeof(line), "%zu item%s, %zu light%s", sc.items.size(), sc.items.size() == 1 ? "" : "s", sc.lights.size(), sc.lights.size() == 1 ? "" : "s");
    ImGui::TextUnformatted(line);
    testRecordText("insp:scene", line);
    const ImGuiTableFlags tf = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_Resizable | ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_ScrollX;
    if (ImGui::BeginTable("##scene_items", 7, tf)) {
        ImGui::TableSetupColumn("item");
        ImGui::TableSetupColumn("kind");
        ImGui::TableSetupColumn("blend");
        ImGui::TableSetupColumn("lit");
        ImGui::TableSetupColumn("points");
        ImGui::TableSetupColumn("prims");
        ImGui::TableSetupColumn("texture");
        ImGui::TableHeadersRow();
        for (const SceneItem& it : sc.items) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(it.name.empty() ? "(unnamed)" : it.name.c_str());
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(sceneItemKindName(it.kind));
            ImGui::TableNextColumn();
            const SceneBlend b = it.material.blend;
            const ImVec4 bc = b == SceneBlend::Additive ? ImVec4(1.0f, 0.75f, 0.35f, 1) : b == SceneBlend::Opaque ? kColMuted : ImVec4(0.6f, 0.8f, 1.0f, 1);
            ImGui::TextColored(bc, "%s", sceneBlendName(b));
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(it.material.lit ? "lit" : "unlit");
            ImGui::TableNextColumn();
            ImGui::Text("%zu", it.geometry ? it.geometry->pointCount() : (size_t)0);
            ImGui::TableNextColumn();
            if (it.kind == SceneItemKind::Mesh && it.geometry) ImGui::Text("%zu", it.geometry->primCount());
            else if (it.kind == SceneItemKind::Volume && it.volume && it.volume->density) // fx.volume (docs/spec/26)
                ImGui::Text("%dx%dx%d vox", it.volume->density->nx, it.volume->density->ny, it.volume->density->nz);
            else ImGui::TextDisabled("-");
            ImGui::TableNextColumn();
            const SceneMaterial& m = it.material;
            if (m.texture) {
                if (m.subUVColumns * m.subUVRows > 1) ImGui::Text("%dx%d  subUV %dx%d", m.texture->width, m.texture->height, m.subUVColumns, m.subUVRows);
                else ImGui::Text("%dx%d", m.texture->width, m.texture->height);
            } else ImGui::TextDisabled("none");
            if (ImGui::IsItemHovered()) {
                ImGui::BeginTooltip();
                ImGui::Text("tint %.2f %.2f %.2f %.2f  emissive %.2f", m.tint.x, m.tint.y, m.tint.z, m.tint.w, m.emissive);
                if (m.erosionTexture) ImGui::Text("erosion %.2f (softness %.2f)", m.erosionThreshold, m.erosionSoftness);
                if (m.distortionTexture) ImGui::Text("distortion %.3f", m.distortionStrength);
                if (sceneFlowUse(m).any()) ImGui::Text("flow %.3f / %.2f s%s", m.flowStrength, m.flowPeriod, m.flowErosion ? " (erosion)" : "");
                if (m.sixWayPositive && m.sixWayNegative) ImGui::TextUnformatted("six-way lighting");
                if (m.depthFade > 0) ImGui::Text("depth fade %.2f m", m.depthFade);
                ImGui::EndTooltip();
            }
        }
        ImGui::EndTable();
    }
    testRecord("insp:scene_items");
    if (!sc.lights.empty() && ImGui::TreeNodeEx("Lights", ImGuiTreeNodeFlags_DefaultOpen)) {
        for (const SceneLight& l : sc.lights) {
            if (l.type == SceneLight::Type::Directional)
                ImGui::BulletText("directional  dir (%.2f, %.2f, %.2f)  colour (%.2f, %.2f, %.2f)  x%.2f", l.direction.x, l.direction.y, l.direction.z, l.color.x, l.color.y, l.color.z, l.intensity);
            else
                ImGui::BulletText("point  at (%.2f, %.2f, %.2f)  radius %.2f  colour (%.2f, %.2f, %.2f)  x%.2f", l.position.x, l.position.y, l.position.z, l.radius, l.color.x, l.color.y, l.color.z,
                                  l.intensity);
        }
        ImGui::TreePop();
    }
    if (!sc.markers.empty() && ImGui::TreeNodeEx("Markers", ImGuiTreeNodeFlags_DefaultOpen)) { // fx.marker (docs/spec/28-timeline.md)
        for (const SceneMarker& m : sc.markers) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(m.color.x, m.color.y, m.color.z, 1));
            ImGui::Bullet();
            ImGui::PopStyleColor();
            ImGui::SameLine();
            ImGui::Text("%s  frame %g%s%s", m.name.c_str(), m.frame, m.comment.empty() ? "" : "  ", m.comment.c_str());
        }
        ImGui::TreePop();
    }
    if (ImGui::TreeNodeEx("Environment", sc.hasEnvironment ? ImGuiTreeNodeFlags_DefaultOpen : 0, "Environment%s", sc.hasEnvironment ? "" : " (defaults)")) {
        const SceneEnvironment& e = sc.environment;
        ImGui::BulletText("background (%.3f, %.3f, %.3f, %.2f)", e.background.x, e.background.y, e.background.z, e.background.w);
        ImGui::BulletText("ambient (%.2f, %.2f, %.2f)", e.ambient.x, e.ambient.y, e.ambient.z);
        if (e.ground) ImGui::BulletText("ground at y = %.2f, %.0f m", e.groundHeight, e.groundSize);
        ImGui::TreePop();
    }
    if (ImGui::TreeNodeEx("Post", ImGuiTreeNodeFlags_DefaultOpen)) {
        const ScenePost& p = sc.post;
        static const char* const tonemaps[] = {"none", "aces", "reinhard"};
        ImGui::BulletText("exposure %.2f  tonemap %s", p.exposure, tonemaps[(size_t)p.tonemap % 3]);
        if (p.bloomIntensity > 0) ImGui::BulletText("bloom %.2f  threshold %.2f  radius %.3f", p.bloomIntensity, p.bloomThreshold, p.bloomRadius);
        else ImGui::BulletText("bloom off");
        ImGui::TreePop();
    }
    if (!sc.impact.events.empty() && ImGui::TreeNodeEx("Impact", ImGuiTreeNodeFlags_DefaultOpen, "Impact%s", sc.impact.active ? "" : " (not active at this frame)")) {
        const SceneImpact& m = sc.impact;
        for (const SceneImpactEvent& e : m.events)
            ImGui::BulletText("%s  %s%.4g frames  at (%.2f, %.2f, %.2f)", e.name.c_str(), e.age < 0 ? "in " : "+", std::abs(e.age), e.center.x, e.center.y, e.center.z);
        if (m.active) {
            ImGui::BulletText("shake (%.3f, %.3f, %.3f) m  (%.2f, %.2f, %.2f) deg  fov %+.2f", m.shakeOffset.x, m.shakeOffset.y, m.shakeOffset.z, m.shakeRotation.x, m.shakeRotation.y,
                              m.shakeRotation.z, m.fovDelta);
            ImGui::BulletText("impact frame %.2f%s  flash %.2f  blur %.3f  chromatic %.3f  lines %.2f", m.frameAmount, m.frameInvert > 0.5f ? " (inverted)" : "", m.flash.w, m.radialBlur, m.chromatic,
                              m.speedLines);
        }
        ImGui::TreePop();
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
    const Node* node = viewGraph().find(viewGraph().displayNode);
    if (!node) {
        ImGui::TextDisabled("No display node.");
        ImGui::End();
        return;
    }
    if (!iterations_.empty()) drawIterationSelector("insp:iter");
    ImGui::TextColored(dataTypeColorV(view_.type), "%s", viewPath_.empty() ? node->name.c_str() : Session::nodePath(*node).c_str());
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
        if (auto sc = std::dynamic_pointer_cast<const Scene>(view_.data)) {
            const bool open = ImGui::BeginTabItem("Scene");
            testRecord("insp:scene_tab");
            if (open) {
                if (ImGui::BeginChild("##scene")) sceneTab(*sc);
                ImGui::EndChild();
                ImGui::EndTabItem();
            }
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

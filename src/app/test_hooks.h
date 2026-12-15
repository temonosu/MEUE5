// Test-only geometry queries for the self-test's interaction pass. Panels record the screen rectangles
// of the widgets the self-test aims at; recording is a no-op unless enabled (--selftest only).
#pragma once
#include <imgui.h>

#include <string>

namespace vfx::app {

struct TestRect {
    ImVec2 min{0, 0}, max{0, 0};
    int frame = -1; // ImGui frame count when recorded
    ImVec2 center() const { return ImVec2((min.x + max.x) * 0.5f, (min.y + max.y) * 0.5f); }
    ImVec2 at(float fx, float fy) const { return ImVec2(min.x + (max.x - min.x) * fx, min.y + (max.y - min.y) * fy); }
};

void testEnable(bool on);
bool testEnabled();
// Records the last ImGui item's rectangle under `key`.
void testRecord(const std::string& key);
void testRecordRect(const std::string& key, ImVec2 min, ImVec2 max);
// The rectangle recorded under `key` during the last `maxAge` frames, or null.
const TestRect* testRect(const std::string& key, int maxAge = 2);
// Free-form values (e.g. the viewport pixel readout).
void testRecordText(const std::string& key, const std::string& value);
std::string testText(const std::string& key);

// Widget wrappers that record their rectangle under `key`.
inline bool recButton(const std::string& key, const char* label, ImVec2 size = ImVec2(0, 0)) {
    const bool r = ImGui::Button(label, size);
    testRecord(key);
    return r;
}
inline bool recMenuItem(const std::string& key, const char* label, const char* shortcut = nullptr, bool selected = false, bool enabled = true) {
    const bool r = ImGui::MenuItem(label, shortcut, selected, enabled);
    testRecord(key);
    return r;
}
inline bool recSelectable(const std::string& key, const char* label, bool selected) {
    const bool r = ImGui::Selectable(label, selected);
    testRecord(key);
    return r;
}

} // namespace vfx::app

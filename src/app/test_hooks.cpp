#include "app/test_hooks.h"

#include <unordered_map>

namespace vfx::app {

namespace {
bool gEnabled = false;
std::unordered_map<std::string, TestRect>& rects() {
    static std::unordered_map<std::string, TestRect> m;
    return m;
}
std::unordered_map<std::string, std::string>& texts() {
    static std::unordered_map<std::string, std::string> m;
    return m;
}
} // namespace

void testEnable(bool on) { gEnabled = on; }
bool testEnabled() { return gEnabled; }

void testRecordRect(const std::string& key, ImVec2 min, ImVec2 max) {
    if (!gEnabled) return;
    TestRect& r = rects()[key];
    r.min = min;
    r.max = max;
    r.frame = ImGui::GetFrameCount();
}

void testRecord(const std::string& key) {
    if (!gEnabled) return;
    testRecordRect(key, ImGui::GetItemRectMin(), ImGui::GetItemRectMax());
}

const TestRect* testRect(const std::string& key, int maxAge) {
    auto it = rects().find(key);
    if (it == rects().end() || ImGui::GetFrameCount() - it->second.frame > maxAge) return nullptr;
    return &it->second;
}

void testRecordText(const std::string& key, const std::string& value) {
    if (gEnabled) texts()[key] = value;
}
std::string testText(const std::string& key) {
    auto it = texts().find(key);
    return it == texts().end() ? std::string() : it->second;
}

} // namespace vfx::app

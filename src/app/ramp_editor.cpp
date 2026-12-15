// Ramp / ColorRamp editor (docs/spec/12-gui.md §4).
//   float ramp : curve preview (pos 0-1 horizontally, value vertically), draggable keys
//   colour ramp: gradient bar with key markers below it
// Double-click empty space adds a key, right-click removes the key under the cursor, Delete / Backspace
// removes the key under the cursor or else the selected one (at least one key stays), Combo for the
// interpolation, numeric pos/value (or ColorEdit4) for the selected key.
#include "app/app.h"

#include <imgui.h>

#include <algorithm>
#include <cmath>

namespace vfx::app {

namespace {

ImU32 toU32(Vec4 c, float alphaOverride = -1) {
    auto ch = [](float v) { return (float)linearToSrgb8(v) / 255.0f; };
    return ImGui::ColorConvertFloat4ToU32(ImVec4(ch(c.x), ch(c.y), ch(c.z), alphaOverride >= 0 ? alphaOverride : std::clamp(c.w, 0.0f, 1.0f)));
}

// Keeps the selection on the same key after sorting.
void sortKeepSelection(Ramp& r, int& sel) {
    if (sel < 0 || sel >= (int)r.keys.size()) {
        r.sort();
        return;
    }
    // Stable sort by position, following the selected key.
    std::vector<size_t> order(r.keys.size());
    for (size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::stable_sort(order.begin(), order.end(), [&](size_t x, size_t y) { return r.keys[x].pos < r.keys[y].pos; });
    std::vector<Ramp::Key> sorted;
    sorted.reserve(order.size());
    const int old = sel;
    for (size_t i = 0; i < order.size(); ++i) {
        sorted.push_back(r.keys[order[i]]);
        if ((int)order[i] == old) sel = (int)i;
    }
    r.keys = std::move(sorted);
}

void checker(ImDrawList* dl, ImVec2 a, ImVec2 b, float cell) {
    dl->AddRectFilled(a, b, IM_COL32(90, 90, 90, 255));
    for (float y = a.y; y < b.y; y += cell)
        for (float x = a.x + (((int)((y - a.y) / cell)) % 2) * cell; x < b.x; x += cell * 2)
            dl->AddRectFilled(ImVec2(x, y), ImVec2(std::min(x + cell, b.x), std::min(y + cell, b.y)), IM_COL32(140, 140, 140, 255));
}

} // namespace

bool rampEditor(const char* id, Ramp& ramp, bool color, RampEditState& st, bool* active, bool* started) {
    bool changed = false;
    *active = false;
    *started = false;
    ImGui::PushID(id);
    if (ramp.keys.empty()) {
        ramp.keys.push_back({0.0f, Vec4(color ? 1.0f : 0.0f, color ? 1.0f : 0.0f, color ? 1.0f : 0.0f, 1.0f)});
        changed = true;
    }
    st.selected = std::clamp(st.selected, 0, (int)ramp.keys.size() - 1);

    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float width = std::max(80.0f, ImGui::GetContentRegionAvail().x);
    const float curveH = color ? 26.0f : 80.0f;
    const float markerH = color ? 14.0f : 0.0f;
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    const float pad = 6.0f; // keeps end keys grabbable
    const ImVec2 a(p0.x + pad, p0.y + 2), b(p0.x + width - pad, p0.y + 2 + curveH);
    const float w = b.x - a.x;
    ImGui::InvisibleButton("##ramp", ImVec2(width, curveH + markerH + 6), ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight);
    const bool hovered = ImGui::IsItemHovered();
    const bool focusedItem = ImGui::IsItemFocused();
    // While the mouse is over the ramp, Delete / Backspace belong to it: the node graph (which may still
    // have the keyboard focus) checks the key owner before deleting the selected nodes.
    if (hovered && !ImGui::GetIO().WantTextInput) {
        ImGui::SetItemKeyOwner(ImGuiKey_Delete);
        ImGui::SetItemKeyOwner(ImGuiKey_Backspace);
    }
    const ImVec2 mouse = ImGui::GetIO().MousePos;
    const std::string tkey = id;
    testRecordRect("ramp:" + tkey, a, b);

    auto keyScreen = [&](const Ramp::Key& k) {
        if (color) return ImVec2(a.x + k.pos * w, b.y + markerH * 0.5f + 2);
        const float v = std::clamp(k.value.x, 0.0f, 1.0f);
        return ImVec2(a.x + k.pos * w, b.y - v * curveH);
    };

    // --- background + curve / gradient
    if (color) {
        checker(dl, a, b, 6);
        const int steps = std::max(2, (int)(w / 3));
        for (int s = 0; s < steps; ++s) {
            const float t0 = (float)s / steps, t1 = (float)(s + 1) / steps;
            dl->AddRectFilledMultiColor(ImVec2(a.x + t0 * w, a.y), ImVec2(a.x + t1 * w + 0.5f, b.y), toU32(ramp.eval(t0)), toU32(ramp.eval(t1)),
                                        toU32(ramp.eval(t1)), toU32(ramp.eval(t0)));
        }
        dl->AddRect(a, b, IM_COL32(0, 0, 0, 200));
    } else {
        dl->AddRectFilled(a, b, IM_COL32(24, 25, 29, 255), 3.0f);
        for (int g = 1; g < 4; ++g) {
            const float y = a.y + curveH * g / 4.0f, x = a.x + w * g / 4.0f;
            dl->AddLine(ImVec2(a.x, y), ImVec2(b.x, y), IM_COL32(255, 255, 255, 18));
            dl->AddLine(ImVec2(x, a.y), ImVec2(x, b.y), IM_COL32(255, 255, 255, 18));
        }
        const int steps = std::max(2, (int)(w / 2));
        ImVec2 prev;
        for (int s = 0; s <= steps; ++s) {
            const float t = (float)s / steps;
            const float v = std::clamp(ramp.evalFloat(t), -0.05f, 1.05f);
            const ImVec2 p(a.x + t * w, b.y - v * curveH);
            if (s > 0) dl->AddLine(prev, p, IM_COL32(110, 180, 255, 255), 2.0f);
            prev = p;
        }
        dl->AddRect(a, b, IM_COL32(70, 72, 80, 255), 3.0f);
    }

    // --- hit test keys
    int hoverKey = -1;
    float best = 9.0f * 9.0f;
    for (size_t k = 0; k < ramp.keys.size(); ++k) {
        const ImVec2 s = keyScreen(ramp.keys[k]);
        const float d = (s.x - mouse.x) * (s.x - mouse.x) + (color ? 0.0f : (s.y - mouse.y) * (s.y - mouse.y));
        if (d < best && (!color || std::fabs(mouse.y - s.y) < markerH + curveH)) {
            best = d;
            hoverKey = (int)k;
        }
    }

    // --- interaction
    if (hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left) && hoverKey >= 0) {
        st.selected = hoverKey;
        st.dragging = hoverKey;
        *started = true;
    }
    if (hovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) && hoverKey < 0) {
        const float t = std::clamp((mouse.x - a.x) / w, 0.0f, 1.0f);
        Ramp::Key k;
        k.pos = t;
        k.value = ramp.eval(t);
        if (!color) k.value = Vec4(std::clamp((b.y - mouse.y) / curveH, 0.0f, 1.0f), 0, 0, 1);
        ramp.keys.push_back(k);
        st.selected = (int)ramp.keys.size() - 1;
        sortKeepSelection(ramp, st.selected);
        changed = true;
    }
    if (st.dragging >= 0 && ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Left, 1.0f) && st.dragging < (int)ramp.keys.size()) {
        Ramp::Key& k = ramp.keys[(size_t)st.dragging];
        const float np = std::clamp((mouse.x - a.x) / w, 0.0f, 1.0f);
        float nv = k.value.x;
        if (!color) nv = std::clamp((b.y - mouse.y) / curveH, 0.0f, 1.0f);
        if (np != k.pos || nv != k.value.x) {
            k.pos = np;
            if (!color) k.value.x = nv;
            st.selected = st.dragging;
            sortKeepSelection(ramp, st.selected);
            st.dragging = st.selected;
            changed = true;
        }
        *active = true;
    }
    if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) st.dragging = -1;
    const bool removeByClick = hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Right) && hoverKey >= 0;
    // Delete / Backspace: when the mouse is over the ramp (the key under the cursor, else the selected
    // one) or the ramp has the keyboard focus (the selected one). Never while a text field is typing.
    const bool removeByKey = (focusedItem || hovered) && !ImGui::GetIO().WantTextInput && (ImGui::IsKeyPressed(ImGuiKey_Delete) || ImGui::IsKeyPressed(ImGuiKey_Backspace));
    if ((removeByClick || removeByKey) && ramp.keys.size() > 1) {
        const int victim = hovered && hoverKey >= 0 ? hoverKey : st.selected;
        ramp.keys.erase(ramp.keys.begin() + victim);
        if (victim < st.selected) --st.selected; // keep the selection on the same key
        st.selected = std::clamp(st.selected, 0, (int)ramp.keys.size() - 1);
        st.dragging = -1;
        changed = true;
    }
    if (hovered && hoverKey < 0) ImGui::SetTooltip("Double-click: add key   Drag: move key   Right-click a key: remove it   Delete: remove the selected key");
    else if (hovered) ImGui::SetTooltip("Drag: move   Right-click / Delete: remove this key");

    // --- key markers
    for (size_t k = 0; k < ramp.keys.size(); ++k) {
        const ImVec2 s = keyScreen(ramp.keys[k]);
        const bool sel = (int)k == st.selected;
        testRecordRect("rampkey:" + tkey + ":" + std::to_string(k), s, s);
        if (color) {
            const ImVec2 t0(s.x, b.y + 1), t1(s.x - 6, b.y + markerH), t2(s.x + 6, b.y + markerH);
            dl->AddTriangleFilled(t0, t1, t2, toU32(ramp.keys[k].value, 1.0f));
            dl->AddTriangle(t0, t1, t2, sel ? IM_COL32(255, 210, 80, 255) : IM_COL32(20, 20, 20, 255), sel ? 2.0f : 1.0f);
        } else {
            dl->AddCircleFilled(s, sel ? 5.5f : 4.5f, sel ? IM_COL32(255, 210, 80, 255) : IM_COL32(230, 230, 235, 255));
            dl->AddCircle(s, sel ? 5.5f : 4.5f, IM_COL32(0, 0, 0, 200));
        }
    }

    // --- controls row: interpolation + selected key
    const char* interps[] = {"linear", "constant", "smooth"};
    int interp = (int)ramp.interp;
    ImGui::SetNextItemWidth(std::min(110.0f, width * 0.3f));
    if (ImGui::BeginCombo("##interp", interps[std::clamp(interp, 0, 2)])) {
        for (int k = 0; k < 3; ++k)
            if (recSelectable("rampinterp:" + tkey + ":" + interps[k], interps[k], k == interp) && k != interp) {
                ramp.interp = (Ramp::Interp)k;
                changed = true;
            }
        ImGui::EndCombo();
    }
    testRecord("rampinterp:" + tkey);
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Interpolation between keys");
    Ramp::Key& key = ramp.keys[(size_t)st.selected];
    ImGui::SameLine();
    ImGui::TextDisabled("%d/%d", st.selected + 1, (int)ramp.keys.size());
    ImGui::SameLine();
    const float rest = ImGui::GetContentRegionAvail().x;
    ImGui::SetNextItemWidth(color ? std::max(50.0f, rest * 0.35f) : std::max(50.0f, rest * 0.5f - 4));
    float pos = key.pos;
    if (ImGui::DragFloat("##pos", &pos, 0.002f, 0.0f, 1.0f, "pos %.3f", ImGuiSliderFlags_AlwaysClamp)) {
        key.pos = pos;
        sortKeepSelection(ramp, st.selected);
        changed = true;
    }
    testRecord("ramppos:" + tkey);
    if (ImGui::IsItemActive()) *active = true;
    if (ImGui::IsItemActivated()) *started = true;
    ImGui::SameLine();
    if (color) {
        Ramp::Key& k2 = ramp.keys[(size_t)st.selected];
        float c[4] = {k2.value.x, k2.value.y, k2.value.z, k2.value.w};
        ImGui::SetNextItemWidth(-1);
        if (ImGui::ColorEdit4("##col", c, ImGuiColorEditFlags_Float | ImGuiColorEditFlags_HDR | ImGuiColorEditFlags_AlphaPreviewHalf | ImGuiColorEditFlags_NoInputs)) {
            k2.value = Vec4(c[0], c[1], c[2], c[3]);
            changed = true;
        }
        if (ImGui::IsItemActive()) *active = true;
        if (ImGui::IsItemActivated()) *started = true;
        ImGui::SameLine();
        ImGui::TextDisabled("%.2f %.2f %.2f %.2f", k2.value.x, k2.value.y, k2.value.z, k2.value.w);
    } else {
        Ramp::Key& k2 = ramp.keys[(size_t)st.selected];
        ImGui::SetNextItemWidth(-1);
        float v = k2.value.x;
        if (ImGui::DragFloat("##val", &v, 0.005f, 0.0f, 0.0f, "value %.3f")) {
            k2.value.x = v;
            changed = true;
        }
        testRecord("rampval:" + tkey);
        if (ImGui::IsItemActive()) *active = true;
        if (ImGui::IsItemActivated()) *started = true;
    }
    ImGui::PopID();
    return changed;
}

} // namespace vfx::app

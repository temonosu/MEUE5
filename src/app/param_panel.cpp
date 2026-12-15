// Parameters panel (REQ-GUI-003). The UI is generated from NodeTypeDef / ParamDef metadata; there is
// no per-node-type UI code. Every change goes through Session::mutate (merge keys group one drag into
// one undo step).
#include "app/app.h"

#include <imgui.h>
#include <imgui_internal.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <cctype>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>

namespace vfx::app {

namespace {

std::string fmtNumber(double v, ParamType t) {
    char buf[64];
    if (t == ParamType::Int || t == ParamType::Bool) std::snprintf(buf, sizeof(buf), "%d", (int)std::lround(v));
    else std::snprintf(buf, sizeof(buf), "%g", v);
    return buf;
}

bool isDefault(const ParamDef& def, const ParamValue& v) {
    try {
        return paramToJson(def, v) == paramToJson(def, paramDefault(def));
    } catch (const std::exception&) {
        return true;
    }
}

const char* componentName(ParamType t, int c) {
    static const char* xyzw[] = {"x", "y", "z", "w"};
    static const char* rgba[] = {"r", "g", "b", "a"};
    return t == ParamType::Color ? rgba[c] : xyzw[c];
}

double clampHard(const ParamDef& d, double v) {
    if (d.hardMin && v < d.min) v = d.min;
    if (d.hardMax && v > d.max) v = d.max;
    return v;
}

// The shortest decimal that reads back as exactly `v`. The widgets edit floats, and storing (double)0.1f
// would put 0.10000000149011612 into the project file.
double tidyFloat(float v) {
    if (!std::isfinite(v)) return v;
    char buf[48];
    for (int digits = 6; digits <= 9; ++digits) {
        std::snprintf(buf, sizeof(buf), "%.*g", digits, (double)v);
        const double d = std::strtod(buf, nullptr);
        if ((float)d == v) return d;
    }
    return v;
}

// ImGui's integer sliders only support half of the int range.
int sliderInt(double v) { return (int)std::clamp(v, (double)(INT_MIN / 2), (double)(INT_MAX / 2)); }

} // namespace

// ---------------------------------------------------------------- File parameters (REQ-GUI-015)

std::vector<std::string> fileParamFilters(const NodeTypeDef& node, const ParamDef& param) {
    // Format words as they appear in help texts ("png, jpg, ...", "OBJ / glTF / GLB") -> extensions, in
    // the order the dialog lists them.
    static const std::vector<std::pair<const char*, std::vector<const char*>>> kFormats = {
        {"png", {".png"}}, {"jpg", {".jpg", ".jpeg"}}, {"jpeg", {".jpg", ".jpeg"}}, {"tga", {".tga"}}, {"bmp", {".bmp"}}, {"hdr", {".hdr"}},
        {"exr", {".exr"}}, {"tif", {".tif", ".tiff"}}, {"tiff", {".tif", ".tiff"}}, {"obj", {".obj"}}, {"gltf", {".gltf"}}, {"glb", {".glb"}},
        {"fbx", {".fbx"}}, {"ply", {".ply"}}, {"stl", {".stl"}}, {"abc", {".abc"}}, {"vdb", {".vdb"}}, {"json", {".json"}}, {"csv", {".csv"}},
        {"wav", {".wav"}},
    };
    static const std::vector<std::string> kImage = {".png", ".jpg", ".jpeg", ".tga", ".bmp", ".hdr", ".exr"};
    static const std::vector<std::string> kMesh = {".obj", ".gltf", ".glb", ".fbx", ".ply", ".stl"};
    std::vector<std::string> words;
    {
        const std::string text = param.help + " " + param.label + " " + node.description;
        std::string w;
        for (size_t k = 0; k <= text.size(); ++k) {
            const char ch = k < text.size() ? text[k] : ' ';
            if (std::isalnum((unsigned char)ch)) w += (char)std::tolower((unsigned char)ch);
            else if (!w.empty()) {
                words.push_back(w);
                w.clear();
            }
        }
    }
    std::vector<std::string> out;
    for (const auto& [word, exts] : kFormats)
        if (std::find(words.begin(), words.end(), word) != words.end())
            for (const char* e : exts)
                if (std::find(out.begin(), out.end(), e) == out.end()) out.push_back(e);
    if (!out.empty()) return out;
    const auto starts = [](const std::string& s, const char* p) { return s.rfind(p, 0) == 0; };
    if (starts(node.category, "Image") || starts(node.name, "img.")) return kImage;
    if (starts(node.category, "Geometry") || starts(node.name, "geo.") || starts(node.name, "io.")) return kMesh;
    return {};
}

std::string App::mergeKey(NodeId id, size_t index) const {
    return "param:" + std::to_string(id) + ":" + std::to_string(index) + ":" + std::to_string(editGeneration_);
}

std::string& App::textBuffer(const std::string& key, const std::string& model) {
    std::string& buf = textBufs_[key];
    const bool editing = lastActiveText_.kind != TextEdit::Kind::None && lastActiveText_.kind != TextEdit::Kind::Number && lastActiveText_.key == key;
    if (!editing) buf = model; // not being edited: mirror the model
    return buf;
}

void App::markTextActive(TextEdit::Kind kind, const std::string& key, const Node& node, size_t index, int comp) {
    activeText_.kind = kind;
    activeText_.key = key;
    activeText_.node = node.id;
    activeText_.def = node.def;
    activeText_.index = index;
    activeText_.comp = comp;
}

void App::flushTextEdit() {
    const TextEdit e = activeText_; // a copy: the commit may change the panel state
    commitTextEdit(e);
}

void App::commitTextEdit(const TextEdit& e) {
    using Kind = TextEdit::Kind;
    if (e.kind == Kind::None) return;
    const Node* n = session_.graph().findDeep(e.node);
    if (!n || n->def != e.def) return; // deleted, or a node of a replaced project that reuses the id
    std::string text = e.key;
    if (e.kind != Kind::Number) {
        const auto it = textBufs_.find(e.key);
        if (it == textBufs_.end()) return;
        text = it->second;
    }
    if (e.kind == Kind::Name) {
        if (text != n->name) run("update_node", {{"node", Session::nodePath(*n)}, {"name", text}});
        return;
    }
    if (e.kind == Kind::Comment) {
        if (text != n->comment) run("update_node", {{"node", Session::nodePath(*n)}, {"comment", text}});
        return;
    }
    if (e.index >= n->params.size()) return;
    const ParamDef& pd = n->def->params[e.index];
    const ParamValue& pv = n->params[e.index];
    ParamValue v = pv;
    if (e.kind == Kind::Text) {
        if (text == pv.s) return;
        v.s = text;
    } else if (e.kind == Kind::Expr) {
        if (e.comp < 0 || e.comp >= 4 || pv.expr[e.comp].empty() || text == pv.expr[e.comp]) return;
        if (text.empty()) { // emptied: back to a plain number, the value the expression had
            double cur = pv.v[e.comp];
            exprError(*n, e.index, e.comp, &cur);
            v.v[e.comp] = cur;
        }
        v.expr[e.comp] = text;
    } else { // a number typed into a slider / drag field
        if (!pd.isNumeric() || e.comp < 0 || e.comp >= pd.components() || !pv.expr[e.comp].empty()) return;
        if (pd.type == ParamType::Int) {
            int i = (int)std::lround(pv.v[e.comp]);
            if (!ImGui::DataTypeApplyFromText(text.c_str(), ImGuiDataType_S32, &i, "%d")) return;
            v.v[e.comp] = clampHard(pd, i);
        } else {
            float f = (float)pv.v[e.comp];
            if (!ImGui::DataTypeApplyFromText(text.c_str(), ImGuiDataType_Float, &f, "%f")) return;
            v.v[e.comp] = clampHard(pd, tidyFloat(f));
        }
        if (v.v[e.comp] == pv.v[e.comp]) return;
    }
    commitParam(e.node, e.index, v, false);
}

void App::commitParam(NodeId id, size_t index, const ParamValue& v, bool merge) {
    const Node* n = session_.graph().findDeep(id);
    if (!n || index >= n->params.size()) return;
    const std::string label = "Set " + n->name + "." + n->def->params[index].name;
    edit(label, [&](Graph& g) {
        Node* node = g.findDeep(id);
        if (!node) throw CommandError("node no longer exists");
        if (node->graph) node->graph->requireEditable();
        if (index >= node->params.size()) throw CommandError("parameter no longer exists");
        node->params[index] = v;
        g.touch();
    }, merge ? mergeKey(id, index) : std::string(), !merge);
}

// Evaluates one expression component in isolation (other components' expressions removed) so that the
// error, if any, belongs to this component. Returns the error message ("" when fine).
std::string App::exprError(const Node& node, size_t index, int comp, double* value) {
    // A stand-in with the node's identity and parameters (a Node is not copyable: containers own their
    // inner graph). Evaluation reads the parameters, the type and the graph it lives in (for ch("../x")
    // and links) and never touches the graph.
    Node probe;
    probe.id = node.id;
    probe.name = node.name;
    probe.def = node.def;
    probe.baseDef = node.baseDef;
    probe.baseParamCount = node.baseParamCount;
    probe.graph = node.graph;
    probe.asset = node.asset;
    probe.locked = node.locked;
    probe.params = node.params;
    for (size_t k = 0; k < probe.params.size(); ++k)
        for (int c = 0; c < 4; ++c)
            if (k != index || c != comp) probe.params[k].expr[c].clear();
    try {
        Evaluator* ev = session_.evaluatorFor(node);
        if (!ev) return {};
        EvalParams ep = ev->evalParams(probe, session_.frame());
        if (value) *value = ep.entries[index].v[comp];
        return {};
    } catch (const std::exception& e) {
        std::string msg = e.what();
        const size_t colon = msg.find("\": ");
        if (colon != std::string::npos) msg = msg.substr(colon + 3);
        return msg;
    }
}

void App::paramContextMenu(NodeId id, size_t index) {
    if (!ImGui::BeginPopup("##param_ctx")) return;
    const Node* node = session_.graph().findDeep(id);
    if (!node || index >= node->params.size()) {
        ImGui::EndPopup();
        return;
    }
    const ParamDef& def = node->def->params[index];
    const ParamValue& pv = node->params[index];
    // At most one item is clicked per frame: the new value is collected here and committed after the
    // menu is drawn (a commit can rebuild the nodes, see App::edit).
    ParamValue nv = pv;
    bool commit = false;
    ImGui::TextDisabled("%s.%s (%s)", node->name.c_str(), def.name.c_str(), paramTypeName(def.type));
    ImGui::Separator();
    if (recMenuItem("pctx:Reset to default", "Reset to default", nullptr, false, !isDefault(def, pv))) {
        nv = paramDefault(def);
        commit = true;
    }
    if (def.isNumeric()) {
        const int n = def.components();
        for (int c = 0; c < n; ++c) {
            const bool has = !pv.expr[c].empty();
            std::string label = has ? "Remove expression" : "Edit expression";
            if (n > 1) label += std::string(" on ") + componentName(def.type, c);
            if (recMenuItem("pctx:" + label, label.c_str())) {
                nv = pv;
                if (has) {
                    double cur = nv.v[c];
                    exprError(*node, index, c, &cur);
                    nv.v[c] = cur;
                    nv.expr[c].clear();
                } else nv.expr[c] = fmtNumber(nv.v[c], def.type);
                commit = true;
            }
        }
    }
    bool promote = false;
    if (node->graph && node->graph->owner() && pv.link.empty()) {
        ImGui::Separator();
        const std::string lbl = "Promote to " + node->graph->owner()->name;
        if (recMenuItem("pctx:Promote", lbl.c_str(), nullptr, false, !Session::isReadOnly(*node->graph))) promote = true;
    }
    if (ImGui::MenuItem("Copy name")) {
        ImGui::SetClipboardText(def.name.c_str());
        status("Copied '" + def.name + "'");
    }
    if (ImGui::MenuItem("Copy value (JSON)")) ImGui::SetClipboardText(paramToJson(def, pv).dump().c_str());
    ImGui::EndPopup();
    if (commit) commitParam(id, index, nv, false);
    else if (promote) promoteParam(id, index);
}

// Expression text field for one component. Returns 0 when the component has no expression, 1 when the
// field was drawn, 2 when it also committed an edit (the caller must stop using `node`, see App::edit).
// `value` / `ok` receive the expression's value at the current frame.
int App::exprComponent(const Node& node, size_t index, int comp, float width, double* valueOut, bool* okOut) {
    const ParamValue& pv = node.params[index];
    if (pv.expr[comp].empty()) return 0;
    const ParamDef& def = node.def->params[index];
    const std::string key = "expr:" + std::to_string(node.id) + ":" + std::to_string(index) + ":" + std::to_string(comp);
    std::string& buf = textBuffer(key, pv.expr[comp]);
    double value = 0;
    const std::string err = exprError(node, index, comp, &value);
    if (valueOut) *valueOut = value;
    if (okOut) *okOut = err.empty();
    ImGui::PushStyleColor(ImGuiCol_Text, err.empty() ? kColExpr : kColError);
    ImGui::PushFont(monoFont());
    ImGui::SetNextItemWidth(width);
    ImGui::PushID(comp);
    ImGui::InputText("##expr", &buf);
    testRecord("expr:" + def.name + ":" + std::to_string(comp));
    ImGui::PopID();
    ImGui::PopFont();
    ImGui::PopStyleColor();
    if (ImGui::IsItemActive()) markTextActive(TextEdit::Kind::Expr, key, node, index, comp);
    const bool done = ImGui::IsItemDeactivatedAfterEdit() && buf != pv.expr[comp];
    if (ImGui::IsItemHovered()) {
        ImGui::BeginTooltip();
        if (err.empty()) ImGui::Text("= %s at frame %g", fmtNumber(value, def.type).c_str(), session_.frame());
        else ImGui::TextColored(kColError, "%s", err.c_str());
        ImGui::TextDisabled("Expression. $F frame, $T seconds, ch(\"name\") ... Right-click to remove.");
        ImGui::EndTooltip();
    }
    if (!done) return 1;
    ParamValue v = pv;
    v.expr[comp] = buf;
    if (buf.empty()) v.v[comp] = value;
    commitParam(node.id, index, v, false);
    return 2;
}

// Draws a numeric parameter. Every path commits last: after commitParam `node` may be gone (App::edit).
void App::drawNumericParam(const Node& node, size_t index) {
    const ParamDef& def = node.def->params[index];
    const ParamValue& pv = node.params[index];
    const int n = def.components();
    const bool anyExpr = pv.hasExpr();
    const float full = ImGui::CalcItemWidth();
    bool changed = false;
    ParamValue nv = pv;

    auto track = [&]() {
        if (ImGui::IsItemActivated()) ++editGeneration_;
        if (ImGui::IsItemDeactivatedAfterEdit()) session_.log("gui", "set_params", node.name + "." + def.name + " = " + paramToJson(def, node.params[index]).dump());
    };
    // A number being typed into the field (double-click / Cmd+click turns a slider into a text input) is
    // remembered like the other text fields, so that flushTextEdit() can apply it.
    auto typed = [&](int comp) {
        const ImGuiID wid = ImGui::GetItemID();
        if (!ImGui::TempInputIsActive(wid)) return;
        const ImGuiInputTextState* st = ImGui::GetInputTextState(wid);
        if (st && st->TextA.Data && st->TextToRevertTo.Data && std::strcmp(st->TextA.Data, st->TextToRevertTo.Data) != 0)
            markTextActive(TextEdit::Kind::Number, st->TextA.Data, node, index, comp);
    };

    if (n == 1) {
        double value = 0;
        bool ok = false;
        if (exprComponent(node, index, 0, full, &value, &ok)) {
            if (ok) {
                ImGui::SameLine(0, 4);
                ImGui::TextDisabled("= %s", fmtNumber(value, def.type).c_str());
            }
            return;
        }
        ImGui::SetNextItemWidth(full);
        switch (def.type) {
            case ParamType::Bool: {
                bool b = pv.v[0] != 0;
                const bool toggled = ImGui::Checkbox("##v", &b);
                testRecord("paramw:" + def.name);
                if (toggled) {
                    nv.v[0] = b ? 1 : 0;
                    commitParam(node.id, index, nv, false);
                }
                return;
            }
            case ParamType::Int: {
                int v = (int)std::lround(pv.v[0]);
                const int lo = sliderInt(def.min), hi = sliderInt(def.max);
                ImGuiSliderFlags fl = (def.hardMin && def.hardMax) ? ImGuiSliderFlags_AlwaysClamp : 0;
                if (def.max - def.min > 2000 && lo >= 0) fl |= ImGuiSliderFlags_Logarithmic;
                if (lo < hi) changed = ImGui::SliderInt("##v", &v, lo, hi, "%d", fl);
                else changed = ImGui::DragInt("##v", &v, 0.2f);
                track();
                typed(0);
                if (changed) nv.v[0] = clampHard(def, v);
                break;
            }
            default: {
                float v = (float)pv.v[0];
                ImGuiSliderFlags fl = (def.hardMin && def.hardMax) ? ImGuiSliderFlags_AlwaysClamp : 0;
                if (def.max - def.min > 2000 && def.min >= 0) fl |= ImGuiSliderFlags_Logarithmic;
                if (def.min < def.max) changed = ImGui::SliderFloat("##v", &v, (float)def.min, (float)def.max, "%.4g", fl);
                else changed = ImGui::DragFloat("##v", &v, 0.01f, 0, 0, "%.4g");
                track();
                typed(0);
                if (changed) nv.v[0] = clampHard(def, tidyFloat(v));
                break;
            }
        }
        if (changed) commitParam(node.id, index, nv, true);
        return;
    }

    // Colour without expressions: one ColorEdit.
    if (def.type == ParamType::Color && !anyExpr) {
        float c[4] = {(float)pv.v[0], (float)pv.v[1], (float)pv.v[2], n > 3 ? (float)pv.v[3] : 1.0f};
        ImGui::SetNextItemWidth(full);
        const ImGuiColorEditFlags fl = ImGuiColorEditFlags_Float | ImGuiColorEditFlags_HDR | ImGuiColorEditFlags_AlphaPreviewHalf | ImGuiColorEditFlags_AlphaBar;
        changed = n > 3 ? ImGui::ColorEdit4("##v", c, fl) : ImGui::ColorEdit3("##v", c, fl);
        track();
        if (changed) {
            // (only the components that moved: the others keep their stored precision)
            for (int k = 0; k < n; ++k)
                if (c[k] != (float)pv.v[k]) nv.v[k] = clampHard(def, tidyFloat(c[k]));
            commitParam(node.id, index, nv, true);
        }
        return;
    }

    // Vectors (and colours with expressions): one field per component, each may hold an expression.
    const float spacing = ImGui::GetStyle().ItemInnerSpacing.x;
    const float w = std::max(20.0f, (full - spacing * (float)(n - 1)) / (float)n);
    const float range = (float)(def.max - def.min);
    const float speed = range > 0 ? std::max(0.001f, range * 0.004f) : 0.01f;
    for (int c = 0; c < n; ++c) {
        if (c > 0) ImGui::SameLine(0, spacing);
        if (const int drawn = exprComponent(node, index, c, w)) {
            if (drawn == 2) return; // committed: the rest of the row is drawn again next frame
            continue;
        }
        ImGui::PushID(c);
        ImGui::SetNextItemWidth(w);
        float v = (float)pv.v[c];
        const float lo = def.hardMin ? (float)def.min : 0.0f, hi = def.hardMax ? (float)def.max : 0.0f;
        const std::string fmt = std::string(componentName(def.type, c)) + " %.3f";
        if (ImGui::DragFloat("##c", &v, speed, lo, (def.hardMin || def.hardMax) && hi <= lo ? FLT_MAX : hi, fmt.c_str())) {
            nv.v[c] = clampHard(def, tidyFloat(v));
            changed = true;
        }
        testRecord("paramc:" + def.name + ":" + std::to_string(c));
        track();
        typed(c);
        ImGui::PopID();
    }
    if (changed) commitParam(node.id, index, nv, true);
}

void App::drawParam(NodeId id, size_t index) {
    const Node* nodePtr = session_.graph().findDeep(id);
    if (!nodePtr || index >= nodePtr->params.size()) return;
    // `node` / `pv` are only valid until the first commit (App::edit); every case below commits last.
    const Node& node = *nodePtr;
    // `def` too: a container's type is its own copy (promoted parameters), rebuilt by some commands. What
    // is needed after a commit is copied first.
    const ParamDef& def = node.def->params[index];
    const ParamValue& pv = node.params[index];
    const std::string paramName = def.name;
    const ParamType paramType = def.type;
    ImGui::PushID((int)index);
    ++paramWidgets_;
    paramTypesDrawn.insert(def.type);

    // label column
    const bool changedFromDefault = !isDefault(def, pv);
    const std::string label = def.label.empty() ? def.name : def.label;
    const bool wide = def.type == ParamType::Ramp || def.type == ParamType::ColorRamp || def.type == ParamType::Code;
    ImGui::AlignTextToFramePadding();
    if (changedFromDefault) ImGui::TextColored(ImVec4(1.0f, 0.82f, 0.45f, 1.0f), "%s", label.c_str());
    else ImGui::TextUnformatted(label.c_str());
    testRecord("paraml:" + def.name);
    if (ImGui::IsItemHovered()) {
        ImGui::BeginTooltip();
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 28);
        ImGui::Text("%s  (%s)", def.name.c_str(), paramTypeName(def.type));
        if (!def.help.empty()) ImGui::TextUnformatted(def.help.c_str());
        if (def.isNumeric() && def.type != ParamType::Bool && def.min < def.max)
            ImGui::TextDisabled("range %g .. %g%s", def.min, def.max, def.hardMin || def.hardMax ? " (hard)" : "");
        ImGui::TextDisabled("default: %s", paramToJson(def, paramDefault(def)).dump().c_str());
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
    if (ImGui::IsItemHovered() && ImGui::IsMouseReleased(ImGuiMouseButton_Right)) ImGui::OpenPopup("##param_ctx");
    const float labelW = std::min(130.0f, ImGui::GetContentRegionAvail().x * 0.38f);
    if (!wide) ImGui::SameLine(labelW);
    ImGui::PushItemWidth(-FLT_MIN);
    ImGui::BeginGroup();

    if (!pv.link.empty()) {
        // follows a parameter of an enclosing container (promoted): edited there
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(kColExpr, "-> %s", pv.link.c_str());
        testRecordText("paramlink:" + def.name, pv.link);
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Promoted: this value follows the container's parameter '%s'. Edit it on the container.", pv.link.c_str());
    } else
    switch (def.type) {
        case ParamType::Float:
        case ParamType::Int:
        case ParamType::Bool:
        case ParamType::Vec2:
        case ParamType::Vec3:
        case ParamType::Vec4:
        case ParamType::Color: drawNumericParam(node, index); break;
        case ParamType::Menu: {
            int cur = -1, pick = -1;
            for (size_t k = 0; k < def.menu.size(); ++k)
                if (def.menu[k] == pv.s) cur = (int)k;
            if (ImGui::BeginCombo("##v", cur >= 0 ? pv.s.c_str() : (pv.s + " (?)").c_str())) {
                for (size_t k = 0; k < def.menu.size(); ++k) {
                    if (recSelectable("combo:" + def.name + ":" + def.menu[k], def.menu[k].c_str(), (int)k == cur) && (int)k != cur) pick = (int)k;
                    if ((int)k == cur) ImGui::SetItemDefaultFocus();
                }
                ImGui::EndCombo();
            }
            if (pick >= 0) {
                ParamValue v = pv;
                v.s = def.menu[(size_t)pick];
                commitParam(id, index, v, false);
            }
            break;
        }
        case ParamType::String: {
            const std::string key = "str:" + std::to_string(id) + ":" + std::to_string(index);
            std::string& buf = textBuffer(key, pv.s);
            ImGui::InputText("##v", &buf);
            testRecord("text:" + def.name);
            if (ImGui::IsItemActive()) markTextActive(TextEdit::Kind::Text, key, node, index);
            if (ImGui::IsItemDeactivatedAfterEdit() && buf != pv.s) {
                ParamValue v = pv;
                v.s = buf;
                commitParam(id, index, v, false);
            }
            break;
        }
        case ParamType::File: {
            const std::string key = "file:" + std::to_string(id) + ":" + std::to_string(index);
            std::string& buf = textBuffer(key, pv.s);
            const float bw = ImGui::CalcTextSize("Browse...").x + ImGui::GetStyle().FramePadding.x * 2;
            ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - bw - 4);
            ImGui::InputText("##v", &buf);
            testRecord("text:" + def.name);
            if (ImGui::IsItemActive()) markTextActive(TextEdit::Kind::Text, key, node, index);
            const bool typedPath = ImGui::IsItemDeactivatedAfterEdit() && buf != pv.s;
            ImGui::SameLine(0, 4);
            const bool browse = ImGui::Button("Browse...");
            testRecord("file:browse:" + def.name);
            if (browse) {
                std::string initial = pv.s;
                if (!initial.empty() && std::filesystem::path(initial).is_relative()) initial = (std::filesystem::path(session_.projectDirectory()) / initial).string();
                if (initial.empty()) initial = session_.projectDirectory();
                // The dialog stays open while agents run commands (MCP is pumped every frame), and a replaced
                // project (new / open / recipe) reuses node ids: the callback checks that the id still names
                // the node and parameter the dialog was opened for, by path, type and parameter name.
                const std::string nodePath = Session::nodePath(node), typeName = node.def->name;
                fileDialog.open(FileDialog::Mode::Open, "Choose file for " + node.name + "." + def.name, fileParamFilters(*node.def, def), initial,
                                [this, id, index, nodePath, typeName, paramName](const std::string& path) {
                    const Node* n = session_.graph().findDeep(id);
                    if (!n || index >= n->params.size() || Session::nodePath(*n) != nodePath || n->def->name != typeName || index >= n->def->params.size() ||
                        n->def->params[index].name != paramName) {
                        status("The file was not used: " + nodePath + "." + paramName + " no longer exists (the project changed while the dialog was open)", true);
                        return;
                    }
                    ParamValue v = n->params[index];
                    // Store paths inside the project directory relative to it (portable projects).
                    std::error_code ec;
                    const auto rel = std::filesystem::relative(path, session_.projectDirectory(), ec);
                    v.s = (!ec && !rel.empty() && rel.string().rfind("..", 0) != 0) ? rel.string() : path;
                    commitParam(id, index, v, false);
                });
            }
            if (ImGui::IsItemHovered()) {
                std::string f;
                for (const std::string& e : fileParamFilters(*node.def, def)) f += (f.empty() ? "" : " ") + e;
                ImGui::SetTooltip("Choose a file (%s)", f.empty() ? "all files" : f.c_str());
            }
            if (typedPath) {
                ParamValue v = pv;
                v.s = buf;
                commitParam(id, index, v, false);
            }
            break;
        }
        case ParamType::Code: {
            const std::string key = "code:" + std::to_string(id) + ":" + std::to_string(index);
            std::string& buf = textBuffer(key, pv.s);
            ImGui::PushFont(monoFont());
            int lines = 1;
            for (char ch : buf) lines += ch == '\n';
            const float h = ImGui::GetTextLineHeight() * (float)std::clamp(lines + 1, 4, 18) + ImGui::GetStyle().FramePadding.y * 2;
            ImGui::InputTextMultiline("##v", &buf, ImVec2(-FLT_MIN, h), ImGuiInputTextFlags_AllowTabInput);
            testRecord("code:" + def.name);
            ImGui::PopFont();
            const bool active = ImGui::IsItemActive();
            if (active) markTextActive(TextEdit::Kind::Text, key, node, index);
            const bool ctrlEnter = active && ImGui::GetIO().KeyCtrl && (ImGui::IsKeyPressed(ImGuiKey_Enter) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter));
            const bool done = (ImGui::IsItemDeactivatedAfterEdit() || ctrlEnter) && buf != pv.s;
            ImGui::TextDisabled(active ? "Cmd+Enter or click outside to apply" : "%d line(s)", lines);
            if (done) {
                ParamValue v = pv;
                v.s = buf;
                commitParam(id, index, v, false);
            }
            break;
        }
        case ParamType::Ramp:
        case ParamType::ColorRamp: {
            RampEditState& st = rampStates_[{id, index}];
            Ramp r = pv.ramp;
            bool active = false, started = false;
            const bool changed = rampEditor(def.name.c_str(), r, def.type == ParamType::ColorRamp, st, &active, &started);
            // One gesture (a key drag on the canvas, a drag of the pos / value field, a colour pick) is one
            // undo step: its commits share a merge key, and the next gesture gets a new one.
            if (started) ++editGeneration_;
            if (changed) {
                ParamValue v = pv;
                v.ramp = r;
                commitParam(id, index, v, active);
            }
            break;
        }
    }
    ImGui::EndGroup();
    testRecord("paramw:" + paramName);
    ImGui::PopItemWidth();
    // right-click anywhere on the widget (ramps use the right button to delete keys: use the label there)
    if (ImGui::IsItemHovered() && ImGui::IsMouseReleased(ImGuiMouseButton_Right) && paramType != ParamType::Ramp && paramType != ParamType::ColorRamp)
        ImGui::OpenPopup("##param_ctx");
    paramContextMenu(id, index);
    ImGui::PopID();
}

void App::drawParameters() {
    if (!ImGui::Begin("Parameters", &showParams)) {
        // Hidden behind another tab: a field that was being edited cannot hand its text back any more.
        flushTextEdit();
        activeText_ = lastActiveText_ = TextEdit();
        paramsShown_ = 0;
        ImGui::End();
        return;
    }
    Node* node = paramNode();
    if ((node ? node->id : 0) != paramsShown_) {
        // The panel switches to another node (the click that selected it also ended the edit, but the
        // previous node's field is not drawn again): apply what was typed to the node it was typed for.
        flushTextEdit();
        activeText_ = TextEdit();
        textBufs_.clear();
        node = paramNode(); // the commit may have rebuilt the nodes
        paramsShown_ = node ? node->id : 0;
    }
    lastActiveText_ = activeText_;
    activeText_ = TextEdit();
    if (!node) {
        ImGui::TextDisabled("No node selected.");
        ImGui::TextDisabled("Click a node in the Node Graph to edit its parameters.");
        ImGui::End();
        return;
    }
    const NodeId id = node->id;
    // Neither the node, its type nor the graph is held across a command: a failed command restores the
    // project snapshot (Session::mutate), which rebuilds every node and frees the inner graphs of
    // containers, and a container's type is its own copy (ownDef), replaced by update_asset, a rejected
    // rename and other rebuilds. gone() looks all three up again by id.
    const NodeTypeDef* def = node->def;
    const bool readOnly = viewReadOnly();
    // Widget ids are per node: text typed for one node can never be delivered to the same field of another.
    ImGui::PushID((int)id);
    auto gone = [&]() { // re-fetches `node` and `def` after a command (see App::edit); true when the node no longer exists
        node = viewGraph().find(id);
        if (node) {
            def = node->def;
            return false;
        }
        ImGui::PopID();
        ImGui::End();
        return true;
    };

    // --- header: name (editable), type, description, comment
    {
        const std::string key = "name:" + std::to_string(id);
        std::string& buf = textBuffer(key, node->name);
        ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0, 0, 0, 0));
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(2, 3));
        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - 4);
        if (readOnly) ImGui::BeginDisabled(); // (REQ-GUI-017: nothing inside a locked instance is editable)
        ImGui::InputText("##node_name", &buf);
        if (readOnly) ImGui::EndDisabled();
        testRecord("params:name");
        ImGui::PopStyleVar();
        ImGui::PopStyleColor();
        if (ImGui::IsItemActive()) markTextActive(TextEdit::Kind::Name, key, *node);
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Node name (click to rename)");
        if (ImGui::IsItemDeactivatedAfterEdit() && buf != node->name) {
            // A rejected name (taken, invalid) is reported in the status bar; the field mirrors the model
            // again from the next frame on.
            run("update_node", {{"node", Session::nodePath(*node)}, {"name", buf}});
            if (gone()) return;
        }
    }
    const DataType dt = def->outputs.empty() ? (def->inputs.empty() ? DataType::None : def->inputs[0].type) : def->outputs[0].type;
    ImGui::TextColored(dataTypeColorV(dt), "%s", def->name.c_str());
    ImGui::SameLine();
    ImGui::TextDisabled("%s  ·  %s", def->label.c_str(), def->category.c_str());
    // flags: on the same line when they fit
    auto flag = [](const char* text, ImVec4 col) {
        ImGui::SameLine();
        if (ImGui::GetContentRegionAvail().x < ImGui::CalcTextSize(text).x) ImGui::NewLine();
        ImGui::TextColored(col, "%s", text);
    };
    if (viewGraph().displayNode == id) flag("[display]", ImVec4(0.35f, 0.8f, 1.0f, 1.0f));
    if (node->bypass) flag("[bypass]", kColWarning);
    ImGui::PushTextWrapPos(0);
    ImGui::TextDisabled("%s", def->description.c_str());
    ImGui::PopTextWrapPos();
    if (readOnly) {
        ImGui::PushTextWrapPos(0);
        ImGui::TextColored(kColWarning, "Inside a locked asset instance: read-only. Unlock the instance to edit it.");
        ImGui::PopTextWrapPos();
        testRecordText("params:readonly", "1");
    }
    if (node->isContainer()) {
        drawContainerSection(id);
        if (gone()) return;
    }
    Evaluator* pev = viewEvaluator();
    if (const NodeStatus* st = pev ? pev->status(id) : nullptr) {
        if (!st->error.empty()) {
            ImGui::PushTextWrapPos(0);
            ImGui::TextColored(kColError, "Error: %s", st->error.c_str());
            ImGui::PopTextWrapPos();
        }
        for (const std::string& w : st->warnings) {
            ImGui::PushTextWrapPos(0);
            ImGui::TextColored(kColWarning, "Warning: %s", w.c_str());
            ImGui::PopTextWrapPos();
        }
    }
    {
        const std::string key = "comment:" + std::to_string(id);
        std::string& buf = textBuffer(key, node->comment);
        ImGui::SetNextItemWidth(-FLT_MIN);
        if (readOnly) ImGui::BeginDisabled();
        ImGui::InputTextWithHint("##comment", "comment", &buf);
        if (readOnly) ImGui::EndDisabled();
        testRecord("params:comment");
        if (ImGui::IsItemActive()) markTextActive(TextEdit::Kind::Comment, key, *node);
        if (ImGui::IsItemDeactivatedAfterEdit() && buf != node->comment) {
            run("update_node", {{"node", Session::nodePath(*node)}, {"comment", buf}});
            if (gone()) return;
        }
    }
    ImGui::Separator();
    ImGui::PopID();

    // (the child window keeps one id for every node; the node id is pushed again inside it)
    if (ImGui::BeginChild("##params", ImVec2(0, 0), ImGuiChildFlags_None)) {
        ImGui::PushID((int)id);
        if (def->params.empty()) ImGui::TextDisabled("This node has no parameters.");
        if (readOnly) ImGui::BeginDisabled();
        for (size_t k = 0;; ++k) {
            // a previous widget may have committed (graph snapshot restored on error, container type rebuilt)
            node = viewGraph().find(id);
            if (!node) break;
            def = node->def;
            if (k >= def->params.size()) break;
            if (node->isContainer() && k == node->baseParamCount) {
                ImGui::SeparatorText("Promoted parameters");
                testRecord("params:promoted");
            }
            if (!paramVisible(*node, def->params[k])) continue;
            drawParam(id, k);
        }
        if (readOnly) ImGui::EndDisabled();
        ImGui::PopID();
    }
    ImGui::EndChild();
    // A number typed into a drag / slider field is dropped by ImGui when a widget drawn earlier in the
    // frame (viewport, node graph) takes the click that ends the edit. Apply it like any other click
    // outside the field (Escape, which involves no click, still cancels).
    if (lastActiveText_.kind == TextEdit::Kind::Number && activeText_.kind == TextEdit::Kind::None &&
        (ImGui::IsMouseClicked(ImGuiMouseButton_Left) || ImGui::IsMouseClicked(ImGuiMouseButton_Right) || ImGui::IsMouseClicked(ImGuiMouseButton_Middle)))
        commitTextEdit(TextEdit(lastActiveText_));
    ImGui::End();
}

} // namespace vfx::app

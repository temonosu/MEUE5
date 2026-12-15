// Viewport panel (REQ-GUI-004). Shows Session::renderPreview of the display node (the same picture as
// the MCP render_preview tool) as a texture. Image: pixel zoom / pan / channels / tiling / exposure and
// a pixel readout. Geometry / volume: orbit camera, shading, blend, wireframe, grid, texture node.
// Scene (REQ-GUI-012): orbit camera, grid, environment background or an override. Every type: exposure,
// render time and renderer, playblast (REQ-GUI-014).
#include "app/app.h"

#include "core/scene.h"
#include "core/image_io.h"
#include "render/render.h"

#include <GLFW/glfw3.h>

#include <imgui.h>
#include <imgui_internal.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <vector>

namespace vfx::app {

namespace {

constexpr float kPi = 3.14159265358979f;

BBox dataBounds(const DataPtr& d) {
    BBox b;
    if (!d) return b;
    if (d->type() == DataType::Geometry) return geometryRenderBounds(static_cast<const Geometry&>(*d), true);
    if (d->type() == DataType::Scene) return sceneRenderBounds(static_cast<const Scene&>(*d));
    if (d->type() == DataType::Volume) {
        const Volume& v = static_cast<const Volume&>(*d);
        b.expand(v.bmin);
        b.expand(v.bmax);
    }
    return b;
}

std::string summaryLine(const json& s) {
    const std::string type = s.value("type", "none");
    char buf[256];
    if (type == "geometry") {
        std::snprintf(buf, sizeof(buf), "%lld pts  %lld prims  %lld verts", (long long)s.value("points", 0), (long long)s.value("primitives", 0),
                      (long long)s.value("vertices", 0));
        return buf;
    }
    if (type == "image") {
        std::snprintf(buf, sizeof(buf), "%d x %d", s.value("width", 0), s.value("height", 0));
        return buf;
    }
    if (type == "scene") {
        const size_t items = s.contains("items") ? s["items"].size() : 0;
        std::snprintf(buf, sizeof(buf), "%zu item%s  %d light%s", items, items == 1 ? "" : "s", s.value("lights", 0), s.value("lights", 0) == 1 ? "" : "s");
        return buf;
    }
    if (type == "volume" && s.contains("resolution")) {
        const json& r = s["resolution"];
        std::snprintf(buf, sizeof(buf), "%d x %d x %d %s", r[0].get<int>(), r[1].get<int>(), r[2].get<int>(), s.value("kind", "").c_str());
        return buf;
    }
    return type;
}

// Display gain of the viewport for 3D previews (images use renderImagePreview's exposure).
void applyViewExposure(Image& img, float stops) {
    if (stops == 0.0f || !std::isfinite(stops)) return;
    const float gain = std::exp2(stops);
    const size_t n = img.pixelCount();
    for (size_t k = 0; k < n; ++k)
        for (size_t c = 0; c < 3; ++c) img.data[k * 4 + c] *= gain;
}

// Self-test: the texture read back from the GPU holds the preview (sRGB-encoded, 1 step tolerance).
bool textureMatches(const Texture& tex, const Image& img) {
    std::vector<uint8_t> px;
    if (!tex.readBack(px) || tex.width() != img.width || tex.height() != img.height) return false;
    const int xs[3] = {0, img.width / 2, img.width - 1}, ys[3] = {0, img.height / 2, img.height - 1};
    for (int y : ys)
        for (int x : xs) {
            const Vec4 c = img.at(x, y);
            const uint8_t* p = &px[((size_t)y * (size_t)img.width + (size_t)x) * 4];
            const float want[3] = {c.x, c.y, c.z};
            for (int k = 0; k < 3; ++k)
                if (std::abs((int)p[k] - (int)linearToSrgb8(want[k])) > 1) return false;
        }
    return true;
}

// True when every pixel has the same colour.
bool isFlat(const Image& img) {
    const size_t n = img.pixelCount();
    for (size_t k = 1; k < n; ++k)
        for (size_t c = 0; c < 3; ++c)
            if (std::fabs(img.data[k * 4 + c] - img.data[c]) > 1e-4f) return false;
    return true;
}

} // namespace

App::ViewportInfo App::viewportInfo() const {
    ViewportInfo v;
    v.hasTexture = view_.tex.valid();
    v.uniform = view_.uniform;
    v.width = view_.tex.width();
    v.height = view_.tex.height();
    v.error = view_.error;
    v.type = view_.type;
    v.renders = view_.renders;
    v.corner = view_.corner;
    v.texVerified = view_.texVerified;
    v.renderMs = view_.renderMs;
    v.backend = view_.backend;
    v.fallback = view_.fallback;
    return v;
}

void App::frameViewportCamera() {
    // Switch to a manual camera that frames the current bounds (F / first zoom or pan).
    const BBox b = dataBounds(view_.data);
    Camera base;
    base.yaw = view_.po.yaw;
    base.pitch = view_.po.pitch;
    base.fovY = view_.po.fov;
    const Camera c = Camera::framing(b, base, std::max(0.05f, view_.aspect));
    view_.po.distance = c.distance;
    view_.po.target = c.target;
    view_.po.hasTarget = true;
    view_.manualCamera = true;
    view_.dirty = true;
}

void App::renderViewportIfNeeded(int pixelSize, bool halfRes, bool dataOnly) {
    Graph& g = viewGraph();
    const Node* node = g.find(g.displayNode);
    view_.updatedFrame = ImGui::GetFrameCount();
    if (!node) {
        view_.tex.release();
        view_.data.reset();
        view_.summary = json();
        view_.error.clear();
        view_.type = DataType::None;
        view_.node = 0;
        return;
    }
    if (view_.node != node->id) {
        view_.output = 0;
        view_.imgZoom = 0;
        view_.manualCamera = false;
    }
    if (view_.output < 0 || view_.output >= (int)node->def->outputs.size()) view_.output = 0;
    const DataType type = node->def->outputs.empty() ? DataType::None : node->def->outputs[(size_t)view_.output].type;

    PreviewOptions& po = view_.po;
    po.output = view_.output;
    po.frame = session_.frame();
    po.iterations = iterations_; // which pass of the loops around the viewed graph (empty at the top level)
    if (!view_.manualCamera) {
        po.distance = -1;
        po.hasTarget = false;
    }
    if (!po.textureNode.empty()) {
        const Node* t = g.findByName(po.textureNode);
        if (!t || t->def->outputs.empty() || t->def->outputs[0].type != DataType::Image) po.textureNode.clear();
    }
    int size = pixelSize;
    if (type == DataType::Image) {
        size = 2048; // renderImagePreview keeps small images 1:1 and box-filters larger ones down to this
    } else {
        size = std::clamp(halfRes ? pixelSize / 2 : pixelSize, 64, 1280);
    }
    po.size = size;

    // What the picture depends on in the project: the evaluator's signature of the shown node (its type,
    // parameters and whole upstream graph, plus the project settings) and of the texture node. Unlike the
    // graph revision it does not change when a node is moved, renamed or commented (spec §6: re-render
    // only when the content, the camera or the frame changes).
    bool timeDep = false;
    uint64_t sig = 0;
    try {
        Evaluator* evp = viewEvaluator();
        if (!evp) throw std::runtime_error("no evaluator");
        Evaluator& ev = *evp;
        timeDep = ev.isTimeDependent(node->id);
        sig = ev.signature(node->id);
        for (int it : iterations_) sig = (sig ^ (uint64_t)(it + 1)) * 0x100000001b3ull;
        if (!po.textureNode.empty())
            if (const Node* t = g.findByName(po.textureNode)) {
                timeDep = timeDep || ev.isTimeDependent(t->id);
                sig ^= ev.signature(t->id) * 0x9e3779b97f4a7c15ull;
            }
    } catch (const std::exception&) {
        sig = g.revision(); // no analysis: fall back to "anything changed"
    }
    char key[512];
    std::snprintf(key, sizeof(key), "%.3f|%s|%.3f|%.3f|%.4f|%.3f,%.3f,%.3f|%d|%s|%s|%d|%d|%s|%.3f|%s|%d|%.3f", type == DataType::Image ? 1.0 : (double)view_.aspect, type == DataType::Image ? "img" : "3d",
                  po.yaw, po.pitch, po.distance, po.target.x, po.target.y, po.target.z, (int)po.ortho, po.shading.c_str(), po.blend.c_str(),
                  (int)po.wireframe, (int)po.grid, po.textureNode.c_str(), po.densityScale, po.channels.c_str(), po.tile, po.exposure);
    if (type == DataType::Scene) {
        const size_t n = std::strlen(key);
        std::snprintf(key + n, sizeof(key) - n, "|scene %d %d %.3f %.3f %.3f", (int)view_.sceneGrid, (int)view_.sceneBgOverride, view_.sceneBg.x, view_.sceneBg.y, view_.sceneBg.z);
    }
    const double frame = timeDep ? session_.frame() : 0.0;
    // The data (cook + summary) depends on less than the picture: not on the camera or the display options.
    const bool sameData = !view_.dirty && view_.node == node->id && view_.output == po.output && view_.frame == frame && view_.signature == sig;
    // (data that failed to cook has no picture to redo)
    const bool samePicture = sameData && (!view_.error.empty() || (!view_.texStale && view_.optionsKey == key && view_.size == size));
    if (dataOnly ? sameData : samePicture) return;

    // Two-step cook: when the last update was slow, show "Cooking..." for one frame first.
    const double expectedMs = (sameData ? 0.0 : view_.cookMs) + (dataOnly ? 0.0 : view_.renderMs);
    if (expectedMs > 100 && !view_.cookingNoticeShown && !playing_ && !screenshotMode) {
        view_.cookingNoticeShown = true;
        cookingNotice_ = true;
        return;
    }
    view_.cookingNoticeShown = false;
    cookingNotice_ = false;

    view_.node = node->id;
    view_.frame = frame;
    view_.signature = sig;
    view_.dirty = false;
    view_.type = type;

    if (!sameData) {
        view_.error.clear();
        const double t0 = nowSeconds();
        try {
            view_.data = session_.cook(*node, view_.output, session_.frame(), iterations_);
        } catch (const CookError& e) {
            view_.data.reset();
            view_.error = "Cook failed at node '" + e.nodeName + "': " + e.what();
        } catch (const std::exception& e) {
            view_.data.reset();
            view_.error = e.what();
        }
        view_.cookMs = (nowSeconds() - t0) * 1000.0;
        if (!view_.error.empty()) {
            view_.tex.release();
            view_.summary = json();
            view_.uniform = true;
            view_.texStale = false;
            return;
        }
        view_.summary = Session::summarize(view_.data);
    }
    if (dataOnly) { // the Viewport panel is hidden: its picture is rendered when it is shown again
        view_.texStale = true;
        return;
    }
    if (!view_.error.empty()) return; // (the cook error of this data is already shown)
    view_.optionsKey = key;
    view_.size = size;
    view_.texStale = false;
    const double t1 = nowSeconds();
    try {
        json info;
        // The preview is square; the panel is not. Frame for the panel's aspect and widen the square's
        // vertical fov so that its centre crop shows exactly a panel-shaped view with the requested fov.
        PreviewOptions ro = po;
        if (type != DataType::Image) {
            const float aspect = std::max(0.05f, view_.aspect);
            if (!view_.manualCamera) {
                Camera base;
                base.yaw = po.yaw;
                base.pitch = po.pitch;
                base.fovY = po.fov;
                const Camera c = Camera::framing(dataBounds(view_.data), base, aspect);
                ro.distance = c.distance;
                ro.target = c.target;
                ro.hasTarget = true;
            }
            if (aspect > 1.0f) ro.fov = 2.0f * std::atan(std::tan(po.fov * 0.5f * kPi / 180.0f) * aspect) * 180.0f / kPi;
        }
        if (type == DataType::Scene) {
            ro.grid = view_.sceneGrid;
            ro.hasBackground = view_.sceneBgOverride; // otherwise the scene's environment background
            ro.background = view_.sceneBg;
        }
        std::shared_ptr<Image> img = session_.renderPreview(*node, ro, &info);
        if (type != DataType::Image) applyViewExposure(*img, po.exposure);
        view_.renderMs = (nowSeconds() - t1) * 1000.0;
        noteRenderBackend(type);
        // A GPU renderer draws in its own off-screen context and must hand the GUI's context back; make
        // sure the texture below goes to the window's context whatever happened.
        if (window_ && glfwGetCurrentContext() != window_) glfwMakeContextCurrent(window_);
        view_.info = info;
        view_.tex.upload(*img, type == DataType::Image);
        view_.corner = img->empty() ? Vec4(0, 0, 0, 0) : img->at(0, 0);
        // Self-test: a preview must show the node's output, not just the viewport's own helpers. The
        // ground grid and the transparency checkerboard alone would pass a "not one flat colour" test, so
        // the check renders once more without them, over a plain background.
        view_.uniform = isFlat(*img);
        if (testEnabled() && !view_.uniform) {
            PreviewOptions bare = ro;
            bare.size = std::min(ro.size, 256);
            bare.grid = false;
            bare.hasBackground = true;
            bare.background = Vec4(0.10f, 0.10f, 0.12f, 1.0f);
            view_.uniform = isFlat(*session_.renderPreview(*node, bare));
            if (window_ && glfwGetCurrentContext() != window_) glfwMakeContextCurrent(window_);
        }
        if (testEnabled()) view_.texVerified = textureMatches(view_.tex, *img);
        ++view_.renders;
    } catch (const std::exception& e) {
        view_.error = e.what();
        view_.tex.release();
        view_.renderMs = (nowSeconds() - t1) * 1000.0;
    }
}

void App::noteRenderBackend(DataType type) {
    if (type == DataType::Image) {
        view_.backend = "CPU"; // image previews are always drawn on the CPU
        view_.fallback.clear();
        return;
    }
    view_.fallback = renderBackend() != RenderBackend::Cpu ? renderFallbackReason() : std::string();
    view_.backend = renderBackend() != RenderBackend::Cpu && gpu_.available && view_.fallback.empty() ? "GPU" : "CPU";
}

void App::drawViewport() {
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(6, 5));
    const bool visible = ImGui::Begin("Viewport", &showViewport, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleVar();
    if (!visible) {
        ImGui::End();
        return;
    }
    Graph& g = viewGraph();
    Node* node = g.find(g.displayNode);
    PreviewOptions& po = view_.po;

    // ---------------------------------------------------------------- toolbar
    if (!node) {
        ImGui::TextDisabled("No display node. Double-click a node in the Node Graph to show it here.");
    } else {
        // (the shown node may have changed since the last render: its output index is validated there)
        if (view_.output < 0 || view_.output >= (int)node->def->outputs.size()) view_.output = 0;
        const DataType type = node->def->outputs.empty() ? DataType::None : node->def->outputs[(size_t)view_.output].type;
        if (!iterations_.empty()) drawIterationSelector("vp:iter");
        ImGui::TextColored(dataTypeColorV(type), "%s", viewPath_.empty() ? node->name.c_str() : Session::nodePath(*node).c_str());
        if (node->def->outputs.size() > 1) {
            ImGui::SameLine();
            ImGui::SetNextItemWidth(110);
            const std::string cur = node->def->outputs[(size_t)view_.output].name;
            if (ImGui::BeginCombo("##output", cur.c_str())) {
                for (size_t k = 0; k < node->def->outputs.size(); ++k)
                    if (ImGui::Selectable(node->def->outputs[k].name.c_str(), (int)k == view_.output)) {
                        view_.output = (int)k;
                        view_.dirty = true;
                    }
                ImGui::EndCombo();
            }
        }
        auto combo = [](const char* id, std::string& value, std::initializer_list<const char*> items, float w) {
            ImGui::SameLine();
            ImGui::SetNextItemWidth(w);
            if (ImGui::BeginCombo(id, value.c_str())) {
                for (const char* it : items)
                    if (ImGui::Selectable(it, value == it)) value = it;
                ImGui::EndCombo();
            }
        };
        if (type == DataType::Image) {
            combo("##channels", po.channels, {"rgba", "rgb", "r", "g", "b", "a"}, 64);
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Channels (rgba is composited over a checkerboard)");
            ImGui::SameLine();
            ImGui::SetNextItemWidth(56);
            const char* tiles[] = {"1x1", "2x2", "3x3"};
            int t = std::clamp(po.tile, 1, 3) - 1;
            if (ImGui::Combo("##tile", &t, tiles, 3)) {
                po.tile = t + 1;
                view_.imgZoom = 0;
            }
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Tile the image to check seams");
            ImGui::SameLine();
            ImGui::SetNextItemWidth(110);
            ImGui::SliderFloat("##exposure", &po.exposure, -6, 6, "exposure %.1f");
            if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) po.exposure = 0;
            ImGui::SameLine();
            if (ImGui::Button("Fit")) view_.imgZoom = 0;
            ImGui::SameLine();
            if (ImGui::Button("1:1")) {
                view_.imgZoom = 1.0f / ImGui::GetIO().DisplayFramebufferScale.x;
                view_.imgPan = ImVec2(0, 0);
            }
        } else if (type == DataType::Scene) {
            ImGui::SameLine();
            ImGui::Checkbox("Grid", &view_.sceneGrid);
            testRecord("vp:scene_grid");
            ImGui::SameLine();
            ImGui::Checkbox("BG", &view_.sceneBgOverride);
            testRecord("vp:scene_bg");
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Override the scene's environment background");
            if (view_.sceneBgOverride) {
                ImGui::SameLine(0, 4);
                ImGui::ColorEdit3("##scene_bg", &view_.sceneBg.x, ImGuiColorEditFlags_NoInputs);
            }
            ImGui::SameLine();
            ImGui::SetNextItemWidth(110);
            ImGui::SliderFloat("##exposure3d", &po.exposure, -6, 6, "exposure %.1f");
            if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) po.exposure = 0;
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Viewport exposure in stops (right-click: 0)");
            ImGui::SameLine();
            if (ImGui::Button("Frame")) {
                view_.manualCamera = false;
                view_.dirty = true;
            }
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Frame the scene (F)");
        } else if (type == DataType::Geometry || type == DataType::Volume) {
            if (type == DataType::Geometry) {
                combo("##shading", po.shading, {"lit", "unlit", "uv", "normals"}, 74);
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("Shading");
                combo("##blend", po.blend, {"opaque", "alpha", "additive"}, 82);
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("Blend mode");
                ImGui::SameLine();
                ImGui::Checkbox("Wire", &po.wireframe);
                ImGui::SameLine();
                ImGui::Checkbox("Grid", &po.grid);
                ImGui::SameLine();
                ImGui::SetNextItemWidth(120);
                if (ImGui::BeginCombo("##texture", po.textureNode.empty() ? "no texture" : po.textureNode.c_str())) {
                    if (ImGui::Selectable("no texture", po.textureNode.empty())) po.textureNode.clear();
                    for (const auto& n : g.nodes())
                        if (!n->def->outputs.empty() && n->def->outputs[0].type == DataType::Image)
                            if (ImGui::Selectable(n->name.c_str(), po.textureNode == n->name)) po.textureNode = n->name;
                    ImGui::EndCombo();
                }
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("Image node used as the geometry texture (needs uv)");
            } else {
                ImGui::SameLine();
                ImGui::SetNextItemWidth(130);
                ImGui::SliderFloat("##density", &po.densityScale, 0.1f, 64.0f, "density %.1f", ImGuiSliderFlags_Logarithmic);
            }
            ImGui::SameLine();
            ImGui::SetNextItemWidth(110);
            ImGui::SliderFloat("##exposure3d", &po.exposure, -6, 6, "exposure %.1f");
            if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) po.exposure = 0;
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Viewport exposure in stops (right-click: 0)");
            ImGui::SameLine();
            if (ImGui::Button("Frame")) {
                view_.manualCamera = false;
                view_.dirty = true;
            }
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Frame the geometry (F)");
        }
        ImGui::SameLine();
        if (recButton("vp:playblast", "Playblast...")) openPlayblast();
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Render the frame range of this node to a PNG sequence or a contact sheet");
        // summary + timing, right aligned
        std::string info = view_.summary.is_object() ? summaryLine(view_.summary) : std::string();
        if (!info.empty()) info += "  ·  ";
        info += "cook " + formatMs(view_.cookMs);
        if (Evaluator* evp = viewEvaluator())
            if (const NodeStatus* st = evp->status(node->id); st && st->cooked) info += " (node " + formatMs(st->cookMs) + ")";
        if (view_.renders > 0) info += "  ·  render " + formatMs(view_.renderMs) + " " + (view_.backend.empty() ? "CPU" : view_.backend);
        testRecordText("vp:timing", info);
        const float w = ImGui::CalcTextSize(info.c_str()).x;
        ImGui::SameLine();
        const float avail = ImGui::GetContentRegionAvail().x;
        if (avail > w) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + avail - w);
        else ImGui::NewLine();
        ImGui::TextDisabled("%s", info.c_str());
    }

    // ---------------------------------------------------------------- picture
    const ImVec2 avail = ImGui::GetContentRegionAvail();
    if (avail.x < 8 || avail.y < 8) {
        ImGui::End();
        return;
    }
    const float fbScale = ImGui::GetIO().DisplayFramebufferScale.x;
    const int pixelSize = (int)std::lround(std::max(avail.x, avail.y) * fbScale);
    view_.panelPixels = pixelSize;
    view_.aspect = avail.x / std::max(1.0f, avail.y);
    view_.interacting = view_.interactFrames > 0;
    if (view_.interactFrames > 0) --view_.interactFrames;
    renderViewportIfNeeded(pixelSize, view_.interacting);

    if (view_.type == DataType::Image) viewportImage(avail);
    else viewportGeometry(avail);
    ImGui::End();
}

void App::viewportImage(ImVec2 avail) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton("##image_view", avail, ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonMiddle);
    testRecord("vp:canvas");
    const bool hovered = ImGui::IsItemHovered();
    const ImVec2 p1(p0.x + avail.x, p0.y + avail.y);
    dl->PushClipRect(p0, p1, true);
    dl->AddRectFilled(p0, p1, IM_COL32(16, 16, 19, 255));
    if (!view_.error.empty()) {
        dl->PopClipRect();
        ImGui::SetCursorScreenPos(ImVec2(p0.x + 10, p0.y + 10));
        ImGui::PushTextWrapPos(p0.x + avail.x - 10);
        ImGui::TextColored(kColError, "%s", view_.error.c_str());
        ImGui::PopTextWrapPos();
        return;
    }
    if (!view_.tex.valid()) {
        dl->PopClipRect();
        return;
    }
    const float tw = (float)view_.tex.width(), th = (float)view_.tex.height();
    const float fit = std::min(avail.x / tw, avail.y / th);
    float zoom = view_.imgZoom > 0 ? view_.imgZoom : fit;
    ImGuiIO& io = ImGui::GetIO();
    if (hovered && io.MouseWheel != 0) {
        const float nz = std::clamp(zoom * std::pow(1.2f, io.MouseWheel), 0.05f, 64.0f);
        // keep the pixel under the cursor fixed
        const ImVec2 c(p0.x + avail.x * 0.5f + view_.imgPan.x, p0.y + avail.y * 0.5f + view_.imgPan.y);
        const ImVec2 rel((io.MousePos.x - c.x) / zoom, (io.MousePos.y - c.y) / zoom);
        view_.imgPan.x += rel.x * (zoom - nz);
        view_.imgPan.y += rel.y * (zoom - nz);
        view_.imgZoom = nz;
        zoom = nz;
    }
    if (ImGui::IsItemActive() && (ImGui::IsMouseDragging(ImGuiMouseButton_Left, 1) || ImGui::IsMouseDragging(ImGuiMouseButton_Middle, 1))) {
        if (view_.imgZoom <= 0) view_.imgZoom = zoom;
        view_.imgPan.x += io.MouseDelta.x;
        view_.imgPan.y += io.MouseDelta.y;
    }
    if (view_.imgZoom <= 0) view_.imgPan = ImVec2(0, 0);
    if (hovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) view_.imgZoom = 0;
    const ImVec2 c(p0.x + avail.x * 0.5f + view_.imgPan.x, p0.y + avail.y * 0.5f + view_.imgPan.y);
    const ImVec2 a(std::floor(c.x - tw * zoom * 0.5f), std::floor(c.y - th * zoom * 0.5f)), b(a.x + tw * zoom, a.y + th * zoom);
    dl->AddImage((ImTextureID)(uintptr_t)view_.tex.id(), a, b);
    dl->AddRect(ImVec2(a.x - 1, a.y - 1), ImVec2(b.x + 1, b.y + 1), IM_COL32(255, 255, 255, 40));

    // pixel readout
    auto img = std::dynamic_pointer_cast<const Image>(view_.data);
    std::string readout;
    if (hovered && img && !img->empty() && io.MousePos.x >= a.x && io.MousePos.x < b.x && io.MousePos.y >= a.y && io.MousePos.y < b.y) {
        const int tile = std::max(1, view_.po.tile);
        float u = (io.MousePos.x - a.x) / (b.x - a.x) * (float)tile, v = (io.MousePos.y - a.y) / (b.y - a.y) * (float)tile;
        u -= std::floor(u);
        v -= std::floor(v);
        const int px = std::clamp((int)(u * (float)img->width), 0, img->width - 1), py = std::clamp((int)(v * (float)img->height), 0, img->height - 1);
        const Vec4 c4 = img->at(px, py);
        char buf[200];
        std::snprintf(buf, sizeof(buf), "x %d  y %d   uv %.4f %.4f   rgba %.4f %.4f %.4f %.4f", px, py, (px + 0.5f) / (float)img->width, (py + 0.5f) / (float)img->height, c4.x, c4.y,
                      c4.z, c4.w);
        readout = buf;
        testRecordText("vp:readout", readout);
    }
    char zbuf[96];
    std::snprintf(zbuf, sizeof(zbuf), "%d%%", (int)std::lround(zoom * io.DisplayFramebufferScale.x * 100));
    const std::string overlay = readout.empty() ? std::string(zbuf) : readout + "    " + zbuf;
    const ImVec2 ts = ImGui::CalcTextSize(overlay.c_str());
    dl->AddRectFilled(ImVec2(p0.x, p1.y - ts.y - 8), ImVec2(p0.x + ts.x + 14, p1.y), IM_COL32(0, 0, 0, 150));
    dl->AddText(ImVec2(p0.x + 7, p1.y - ts.y - 4), IM_COL32(220, 222, 228, 255), overlay.c_str());
    dl->PopClipRect();
}

void App::viewportGeometry(ImVec2 avail) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton("##geo_view", avail, ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonMiddle);
    testRecord("vp:canvas");
    const bool hovered = ImGui::IsItemHovered();
    const ImVec2 p1(p0.x + avail.x, p0.y + avail.y);
    dl->PushClipRect(p0, p1, true);
    dl->AddRectFilled(p0, p1, IM_COL32(26, 26, 31, 255));
    ImGuiIO& io = ImGui::GetIO();
    PreviewOptions& po = view_.po;

    if (viewGraph().find(viewGraph().displayNode) && view_.error.empty()) {
        // camera interaction
        const bool active = ImGui::IsItemActive();
        const bool panning = active && (ImGui::IsMouseDragging(ImGuiMouseButton_Middle, 0) || (ImGui::IsMouseDragging(ImGuiMouseButton_Left, 0) && io.KeyShift));
        const bool rotating = active && !panning && ImGui::IsMouseDragging(ImGuiMouseButton_Left, 0);
        if (rotating && (io.MouseDelta.x != 0 || io.MouseDelta.y != 0)) {
            po.yaw -= io.MouseDelta.x * 0.4f;
            po.pitch = std::clamp(po.pitch + io.MouseDelta.y * 0.4f, -89.0f, 89.0f);
            view_.interactFrames = 2;
        }
        if (panning && (io.MouseDelta.x != 0 || io.MouseDelta.y != 0)) {
            if (!view_.manualCamera) frameViewportCamera();
            const float yaw = po.yaw * kPi / 180.0f, pitch = po.pitch * kPi / 180.0f;
            const Vec3 fwd(-std::sin(yaw) * std::cos(pitch), -std::sin(pitch), -std::cos(yaw) * std::cos(pitch));
            const Vec3 right = normalize(cross(fwd, Vec3(0, 1, 0)));
            const Vec3 up = cross(right, fwd);
            const float unitsPerPx = 2.0f * po.distance * std::tan(po.fov * 0.5f * kPi / 180.0f) / std::max(1.0f, avail.y);
            po.target = po.target - right * (io.MouseDelta.x * unitsPerPx) + up * (io.MouseDelta.y * unitsPerPx);
            view_.interactFrames = 2;
        }
        if (hovered && io.MouseWheel != 0) {
            if (!view_.manualCamera) frameViewportCamera();
            po.distance = std::clamp(po.distance * std::pow(0.88f, io.MouseWheel), 1e-3f, 1e5f);
            view_.interactFrames = 2;
        }
        if (hovered && ImGui::IsKeyPressed(ImGuiKey_F, false) && !io.WantTextInput) {
            view_.manualCamera = false;
            view_.dirty = true;
        }
    }

    if (!view_.error.empty()) {
        dl->PopClipRect();
        ImGui::SetCursorScreenPos(ImVec2(p0.x + 10, p0.y + 10));
        ImGui::PushTextWrapPos(p0.x + avail.x - 10);
        ImGui::TextColored(kColError, "%s", view_.error.c_str());
        ImGui::PopTextWrapPos();
        return;
    }
    if (view_.tex.valid()) {
        // The preview is square: crop it to the panel's aspect (centre).
        float u0 = 0, v0 = 0, u1 = 1, v1 = 1;
        if (avail.x >= avail.y) {
            const float r = avail.y / avail.x;
            v0 = 0.5f - r * 0.5f;
            v1 = 0.5f + r * 0.5f;
        } else {
            const float r = avail.x / avail.y;
            u0 = 0.5f - r * 0.5f;
            u1 = 0.5f + r * 0.5f;
        }
        dl->AddImage((ImTextureID)(uintptr_t)view_.tex.id(), p0, p1, ImVec2(u0, v0), ImVec2(u1, v1));
        const char* help = "LMB orbit  ·  MMB / Shift+LMB pan  ·  wheel zoom  ·  F frame";
        dl->AddText(ImVec2(p0.x + 8, p1.y - ImGui::GetTextLineHeight() - 6), IM_COL32(170, 172, 180, 160), help);
        char cam[96];
        std::snprintf(cam, sizeof(cam), "yaw %.0f  pitch %.0f%s", po.yaw, po.pitch, view_.interacting ? "  (draft)" : "");
        const float w = ImGui::CalcTextSize(cam).x;
        dl->AddText(ImVec2(p1.x - w - 8, p1.y - ImGui::GetTextLineHeight() - 6), IM_COL32(170, 172, 180, 160), cam);
    } else if (!viewGraph().find(viewGraph().displayNode)) {
        const char* hint = "Nothing to show";
        const ImVec2 ts = ImGui::CalcTextSize(hint);
        dl->AddText(ImVec2(p0.x + (avail.x - ts.x) * 0.5f, p0.y + (avail.y - ts.y) * 0.5f), IM_COL32(120, 122, 130, 255), hint);
    }
    dl->PopClipRect();
}

} // namespace vfx::app

// ---------------------------------------------------------------- playblast (REQ-GUI-014)

namespace vfx::app {

namespace {
std::string fileSafe(std::string s) {
    for (char& ch : s)
        if (!std::isalnum((unsigned char)ch) && ch != '_' && ch != '-') ch = '_';
    return s.empty() ? std::string("node") : s;
}
} // namespace

std::vector<std::string> App::playblast(const PlayblastSettings& ps, std::string* error) {
    namespace fs = std::filesystem;
    std::vector<std::string> written;
    auto fail = [&](const std::string& msg) {
        if (error) *error = msg;
        status("Playblast: " + msg, true);
        session_.log("gui", "playblast", msg, true);
        return std::vector<std::string>();
    };
    Graph& g = viewGraph();
    const Node* node = g.find(g.displayNode);
    if (!node) return fail("no display node: double-click a node to show it first");
    if (ps.directory.empty()) return fail("choose an output directory");
    const int step = std::max(1, ps.step);
    const int64_t a = std::min(ps.start, ps.end), b = std::max(ps.start, ps.end);
    std::vector<double> frames;
    int effectiveStep = step;
    for (;;) {
        frames.clear();
        for (int64_t f = a; f <= b && frames.size() <= 100000; f += effectiveStep) frames.push_back((double)f);
        if (!ps.contactSheet || frames.size() <= 64) break;
        effectiveStep *= 2; // a contact sheet holds at most 64 cells
    }
    if (!ps.contactSheet && frames.size() > 10000) return fail("more than 10000 frames: use a larger step");
    std::error_code ec;
    fs::path dir = fs::path(ps.directory);
    if (dir.is_relative()) dir = fs::path(session_.projectDirectory()) / dir;
    fs::create_directories(dir, ec);
    if (!fs::is_directory(dir, ec)) return fail("cannot create directory '" + dir.string() + "'");

    // The viewport's camera and display options; an automatic camera is framed once, on the data shown
    // now, so that the camera holds still over the range (an effect grows inside a fixed frame).
    const DataType type = node->def->outputs.empty() ? DataType::None : node->def->outputs[(size_t)std::clamp(view_.output, 0, (int)node->def->outputs.size() - 1)].type;
    PreviewOptions ro = view_.po;
    ro.output = view_.output;
    ro.size = ps.contactSheet ? std::clamp(ps.size, 32, 512) : std::clamp(ps.size, 32, 2048);
    if (type != DataType::Image && !view_.manualCamera) {
        Camera base;
        base.yaw = ro.yaw;
        base.pitch = ro.pitch;
        base.fovY = ro.fov;
        const Camera cam = Camera::framing(dataBounds(view_.data), base, 1.0f);
        ro.distance = cam.distance;
        ro.target = cam.target;
        ro.hasTarget = true;
    }
    if (type == DataType::Scene) {
        ro.grid = view_.sceneGrid;
        ro.hasBackground = view_.sceneBgOverride;
        ro.background = view_.sceneBg;
    }
    const std::string base = fileSafe(node->name);
    const double t0 = nowSeconds();
    std::vector<ImagePtr> cells;
    std::vector<std::string> labels;
    try {
        for (double f : frames) {
            ro.frame = f;
            std::shared_ptr<Image> img = session_.renderPreview(*node, ro);
            if (type != DataType::Image) applyViewExposure(*img, ro.exposure);
            if (ps.contactSheet) {
                cells.push_back(img);
                char lb[32];
                std::snprintf(lb, sizeof(lb), "f%lld", (long long)f);
                labels.push_back(lb);
                continue;
            }
            char name[64];
            std::snprintf(name, sizeof(name), ".%04lld.png", (long long)f);
            const std::string path = (dir / (base + name)).string();
            const std::vector<uint8_t> png = encodePreviewPng(*img);
            std::string werr;
            if (!writeFileBytes(path, png.data(), png.size(), &werr)) return fail("cannot write '" + path + "': " + werr);
            written.push_back(path);
        }
        if (ps.contactSheet && !cells.empty()) {
            const int columns = std::max(1, (int)std::ceil(std::sqrt((double)cells.size())));
            std::shared_ptr<Image> sheet = makeContactSheet(cells, columns, ro.size, labels);
            const std::string path = (dir / (base + "_contact.png")).string();
            const std::vector<uint8_t> png = encodePreviewPng(*sheet);
            std::string werr;
            if (!writeFileBytes(path, png.data(), png.size(), &werr)) return fail("cannot write '" + path + "': " + werr);
            written.push_back(path);
        }
    } catch (const std::exception& e) {
        if (window_ && glfwGetCurrentContext() != window_) glfwMakeContextCurrent(window_);
        return fail(e.what());
    }
    if (window_ && glfwGetCurrentContext() != window_) glfwMakeContextCurrent(window_);
    char msg[512];
    std::snprintf(msg, sizeof(msg), "%s: %zu frame(s) of %s -> %s (%s%s)", ps.contactSheet ? "contact sheet" : "PNG sequence", frames.size(), node->name.c_str(),
                  ps.contactSheet ? written.empty() ? "?" : written[0].c_str() : dir.string().c_str(), formatMs((nowSeconds() - t0) * 1000.0).c_str(),
                  ps.contactSheet && effectiveStep != step ? (", step widened to " + std::to_string(effectiveStep)).c_str() : "");
    playblastResult_ = msg;
    status(std::string("Playblast ") + msg);
    session_.log("gui", "playblast", msg);
    return written;
}

void App::openPlayblast() {
    const ProjectSettings& st = session_.graph().settings;
    PlayblastSettings& ps = playblastSettings;
    if (ps.start == 0 && ps.end == 0) {
        ps.start = st.frameStart;
        ps.end = st.frameEnd;
    }
    if (ps.directory.empty()) ps.directory = (std::filesystem::path(session_.projectDirectory()) / "playblast").string();
    openPlayblast_ = true;
    redrawFrames_ = std::max(redrawFrames_, 3);
}

void App::drawPlayblastPopup() {
    if (openPlayblast_) {
        ImGui::OpenPopup("Playblast");
        openPlayblast_ = false;
    }
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    if (!ImGui::BeginPopupModal("Playblast", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) return;
    PlayblastSettings& ps = playblastSettings;
    const Node* node = viewGraph().find(viewGraph().displayNode);
    ImGui::TextColored(kColAccent, "%s", node ? node->name.c_str() : "(no display node)");
    ImGui::SameLine();
    ImGui::TextDisabled("rendered with the viewport camera, options and exposure");
    if (ImGui::RadioButton("PNG sequence", !ps.contactSheet)) ps.contactSheet = false;
    testRecord("pb:sequence");
    ImGui::SameLine();
    if (ImGui::RadioButton("Contact sheet", ps.contactSheet)) ps.contactSheet = true;
    testRecord("pb:contact");
    ImGui::SetNextItemWidth(80);
    ImGui::InputInt("start", &ps.start, 0, 0);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(80);
    ImGui::InputInt("end", &ps.end, 0, 0);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(60);
    ImGui::InputInt("step", &ps.step, 0, 0);
    ps.step = std::clamp(ps.step, 1, 100000);
    ps.start = std::clamp(ps.start, -1000000, 1000000);
    ps.end = std::clamp(ps.end, -1000000, 1000000);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(70);
    ImGui::InputInt(ps.contactSheet ? "cell px" : "size px", &ps.size, 0, 0);
    ps.size = std::clamp(ps.size, 32, ps.contactSheet ? 512 : 2048);
    const int64_t count = (std::abs((int64_t)ps.end - (int64_t)ps.start)) / ps.step + 1;
    ImGui::TextDisabled("%lld frame(s)%s", (long long)count, ps.contactSheet && count > 64 ? " - more than 64: the step is widened" : "");
    ImGui::SetNextItemWidth(420);
    ImGui::InputText("##pb_dir", &ps.directory);
    testRecord("pb:dir");
    ImGui::SameLine();
    if (recButton("pb:browse", "Browse...")) {
        ImGui::CloseCurrentPopup();
        fileDialog.open(FileDialog::Mode::Directory, "Playblast To (select or name a directory)", {}, ps.directory, [this](const std::string& path) {
            playblastSettings.directory = path;
            openPlayblast_ = true;
        });
    }
    if (!playblastResult_.empty()) ImGui::TextDisabled("last: %s", playblastResult_.c_str());
    ImGui::Separator();
    if (recButton("pb:render", "Render", ImVec2(100, 0))) {
        playblast(ps);
        ImGui::CloseCurrentPopup();
    }
    ImGui::SameLine();
    if (recButton("pb:cancel", "Cancel", ImVec2(100, 0)) || (ImGui::IsKeyPressed(ImGuiKey_Escape) && !ImGui::GetIO().WantTextInput)) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

} // namespace vfx::app

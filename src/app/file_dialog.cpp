#include "app/file_dialog.h"

#include "app/test_hooks.h"

#include <imgui.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>

namespace vfx::app {

namespace fs = std::filesystem;

std::string homeDirectory() {
    if (const char* h = std::getenv("HOME")) return h;
    if (const char* h = std::getenv("USERPROFILE")) return h;
    std::error_code ec;
    return fs::current_path(ec).string();
}

namespace {
std::string lower(std::string s) {
    for (char& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}
std::string humanSize(uintmax_t b) {
    char buf[32];
    if (b < 1024) std::snprintf(buf, sizeof(buf), "%llu B", (unsigned long long)b);
    else if (b < 1024 * 1024) std::snprintf(buf, sizeof(buf), "%.1f KB", (double)b / 1024.0);
    else std::snprintf(buf, sizeof(buf), "%.1f MB", (double)b / (1024.0 * 1024.0));
    return buf;
}
} // namespace

void FileDialog::open(Mode mode, std::string title, std::vector<std::string> filters, std::string initialPath,
                      std::function<void(const std::string&)> onOk) {
    mode_ = mode;
    title_ = std::move(title);
    filters_ = std::move(filters);
    filterIndex_ = 0;
    onOk_ = std::move(onOk);
    error_.clear();
    fileBuf_.clear();
    selected_ = -1;
    confirmOverwrite_ = false;
    std::error_code ec;
    fs::path p = initialPath.empty() ? fs::current_path(ec) : fs::path(initialPath);
    if (p.is_relative()) p = fs::current_path(ec) / p;
    if (mode == Mode::Directory) {
        proposeDirectory(p.string());
    } else if (fs::is_directory(p, ec)) {
        dir_ = p.lexically_normal().string();
    } else {
        dir_ = p.parent_path().lexically_normal().string();
        fileBuf_ = p.filename().string();
    }
    if (!fs::is_directory(dir_, ec)) dir_ = homeDirectory();
    pathBuf_ = dir_;
    refresh();
    requestOpen_ = true;
}

// Directory mode: lists `path` when it exists; otherwise lists its nearest existing ancestor and keeps the
// missing part as the proposed new directory (the "Folder" field), instead of silently dropping it.
void FileDialog::proposeDirectory(const std::string& path) {
    std::error_code ec;
    fs::path base = fs::path(path).lexically_normal(), rest;
    if (!base.has_filename() && base.has_parent_path()) base = base.parent_path(); // trailing separator
    while (!fs::is_directory(base, ec) && base.has_parent_path() && base.parent_path() != base) {
        rest = rest.empty() ? base.filename() : base.filename() / rest;
        base = base.parent_path();
    }
    dir_ = base.string();
    fileBuf_ = rest.string();
}

void FileDialog::navigate(const std::string& dir) {
    if (mode_ == Mode::Directory && selected_ >= 0) fileBuf_.clear(); // the name of the entry that was selected
    dir_ = fs::path(dir).lexically_normal().string();
    pathBuf_ = dir_;
    refresh();
}

void FileDialog::close() {
    visible_ = false;
    requestOpen_ = false;
}

bool FileDialog::accepts(const std::string& filename) const {
    if (filters_.empty() || filterIndex_ == 1) return true;
    const std::string l = lower(filename);
    for (const std::string& f : filters_) {
        const std::string e = lower(f);
        if (l.size() >= e.size() && l.compare(l.size() - e.size(), e.size(), e) == 0) return true;
    }
    return false;
}

void FileDialog::refresh() {
    entries_.clear();
    std::error_code ec;
    for (fs::directory_iterator it(dir_, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec)) {
        Entry e;
        e.name = it->path().filename().string();
        if (e.name.empty() || e.name[0] == '.') continue; // hidden files
        std::error_code ec2;
        e.dir = it->is_directory(ec2);
        if (!e.dir) {
            if (mode_ == Mode::Directory || !accepts(e.name)) continue;
            e.size = it->file_size(ec2);
        }
        entries_.push_back(std::move(e));
    }
    if (ec) error_ = "cannot list '" + dir_ + "': " + ec.message();
    std::sort(entries_.begin(), entries_.end(), [](const Entry& a, const Entry& b) {
        if (a.dir != b.dir) return a.dir;
        return lower(a.name) < lower(b.name);
    });
    selected_ = -1;
}

void FileDialog::confirm(const std::string& path) {
    auto cb = onOk_;
    close();
    if (cb) cb(path);
}

void FileDialog::draw() {
    const char* popupId = "##vfx_file_dialog";
    if (requestOpen_) {
        ImGui::OpenPopup(popupId);
        requestOpen_ = false;
        visible_ = true;
    }
    if (!visible_) return;
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(std::min(760.0f, vp->Size.x * 0.9f), std::min(520.0f, vp->Size.y * 0.85f)), ImGuiCond_Appearing);
    bool open = true;
    // BeginPopupModal needs the same id as OpenPopup: use the fixed id and draw the title ourselves.
    if (!ImGui::BeginPopupModal(popupId, &open, ImGuiWindowFlags_NoTitleBar)) {
        visible_ = false;
        return;
    }
    ImGui::TextUnformatted(title_.c_str());
    ImGui::Separator();

    // --- path bar
    if (ImGui::Button("Up")) {
        fs::path p(dir_);
        if (p.has_parent_path() && p.parent_path() != p) navigate(p.parent_path().string());
    }
    ImGui::SameLine();
    if (ImGui::Button("Home")) navigate(homeDirectory());
    ImGui::SameLine();
    ImGui::SetNextItemWidth(-1);
    const bool pathEntered = ImGui::InputText("##path", &pathBuf_, ImGuiInputTextFlags_EnterReturnsTrue);
    testRecord("fd:path");
    if (pathEntered) {
        std::error_code ec;
        fs::path p(pathBuf_);
        if (fs::is_directory(p, ec)) {
            navigate(p.string());
            error_.clear();
        } else if (mode_ == Mode::Directory && p.is_absolute() && !fs::exists(p, ec)) {
            // a new directory typed as a full path: list what exists of it, propose the rest
            proposeDirectory(p.string());
            refresh();
            error_.clear();
        } else if (mode_ != Mode::Directory && fs::is_directory(p.parent_path(), ec)) {
            dir_ = p.parent_path().lexically_normal().string();
            fileBuf_ = p.filename().string();
            refresh();
        } else {
            error_ = "no such directory: " + pathBuf_;
        }
        pathBuf_ = dir_;
    }

    // --- listing
    const float footer = ImGui::GetFrameHeightWithSpacing() * 2.6f;
    if (ImGui::BeginChild("##list", ImVec2(0, -footer), ImGuiChildFlags_Borders)) {
        if (ImGui::BeginTable("##files", 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY)) {
            ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableSetupColumn("Size", ImGuiTableColumnFlags_WidthFixed, 90);
            std::string enterDir;
            for (int k = 0; k < (int)entries_.size(); ++k) {
                const Entry& e = entries_[(size_t)k];
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                const std::string label = (e.dir ? "[dir]  " : "       ") + e.name;
                if (ImGui::Selectable(label.c_str(), selected_ == k, ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowDoubleClick)) {
                    selected_ = k;
                    if (!e.dir || mode_ == Mode::Directory) fileBuf_ = e.name;
                    if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
                        if (e.dir) enterDir = (fs::path(dir_) / e.name).string();
                        else if (mode_ == Mode::Open) {
                            const std::string path = (fs::path(dir_) / e.name).string();
                            ImGui::EndTable();
                            ImGui::EndChild();
                            ImGui::CloseCurrentPopup();
                            ImGui::EndPopup();
                            confirm(path);
                            return;
                        }
                    }
                }
                ImGui::TableNextColumn();
                if (!e.dir) ImGui::TextDisabled("%s", humanSize(e.size).c_str());
            }
            ImGui::EndTable();
            if (!enterDir.empty()) navigate(enterDir);
        }
    }
    ImGui::EndChild();

    // --- footer
    bool ok = false;
    if (mode_ != Mode::Directory) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("File");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(-200);
        if (ImGui::InputText("##file", &fileBuf_, ImGuiInputTextFlags_EnterReturnsTrue)) ok = true;
        testRecord("fd:file");
        ImGui::SameLine();
    } else {
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("Folder");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(-1);
        if (ImGui::InputTextWithHint("##file", "name of a new or existing sub-folder (empty: the folder listed above)", &fileBuf_, ImGuiInputTextFlags_EnterReturnsTrue)) ok = true;
        if (ImGui::IsItemEdited()) {
            selected_ = -1; // typed: no longer the name of the selected entry
            error_.clear();
        }
        testRecord("fd:file");
    }
    // Directory mode: the directory OK would return (created when it does not exist yet).
    fs::path target;
    if (mode_ == Mode::Directory) {
        target = fileBuf_.empty() ? fs::path(dir_) : fs::path(fileBuf_).is_absolute() ? fs::path(fileBuf_) : fs::path(dir_) / fileBuf_;
        target = target.lexically_normal();
        if (!target.has_filename() && target.has_parent_path()) target = target.parent_path();
    }
    if (!filters_.empty()) {
        std::string all;
        for (const std::string& f : filters_) all += (all.empty() ? "*" : ", *") + f;
        const char* items[2] = {all.c_str(), "All files"};
        ImGui::SetNextItemWidth(-1);
        if (ImGui::Combo("##filter", &filterIndex_, items, 2)) refresh();
    }
    if (!error_.empty()) ImGui::TextColored(ImVec4(1, 0.4f, 0.35f, 1), "%s", error_.c_str());
    else if (mode_ == Mode::Directory) {
        std::error_code ec;
        ImGui::TextDisabled("%s%s", target.string().c_str(), fs::is_directory(target, ec) ? "" : "   (will be created)");
        testRecordText("fd:target", target.string());
    } else ImGui::NewLine();
    const char* okLabel = mode_ == Mode::Open ? "Open" : mode_ == Mode::Save ? "Save" : "Select";
    ImGui::SetCursorPosX(ImGui::GetWindowWidth() - 200);
    if (recButton("fd:ok", okLabel, ImVec2(90, 0))) ok = true;
    ImGui::SameLine();
    if (recButton("fd:cancel", "Cancel", ImVec2(90, 0)) || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
        ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
        close();
        return;
    }

    if (ok) {
        std::error_code ec;
        if (mode_ == Mode::Directory) {
            if (fs::exists(target, ec) && !fs::is_directory(target, ec)) error_ = "'" + target.string() + "' is a file, not a directory";
            else {
                fs::create_directories(target, ec);
                if (!fs::is_directory(target, ec)) error_ = "cannot create '" + target.string() + "'" + (ec ? ": " + ec.message() : std::string());
                else {
                    ImGui::CloseCurrentPopup();
                    ImGui::EndPopup();
                    confirm(target.string());
                    return;
                }
            }
        } else if (fileBuf_.empty()) error_ = "enter a file name";
        else {
            fs::path p = fs::path(fileBuf_).is_absolute() ? fs::path(fileBuf_) : fs::path(dir_) / fileBuf_;
            // Add the extension unless the name already ends with one of the filter's ("fire_v1.2" is a
            // name with a dot, not a name with an extension).
            if (mode_ == Mode::Save && !filters_.empty() && filterIndex_ == 0 && !accepts(p.filename().string())) p += filters_[0];
            if (fs::is_directory(p, ec)) {
                dir_ = p.lexically_normal().string();
                pathBuf_ = dir_;
                fileBuf_.clear();
                refresh();
            } else if (mode_ == Mode::Open && !fs::exists(p, ec)) {
                error_ = "file not found: " + p.string();
            } else if (mode_ == Mode::Save && fs::exists(p, ec)) {
                confirmOverwrite_ = true;
                overwritePath_ = p.string();
                ImGui::OpenPopup("Overwrite?");
            } else {
                ImGui::CloseCurrentPopup();
                ImGui::EndPopup();
                confirm(p.string());
                return;
            }
        }
    }

    if (ImGui::BeginPopupModal("Overwrite?", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::Text("'%s' already exists.\nReplace it?", overwritePath_.c_str());
        bool done = false;
        if (recButton("fd:replace", "Replace", ImVec2(100, 0))) {
            ImGui::CloseCurrentPopup();
            done = true;
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel", ImVec2(100, 0))) {
            ImGui::CloseCurrentPopup();
            confirmOverwrite_ = false;
        }
        ImGui::EndPopup();
        if (done) {
            ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
            confirm(overwritePath_);
            return;
        }
    }
    ImGui::EndPopup();
    if (!open) close();
}

} // namespace vfx::app

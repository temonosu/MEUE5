// Built-in, non-blocking file browser drawn with ImGui (REQ-GUI-009): directory listing, direct path
// entry, extension filter and overwrite confirmation. No native dialogs, no extra dependencies.
// Directory mode picks the listed directory, or the (possibly new) sub-directory named in the "Folder"
// field; a directory that does not exist yet is created on confirm.
#pragma once
#include <functional>
#include <string>
#include <vector>

namespace vfx::app {

class FileDialog {
public:
    enum class Mode { Open, Save, Directory };

    // `filters`: extensions with the dot (".vfxproj"); empty = all files. The callback runs on OK.
    // In Directory mode `initialPath` may name a directory that does not exist yet: it stays the proposed
    // target (its nearest existing ancestor is listed, the rest is put into the "Folder" field).
    void open(Mode mode, std::string title, std::vector<std::string> filters, std::string initialPath,
              std::function<void(const std::string&)> onOk);
    void draw(); // call every frame
    bool isOpen() const { return visible_ || requestOpen_; }
    const std::vector<std::string>& filters() const { return filters_; }
    const std::string& title() const { return title_; }
    Mode mode() const { return mode_; }
    void close();

private:
    void refresh();
    void navigate(const std::string& dir);
    void proposeDirectory(const std::string& path);
    bool accepts(const std::string& filename) const;
    void confirm(const std::string& path);

    struct Entry {
        std::string name;
        bool dir = false;
        uintmax_t size = 0;
    };
    Mode mode_ = Mode::Open;
    std::string title_;
    std::vector<std::string> filters_;
    int filterIndex_ = 0; // 0 = the given filters, 1 = all files
    std::string dir_, pathBuf_, fileBuf_, error_;
    std::vector<Entry> entries_;
    std::function<void(const std::string&)> onOk_;
    bool visible_ = false, requestOpen_ = false, confirmOverwrite_ = false;
    std::string overwritePath_;
    int selected_ = -1;
};

std::string homeDirectory();

} // namespace vfx::app

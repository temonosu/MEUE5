// Format detection, file reading and the process-wide parse cache (key: path + modification time +
// size). Spec: docs/spec/15-mesh-import.md REQ-MESHIO-013 / 014
#include "nodes/io/mesh_import.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <list>

namespace vfx::meshio {

namespace fs = std::filesystem;

std::string detectFormat(const std::string& path, const char* data, size_t size) {
    std::string ext = fs::path(path).extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return (char)std::tolower(c); });
    if (ext == ".obj") return "obj";
    if (ext == ".gltf" || ext == ".glb") return "gltf";
    if (ext == ".fbx") return "fbx";
    if (ext == ".ply") return "ply";
    if (ext == ".stl") return "stl";
    auto starts = [&](const char* m) { const size_t n = std::strlen(m); return size >= n && std::memcmp(data, m, n) == 0; };
    if (starts("glTF")) return "gltf";
    if (starts("Kaydara FBX Binary") || starts("; FBX")) return "fbx";
    if (starts("ply\n") || starts("ply\r")) return "ply";
    if (starts("solid")) return "stl";
    return {};
}

std::shared_ptr<ParsedFile> parseMemory(const std::string& format, const char* data, size_t size, const std::string& path) {
    const std::string stem = fs::path(path).stem().string();
    if (format == "obj") return readObj(data, size, stem.empty() ? "mesh" : stem);
    if (format == "ply") return readPly(data, size, stem.empty() ? "mesh" : stem);
    if (format == "stl") return readStl(data, size, stem.empty() ? "mesh" : stem);
    if (format == "gltf") return readGltf(data, size, path);
    if (format == "fbx") return readFbx(data, size, path);
    throw ImportError("unsupported mesh format '" + format + "'");
}

namespace {

struct Entry {
    std::string path;
    int64_t mtime = 0;
    uint64_t size = 0;
    ParsedFilePtr file;
    size_t bytes = 0;
};

constexpr size_t kCacheBytes = (size_t)1 << 30;
constexpr size_t kCacheEntries = 64;

std::mutex gMutex;
std::list<Entry> gEntries; // most recently used first
size_t gBytes = 0;
std::atomic<uint64_t> gParses{0};

void evictLocked() {
    while (!gEntries.empty() && (gBytes > kCacheBytes || gEntries.size() > kCacheEntries)) {
        gBytes -= gEntries.back().bytes;
        gEntries.pop_back();
    }
}

} // namespace

ParsedFilePtr loadParsedFile(const std::string& absolutePath) {
    std::error_code ec;
    const fs::path p(absolutePath);
    const auto st = fs::status(p, ec);
    if (ec || !fs::exists(st)) throw ImportError("file does not exist");
    if (fs::is_directory(st)) throw ImportError("the path is a directory, not a mesh file");
    const uint64_t size = fs::file_size(p, ec);
    if (ec) throw ImportError("cannot read the file size: " + ec.message());
    const auto mt = fs::last_write_time(p, ec);
    const int64_t mtime = ec ? 0 : (int64_t)mt.time_since_epoch().count();
    {
        std::lock_guard<std::mutex> lock(gMutex);
        for (auto it = gEntries.begin(); it != gEntries.end(); ++it)
            if (it->path == absolutePath && it->mtime == mtime && it->size == size) {
                gEntries.splice(gEntries.begin(), gEntries, it);
                return it->file;
            }
    }
    if (size > kMaxFileBytes) throw ImportError("the file is " + std::to_string(size >> 20) + " MiB, above the 2 GiB import limit");
    if (size == 0) throw ImportError("the file is empty");
    std::vector<char> data((size_t)size);
    {
        std::ifstream in(p, std::ios::binary);
        if (!in) throw ImportError("cannot open the file for reading (check permissions)");
        in.read(data.data(), (std::streamsize)size);
        if ((uint64_t)in.gcount() != size) throw ImportError("cannot read the whole file (it changed while reading or the disk failed)");
    }
    const std::string format = detectFormat(absolutePath, data.data(), data.size());
    if (format.empty()) throw ImportError("unsupported file type: use .obj, .gltf, .glb, .fbx, .ply or .stl");
    std::shared_ptr<ParsedFile> parsed;
    try {
        parsed = parseMemory(format, data.data(), data.size(), absolutePath);
    } catch (const std::bad_alloc&) {
        throw ImportError("out of memory while parsing the file");
    } catch (const std::length_error&) {
        throw ImportError("the file declares more data than can be allocated");
    }
    gParses.fetch_add(1);
    parsed->bytes = std::max<size_t>(parsed->bytes, 1024);
    ParsedFilePtr result = parsed;
    {
        std::lock_guard<std::mutex> lock(gMutex);
        // Drop stale versions of the same path.
        for (auto it = gEntries.begin(); it != gEntries.end();) {
            if (it->path == absolutePath) { gBytes -= it->bytes; it = gEntries.erase(it); }
            else ++it;
        }
        gEntries.push_front(Entry{absolutePath, mtime, size, result, parsed->bytes});
        gBytes += parsed->bytes;
        evictLocked();
    }
    return result;
}

void clearMeshImportCache() {
    std::lock_guard<std::mutex> lock(gMutex);
    gEntries.clear();
    gBytes = 0;
}

uint64_t meshImportParseCount() { return gParses.load(); }

} // namespace vfx::meshio

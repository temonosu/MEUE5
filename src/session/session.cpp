// Session core: project I/O, undo, summaries, previews and export. Commands are in commands.cpp.
#include "session/session.h"

#include "core/image_io.h"
#include "export/export.h"
#include "render/render.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <unordered_map>

namespace vfx {

namespace fs = std::filesystem;

namespace {

double nowSeconds() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

json vec3Json(Vec3 v) { return json::array({v.x, v.y, v.z}); }

// Rounds to 6 significant digits so summaries stay compact in JSON.
double tidy(double v) {
    if (!std::isfinite(v)) return 0.0;
    if (v == 0) return 0.0;
    const double mag = std::pow(10.0, 5 - (int)std::floor(std::log10(std::fabs(v))));
    return std::round(v * mag) / mag;
}
json tidyArray(const float* v, int n) {
    json a = json::array();
    for (int k = 0; k < n; ++k) a.push_back(tidy(v[k]));
    return a;
}

json attribSetJson(const AttributeSet& set) {
    json list = json::array();
    for (const Attribute& a : set.all()) {
        json e;
        e["name"] = a.name;
        e["type"] = a.type == AttribType::Float ? (a.tupleSize == 1 ? "float" : a.tupleSize == 2 ? "vector2" : a.tupleSize == 3 ? "vector" : "vector4")
                                                 : a.type == AttribType::Int ? "int" : "string";
        if (a.type == AttribType::Float && !a.f.empty()) {
            float mn[4] = {0, 0, 0, 0}, mx[4] = {0, 0, 0, 0};
            for (int c = 0; c < a.tupleSize; ++c) mn[c] = mx[c] = a.f[(size_t)c];
            const size_t n = a.f.size() / (size_t)a.tupleSize;
            for (size_t k = 0; k < n; ++k)
                for (int c = 0; c < a.tupleSize; ++c) {
                    const float v = a.f[k * (size_t)a.tupleSize + (size_t)c];
                    mn[c] = std::min(mn[c], v);
                    mx[c] = std::max(mx[c], v);
                }
            if (a.tupleSize == 1) { e["min"] = tidy(mn[0]); e["max"] = tidy(mx[0]); }
            else { e["min"] = tidyArray(mn, a.tupleSize); e["max"] = tidyArray(mx, a.tupleSize); }
        } else if (a.type == AttribType::Int && !a.i.empty()) {
            auto [lo, hi] = std::minmax_element(a.i.begin(), a.i.end());
            e["min"] = *lo;
            e["max"] = *hi;
        }
        list.push_back(std::move(e));
    }
    return list;
}

} // namespace

std::string base64Encode(const uint8_t* data, size_t n) {
    static const char* tbl = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((n + 2) / 3 * 4);
    for (size_t i = 0; i < n; i += 3) {
        const uint32_t b0 = data[i], b1 = i + 1 < n ? data[i + 1] : 0, b2 = i + 2 < n ? data[i + 2] : 0;
        const uint32_t v = (b0 << 16) | (b1 << 8) | b2;
        out += tbl[(v >> 18) & 63];
        out += tbl[(v >> 12) & 63];
        out += i + 1 < n ? tbl[(v >> 6) & 63] : '=';
        out += i + 2 < n ? tbl[v & 63] : '=';
    }
    return out;
}

std::vector<uint8_t> encodePreviewPng(const Image& img) { return encodePng(img, 3, 8, true); }

Session::Session() : eval_(&graph_), startTime_(nowSeconds()) {}

// ---------------------------------------------------------------- undo

void Session::pushUndo(const std::string& label, const std::string& mergeKey, std::string snapshot) {
    redo_.clear();
    if (!mergeKey.empty() && !undo_.empty() && undo_.back().mergeKey == mergeKey) return; // same drag: keep the first snapshot
    undo_.push_back({label, mergeKey, std::move(snapshot)});
    if (undo_.size() > 100) undo_.erase(undo_.begin());
}

void Session::restore(const std::string& snapshot) {
    graph_.fromJson(json::parse(snapshot));
    changed();
}

void Session::mutate(const std::string& label, const std::function<void(Graph&)>& fn, const std::string& mergeKey) {
    std::string before = graph_.toJson().dump();
    try {
        fn(graph_);
    } catch (...) {
        // A failed change leaves the graph and the history (undo and redo) exactly as they were.
        graph_.fromJson(json::parse(before));
        changed();
        throw;
    }
    pushUndo(label, mergeKey, std::move(before));
    dirty_ = true;
    changed();
}

std::string Session::undo() {
    if (undo_.empty()) throw CommandError("nothing to undo");
    UndoStep step = std::move(undo_.back());
    undo_.pop_back();
    redo_.push_back({step.label, {}, graph_.toJson().dump()});
    restore(step.snapshot);
    dirty_ = true;
    return step.label;
}

std::string Session::redo() {
    if (redo_.empty()) throw CommandError("nothing to redo");
    UndoStep step = std::move(redo_.back());
    redo_.pop_back();
    undo_.push_back({step.label, {}, graph_.toJson().dump()});
    restore(step.snapshot);
    dirty_ = true;
    return step.label;
}

// ---------------------------------------------------------------- project

void Session::newProject() {
    graph_.clear();
    eval_.clearState();
    projectPath_.clear();
    undo_.clear();
    redo_.clear();
    dirty_ = false;
    frame_ = 0;
    changed();
}

void Session::openProject(const std::string& path) {
    // Only regular files of a sane size: reading a FIFO or a device would block or never end.
    std::error_code fec;
    const fs::file_status fst = fs::status(path, fec);
    if (fec || !fs::exists(fst)) throw CommandError("cannot open project file '" + path + "'");
    if (!fs::is_regular_file(fst)) throw CommandError("'" + path + "' is not a regular file");
    constexpr uintmax_t kMaxProjectBytes = 256ull << 20;
    const uintmax_t bytes = fs::file_size(path, fec);
    if (fec || bytes > kMaxProjectBytes) throw CommandError("'" + path + "' is too large to be a project file (limit 256 MB)");
    std::ifstream in(path, std::ios::binary);
    if (!in) throw CommandError("cannot open project file '" + path + "'");
    std::stringstream ss;
    ss << in.rdbuf();
    json j;
    try {
        if (jsonNestingExceeds(ss.str(), kMaxJsonNesting)) throw std::runtime_error("nested more than " + std::to_string(kMaxJsonNesting) + " levels deep");
        j = json::parse(ss.str());
    } catch (const std::exception& e) {
        throw CommandError("'" + path + "' is not valid JSON: " + e.what());
    }
    graph_.fromJson(j); // throws GraphError and leaves the graph untouched on failure
    eval_.clearState();
    std::error_code ec;
    projectPath_ = fs::absolute(path, ec).lexically_normal().string();
    fs::current_path(fs::path(projectPath_).parent_path(), ec); // relative file parameters resolve against the project
    undo_.clear();
    redo_.clear();
    dirty_ = false;
    frame_ = graph_.settings.frameStart;
    changed();
}

void Session::saveProject(const std::string& path) {
    std::string target = path.empty() ? projectPath_ : path;
    if (target.empty()) throw CommandError("the project has no file yet: pass a path");
    std::error_code ec;
    fs::path p = fs::absolute(target, ec).lexically_normal();
    if (p.extension().empty()) p += ".vfxproj";
    if (p.has_parent_path()) fs::create_directories(p.parent_path(), ec);
    const std::string text = graph_.toJson().dump(2) + "\n";
    std::string err;
    if (!writeFileBytes(p.string(), text.data(), text.size(), &err)) throw CommandError("cannot write '" + p.string() + "': " + err);
    projectPath_ = p.string();
    fs::current_path(p.parent_path(), ec);
    dirty_ = false;
    changed();
}

std::string Session::projectDirectory() const {
    std::error_code ec;
    if (!projectPath_.empty()) return fs::path(projectPath_).parent_path().string();
    return fs::current_path(ec).string();
}

void Session::setFrame(double f) {
    if (f == frame_) return;
    frame_ = f;
    changed();
}

// ---------------------------------------------------------------- summaries

json Session::summarize(const DataPtr& data) {
    json j;
    if (!data) {
        j["type"] = "none";
        return j;
    }
    j["type"] = dataTypeName(data->type());
    if (data->type() == DataType::Geometry) {
        const Geometry& g = static_cast<const Geometry&>(*data);
        j["points"] = g.pointCount();
        j["primitives"] = g.primCount();
        j["polygons"] = g.primCount() - g.polylineCount();
        j["polylines"] = g.polylineCount();
        j["triangles"] = g.triangleCount();
        j["vertices"] = g.vertexCount();
        if (g.pointCount() > 0) {
            const BBox b = g.bounds();
            j["bounds"] = {{"min", tidyArray(&b.min.x, 3)}, {"max", tidyArray(&b.max.x, 3)}};
            const Vec3 size = b.size(), center = b.center();
            j["bounds"]["size"] = tidyArray(&size.x, 3);
            j["bounds"]["center"] = tidyArray(&center.x, 3);
        }
        json attrs = json::object();
        attrs["point"] = attribSetJson(g.points);
        if (!g.vertices.all().empty()) attrs["vertex"] = attribSetJson(g.vertices);
        if (!g.prims.all().empty()) attrs["primitive"] = attribSetJson(g.prims);
        if (!g.detail.all().empty()) attrs["detail"] = attribSetJson(g.detail);
        j["attributes"] = std::move(attrs);
    } else if (data->type() == DataType::Image) {
        const Image& img = static_cast<const Image&>(*data);
        j["width"] = img.width;
        j["height"] = img.height;
        if (!img.empty()) {
            const Image::Stats s = img.stats();
            j["min"] = tidyArray(&s.min.x, 4);
            j["max"] = tidyArray(&s.max.x, 4);
            j["mean"] = tidyArray(&s.mean.x, 4);
            if (s.nonFinite > 0) {
                j["non_finite_values"] = s.nonFinite;
                j["warning"] = "the image contains NaN or infinite values (min/max/mean cover the finite ones); a parameter upstream is probably out of its useful range";
            }
            j["channels_note"] = "values are linear RGBA";
        }
    } else if (data->type() == DataType::Volume) {
        const Volume& v = static_cast<const Volume&>(*data);
        j["resolution"] = json::array({v.nx, v.ny, v.nz});
        j["kind"] = v.components >= 3 ? "vector" : "scalar";
        if (!v.name.empty()) j["name"] = v.name;
        j["bounds"] = {{"min", tidyArray(&v.bmin.x, 3)}, {"max", tidyArray(&v.bmax.x, 3)}};
        if (!v.empty()) {
            double lo = 1e300, hi = -1e300, sum = 0;
            const size_t n = v.voxelCount();
            for (size_t k = 0; k < n; ++k) {
                double m;
                if (v.components >= 3) {
                    const float* p = &v.data[k * (size_t)v.components];
                    m = std::sqrt((double)p[0] * p[0] + (double)p[1] * p[1] + (double)p[2] * p[2]);
                } else {
                    m = v.data[k];
                }
                lo = std::min(lo, m);
                hi = std::max(hi, m);
                sum += m;
            }
            const char* what = v.components >= 3 ? "magnitude" : "value";
            j[std::string("min_") + what] = tidy(lo);
            j[std::string("max_") + what] = tidy(hi);
            j[std::string("mean_") + what] = tidy(sum / (double)n);
        }
    }
    j["memory_bytes"] = data->memoryUsage();
    return j;
}

json Session::nodeStatus(const Node& node) {
    json j = json::object();
    try {
        if (eval_.isTimeDependent(node.id)) j["time_dependent"] = true;
    } catch (const std::exception&) {
    }
    if (const NodeStatus* st = eval_.status(node.id)) {
        if (!st->error.empty()) j["error"] = st->error;
        if (!st->warnings.empty()) j["warnings"] = st->warnings;
        if (st->cooked) j["cook_ms"] = tidy(st->cookMs);
    }
    return j;
}

json Session::nodeToJson(const Node& node, bool allParams) {
    json j;
    j["name"] = node.name;
    j["type"] = node.def->name;
    json inputs = json::object();
    for (size_t p = 0; p < node.inputs.size(); ++p) {
        if (node.inputs[p].empty()) continue;
        json links = json::array();
        for (const Link& l : node.inputs[p]) {
            const Node* src = graph_.find(l.node);
            if (!src) continue;
            std::string s = src->name;
            if (l.output > 0 && (size_t)l.output < src->def->outputs.size()) s += "." + src->def->outputs[(size_t)l.output].name;
            links.push_back(std::move(s));
        }
        inputs[node.def->inputs[p].name] = node.def->inputs[p].multi ? links : links[0];
    }
    if (!inputs.empty()) j["inputs"] = std::move(inputs);
    json params = json::object();
    for (size_t k = 0; k < node.def->params.size(); ++k) {
        const ParamDef& def = node.def->params[k];
        json v = paramToJson(def, node.params[k]);
        if (allParams || v != paramToJson(def, paramDefault(def))) params[def.name] = std::move(v);
    }
    if (!params.empty()) j["params"] = std::move(params);
    if (node.bypass) j["bypass"] = true;
    if (!node.comment.empty()) j["comment"] = node.comment;
    if (graph_.displayNode == node.id) j["display"] = true;
    j["position"] = json::array({std::round(node.x), std::round(node.y)});
    json st = nodeStatus(node);
    if (!st.empty()) j["status"] = std::move(st);
    return j;
}

// ---------------------------------------------------------------- preview

std::shared_ptr<Image> Session::renderPreview(const Node& node, const PreviewOptions& opt, json* info) {
    DataPtr data;
    try {
        data = eval_.cook(node.id, opt.output, opt.frame);
    } catch (const CookError& e) {
        throw CommandError("cook failed at node '" + e.nodeName + "': " + e.what());
    }
    if (!data) throw CommandError("node '" + node.name + "' produced no data");
    if (info) (*info)["type"] = dataTypeName(data->type());
    const int size = std::clamp(opt.size, 16, 2048);

    if (data->type() == DataType::Image) {
        ImageViewOptions vo;
        vo.maxSize = size;
        if (!parseChannelView(opt.channels, vo.channels)) throw CommandError("unknown channels '" + opt.channels + "' (use rgba, rgb, r, g, b or a)");
        vo.tile = std::clamp(opt.tile, 1, 4);
        vo.exposure = opt.exposure;
        if (opt.hasBackground) { // an explicit background replaces the transparency checkerboard
            vo.checker = false;
            vo.under = Vec3(opt.background.x, opt.background.y, opt.background.z);
        }
        const Image& img = static_cast<const Image&>(*data);
        if (info) { (*info)["width"] = img.width; (*info)["height"] = img.height; }
        return renderImagePreview(img, vo);
    }

    Camera cam;
    cam.yaw = opt.yaw;
    cam.pitch = opt.pitch;
    cam.fovY = opt.fov;
    cam.ortho = opt.ortho;
    const bool manual = opt.distance > 0;
    if (manual) {
        cam.distance = opt.distance;
        cam.orthoHeight = opt.distance;
        cam.target = opt.target;
    }
    const Vec4 background = opt.hasBackground ? Vec4(opt.background.x, opt.background.y, opt.background.z, 1.0f) : Vec4(0.10f, 0.10f, 0.12f, 1.0f);

    if (data->type() == DataType::Geometry) {
        const Geometry& geo = static_cast<const Geometry&>(*data);
        GeoRenderOptions ro;
        ro.width = ro.height = size;
        ro.camera = cam;
        ro.autoFrame = !manual;
        if (!parseShadeMode(opt.shading, ro.shading)) throw CommandError("unknown shading '" + opt.shading + "' (use lit, unlit, uv or normals)");
        if (!parseBlendMode(opt.blend, ro.blend)) throw CommandError("unknown blend '" + opt.blend + "' (use opaque, alpha or additive)");
        ro.wireframe = opt.wireframe;
        ro.showGrid = opt.grid;
        ro.background = background;
        ro.supersample = size <= 1024 ? 2 : 1;
        ImagePtr tex;
        if (!opt.textureNode.empty()) {
            const Node& tn = graph_.resolve(opt.textureNode);
            DataPtr td;
            try {
                td = eval_.cook(tn.id, 0, opt.frame);
            } catch (const CookError& e) {
                throw CommandError("cook failed at node '" + e.nodeName + "': " + e.what());
            }
            if (!td || td->type() != DataType::Image) throw CommandError("texture node '" + tn.name + "' does not output an image");
            tex = std::static_pointer_cast<const Image>(td);
            if (opt.textureAlphaFromLuminance) {
                // Greyscale masks carry their opacity in RGB: show them the way an alpha/additive
                // material that reads the mask as opacity would.
                auto masked = std::make_shared<Image>(*tex);
                for (size_t k = 0; k < masked->pixelCount(); ++k) {
                    float* px = &masked->data[k * 4];
                    px[3] *= std::clamp(0.2126f * px[0] + 0.7152f * px[1] + 0.0722f * px[2], 0.0f, 1.0f);
                }
                tex = masked;
            }
            ro.texture = tex.get();
        }
        if (info && geo.pointCount() > 0) {
            const BBox b = geo.bounds();
            (*info)["bounds"] = {{"min", vec3Json(b.min)}, {"max", vec3Json(b.max)}};
        }
        return renderGeometry(geo, ro);
    }

    const Volume& vol = static_cast<const Volume&>(*data);
    if (vol.components != 1) {
        // Vector fields are shown as their magnitude.
        Volume mag(vol.nx, vol.ny, vol.nz, 1, vol.bmin, vol.bmax);
        const size_t n = vol.voxelCount();
        float peak = 1e-6f;
        for (size_t k = 0; k < n; ++k) {
            const float* p = &vol.data[k * (size_t)vol.components];
            mag.data[k] = std::sqrt(p[0] * p[0] + p[1] * p[1] + p[2] * p[2]);
            peak = std::max(peak, mag.data[k]);
        }
        for (float& v : mag.data) v /= peak;
        if (info) (*info)["note"] = "vector volume shown as normalised magnitude";
        VolumeRenderOptions ro;
        ro.width = ro.height = size;
        ro.camera = cam;
        ro.autoFrame = !manual;
        ro.densityScale = opt.densityScale * 0.5f;
        ro.background = background;
        return renderVolume(mag, ro);
    }
    VolumeRenderOptions ro;
    ro.width = ro.height = size;
    ro.camera = cam;
    ro.autoFrame = !manual;
    ro.densityScale = opt.densityScale;
    ro.background = background;
    return renderVolume(vol, ro);
}

// ---------------------------------------------------------------- export

json Session::exportAssets(const std::vector<std::string>& nodes, const std::string& directory, double frame,
                           const std::function<void(float, const std::string&)>& progress) {
    std::vector<const Node*> targets;
    if (nodes.empty()) {
        for (const auto& n : graph_.nodes())
            if (n->def->exportFn && !n->bypass) targets.push_back(n.get());
        if (targets.empty()) throw CommandError("the graph has no export nodes: add an out.texture / out.flipbook / out.mesh / out.vat / out.vectorfield / out.pointcache node");
    } else {
        for (const std::string& name : nodes) {
            const Node& n = graph_.resolve(name);
            if (!n.def->exportFn) throw CommandError("node '" + n.name + "' (" + n.def->name + ") is not an export node");
            targets.push_back(&n);
        }
    }
    std::error_code ec;
    fs::path dir = directory.empty() ? fs::path(graph_.settings.exportDir) : fs::path(directory);
    if (dir.is_relative()) dir = fs::path(projectDirectory()) / dir;
    dir = dir.lexically_normal();
    fs::create_directories(dir, ec);
    if (!fs::is_directory(dir, ec)) throw CommandError("cannot create export directory '" + dir.string() + "'");

    ExportSink sink;
    sink.directory = dir.string();
    json exported = json::array();
    for (size_t k = 0; k < targets.size(); ++k) {
        const Node& n = *targets[k];
        const float base = (float)k / (float)targets.size(), span = 1.0f / (float)targets.size();
        sink.progress = [&](float f, const std::string& msg) {
            if (progress) progress(base + span * std::clamp(f, 0.0f, 1.0f), n.name + ": " + msg);
        };
        if (progress) progress(base, n.name);
        const size_t before = sink.files.size();
        try {
            eval_.runExport(n.id, frame, sink);
        } catch (const CookError& e) {
            throw CommandError("export failed at node '" + e.nodeName + "': " + e.what());
        }
        for (size_t f = before; f < sink.files.size(); ++f) {
            json e;
            e["node"] = n.name;
            e["kind"] = sink.files[f].kind;
            e["path"] = sink.files[f].path;
            std::error_code sec;
            e["bytes"] = (uint64_t)fs::file_size(sink.files[f].path, sec);
            exported.push_back(std::move(e));
        }
    }
    json result;
    result["directory"] = dir.string();
    result["files"] = std::move(exported);
    try {
        writeExportPackage(dir.string(), graph_.settings, sink.files);
        result["manifest"] = (dir / "export_manifest.json").string();
        result["import_script"] = (dir / "import_to_unreal.py").string();
        result["next_step"] = "In the Unreal Editor run: py \"" + (dir / "import_to_unreal.py").string() + "\" (Output Log, Cmd mode) to import everything into " + graph_.settings.ueContentPath;
    } catch (const std::exception& e) {
        throw CommandError(std::string("files were exported but the manifest could not be written: ") + e.what());
    }
    if (progress) progress(1.0f, "done");
    return result;
}

// ---------------------------------------------------------------- recipes

std::vector<std::string> Session::applyRecipe(const std::string& name, const std::string& mode, const std::string& prefix, json* info) {
    const RecipeInfo* recipe = nullptr;
    for (const RecipeInfo& r : recipes())
        if (r.name == name) recipe = &r;
    if (!recipe) {
        std::string names;
        for (const RecipeInfo& r : recipes()) names += (names.empty() ? "" : ", ") + r.name;
        throw CommandError("unknown recipe '" + name + "' (available: " + names + ")");
    }
    json j;
    try {
        j = json::parse(recipe->json);
    } catch (const std::exception& e) {
        throw CommandError("recipe '" + name + "' is corrupt: " + e.what());
    }
    std::vector<std::string> created;
    if (mode == "replace") {
        mutate("Apply recipe " + name, [&](Graph& g) {
            g.fromJson(j);
            for (const auto& n : g.nodes()) created.push_back(n->name);
        });
        frame_ = graph_.settings.frameStart;
        return created;
    }
    if (mode != "merge") throw CommandError("mode must be 'merge' or 'replace'");
    Graph src;
    src.fromJson(j);
    mutate("Apply recipe " + name, [&](Graph& g) {
        // Offset the new nodes below the existing graph.
        float maxY = 0, minSrcY = 1e9f;
        bool any = false;
        for (const auto& n : g.nodes()) { maxY = any ? std::max(maxY, n->y) : n->y; any = true; }
        for (const auto& n : src.nodes()) minSrcY = std::min(minSrcY, n->y);
        const float dy = any ? maxY + 140.0f - minSrcY : 0.0f;
        std::unordered_map<NodeId, NodeId> map;
        for (const auto& sn : src.nodes()) {
            Node& n = g.addNode(sn->def->name, prefix.empty() ? sn->name : prefix + sn->name);
            n.params = sn->params;
            n.x = sn->x;
            n.y = sn->y + dy;
            n.bypass = sn->bypass;
            n.comment = sn->comment;
            map[sn->id] = n.id;
            created.push_back(n.name);
        }
        for (const auto& sn : src.nodes())
            for (size_t p = 0; p < sn->inputs.size(); ++p)
                for (const Link& l : sn->inputs[p]) g.connect(map.at(l.node), l.output, map.at(sn->id), (int)p);
        if (src.displayNode && map.count(src.displayNode)) g.displayNode = map[src.displayNode];
        // The recipe's expressions refer to its project globals ($SEED, $RADIUS, ...): bring over the
        // ones the project does not define yet. Existing ones keep the project's value.
        json added = json::object(), kept = json::object();
        for (const auto& [gname, value] : src.settings.globals) {
            const auto it = g.settings.globals.find(gname);
            if (it == g.settings.globals.end()) {
                g.settings.globals[gname] = value;
                added[gname] = value;
            } else if (it->second != value) {
                kept[gname] = {{"project", it->second}, {"recipe", value}};
            }
        }
        if (info) {
            if (!added.empty()) (*info)["globals_added"] = std::move(added);
            if (!kept.empty()) (*info)["globals_kept"] = std::move(kept);
        }
        g.touch();
    });
    return created;
}

// ---------------------------------------------------------------- activity

void Session::log(const std::string& source, const std::string& command, const std::string& summary, bool error) {
    activity_.push_back({nowSeconds() - startTime_, source, command, summary, error});
    while (activity_.size() > 500) activity_.pop_front();
}

} // namespace vfx

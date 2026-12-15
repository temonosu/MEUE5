// geo.load — imports an external mesh (OBJ, glTF/GLB, FBX, PLY, STL), optionally animated or as a
// file sequence. Spec: docs/spec/15-mesh-import.md (REQ-MESHIO-001..016, 020)
#include "core/graph.h"
#include "core/node.h"
#include "nodes/io/mesh_import.h"

#include <cmath>
#include <cstring>
#include <filesystem>
#include <map>
#include <set>

namespace vfx {
namespace {

namespace fs = std::filesystem;
using namespace meshio;

// A file name with a frame token: prefix + number (zero padded to `pad`) + suffix.
struct SeqPattern {
    bool active = false;
    std::string dir, prefix, suffix;
    int pad = 1;
    std::string pathFor(int64_t n) const {
        std::string digits = std::to_string(n < 0 ? -n : n);
        while ((int)digits.size() < pad) digits.insert(digits.begin(), '0');
        if (n < 0) digits.insert(digits.begin(), '-');
        return (fs::path(dir) / (prefix + digits + suffix)).string();
    }
};

// Recognises "$F", "$F2".."$F9" and runs of '#' in the file-name part of the path.
SeqPattern parsePattern(const std::string& absPath) {
    SeqPattern s;
    const fs::path p(absPath);
    const std::string name = p.filename().string();
    for (size_t i = 0; i < name.size(); ++i) {
        if (name[i] == '$' && i + 1 < name.size() && name[i + 1] == 'F') {
            size_t j = i + 2;
            int pad = 1;
            if (j < name.size() && name[j] >= '1' && name[j] <= '9') { pad = name[j] - '0'; ++j; }
            s = {true, p.parent_path().string(), name.substr(0, i), name.substr(j), pad};
            return s;
        }
        if (name[i] == '#') {
            size_t j = i;
            while (j < name.size() && name[j] == '#') ++j;
            s = {true, p.parent_path().string(), name.substr(0, i), name.substr(j), (int)std::min<size_t>(j - i, 9)};
            return s;
        }
    }
    return s;
}

// Files in the directory that match the pattern (any digit count >= 1), by number, with the path that
// is actually read: the scan and the load agree whatever the padding on disk (REQ-MESHIO-011). When
// several names give the same number (seq.2.obj next to seq.0002.obj), the one padded like the token
// wins, otherwise the lexicographically first name.
std::map<int64_t, std::string> scanSequence(const SeqPattern& s) {
    std::map<int64_t, std::string> nums;
    std::error_code ec;
    size_t seen = 0;
    for (fs::directory_iterator it(s.dir.empty() ? "." : s.dir, ec), end; !ec && it != end; it.increment(ec)) {
        if (++seen > 100000) break;
        const std::string n = it->path().filename().string();
        if (n.size() <= s.prefix.size() + s.suffix.size()) continue;
        if (n.compare(0, s.prefix.size(), s.prefix) != 0) continue;
        if (n.compare(n.size() - s.suffix.size(), s.suffix.size(), s.suffix) != 0) continue;
        const std::string mid = n.substr(s.prefix.size(), n.size() - s.prefix.size() - s.suffix.size());
        if (mid.empty() || mid.size() > 9) continue;
        bool digits = true;
        for (char c : mid) digits &= c >= '0' && c <= '9';
        if (!digits) continue;
        const int64_t num = std::stoll(mid);
        const std::string full = (fs::path(s.dir) / n).string();
        auto [slot, inserted] = nums.emplace(num, full);
        if (!inserted) {
            const std::string want = s.pathFor(num);
            if (slot->second != want && (full == want || full < slot->second)) slot->second = full;
        }
    }
    return nums;
}

// Wraps x into [0, len) for loop, folds for pingpong, clamps otherwise.
double wrapTime(double x, double len, int mode) {
    if (!(len > 0)) return 0;
    if (mode == 1) { double r = std::fmod(x, len); return r < 0 ? r + len : r; }
    if (mode == 2) {
        double r = std::fmod(x, 2 * len);
        if (r < 0) r += 2 * len;
        return r > len ? 2 * len - r : r;
    }
    return std::clamp(x, 0.0, len);
}

struct LoadState {
    ParsedFilePtr file;
    uint64_t optKey = 0;
    double time = 0;
    size_t clip = 0;
    GeometryPtr geo;
};

std::string absolutePath(const std::string& file) {
    std::error_code ec;
    fs::path path(file);
    if (path.is_relative()) path = fs::absolute(path, ec); // relative to the current directory, like img.load
    return path.lexically_normal().string();
}

// 'frame' was given explicitly (an expression or a link to a container parameter): it decides the time.
bool frameExplicit(const Node& n) {
    const ParamValue& f = n.param("frame");
    return f.hasExpr() || !f.link.empty();
}

// NodeTypeDef::timeDependent (REQ-EVAL-012, REQ-MESHIO-010): with follow_frame on and no explicit
// 'frame', animated files and file sequences play at the project frame, so the node is time
// dependent; static files are not. Must agree with cookLoad: whenever the cook reads the project
// frame this returns true (values it cannot know here, such as linked parameters, count as "maybe").
bool loadTimeDependent(const Node& n) {
    const ParamValue& follow = n.param("follow_frame");
    if (follow.link.empty() && !follow.hasExpr() && follow.v[0] == 0) return false;
    if (frameExplicit(n)) return false;
    const ParamValue& file = n.param("file");
    if (!file.link.empty()) return true;
    if (file.s.empty()) return false;
    const std::string abs = absolutePath(file.s);
    if (parsePattern(abs).active) return true;
    return loadParsedFile(abs)->animated(); // shared parse cache: the cook reuses it; errors count as false
}

void cookLoad(CookContext& ctx) {
    const std::string& file = ctx.s("file");
    if (file.empty()) ctx.fail("no file set: choose a mesh file (.obj, .gltf, .glb, .fbx, .ply or .stl)");
    std::error_code ec;
    std::string abs = absolutePath(file);

    const double fps = ctx.fps() > 0 ? ctx.fps() : 30.0;
    const bool explicitFrame = frameExplicit(ctx.node());
    // Animated files and sequences follow the project frame unless 'frame' is given or follow_frame is off.
    const bool followProject = ctx.b("follow_frame") && !explicitFrame;
    const double frameValue = followProject ? ctx.frame() : (double)ctx.f("frame");
    const double localFrames = (frameValue - (double)ctx.f("start_frame")) * (double)ctx.f("speed") + (double)ctx.f("offset");
    const int loopMode = ctx.menu("loop");
    const bool frameAnimated = explicitFrame || followProject;

    // File sequences.
    int64_t seqNumber = -1;
    const SeqPattern seq = parsePattern(abs);
    if (seq.active) {
        const std::map<int64_t, std::string> nums = scanSequence(seq);
        if (nums.empty())
            ctx.fail("no files match the sequence pattern '" + abs + "' (frame tokens: $F, $F4, ####); check the directory and the name around the token");
        const int64_t lo = nums.begin()->first, hi = nums.rbegin()->first;
        const double len = (double)(hi - lo + 1);
        double idx = std::round(localFrames);
        if (loopMode == 0) idx = std::clamp(idx, 0.0, len - 1);
        else if (loopMode == 1) { idx = std::fmod(idx, len); if (idx < 0) idx += len; }
        else {
            const double period = std::max(1.0, 2 * (len - 1));
            double r = std::fmod(idx, period);
            if (r < 0) r += period;
            idx = r > len - 1 ? period - r : r;
        }
        seqNumber = lo + (int64_t)idx;
        if (!nums.count(seqNumber))
            ctx.fail("sequence frame " + std::to_string(seqNumber) + " is missing: '" + seq.pathFor(seqNumber) + "' does not exist (the sequence has " +
                     std::to_string(nums.size()) + " files numbered " + std::to_string(lo) + ".." + std::to_string(hi) + ")");
        abs = nums.at(seqNumber);
        if (!frameAnimated) ctx.warn("'file' is a file sequence but follow_frame is off and 'frame' is a constant: the import is frozen; turn follow_frame on or set frame to $F to play the sequence");
    }

    if (!fs::exists(abs, ec)) ctx.fail("cannot read mesh '" + file + "': file does not exist (resolved to '" + abs + "')");
    ParsedFilePtr parsed;
    try {
        parsed = loadParsedFile(abs);
    } catch (const ImportError& e) {
        ctx.fail("cannot read mesh '" + abs + "': " + e.what());
    } catch (const std::exception& e) {
        ctx.fail("cannot read mesh '" + abs + "': " + e.what());
    }

    BuildOptions opt;
    opt.weld = ctx.b("weld");
    opt.triangulate = ctx.b("triangulate");
    opt.pointsOnly = ctx.b("points_only");
    opt.singlePiece = ctx.menuIs("pieces", "single");
    opt.objects = ctx.s("objects");
    opt.scale = ctx.f("scale");
    if (!(opt.scale > 0) || !std::isfinite(opt.scale)) ctx.fail("scale must be a positive number");
    const std::string upAxis = ctx.s("up_axis");
    if (parsed->axisFromFile) {
        if (upAxis != "auto") ctx.warn("up_axis is ignored for FBX files: their axes and units are read from the file");
        opt.zUp = false;
    } else {
        opt.zUp = upAxis == "z" || (upAxis == "auto" && parsed->zUpDefault);
    }

    // Animation clip and time.
    size_t clip = 0;
    double time = 0, animLength = 0;
    if (parsed->animated()) {
        const std::string& clipName = ctx.s("clip");
        if (!clipName.empty()) {
            bool found = false;
            for (size_t k = 0; k < parsed->clips.size(); ++k)
                if (parsed->clips[k].name == clipName) { clip = k; found = true; break; }
            if (!found) {
                std::string names;
                for (const ClipInfo& c : parsed->clips) names += (names.empty() ? "" : ", ") + ("'" + c.name + "'");
                ctx.fail("the file has no animation named '" + clipName + "' (available: " + names + ")");
            }
        }
        const ClipInfo& ci = parsed->clips[clip];
        animLength = ci.end - ci.start;
        time = ci.start + wrapTime(localFrames / fps, animLength, loopMode);
        if (!frameAnimated && !seq.active && animLength > 0)
            ctx.warn("the file is animated ('" + ci.name + "', " + std::to_string(animLength) + " s) but follow_frame is off and 'frame' is a constant: the import is frozen; turn follow_frame on or set frame to $F to play it");
    } else if (!ctx.s("clip").empty()) {
        ctx.warn("the file has no animation; 'clip' is ignored");
    }

    // Per-node memo: the same file, options and time give the same geometry.
    uint64_t optKey = 1469598103934665603ull;
    auto mix = [&](uint64_t v) { optKey = (optKey ^ v) * 1099511628211ull; };
    mix(opt.weld); mix(opt.triangulate); mix(opt.pointsOnly); mix(opt.singlePiece); mix(opt.zUp);
    uint32_t sb; std::memcpy(&sb, &opt.scale, 4); mix(sb);
    for (char c : opt.objects) mix((uint8_t)c);
    for (char c : abs) mix((uint8_t)c);
    auto& slot = ctx.state();
    auto state = std::static_pointer_cast<LoadState>(slot);
    if (state && state->file == parsed && state->optKey == optKey && state->clip == clip && state->time == time && state->geo) {
        ctx.setOutput(state->geo);
        return;
    }

    int matched = 0;
    std::shared_ptr<Geometry> g;
    try {
        auto layout = parsed->layout(opt.weld);
        if (parsed->animated()) {
            const ImportedMesh m = parsed->evaluate(clip, time);
            g = buildGeometry(m, *layout, opt, &matched);
        } else {
            g = buildGeometry(parsed->rest, *layout, opt, &matched);
        }
    } catch (const ImportError& e) {
        ctx.fail("cannot import mesh '" + abs + "': " + e.what());
    } catch (const std::bad_alloc&) {
        ctx.fail("out of memory while importing mesh '" + abs + "'");
    }
    if (!opt.objects.empty() && matched == 0) {
        std::string names;
        for (size_t k = 0; k < parsed->rest.objects.size() && k < 20; ++k) names += (k ? ", " : "") + parsed->rest.objects[k].name;
        ctx.warn("no object matches '" + opt.objects + "' (objects in the file: " + names + ")");
    }
    g->detail.addString("source_file").s[0] = abs;
    g->detail.addString("source_format").s[0] = parsed->format;
    g->detail.addFloat("anim_length", 1, 0.0f).f[0] = (float)animLength;
    g->detail.addInt("sequence_frame", -1).i[0] = (int32_t)seqNumber;

    auto st = std::make_shared<LoadState>();
    st->file = parsed;
    st->optKey = optKey;
    st->time = time;
    st->clip = clip;
    st->geo = g;
    slot = st;
    ctx.setOutput(g);
}

NodeTypeDef makeLoad() {
    NodeTypeDef d;
    d.name = "geo.load";
    d.label = "Load Mesh";
    d.category = "Geometry/Import";
    d.description =
        "Imports an external mesh file: OBJ, glTF 2.0 (.gltf/.glb), FBX (binary and ASCII), PLY (meshes and point clouds) or STL. "
        "Positions are welded so imported meshes subdivide and smooth like native ones; writes N, uv, uv2, Cd/Alpha, prim name/material "
        "and a piece number per object. glTF and FBX animation (node transforms, skinning, blend shapes) and file sequences "
        "(mesh.$F4.obj or mesh.####.obj) follow the project frame automatically; static files are not time dependent.";
    d.outputs = {geoOut()};
    d.params = {
        P::File("file").tip("Mesh file (.obj .gltf .glb .fbx .ply .stl). Relative paths resolve against the current directory, like img.load. "
                            "A frame token ($F, $F4 = 4-digit zero padded, or ####) loads one file of a numbered sequence per frame."),
        P::String("objects").tip("Objects to keep, by name: space-separated patterns with * and ? wildcards; prefix ^ to exclude. Empty keeps all."),
        P::Menu("pieces", {"per_object", "single"}, 0).tip("per_object: int 'piece' = object number (for explode, rigid bodies, VAT); single: all objects form piece 0."),
        P::Bool("weld", true).tip("Merge vertices with identical positions within an object so shared edges are connected (needed for subdivision and smoothing)."),
        P::Bool("triangulate", false).tip("Split every polygon into triangles."),
        P::Bool("points_only", false).tip("Discard polygons and keep only the (welded) points, e.g. to scatter copies on a scanned point cloud."),
        P::Menu("up_axis", {"auto", "y", "z"}, 0).tip("Up axis of the file's data. auto: Y-up for OBJ/glTF/PLY, Z-up for STL; FBX always uses the axes stored in the file. "
                                                       "z converts (x, y, z) to (x, z, -y)."),
        P::Float("scale", 1.0).hardRange(1e-6, 1e6).range(0.001, 100).tip("Uniform scale applied after the axis conversion (0.01 for files authored in centimetres)."),
        P::Bool("follow_frame", true).tip("Animated files and file sequences play at the project frame (like frame = $F) unless 'frame' has an "
                                          "expression. Off: 'frame' picks the time and a constant freezes the import. Static files never recook per frame."),
        P::Float("frame", 0.0).range(0, 240).tip("Frame at which to evaluate the animation or pick the sequence file when follow_frame is off "
                                                 "(a constant freezes the import). An expression (e.g. $F * 0.5) always decides the time."),
        P::Float("start_frame", 0.0).range(0, 240).tip("Project frame at which the file's animation (or the first sequence file) starts."),
        P::Float("offset", 0.0).range(-240, 240).tip("Frames added to the local time (skips into the animation or sequence)."),
        P::Float("speed", 1.0).hardRange(-100, 100).range(0, 4).tip("Playback speed multiplier (2 = twice as fast, negative plays backwards)."),
        P::Menu("loop", {"clamp", "loop", "pingpong"}, 0).tip("Outside the animation or sequence range: hold the end (clamp), repeat (loop) or play back and forth (pingpong)."),
        P::String("clip").tip("Animation to play: glTF animation name or FBX animation stack name. Empty plays the first one."),
    };
    d.time = TimeBehavior::Independent; // time dependence through the 'frame' expression or loadTimeDependent
    d.timeDependent = loadTimeDependent;
    d.cook = cookLoad;
    return d;
}
VFX_REGISTER_NODE(makeLoad);

} // namespace
} // namespace vfx

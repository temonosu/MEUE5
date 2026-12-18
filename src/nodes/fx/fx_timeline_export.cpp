// out.effect `timeline`. Spec: docs/spec/28-timeline.md §4, §5 (REQ-TL-010..018)
#include "nodes/fx/fx_timeline_export.h"

#include "core/graph.h"
#include "core/hash.h"
#include "core/image_io.h"
#include "core/ribbon.h"
#include "core/timeline.h"
#include "export/export.h"
#include "render/render.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <numeric>
#include <set>

namespace vfx::fxtl {
namespace {

constexpr double kPiD = 3.14159265358979323846;
constexpr double kDeg = 180.0 / kPiD;
constexpr double kSensorW = 36.0, kSensorH = 20.25; // mm, 16:9
constexpr int kMaxSpriteActors = 16;
// Key tolerances (docs/spec/28-timeline.md §4.2)
constexpr double kTolLocationCm = 0.1, kTolRotationDeg = 0.05, kTolScale = 0.001, kTolFocalMm = 0.005, kTolSeconds = 0.0005, kTolCurve = 0.002;

std::string sanitize(const std::string& s) {
    std::string out;
    for (unsigned char c : s) out += (std::isalnum(c) || c == '_' || c == '-') ? (char)c : '_';
    return out.empty() ? std::string("Unnamed") : out;
}
double roundTo(double v, int decimals) {
    if (!std::isfinite(v)) return 0.0;
    const double k = std::pow(10.0, decimals), r = std::round(v * k) / k;
    return r == 0.0 ? 0.0 : r; // no -0
}
json frameJson(double f) {
    const double r = roundTo(f, 4);
    return r == std::floor(r) && std::abs(r) < 1e15 ? json((int64_t)r) : json(r);
}
std::string num(double v) {
    char b[48];
    std::snprintf(b, sizeof(b), "%.10g", v);
    return b;
}
bool finite3(Vec3 v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }
// Internal (x, y, z) Y-up -> Unreal (x, z, y) Z-up.
Vec3 S(Vec3 v) { return {v.x, v.z, v.y}; }

// ------------------------------------------------------------------------------------------------ keys

// Samples of one quantity: `dim` numbers per time.
struct Track {
    size_t dim = 1;
    std::vector<double> t, v;
    void add(double time, std::initializer_list<double> vals) {
        t.push_back(time);
        v.insert(v.end(), vals.begin(), vals.end());
    }
    double peak() const {
        double p = 0;
        for (double x : v)
            if (std::isfinite(x)) p = std::max(p, std::abs(x));
        return p;
    }
    bool constantAt(std::initializer_list<double> vals) const {
        size_t c = 0;
        for (double x : v)
            if (std::abs(x - *(vals.begin() + (std::ptrdiff_t)(c++ % dim))) > 1e-6) return false;
        return true;
    }
};

// {"frames", "values"}: the reduced keys. Values are rounded first, so the error bound holds for the numbers written.
json keysJson(const Track& in, double tol, int decimals) {
    std::vector<double> v(in.v.size());
    for (size_t i = 0; i < v.size(); ++i) v[i] = roundTo(in.v[i], decimals);
    json frames = json::array(), values = json::array();
    for (size_t i : reduceKeys(in.t, v, in.dim, std::vector<double>(in.dim, tol))) {
        frames.push_back(frameJson(in.t[i]));
        if (in.dim == 1) {
            values.push_back(v[i]);
        } else {
            json a = json::array();
            for (size_t c = 0; c < in.dim; ++c) a.push_back(v[i * in.dim + c]);
            values.push_back(std::move(a));
        }
    }
    return {{"frames", std::move(frames)}, {"values", std::move(values)}};
}
json constantKey(double frame, double value) { return {{"frames", json::array({frameJson(frame)})}, {"values", json::array({value})}}; }
double scaleTolerance(const Track& t) { return std::max(kTolScale, 0.001 * t.peak()); }
double curveTolerance(const Track& t) { return std::max(1e-4, kTolCurve * t.peak()); }

// ------------------------------------------------------------------------------------------------ transforms

// Unreal rotator (degrees) of the rotation whose axes are X, Y, Z (TMatrix::Rotator, UnrealMath.cpp).
std::array<double, 3> rotatorFromAxes(Vec3 X, Vec3 Y, Vec3 Z) {
    auto clean = [](Vec3 v) { // rounding noise would flip atan2 by 180 degrees at the poles
        for (int i = 0; i < 3; ++i)
            if (std::abs(v[i]) < 1e-6f) v[i] = 0.0f;
        return v;
    };
    X = clean(X);
    Y = clean(Y);
    Z = clean(Z);
    const double pitch = std::atan2((double)X.z, std::sqrt((double)X.x * X.x + (double)X.y * X.y));
    const double yaw = std::atan2((double)X.y, (double)X.x);
    const double sx = -std::sin(yaw), sy = std::cos(yaw);
    const double roll = std::atan2(Z.x * sx + Z.y * sy, Y.x * sx + Y.y * sy);
    return {pitch * kDeg, yaw * kDeg, roll * kDeg};
}

// One sample of an actor's transform in Unreal space.
struct Pose {
    double frame = 0;
    Vec3 location{0};                    // cm
    std::array<double, 3> rotation{0, 0, 0}; // pitch, yaw, roll
    bool hasRotation = false;            // false: a collapsed axis, the rotation of a neighbouring sample is used
    Vec3 scale{0, 0, 0};
    bool sheared = false;
};

// Location / rotation / scale of the matrix whose columns are the given Unreal axes (with their lengths). A mirrored
// matrix gets a negative X scale.
Pose poseFromAxes(Vec3 location, Vec3 X, Vec3 Y, Vec3 Z) {
    Pose p;
    p.location = location;
    const float lx = length(X), ly = length(Y), lz = length(Z);
    p.scale = {std::isfinite(lx) ? lx : 0.0f, std::isfinite(ly) ? ly : 0.0f, std::isfinite(lz) ? lz : 0.0f};
    const float big = std::max(p.scale.x, std::max(p.scale.y, p.scale.z));
    const float eps = std::max(1e-9f, big * 1e-5f);
    const int flat = (p.scale.x <= eps) + (p.scale.y <= eps) + (p.scale.z <= eps);
    if (flat > 1) return p;
    Vec3 x = p.scale.x > eps ? X / lx : Vec3(0), y = p.scale.y > eps ? Y / ly : Vec3(0), z = p.scale.z > eps ? Z / lz : Vec3(0);
    if (p.scale.x <= eps) x = normalize(cross(y, z));
    if (p.scale.y <= eps) y = normalize(cross(z, x));
    if (p.scale.z <= eps) z = normalize(cross(x, y));
    if (dot(cross(x, y), z) < 0) {
        x = -x;
        p.scale.x = -p.scale.x;
    }
    p.sheared = std::abs(dot(x, y)) > 1e-3f || std::abs(dot(x, z)) > 1e-3f || std::abs(dot(y, z)) > 1e-3f;
    y = normalize(y - x * dot(x, y));
    z = cross(x, y);
    p.rotation = rotatorFromAxes(x, y, z);
    p.hasRotation = true;
    return p;
}
// The transform of a mesh whose Unreal vertices are S(p) x 100: p' = M p.
Pose poseFromMatrix(const Mat4& M) {
    return poseFromAxes(S(M.transformPoint(Vec3(0))) * 100.0f, S(M.transformDir(Vec3(1, 0, 0))), S(M.transformDir(Vec3(0, 0, 1))),
                        S(M.transformDir(Vec3(0, 1, 0))));
}

// The equivalent rotator nearest to the previous key, so that interpolated angles take the short way.
std::array<double, 3> nearestRotator(const std::array<double, 3>& prev, const std::array<double, 3>& r) {
    auto wrapTo = [&](std::array<double, 3> a) {
        for (size_t i = 0; i < 3; ++i) a[i] += 360.0 * std::round((prev[i] - a[i]) / 360.0);
        return a;
    };
    auto dist = [&](const std::array<double, 3>& a) { return std::abs(a[0] - prev[0]) + std::abs(a[1] - prev[1]) + std::abs(a[2] - prev[2]); };
    const std::array<double, 3> a = wrapTo(r), b = wrapTo({180.0 - r[0], r[1] + 180.0, r[2] + 180.0});
    return dist(b) + 1e-6 < dist(a) ? b : a;
}
// Fills missing rotations from the neighbours and makes the angles continuous.
void finishRotations(std::vector<Pose>& poses) {
    for (size_t i = 0; i < poses.size(); ++i) {
        if (poses[i].hasRotation) continue;
        size_t from = poses.size();
        for (size_t k = i; k-- > 0 && from == poses.size();)
            if (poses[k].hasRotation) from = k;
        for (size_t k = i + 1; k < poses.size() && from == poses.size(); ++k)
            if (poses[k].hasRotation) from = k;
        if (from < poses.size()) poses[i].rotation = poses[from].rotation;
        poses[i].hasRotation = from < poses.size();
    }
    for (size_t i = 1; i < poses.size(); ++i) poses[i].rotation = nearestRotator(poses[i - 1].rotation, poses[i].rotation);
}
void transformKeys(json& out, std::vector<Pose> poses) {
    finishRotations(poses);
    Track loc, rot, scl;
    loc.dim = rot.dim = scl.dim = 3;
    for (const Pose& p : poses) {
        loc.add(p.frame, {p.location.x, p.location.y, p.location.z});
        rot.add(p.frame, {p.rotation[0], p.rotation[1], p.rotation[2]});
        scl.add(p.frame, {p.scale.x, p.scale.y, p.scale.z});
    }
    out["location"] = keysJson(loc, kTolLocationCm, 3);
    out["rotation"] = keysJson(rot, kTolRotationDeg, 4);
    out["scale"] = keysJson(scl, scaleTolerance(scl), 6);
}

// ------------------------------------------------------------------------------------------------ view

struct View {
    Vec3 pos{0, 0, 1}, fwd{0, 0, -1}, right{1, 0, 0}, up{0, 1, 0};
    double fovY = 40;
    bool valid = false; // an fx.scene camera
};
View viewOf(const Camera& cam, bool valid) {
    View v;
    v.pos = cam.position();
    v.fwd = normalize(cam.target - v.pos);
    v.right = normalize(cross(v.fwd, Vec3(0, 1, 0)));
    if (length(v.right) < 1e-6f) v.right = normalize(cross(v.fwd, Vec3(0, 0, 1)));
    v.up = cross(v.right, v.fwd);
    v.fovY = std::clamp((double)cam.fovY, 1.0, 170.0);
    v.valid = valid;
    return v;
}

const Attribute* pointFloats(const Geometry& g, const char* name, int tuple) {
    const Attribute* a = g.points.find(name);
    return a && a->type == AttribType::Float && !a->f.empty() && a->tupleSize >= tuple ? a : nullptr;
}

uint64_t geometryHash(const Geometry& g) {
    Hasher h;
    h.u64(g.pointCount()).u64(g.primCount());
    for (size_t i = 0; i < g.pointCount(); ++i) {
        const Vec3 p = g.P(i);
        h.bytes(&p.x, sizeof(float)).bytes(&p.y, sizeof(float)).bytes(&p.z, sizeof(float));
    }
    for (const char* name : {"uv", "Cd", "Alpha", "N"})
        if (const Attribute* a = g.points.find(name); a && !a->f.empty()) h.str(name).bytes(a->f.data(), a->f.size() * sizeof(float));
    return h.value();
}

// ------------------------------------------------------------------------------------------------ layers

struct SpriteSample {
    Pose pose;
    Vec4 color{1, 1, 1, 1};
};
// A ribbon item expanded for the preview camera: the corners of every strip, world space.
struct RibbonSample {
    double frame = 0;
    Vec3 start{0}, end{0}, side{1, 0, 0}; // centre line ends and width direction
    float width = 0;                      // widest point
    double weight = 0;                    // area x alpha: how much of the picture it covers
    Mat4 transform;
};

struct Layer {
    std::string name;
    SceneItemKind kind = SceneItemKind::Mesh;
    std::vector<double> t;      // sampled frames
    std::vector<int> si;        // sample numbers (gaps = the layer was hidden)
    std::vector<double> seenT;  // the samples that show something: particle layers without a particle do not count
    std::vector<int> seenSi;
    std::vector<double> age;    // seconds
    std::vector<Pose> poses;    // meshes and decals
    GeometryPtr geometry;       // meshes: of the first sample
    uint64_t geoHash = 0;
    bool animated = false;      // the geometry changes between samples
    std::vector<std::vector<SpriteSample>> sprites; // per sprite index
    size_t spriteMax = 0;
    bool spriteFramesDiffer = false;
    bool viewFacing = false;    // oriented by the preview camera
    // ribbons
    std::vector<RibbonSample> ribbons;
    std::vector<RibbonStrip> bestStrips; // world space, at the sample with the largest weight
    size_t best = 0;
    bool straight = true;
    std::vector<std::array<Vec3, 4>> corners; // a0, b0, a_last, b_last of the first strip (straight ribbons)
};

struct LightLayer {
    std::string name;
    SceneLight first;
    std::vector<double> t;
    std::vector<int> si;
    std::vector<SceneLight> l;
};

double stripWeight(const std::vector<RibbonStrip>& strips) {
    double w = 0;
    for (const RibbonStrip& s : strips)
        for (size_t i = 0; i + 1 < s.a.size(); ++i) {
            const Vec3 d1 = s.b[i + 1].p - s.a[i].p, d2 = s.a[i + 1].p - s.b[i].p;
            const double area = 0.5 * length(cross(d1, d2));
            const double al = 0.25 * (s.a[i].col.w + s.b[i].col.w + s.a[i + 1].col.w + s.b[i + 1].col.w);
            if (std::isfinite(area) && std::isfinite(al)) w += area * std::max(0.0, al);
        }
    return w;
}

// Quads of the strips as a mesh: `point` maps a corner, `normal` its normal.
template <class P, class N>
std::shared_ptr<Geometry> stripsToMesh(const std::vector<RibbonStrip>& strips, P&& point, N&& normal) {
    auto g = std::make_shared<Geometry>();
    Attribute &n = g->points.addFloat("N", 3), &uv = g->points.addFloat("uv", 2), &cd = g->points.addFloat("Cd", 3, 1.0f), &al = g->points.addFloat("Alpha", 1, 1.0f);
    for (const RibbonStrip& s : strips) {
        const size_t c = s.a.size();
        if (c < 2) continue;
        const int first = g->addPoints(2 * c);
        for (size_t i = 0; i < c; ++i)
            for (int k = 0; k < 2; ++k) {
                const RibbonVertex& rv = k == 0 ? s.a[i] : s.b[i];
                const size_t p = (size_t)first + 2 * i + (size_t)k;
                g->setP(p, point(rv.p));
                n.setVec3(p, normalize(normal(rv.n)));
                uv.setVec2(p, rv.uv);
                cd.setVec3(p, rv.col.xyz());
                al.setFloat(p, rv.col.w);
            }
        for (size_t i = 0; i + 1 < c; ++i) {
            const int a0 = first + 2 * (int)i;
            g->addQuad(a0, a0 + 1, a0 + 3, a0 + 2);
        }
    }
    return g;
}

// The frame of a straight ribbon: internal axes T (along), Nn (normal) and W (across) of one sample.
struct BeamFrame {
    Vec3 T{1, 0, 0}, N{0, 1, 0}, W{0, 0, 1};
    float len = 0, width = 0;
    bool ok = false;
};
BeamFrame beamFrame(const RibbonSample& r) {
    BeamFrame f;
    f.len = length(r.end - r.start);
    f.width = r.width;
    if (!(f.len > 1e-6f) || !(f.width > 1e-9f)) return f;
    f.T = (r.end - r.start) / f.len;
    const Vec3 w = r.side - f.T * dot(r.side, f.T);
    if (length(w) < 1e-6f) return f;
    f.W = normalize(w);
    f.N = -cross(f.T, f.W); // Unreal's Z = X x Y in its own (mirrored) space
    f.ok = true;
    return f;
}

json spansJson(const std::vector<double>& t, const std::vector<int>& si, double step) {
    json spans = json::array();
    for (size_t i = 0; i < t.size();) {
        size_t k = i;
        while (k + 1 < t.size() && si[k + 1] == si[k] + 1) ++k;
        spans.push_back(json::array({frameJson(t[i]), frameJson(t[k] + step)}));
        i = k + 1;
    }
    return spans;
}

// 29.97 -> 30000 / 1001, whole rates as they are, anything else to a thousandth.
std::pair<int, int> frameRate(double fps) {
    if (std::abs(fps - std::round(fps)) < 1e-6) return {(int)std::lround(fps), 1};
    const double ntsc = std::round(fps);
    if (ntsc >= 1 && std::abs(fps - ntsc * 1000.0 / 1001.0) < 0.01) return {(int)ntsc * 1000, 1001};
    const int n = (int)std::lround(std::clamp(fps, 0.001, 1e6) * 1000.0), g = std::gcd(std::max(1, n), 1000);
    return {std::max(1, n) / g, 1000 / g};
}

// ------------------------------------------------------------------------------------------------ text files

std::string csvField(const std::string& s) {
    if (s.find_first_of(",\"\r\n") == std::string::npos) return s;
    std::string out = "\"";
    for (char c : s) out += c == '"' ? std::string("\"\"") : std::string(1, c);
    return out + "\"";
}
// Row name of a marker in the Unreal curve table. The importer turns these characters into '_' (UCurveTable::MakeValidName) and
// compares row names without case, so the same is done here and a clash gets a number. "None" would be the null name.
std::string tableRowName(const std::string& name, std::set<std::string>& used) {
    std::string row = name;
    for (char& c : row)
        if (c == '"' || c == '\'' || c == ' ' || c == ',' || c == '\n' || c == '\r' || c == '\t') c = '_';
    const auto lower = [](std::string s) {
        for (char& c : s) c = (char)std::tolower((unsigned char)c);
        return s;
    };
    if (row.empty() || lower(row) == "none") row += "_marker"; // FName "None" is the null name: Evaluate Curve Table Row never finds that row
    const std::string base = row;
    for (int n = 2; !used.insert(lower(row)).second; ++n) row = base + "_" + std::to_string(n);
    return row;
}
std::string xmlText(const std::string& s) {
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (s.compare(i, 3, "\xEF\xBF\xBE") == 0 || s.compare(i, 3, "\xEF\xBF\xBF") == 0) { // U+FFFE / U+FFFF are not XML characters
            i += 2;
            continue;
        }
        switch (c) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '"': out += "&quot;"; break;
            default: out += (unsigned char)c < 0x20 ? ' ' : c;
        }
    }
    return out;
}
// Width of UTF-8 text in Latin letters: East Asian letters and emoji are about 1.8 of them wide.
double letterWidth(const std::string& s, size_t i) {
    const unsigned char c = (unsigned char)s[i], d = i + 1 < s.size() ? (unsigned char)s[i + 1] : 0;
    if ((c & 0xC0) == 0x80) return 0; // inside a code point
    return c >= 0xE3 || (c == 0xE1 && d >= 0x84 && d < 0x88) ? 1.8 : 1.0; // U+3000 and up, Hangul Jamo
}
double textWidth(const std::string& s) {
    double w = 0;
    for (size_t i = 0; i < s.size(); ++i) w += letterWidth(s, i);
    return w;
}
std::string shorten(const std::string& s, double max) {
    if (textWidth(s) <= max) return s;
    double w = 1; // the ellipsis
    size_t i = 0;
    for (; i < s.size(); ++i) {
        const double g = letterWidth(s, i);
        if (g > 0 && w + g > max) break;
        w += g;
    }
    return s.substr(0, i) + "\xE2\x80\xA6";
}
// 1-2-5 step that puts at most `most` ticks on the range.
double niceStep(double range, int most, double smallest) {
    double s = smallest;
    for (int k = 0; range / s > most && k < 60; ++k) s = k % 3 == 0 ? s * 2 : k % 3 == 1 ? s * 2.5 : s * 2;
    return s;
}

struct ChartRow {
    std::string name, type, color;
    json spans;
    double first = 0, last = 0; // frames shown in the label
};
struct Chart {
    std::string title;
    double start = 0, end = 1, fps = 30; // end exclusive
    std::vector<ChartRow> rows;
    json markers;
};

// One hue per kind of layer, fixed (steps validated for the dark panel); every row also names its type.
const char* typeColor(const std::string& type) {
    if (type == "sprite") return "#338ced";
    if (type == "mesh") return "#e76624";
    if (type == "ribbon" || type == "beam") return "#00a888";
    if (type == "particles") return "#e24d8b";
    if (type == "decal") return "#0aac23";
    if (type == "volume") return "#9887ef";
    return "#d28e05"; // lights
}

std::string svgChart(const Chart& c) {
    const double W = 1100, left = 264, right = W - 74, rowH = 20, barH = 12;
    const double span = std::max(1e-6, c.end - c.start);
    const auto X = [&](double f) { return left + (f - c.start) / span * (right - left); };
    const auto n1 = [](double v) {
        char b[32];
        std::snprintf(b, sizeof(b), "%.1f", v);
        return std::string(b);
    };
    // Marker names in as many lines as needed to keep them apart.
    struct Label {
        std::string text;
        double x, w;
        int line;
    };
    std::vector<Label> labels;
    std::vector<double> lineEnd;
    for (const json& m : c.markers) {
        if (!m.value("in_range", true)) continue;
        const double x = X(m["frame"].get<double>());
        Label l{shorten(m["name"].get<std::string>(), 30) + "  " + num(m["frame"].get<double>()), x, 0, 0};
        l.w = 6.4 * textWidth(l.text) + 10;
        const double from = std::min(x, W - 8 - l.w);
        size_t line = 0;
        while (line < lineEnd.size() && lineEnd[line] > from) ++line;
        if (line == lineEnd.size()) lineEnd.push_back(0);
        lineEnd[line] = from + l.w;
        l.x = from;
        l.line = (int)line;
        labels.push_back(std::move(l));
    }
    const double legendY = 44, labelTop = 64, labelH = 15 * (double)lineEnd.size();
    const double axisTop = labelTop + labelH + 14, top = axisTop + 8, bottom = top + rowH * (double)std::max<size_t>(1, c.rows.size()), H = bottom + 40;
    std::string s = "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 " + num(W) + " " + num(H) + "\" width=\"" + num(W) + "\" height=\"" + num(H) +
                    "\" font-family=\"system-ui, 'Segoe UI', 'Hiragino Sans', sans-serif\" font-size=\"11\">\n";
    s += "<title>" + xmlText(c.title) + "</title>\n";
    s += "<rect width=\"" + num(W) + "\" height=\"" + num(H) + "\" rx=\"6\" fill=\"#191919\"/>\n"; // its own background: readable on any page
    s += "<text x=\"16\" y=\"26\" font-size=\"15\" font-weight=\"600\" fill=\"#efefef\">" + xmlText(c.title) + "</text>\n";
    // legend
    double lx = 16;
    std::set<std::string> seen;
    for (const ChartRow& r : c.rows) {
        const std::string label = r.type == "beam" || r.type == "ribbon" ? "ribbon / beam" : r.type.rfind("light", 0) == 0 ? "light" : r.type;
        if (!seen.insert(label).second) continue;
        s += "<rect x=\"" + n1(lx) + "\" y=\"" + n1(legendY - 8) + "\" width=\"10\" height=\"10\" rx=\"2\" fill=\"" + r.color + "\"/><text x=\"" + n1(lx + 15) + "\" y=\"" +
             n1(legendY + 1) + "\" fill=\"#9c9c9c\">" + xmlText(label) + "</text>\n";
        lx += 15 + 6.4 * (double)label.size() + 16;
    }
    // grid and axes: seconds above, frames below
    const double frames = span;
    // Numbers sit on the marker lines: they are written last, with a halo in the panel's colour.
    // Two texts instead of paint-order, which some viewers ignore (the halo would hide the number).
    const auto haloText = [&](double x, double ty, const char* anchor, const std::string& text) {
        const std::string at = "<text x=\"" + n1(x) + "\" y=\"" + n1(ty) + "\" text-anchor=\"" + anchor + "\"";
        return at + " fill=\"#191919\" stroke=\"#191919\" stroke-width=\"4\" aria-hidden=\"true\">" + text + "</text>" + at + " fill=\"#9c9c9c\">" + text + "</text>\n";
    };
    std::string over;
    over += "<text x=\"" + n1(left - 10) + "\" y=\"" + n1(axisTop) + "\" text-anchor=\"end\" fill=\"#9c9c9c\">seconds</text>\n";
    const double ss = niceStep(frames / c.fps, 12, 0.01);
    for (int k = 0; k * ss <= frames / c.fps + 1e-9; ++k)
        over += haloText(X(c.start + k * ss * c.fps), axisTop, "middle", num(roundTo(k * ss, 4)));
    const double fs = niceStep(frames, 12, 1);
    over += "<text x=\"" + n1(left - 10) + "\" y=\"" + n1(bottom + 18) + "\" text-anchor=\"end\" fill=\"#9c9c9c\">frames</text>\n";
    for (double f = std::ceil(c.start / fs) * fs; f <= c.end + 1e-9; f += fs) {
        s += "<line x1=\"" + n1(X(f)) + "\" y1=\"" + n1(top) + "\" x2=\"" + n1(X(f)) + "\" y2=\"" + n1(bottom) + "\" stroke=\"#333333\"/>\n";
        over += haloText(X(f), bottom + 18, "middle", num(f));
    }
    // layers and lights
    double y = top;
    for (const ChartRow& r : c.rows) {
        s += "<text x=\"16\" y=\"" + n1(y + 14) + "\" fill=\"#efefef\">" + xmlText(shorten(r.name, 26)) + "</text><text x=\"" + n1(left - 10) + "\" y=\"" + n1(y + 14) +
             "\" text-anchor=\"end\" fill=\"#9c9c9c\">" + xmlText(r.type) + "</text>\n";
        double x1 = left;
        for (const json& sp : r.spans) {
            const double a = X(sp[0].get<double>()), b = X(sp[1].get<double>());
            x1 = std::max(x1, b);
            s += "<rect class=\"bar\" x=\"" + n1(a) + "\" y=\"" + n1(y + (rowH - barH) / 2) + "\" width=\"" + n1(std::max(1.5, b - a)) + "\" height=\"" + num(barH) +
                 "\" rx=\"3\" fill=\"" + r.color + "\"><title>" + xmlText(r.name) + " (" + xmlText(r.type) + "): frames " + num(sp[0].get<double>()) + " to " +
                 num(sp[1].get<double>()) + "</title></rect>\n";
        }
        over += haloText(x1 + 6, y + 14, "start", num(r.first) + (r.last != r.first ? "\xE2\x80\x93" + num(r.last) : ""));
        y += rowH;
    }
    // markers
    size_t li = 0;
    for (const json& m : c.markers) {
        if (!m.value("in_range", true)) continue;
        const Label& l = labels[li++];
        const double x = X(m["frame"].get<double>());
        const json col = m["color"];
        char hex[16];
        const auto byte = [&](int i) {
            const double v = std::clamp(col[(size_t)i].get<double>(), 0.0, 1.0);
            return (int)std::lround(255.0 * (v <= 0.0031308 ? 12.92 * v : 1.055 * std::pow(v, 1 / 2.4) - 0.055)); // linear -> sRGB
        };
        std::snprintf(hex, sizeof(hex), "#%02x%02x%02x", byte(0), byte(1), byte(2));
        const double ly = labelTop + 15 * l.line;
        const std::string comment = m["comment"].get<std::string>();
        s += "<line class=\"marker\" x1=\"" + n1(x) + "\" y1=\"" + n1(ly - 3) + "\" x2=\"" + n1(x) + "\" y2=\"" + n1(bottom) + "\" stroke=\"" + hex +
             "\" stroke-width=\"1.5\" stroke-dasharray=\"6 4\"><title>" + xmlText(m["name"].get<std::string>() + (comment.empty() ? "" : ": " + comment)) + "</title></line>\n";
        over += "<rect x=\"" + n1(l.x) + "\" y=\"" + n1(ly - 5) + "\" width=\"" + n1(l.w) + "\" height=\"14\" rx=\"2\" fill=\"#191919\"/><circle cx=\"" + n1(l.x + 4) + "\" cy=\"" +
                n1(ly + 2) + "\" r=\"3\" fill=\"" + hex + "\"/><text x=\"" + n1(l.x + 10) + "\" y=\"" + n1(ly + 6) + "\" fill=\"#efefef\">" + xmlText(l.text) + "</text>\n";
    }
    return s + over + "</svg>\n";
}

} // namespace

// ------------------------------------------------------------------------------------------------ exporter

struct TimelineExporter::Impl {
    CookContext& ctx;
    ExportSink& sink;
    std::string fx;
    double start, end, step, fps;
    bool sequence;
    std::vector<SceneMarker> markers;
    bool haveMarkers = false, markersMove = false;
    std::map<int, View> views; // per sample
    std::vector<double> viewFrames;
    bool sceneCamera = false;
    std::vector<Layer> layers;
    std::map<std::string, size_t> layerIndex;
    std::vector<LightLayer> lights;
    std::map<std::string, size_t> lightIndex;
    std::map<uint64_t, std::string> bakedMeshes; // geometry -> asset: layers that share a mesh share the file

    Impl(CookContext& c, ExportSink& s, std::string name, double a, double b, double st, bool seq)
        : ctx(c), sink(s), fx(std::move(name)), start(a), end(b), step(st), fps(std::max(1e-6, c.fps())), sequence(seq) {}

    double seconds(double f) const { return roundTo((f - start) / fps, 6); }
    void write(const std::string& file, const std::string& text, const char* what) {
        const std::string path = (std::filesystem::path(sink.directory) / file).string();
        std::string err;
        if (!writeFileBytes(path, text.data(), text.size(), &err)) ctx.fail("cannot write '" + path + "': " + err + " (check the export directory permissions)");
        sink.add(path, "timeline", {{"name", std::filesystem::path(file).stem().string()}, {"node", ctx.node().name}, {"effect", fx}, {"content", what}});
    }

    void sampleSprites(Layer& L, const SceneItem& it, double f, const View& v);
    void sampleRibbon(Layer& L, const SceneItem& it, double f, const View& v);
    std::string bakeMesh(const Geometry& g, const std::string& layer);
    json meshActor(Layer& L, const json& j);
    json spriteActor(Layer& L, const json& j);
    json decalActor(Layer& L, const json& j);
    json ribbonActor(Layer& L, const json& j);
    json volumeActor(const Layer& L, const json& j);
    json actor(Layer* L, const json& j);
    json curves(const Layer* L, const json& j);
    json lightActor(const LightLayer& L);
    json cameraJson();
};

TimelineExporter::TimelineExporter(CookContext& ctx, ExportSink& sink, std::string fxName, double start, double end, double step, bool sequence)
    : d_(std::make_unique<Impl>(ctx, sink, std::move(fxName), start, end, step, sequence)) {}
TimelineExporter::~TimelineExporter() = default;

void TimelineExporter::frame(const Scene& s, double f, int si) {
    Impl& d = *d_;
    if (!d.haveMarkers) {
        d.markers = s.markers;
        d.haveMarkers = true;
    } else if (!d.markersMove) {
        d.markersMove = s.markers.size() != d.markers.size();
        for (size_t i = 0; i < s.markers.size() && !d.markersMove; ++i)
            d.markersMove = s.markers[i].name != d.markers[i].name || std::abs(s.markers[i].frame - d.markers[i].frame) > 1e-3;
    }
    Camera cam;
    if (s.camera.valid) { // the preview camera without the shake of fx.impact (docs/spec/28-timeline.md §5.4)
        cam.target = s.camera.target;
        cam.yaw = s.camera.yaw;
        cam.pitch = s.camera.pitch;
        cam.distance = s.camera.distance;
        cam.fovY = s.camera.fovY;
        d.sceneCamera = true;
    } else if (d.views.empty()) {
        cam = Camera::framing(sceneRenderBounds(s), cam, (float)(kSensorW / kSensorH));
    }
    d.views[si] = !s.camera.valid && !d.views.empty() ? d.views.begin()->second : viewOf(cam, s.camera.valid);
    d.views[si].valid = s.camera.valid;
    d.viewFrames.push_back(f);
}

void TimelineExporter::Impl::sampleSprites(Layer& L, const SceneItem& it, double f, const View& v) {
    if (!it.geometry) return;
    const Geometry& g = *it.geometry;
    L.spriteMax = std::max(L.spriteMax, g.pointCount());
    L.viewFacing = it.facing != SpriteFacing::Horizontal;
    if (L.spriteMax > (size_t)kMaxSpriteActors) {
        L.sprites.clear();
        return;
    }
    const Attribute *Cd = pointFloats(g, "Cd", 3), *Alpha = pointFloats(g, "Alpha", 1), *pscale = pointFloats(g, "pscale", 1), *vel = pointFloats(g, "v", 3),
                    *rot = pointFloats(g, "spriterot", 1), *fr = pointFloats(g, "frame", 1);
    const Mat4& M = it.transform;
    const float det = std::abs(dot(M.transformDir(Vec3(1, 0, 0)), cross(M.transformDir(Vec3(0, 1, 0)), M.transformDir(Vec3(0, 0, 1)))));
    const float sizeMul = it.sizeScale * (std::isfinite(det) ? std::cbrt(det) : 1.0f);
    const float aspect = std::isfinite(it.aspect) && it.aspect > 0 ? it.aspect : 1.0f;
    L.sprites.resize(std::max(L.sprites.size(), g.pointCount()));
    for (size_t i = 0; i < g.pointCount(); ++i) {
        // The half axes of the quad, as the renderer builds them (render/scene_render.cpp setupSprites).
        const Vec3 c = M.transformPoint(g.P(i));
        const float r = (pscale ? pscale->getFloat(i) : 0.05f) * sizeMul;
        if (!finite3(c) || !std::isfinite(r)) continue;
        const float deg = rot ? rot->getFloat(i) : 0.0f, th = (std::isfinite(deg) ? deg : 0.0f) * kDegToRad, cs = std::cos(th), sn = std::sin(th);
        Vec3 U = v.right * cs + v.up * sn, V = -(v.up * cs - v.right * sn); // unit directions
        float hu = std::max(0.0f, r), hv = hu * aspect;                     // half sizes
        if (it.facing == SpriteFacing::Horizontal) {
            U = Vec3(cs, 0, -sn);
            V = Vec3(sn, 0, cs);
        } else if (it.facing == SpriteFacing::Velocity && vel) {
            const Vec3 w = M.transformDir(vel->getVec3(i)), p = w - v.fwd * dot(w, v.fwd);
            const float len = length(p);
            if (std::isfinite(len) && len > 1e-6f) {
                U = p / len;
                V = -normalize(cross(v.fwd, U));
                hu += 0.5f * std::max(0.0f, it.stretch) * len;
            }
        }
        SpriteSample s;
        // Engine plane: 1 m, u along +X, v along +Y, front +Z = X x Y.
        s.pose = poseFromAxes(S(c) * 100.0f, S(U), S(V), cross(S(U), S(V)));
        s.pose.scale = {2 * hu, 2 * hv, 1};
        s.pose.frame = f;
        if (it.material.useVertexColor) s.color = Vec4(Cd ? Cd->getVec3(i) : Vec3(1), Alpha ? Alpha->getFloat(i) : 1.0f);
        if (fr && std::abs(fr->getFloat(i) - fr->getFloat(0)) > 1e-3f) L.spriteFramesDiffer = true;
        L.sprites[i].push_back(s);
    }
}

void TimelineExporter::Impl::sampleRibbon(Layer& L, const SceneItem& it, double f, const View& v) {
    L.viewFacing = L.viewFacing || it.ribbonFacing == RibbonFacing::Camera;
    std::vector<RibbonStrip> strips;
    if (it.geometry) buildRibbonStrips(it, RibbonView{v.pos, v.fwd, false}, strips, false);
    strips.erase(std::remove_if(strips.begin(), strips.end(), [](const RibbonStrip& s) { return s.a.size() < 2; }), strips.end());
    RibbonSample r;
    r.frame = f;
    r.transform = it.transform;
    r.weight = stripWeight(strips);
    std::array<Vec3, 4> corner{};
    if (!strips.empty()) {
        const RibbonStrip& s0 = strips.front();
        const auto mid = [](const RibbonStrip& s, size_t i) { return (s.a[i].p + s.b[i].p) * 0.5f; };
        r.start = mid(s0, 0);
        r.end = mid(s0, s0.a.size() - 1);
        Vec3 sum(0);
        float total = 0;
        for (const RibbonStrip& s : strips)
            for (size_t i = 0; i < s.a.size(); ++i) {
                const Vec3 w = s.b[i].p - s.a[i].p;
                const float l = length(w);
                sum += w;
                total += l;
                if (l > r.width) {
                    r.width = l;
                    r.side = w / l;
                }
            }
        if (length(sum) > 0.2f * total && total > 0) r.side = normalize(sum); // steadier than one point of a jittered strip; a twisted one cancels out
        const Vec3 d = r.end - r.start;
        const float len = length(d), slack = std::max(1e-5f, 0.01f * r.width);
        for (const RibbonStrip& s : strips)
            for (size_t i = 0; i < s.a.size() && L.straight; ++i) {
                const Vec3 p = mid(s, i) - r.start;
                const float along = len > 1e-9f ? dot(p, d) / len : 0.0f;
                if (length(p - (len > 1e-9f ? d / len * along : Vec3(0))) > slack || along < -slack || along > len + slack) L.straight = false;
            }
        corner = {s0.a.front().p, s0.b.front().p, s0.a.back().p, s0.b.back().p};
    }
    if (L.ribbons.empty() || r.weight > L.ribbons[L.best].weight) {
        L.best = L.ribbons.size();
        L.bestStrips = strips;
    }
    L.ribbons.push_back(r);
    L.corners.push_back(corner);
}

void TimelineExporter::item(const std::string& layer, const SceneItem& it, double f, int si) {
    Impl& d = *d_;
    const auto [found, added] = d.layerIndex.try_emplace(layer, d.layers.size());
    if (added) {
        Layer L;
        L.name = layer;
        L.kind = it.kind;
        d.layers.push_back(std::move(L));
    }
    Layer& L = d.layers[found->second];
    L.t.push_back(f);
    L.si.push_back(si);
    if (it.layerType != "particles" || !it.geometry || it.geometry->pointCount() > 0) { // a simulation is there before its first particle
        L.seenT.push_back(f);
        L.seenSi.push_back(si);
    }
    L.age.push_back(it.life >= 0 ? (double)it.age : (f - L.t.front()) / d.fps);
    if (!d.sequence || it.layerType == "particles") return;
    const auto vi = d.views.find(si);
    const View view = vi != d.views.end() ? vi->second : View{};
    switch (it.kind) {
        case SceneItemKind::Sprites: d.sampleSprites(L, it, f, view); break;
        case SceneItemKind::Ribbons: d.sampleRibbon(L, it, f, view); break;
        case SceneItemKind::Decal: { // local X = projection direction, Y = v, Z = u (docs/spec/24-decals.md §5.1)
            const Mat4& M = it.transform;
            Pose p = poseFromAxes(S(M.transformPoint(Vec3(0))) * 100.0f, S(-M.transformDir(Vec3(0, 1, 0))), S(M.transformDir(Vec3(0, 0, 1))), S(M.transformDir(Vec3(1, 0, 0))));
            p.scale = Vec3(1);
            p.frame = f;
            L.poses.push_back(p);
            break;
        }
        case SceneItemKind::Volume: break; // its placement is in the layer's curves
        default: {
            Pose p = poseFromMatrix(it.transform);
            p.frame = f;
            L.poses.push_back(p);
            if (!L.geometry) {
                L.geometry = it.geometry;
                if (it.geometry) L.geoHash = geometryHash(*it.geometry);
            } else if (!L.animated && it.geometry && it.geometry != L.geometry) {
                L.animated = geometryHash(*it.geometry) != L.geoHash;
            }
        }
    }
}

void TimelineExporter::light(const std::string& layer, const SceneLight& l, double f, int si) {
    Impl& d = *d_;
    const auto [found, added] = d.lightIndex.try_emplace(layer, d.lights.size());
    if (added) {
        LightLayer L;
        L.name = layer;
        L.first = l;
        d.lights.push_back(std::move(L));
    }
    LightLayer& L = d.lights[found->second];
    L.t.push_back(f);
    L.si.push_back(si);
    L.l.push_back(l);
}

// ------------------------------------------------------------------------------------------------ actors

namespace {
json noActor(const std::string& reason) { return {{"kind", "none"}, {"reason", reason}}; }
bool hasStandalone(const json& j) { return j.contains("standalone") && j["standalone"].is_object(); }
std::string materialName(const json& j, bool standalone) { return j["material"].value("name", std::string()) + (standalone ? "_Standalone" : ""); }

// EffectTime that lands on the centre of the k-th texel of the layer's curves texture, and the layer's age (§5.1).
json clockKeys(const Layer& L, const json& j) {
    const double ls = j.value("start_seconds", 0.0), ld = std::max(1e-3, j.value("duration_seconds", 1.0));
    const size_t n = L.t.size();
    Track et, ag;
    for (size_t k = 0; k < n; ++k) {
        const double u = n > 1 ? (double)k / (double)(n - 1) : 0.5;
        et.add(L.t[k], {ls + ld * std::clamp(u, 1e-4, 1.0 - 1e-4)});
        ag.add(L.t[k], {std::max(0.0, L.age[k])}); // a negative LayerAge would switch the override off
    }
    return {{"EffectTime", keysJson(et, kTolSeconds, 6)}, {"LayerAge", keysJson(ag, kTolSeconds, 6)}};
}
void commonActor(json& a, const json& j, const Layer& L, bool standalone) {
    a["material"] = materialName(j, standalone);
    a["scalars"] = clockKeys(L, j);
    a["sort_priority"] = j.value("sort_priority", 0);
    a["notes"] = json::array();
}
} // namespace

std::string TimelineExporter::Impl::bakeMesh(const Geometry& g, const std::string& layer) {
    const uint64_t h = geometryHash(g);
    if (const auto it = bakedMeshes.find(h); it != bakedMeshes.end()) return it->second;
    const std::string asset = "SM_FX_" + fx + "_" + sanitize(layer);
    MeshWriteOptions opt;
    opt.name = asset;
    const std::vector<uint8_t> bytes = encodeGlb(g, opt);
    const std::string path = (std::filesystem::path(sink.directory) / (asset + ".glb")).string();
    std::string err;
    if (!writeFileBytes(path, bytes.data(), bytes.size(), &err)) ctx.fail("cannot write '" + path + "': " + err + " (check the export directory permissions)");
    const BBox b = g.bounds();
    const Vec3 lo = toUnrealPosition(b.min), hi = toUnrealPosition(b.max);
    sink.add(path, "mesh", {{"name", asset}, {"node", ctx.node().name}, {"format", "glb"}, {"vertices", g.pointCount()}, {"triangles", g.triangleCount()},
                            {"has_vertex_colors", g.findPointOrVertex("Cd") != nullptr}, {"uv_sets", g.findPointOrVertex("uv") ? 1 : 0},
                            {"bounds_min", json::array({lo.x, lo.y, lo.z})}, {"bounds_max", json::array({hi.x, hi.y, hi.z})}, {"role", "timeline_" + sanitize(layer)}, {"effect_layer", layer}});
    bakedMeshes[h] = asset;
    return asset;
}

json TimelineExporter::Impl::meshActor(Layer& L, const json& j) {
    if (!L.geometry || L.geometry->triangleCount() == 0) return noActor("the layer has no polygons");
    json a = {{"kind", "static_mesh"}};
    commonActor(a, j, L, true);
    const json m = j.value("mesh", json());
    if (m.is_object() && m.value("exported", false) && !m.value("asset", std::string()).empty()) a["mesh"] = m["asset"];
    else a["mesh"] = bakeMesh(*L.geometry, L.name);
    if (L.animated) a["notes"].push_back("the geometry changes over time; the sequence shows one static pose of it (out.vat exports the motion)");
    if (std::any_of(L.poses.begin(), L.poses.end(), [](const Pose& p) { return p.sheared; }))
        a["notes"].push_back("the transform is sheared (a non-uniform scale over a rotation), which an actor cannot represent; the nearest rotation and scale are used");
    a["scalars"]["CurveScale"] = constantKey(L.t.front(), 0.0); // the actor's scale is keyed instead
    json inst = json::object();
    transformKeys(inst, L.poses);
    a["instances"] = json::array({inst});
    return a;
}

json TimelineExporter::Impl::spriteActor(Layer& L, const json& j) {
    if (L.spriteMax > (size_t)kMaxSpriteActors)
        return noActor(std::to_string(L.spriteMax) + " sprites (the sequence places at most " + std::to_string(kMaxSpriteActors) + " planes per layer): use the Niagara emitter of niagara_steps");
    json a = {{"kind", "plane"}, {"mesh", "/Engine/BasicShapes/Plane"}};
    commonActor(a, j, L, true);
    a["scalars"]["CurveScale"] = constantKey(L.t.front(), 0.0);
    json list = json::array();
    for (const std::vector<SpriteSample>& s : L.sprites) {
        if (s.empty()) continue;
        std::vector<Pose> poses;
        Track tint;
        tint.dim = 4;
        for (const SpriteSample& q : s) {
            poses.push_back(q.pose);
            tint.add(q.pose.frame, {q.color.x, q.color.y, q.color.z, q.color.w});
        }
        json inst = json::object();
        transformKeys(inst, poses);
        if (!tint.constantAt({1, 1, 1, 1})) inst["tint"] = keysJson(tint, curveTolerance(tint), 5);
        if (poses.size() != L.t.size()) inst["spans"] = json::array({json::array({frameJson(poses.front().frame), frameJson(poses.back().frame + step)})});
        list.push_back(std::move(inst));
    }
    if (list.empty()) return noActor("the layer has no sprites");
    a["instances"] = std::move(list);
    if (L.viewFacing) a["notes"].push_back("camera-facing: the plane faces the preview camera, not a camera you move");
    if (L.spriteFramesDiffer) a["notes"].push_back("the sprites show different flipbook cells in the preview; the material plays their mean cell");
    if (j.value("textures", json::object()).contains("sixway_positive"))
        a["notes"].push_back("six-way lighting is approximated by the material");
    return a;
}

json TimelineExporter::Impl::decalActor(Layer& L, const json& j) {
    const json dj = j.value("decal", json::object());
    json a = {{"kind", "decal"}};
    commonActor(a, j, L, false);
    a["decal_size"] = dj.value("decal_size_half_cm", json::array({1, 1, 1}));
    json inst = json::object();
    transformKeys(inst, L.poses);
    inst.erase("scale");
    a["instances"] = json::array({inst});
    return a;
}

json TimelineExporter::Impl::ribbonActor(Layer& L, const json& j) {
    if (L.ribbons.empty() || L.bestStrips.empty() || !(L.ribbons[L.best].weight > 0)) return noActor("the ribbon is never visible in the sampled frames");
    json a = {{"kind", "static_mesh"}};
    commonActor(a, j, L, true);
    a["scalars"]["CurveScale"] = constantKey(L.t.front(), 0.0);
    const RibbonSample& pose = L.ribbons[L.best];
    const std::string baked = "frame " + num(pose.frame);
    const bool beam = j.value("type", std::string()) == "beam"; // its ends are pinned, whatever the jitter does between them
    json inst = json::object();

    // A straight ribbon is one unit shape moved, stretched and widened; check that against the corners of every sample.
    const BeamFrame bf = beamFrame(pose);
    bool straight = L.straight && bf.ok;
    const auto toLocal = [&](Vec3 p) {
        const Vec3 d = p - pose.start;
        return Vec3(dot(d, bf.T) / bf.len, dot(d, bf.N) / bf.width, dot(d, bf.W) / bf.width);
    };
    const std::array<Vec3, 4>& pc = L.corners[L.best];
    for (size_t k = 0; k < L.ribbons.size() && straight; ++k) {
        const BeamFrame f = beamFrame(L.ribbons[k]);
        if (!f.ok) continue;
        for (size_t c = 0; c < 4; ++c) {
            const Vec3 q = toLocal(pc[c]), p = L.ribbons[k].start + f.T * (f.len * q.x) + f.N * (f.width * q.y) + f.W * (f.width * q.z);
            if (length(p - L.corners[k][c]) > std::max(1e-4f, 0.01f * f.width)) straight = false;
        }
    }
    if (straight || (beam && bf.ok)) {
        if (!straight) a["notes"].push_back("the bends between the ends (jitter, sag) are those of " + baked + "; start, end, length and width are animated");
        const auto mesh = stripsToMesh(L.bestStrips, toLocal, [&](Vec3 n) { return Vec3(dot(n, bf.T) * bf.len, dot(n, bf.N) * bf.width, dot(n, bf.W) * bf.width); });
        a["mesh"] = bakeMesh(*mesh, L.name);
        std::vector<Pose> poses;
        for (const RibbonSample& r : L.ribbons) {
            const BeamFrame f = beamFrame(r);
            Pose p;
            if (f.ok) p = poseFromAxes(S(r.start) * 100.0f, S(f.T), S(f.W), S(f.N));
            p.location = S(r.start) * 100.0f;
            p.scale = f.ok ? Vec3(f.len, f.width, f.width) : Vec3(0);
            p.frame = r.frame;
            poses.push_back(p);
        }
        transformKeys(inst, poses);
        const auto [lo, hi] = std::minmax_element(L.ribbons.begin(), L.ribbons.end(), [](const RibbonSample& x, const RibbonSample& y) { return length(x.end - x.start) < length(y.end - y.start); });
        if (j.value("ribbon", json::object()).value("uv_mode", std::string()) == "tile" && length(hi->end - hi->start) > 1.02f * length(lo->end - lo->start))
            a["notes"].push_back("the beam changes length; its tiled texture stretches with it (the preview repeats it every tile_length)");
    } else {
        // One pose in the layer's own space; the fade of its size becomes opacity.
        const Mat4 inv = pose.transform.inverse(), nm = pose.transform.transposed();
        const auto mesh = stripsToMesh(L.bestStrips, [&](Vec3 p) { return inv.transformPoint(p); }, [&](Vec3 n) { return nm.transformDir(n); });
        a["mesh"] = bakeMesh(*mesh, L.name);
        std::vector<Pose> poses;
        Track tint;
        tint.dim = 4;
        for (const RibbonSample& r : L.ribbons) {
            Pose p = poseFromMatrix(r.transform);
            p.frame = r.frame;
            poses.push_back(p);
            tint.add(r.frame, {1, 1, 1, std::clamp(r.weight / pose.weight, 0.0, 1.0)});
        }
        transformKeys(inst, poses);
        if (!tint.constantAt({1, 1, 1, 1})) inst["tint"] = keysJson(tint, curveTolerance(tint), 5);
        a["notes"].push_back("the shape is frozen at " + baked + " (its motion, growth and jitter need Niagara); growing and thinning are shown as opacity");
    }
    if (j.contains("baked_mesh") && j["baked_mesh"].is_object() && j["baked_mesh"].value("out_type", std::string()) == "out.vat")
        a["notes"].push_back("the moving shape is in " + j["baked_mesh"].value("asset", std::string("the out.vat mesh")) + ": use it with its VAT material");
    if (L.viewFacing) a["notes"].push_back("camera-facing: the strip faces the preview camera, not a camera you move");
    a["instances"] = json::array({inst});
    return a;
}

json TimelineExporter::Impl::volumeActor(const Layer& L, const json& j) {
    const json v = j.value("volume", json::object());
    const std::string flip = v.value("flipbook_layer", std::string());
    if (!v.contains("vdb")) return noActor("drawn as the flipbook layer " + flip + " (ue_output flipbook)");
    const json& vdb = v["vdb"];
    const json& c = j["curves"];
    const size_t n = std::min(L.t.size(), c.value("density_mul", json::array()).size());
    if (n == 0) return noActor("the volume has no frames");
    json a = {{"kind", "volume"}, {"asset", vdb.value("asset", std::string())}, {"material", vdb.value("material", std::string())}, {"notes", json::array()}};
    if (!flip.empty()) a["flipbook_layer"] = flip;
    std::vector<Pose> poses;
    Track fr, dm, em;
    const int frames = vdb.value("frames", (int)n);
    for (size_t k = 0; k < n; ++k) {
        Pose p;
        p.frame = L.t[k];
        const json &loc = c["position_ue_cm"][k], &rot = c["rotation_ue"][k], &s = c["scale"][k];
        p.location = Vec3(loc[0].get<float>(), loc[1].get<float>(), loc[2].get<float>());
        p.rotation = {rot.value("pitch", 0.0), rot.value("yaw", 0.0), rot.value("roll", 0.0)};
        p.hasRotation = true;
        p.scale = Vec3(s[0].get<float>(), s[1].get<float>(), s[2].get<float>());
        poses.push_back(p);
        fr.add(L.t[k], {std::min((double)k, (double)std::max(0, frames - 1)) + 0.01}); // the component truncates Frame
        dm.add(L.t[k], {c["density_mul"][k].get<double>()});
        em.add(L.t[k], {c["emissive_mul"][k].get<double>()});
    }
    json inst = json::object();
    transformKeys(inst, poses);
    a["instances"] = json::array({inst});
    a["frame"] = keysJson(fr, 0.0, 3);
    if (!dm.constantAt({1})) a["density_mul"] = keysJson(dm, curveTolerance(dm), 5);
    if (!em.constantAt({1})) a["emissive_mul"] = keysJson(em, curveTolerance(em), 5);
    return a;
}

json TimelineExporter::Impl::actor(Layer* L, const json& j) {
    const std::string type = j.value("type", std::string());
    if (!L || L->t.empty()) return noActor("the layer is never visible in the sampled frames");
    if (type == "particles") return noActor("particles: their motion needs Niagara (NS_" + fx + ", niagara_steps) or the point cache");
    if (type == "volume") return volumeActor(*L, j);
    if (type == "decal") return decalActor(*L, j);
    if (!hasStandalone(j)) return noActor("no particle-free material: set out.effect material_target to standalone or both");
    if (L->kind == SceneItemKind::Sprites) return spriteActor(*L, j);
    if (L->kind == SceneItemKind::Ribbons) return ribbonActor(*L, j);
    return meshActor(*L, j);
}

// The layer's curves of FX_<name>.json as reduced keys. Positions are kept in Unreal centimetres only.
json TimelineExporter::Impl::curves(const Layer* L, const json& j) {
    json out = json::object();
    const json c = j.value("curves", json::object());
    static const std::set<std::string> skip{"frames", "position", "head_position", "beam_start", "beam_end"}; // metre copies of *_ue_cm
    for (auto it = c.begin(); it != c.end(); ++it) {
        if (skip.count(it.key()) && (it.key() == "frames" || c.contains(it.key() + "_ue_cm"))) continue;
        const json& v = it.value();
        if (!v.is_array() || v.empty()) continue;
        Track t;
        t.dim = v[0].is_object() ? 3 : v[0].is_array() ? v[0].size() : 1;
        bool ok = t.dim > 0 && L && L->t.size() == v.size();
        for (size_t k = 0; k < v.size() && ok; ++k) {
            if (v[k].is_number()) t.add(L->t[k], {v[k].get<double>()});
            else if (v[k].is_object()) t.add(L->t[k], {v[k].value("pitch", 0.0), v[k].value("yaw", 0.0), v[k].value("roll", 0.0)});
            else if (v[k].is_array() && v[k].size() == t.dim) {
                t.t.push_back(L->t[k]);
                for (const json& x : v[k]) t.v.push_back(x.is_number() ? x.get<double>() : 0.0);
            } else ok = false;
        }
        if (!ok) continue;
        const std::string& key = it.key();
        const bool cm = key.size() > 6 && key.compare(key.size() - 6, 6, "_ue_cm") == 0;
        out[key] = keysJson(t, cm ? kTolLocationCm : key == "rotation_ue" ? kTolRotationDeg : key == "scale" ? scaleTolerance(t) : curveTolerance(t), 4);
    }
    return out;
}

json TimelineExporter::Impl::lightActor(const LightLayer& L) {
    const bool point = L.first.type == SceneLight::Type::Point;
    // Preview: radiance = albedo x colour x I x (1 - d/r)^2 x N.L; Unreal's Lambert has 1/pi, and its exponent falloff
    // (1 - (d/r)^2)^4.25 x 0.8 follows (1 - d/r)^2 within 5 % of the peak from d = 0.1 r on (docs/spec/28-timeline.md §5.5).
    const double k = point ? 0.8 * kPiD : kPiD;
    Track inten, color, radius;
    color.dim = 3;
    std::vector<Pose> poses;
    Vec3 last(1);
    for (size_t i = 0; i < L.t.size(); ++i) {
        const SceneLight& l = L.l[i];
        const float m = std::max(l.color.x, std::max(l.color.y, l.color.z)); // UE light colours stop at 1
        if (m > 1e-6f) last = l.color / m;
        inten.add(L.t[i], {k * std::max(0.0f, l.intensity) * std::max(0.0f, m)});
        color.add(L.t[i], {last.x, last.y, last.z});
        radius.add(L.t[i], {l.radius * 100.0});
        Pose p;
        if (point) {
            p.location = S(l.position) * 100.0f;
            p.hasRotation = true;
        } else {
            const Vec3 x = length(l.direction) > 1e-6f ? normalize(S(l.direction)) : Vec3(0, 0, -1); // shines along +X
            const Vec3 up = std::abs(x.z) > 0.9999f ? Vec3(1, 0, 0) : Vec3(0, 0, 1);
            const Vec3 y = normalize(cross(up, x));
            p = poseFromAxes(Vec3(0), x, y, cross(x, y));
            p.rotation[2] = 0;
        }
        p.scale = Vec3(1);
        p.frame = L.t[i];
        poses.push_back(p);
    }
    json a = {{"kind", point ? "point_light" : "directional_light"}};
    transformKeys(a, poses);
    a.erase("scale");
    a.erase(point ? "rotation" : "location");
    a["intensity"] = keysJson(inten, curveTolerance(inten), 5);
    a["color"] = keysJson(color, curveTolerance(color), 5);
    if (point) {
        a["attenuation_radius"] = keysJson(radius, kTolLocationCm, 3);
        a["falloff_exponent"] = 4.25;
    }
    return a;
}

json TimelineExporter::Impl::cameraJson() {
    std::vector<Pose> poses;
    Track focal, fov;
    size_t i = 0;
    for (const auto& [si, v] : views) {
        const double f = viewFrames[i++];
        if (!v.valid) continue;
        const Vec3 X = S(v.fwd), Y = S(v.right), Z = S(v.up);
        Pose p = poseFromAxes(S(v.pos) * 100.0f, X, Y, Z);
        p.frame = f;
        poses.push_back(p);
        focal.add(f, {0.5 * kSensorH / std::tan(0.5 * v.fovY / kDeg)});
        fov.add(f, {v.fovY});
    }
    json c = {{"sensor_width_mm", kSensorW}, {"sensor_height_mm", kSensorH}};
    transformKeys(c, poses);
    c.erase("scale");
    c["focal_length_mm"] = keysJson(focal, kTolFocalMm, 5);
    c["fov_y_deg"] = keysJson(fov, 0.01, 4);
    return c;
}

// ------------------------------------------------------------------------------------------------ files

json TimelineExporter::finish(const json& fx) {
    Impl& d = *d_;
    const double endEx = d.start + std::floor((d.end - d.start) / d.step + 1e-6) * d.step + d.step;
    json t = json::object();
    t["vfxtool"] = "effect_timeline";
    t["version"] = 1;
    t["effect"] = d.fx;
    t["mode"] = d.sequence ? "sequence" : "files";
    t["fps"] = d.fps;
    const auto rate = frameRate(d.fps);
    t["frame_rate"] = json::array({rate.first, rate.second});
    t["frame_range"] = json::array({frameJson(d.start), frameJson(d.end)});
    t["frame_end_exclusive"] = frameJson(endEx);
    t["frame_step"] = d.step;
    t["duration_seconds"] = d.seconds(endEx);
    t["coordinates"] = "Unreal: centimetres, Z up; rotations are (pitch, yaw, roll) in degrees";
    t["interpolation"] = "linear";
    t["key_tolerance"] = {{"location_cm", kTolLocationCm}, {"rotation_deg", kTolRotationDeg}, {"scale", kTolScale}, {"focal_length_mm", kTolFocalMm},
                          {"seconds", kTolSeconds}, {"curve_fraction_of_peak", kTolCurve}};

    json markers = json::array();
    std::set<std::string> rows;
    for (const SceneMarker& m : uniqueMarkers(d.markers)) {
        const bool in = m.frame >= d.start - 1e-6 && m.frame < endEx - 1e-6;
        markers.push_back({{"name", m.name}, {"frame", frameJson(m.frame)}, {"seconds", d.seconds(m.frame)},
                           {"color", json::array({roundTo(m.color.x, 4), roundTo(m.color.y, 4), roundTo(m.color.z, 4), roundTo(m.color.w, 4)})}, {"comment", m.comment}, {"in_range", in},
                           {"table_row", tableRowName(m.name, rows)}});
        if (!in) d.ctx.warn("marker '" + m.name + "' is at frame " + num(m.frame) + ", outside the exported range " + num(d.start) + " to " + num(d.end));
    }
    if (d.markersMove) d.ctx.warn("the markers move while the effect plays (an animated fx.marker or fx.timeshift parameter); the timeline uses the ones of the first frame");
    t["markers"] = markers;

    if (d.sceneCamera) t["camera"] = d.cameraJson();
    else t["camera_note"] = "no camera: add fx.scene (set_camera on) to give the sequence the preview's framing; camera-facing layers face a view from yaw 35, pitch 20 degrees";

    json layers = json::array();
    Chart chart;
    chart.title = "FX_" + d.fx + " timeline";
    chart.start = d.start;
    chart.end = endEx;
    chart.fps = d.fps;
    chart.markers = markers;
    std::string csv = "name,type,start_frame,end_frame,start_seconds,end_seconds\n";
    const auto row = [&](const std::string& name, const std::string& type, double a, double b, double bEnd) {
        csv += csvField(name) + "," + type + "," + num(a) + "," + num(b) + "," + num(d.seconds(a)) + "," + num(d.seconds(bEnd)) + "\n";
    };
    for (const json& j : fx.value("layers", json::array())) {
        const std::string name = j.value("name", std::string()), type = j.value("type", std::string());
        const auto found = d.layerIndex.find(name);
        Layer* L = found != d.layerIndex.end() ? &d.layers[found->second] : nullptr;
        if (!L || L->t.empty()) continue;
        const bool seen = !L->seenT.empty();
        const std::vector<double>& vt = seen ? L->seenT : L->t;
        const double a = vt.front(), b = vt.back();
        json e = {{"name", name}, {"type", type}, {"start_frame", frameJson(a)}, {"end_frame", frameJson(b)}, {"start_seconds", d.seconds(a)},
                  {"end_seconds", d.seconds(b + d.step)}, {"spans", spansJson(vt, seen ? L->seenSi : L->si, d.step)}};
        e["curves"] = d.curves(L, j);
        if (d.sequence) e["actor"] = d.actor(L, j);
        chart.rows.push_back({name, type, typeColor(type), e["spans"], a, b});
        row(name, type, a, b, b + d.step);
        layers.push_back(std::move(e));
    }
    t["layers"] = layers;

    json lights = json::array();
    for (const LightLayer& L : d.lights) {
        const bool point = L.first.type == SceneLight::Type::Point;
        const double a = L.t.front(), b = L.t.back();
        // fx.scene names its sun "<node>_sun"; an fx.light has its node's name.
        const bool env = !point && L.name.size() > 4 && L.name.compare(L.name.size() - 4, 4, "_sun") == 0 && !d.ctx.graph().findByName(L.name);
        Track inten, color, pos;
        color.dim = pos.dim = 3;
        for (size_t i = 0; i < L.t.size(); ++i) {
            inten.add(L.t[i], {L.l[i].intensity});
            color.add(L.t[i], {L.l[i].color.x, L.l[i].color.y, L.l[i].color.z});
            const Vec3 p = toUnrealPosition(L.l[i].position);
            pos.add(L.t[i], {p.x, p.y, p.z});
        }
        json e = {{"name", L.name}, {"type", point ? "point" : "directional"}, {"environment", env}, {"start_frame", frameJson(a)}, {"end_frame", frameJson(b)},
                  {"start_seconds", d.seconds(a)}, {"end_seconds", d.seconds(b + d.step)}, {"spans", spansJson(L.t, L.si, d.step)}};
        e["curves"] = {{"intensity", keysJson(inten, curveTolerance(inten), 4)}, {"color", keysJson(color, curveTolerance(color), 4)}};
        if (point) e["curves"]["position_ue_cm"] = keysJson(pos, kTolLocationCm, 3);
        if (d.sequence) e["actor"] = d.lightActor(L);
        const std::string type = point ? "light_point" : "light_directional";
        chart.rows.push_back({L.name, type == "light_point" ? "light, point" : "light, sun", typeColor(type), e["spans"], a, b});
        row(L.name, type, a, b, b + d.step);
        lights.push_back(std::move(e));
    }
    t["lights"] = lights;
    for (const json& m : markers) row(m["name"].get<std::string>(), "marker", m["frame"].get<double>(), m["frame"].get<double>(), m["frame"].get<double>());
    if (fx.contains("impact")) t["impact"] = {{"source", "FX_" + d.fx + ".json"}, {"block", "impact"}};

    const std::string base = "FX_" + d.fx;
    d.write(base + "_Timeline.json", t.dump(1) + "\n", "timeline");
    d.write(base + "_Timeline.csv", csv, "table");
    d.write(base + "_Timeline.svg", svgChart(chart), "chart");
    if (!markers.empty()) {
        std::string table = "Name,0\n"; // Unreal curve table: one key at 0 whose value is the time in seconds
        for (const json& m : markers) table += m["table_row"].get<std::string>() + "," + num(m["seconds"].get<double>()) + "\n";
        d.write(base + "_Markers.csv", table, "marker_table");
    }
    if (!d.sequence) return nullptr;
    for (json& L : t["layers"]) L.erase("curves"); // the manifest only needs the actors
    for (json& L : t["lights"]) L.erase("curves");
    return t;
}

} // namespace vfx::fxtl

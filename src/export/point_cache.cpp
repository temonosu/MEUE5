// Houdini Niagara point caches (.hbjson / .hjson / .hcsv). Spec: docs/spec/10-export-ue5.md
// REQ-EXPORT-005; layouts: docs/research/ue5-formats.md §3 (HoudiniNiagara loaders, SideFX Labs hbjson.py).
// Written in Houdini space (= internal space: Y-up, metres); the plugin converts when sampling.
#include "export/export_internal.h"

#include <cstdio>
#include <cstring>
#include <set>
#include <stdexcept>

namespace vfx {

namespace exportutil {

std::vector<CacheAttrib> pointCacheAttributes(const std::vector<GeometryPtr>& frames, const std::vector<std::string>& extra) {
    // First frame that has the attribute decides its layout.
    auto lookup = [&](const std::string& name) -> const Attribute* {
        for (const GeometryPtr& g : frames)
            if (g)
                if (const Attribute* a = g->points.find(name)) return a;
        return nullptr;
    };
    std::vector<CacheAttrib> out;
    auto addAttr = [&](const std::string& name, int forcedSize) {
        for (const CacheAttrib& c : out)
            if (c.name == name) return;
        const Attribute* a = lookup(name);
        if (!a || a->type == AttribType::String) return;
        CacheAttrib c;
        c.name = name;
        c.isInt = a->type == AttribType::Int;
        c.size = c.isInt ? 1 : (forcedSize > 0 ? forcedSize : a->tupleSize);
        if (c.isInt) c.def[0] = (float)a->defI;
        else for (int k = 0; k < 4; ++k) c.def[k] = a->defF[k];
        out.push_back(c);
    };
    // Built-in set. SideFX Labs writes `id` first; P is always present.
    addAttr("id", 1);
    addAttr("P", 3);
    addAttr("v", 3);
    addAttr("age", 1);
    addAttr("life", 1);
    addAttr("pscale", 1);
    addAttr("Cd", 3);
    addAttr("Alpha", 1);
    for (const std::string& e : extra)
        if (!e.empty()) addAttr(e, 0);
    return out;
}

namespace {

// Values of attribute `c` for point `i` of `g` (defaults where the frame lacks it).
void pointValues(const Geometry& g, const CacheAttrib& c, size_t i, double* v) {
    const Attribute* a = g.points.find(c.name);
    for (int k = 0; k < c.size; ++k) v[k] = c.def[k];
    if (!a) return;
    if (a->type == AttribType::Int) { v[0] = a->i[i]; return; }
    if (a->type != AttribType::Float) return;
    for (int k = 0; k < c.size && k < a->tupleSize; ++k) v[k] = a->getFloat(i, k);
}

std::string componentName(const CacheAttrib& c, int k) {
    if (c.size == 1) return c.name;
    static const char* xyzw[4] = {"x", "y", "z", "w"};
    static const char* rgba[4] = {"r", "g", "b", "a"};
    return c.name + "." + (c.name == "Cd" ? rgba[k] : xyzw[k]);
}

std::string csvNum(double v) {
    if (v == 0 || !(v == v)) v = 0;
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.9g", v);
    return buf;
}

// ---- hbjson primitives (little endian, untagged values)
struct BinWriter {
    std::vector<uint8_t> b;
    void ch(char c) { b.push_back((uint8_t)c); }
    void u8(uint8_t v) { b.push_back(v); }
    void u16(uint16_t v) { b.push_back((uint8_t)v); b.push_back((uint8_t)(v >> 8)); }
    void u32(uint32_t v) { for (int k = 0; k < 4; ++k) b.push_back((uint8_t)(v >> (8 * k))); }
    void i32(int32_t v) { u32((uint32_t)v); }
    void f32(float v) { uint32_t u; std::memcpy(&u, &v, 4); u32(u); }
    // String: marker 'B' | 'H' | 'L' followed by a u8 | u16 | u32 length and the UTF-8 bytes.
    void str(const std::string& s) {
        if (s.size() < 0x100) { ch('B'); u8((uint8_t)s.size()); }
        else if (s.size() < 0x10000) { ch('H'); u16((uint16_t)s.size()); }
        else { ch('L'); u32((uint32_t)s.size()); }
        b.insert(b.end(), s.begin(), s.end());
    }
};

} // namespace

std::vector<uint8_t> encodePointCacheFrames(const std::vector<GeometryPtr>& frames, const std::vector<double>& frameNumbers,
                                            const PointCacheOptions& opt) {
    if (frames.size() != frameNumbers.size()) throw std::runtime_error("point cache: frame list and frame numbers differ in length");
    const std::vector<CacheAttrib> attrs = pointCacheAttributes(frames, opt.attributes);
    const double fps = opt.fps > 0 ? opt.fps : 30.0;
    static const Geometry kEmpty;
    auto frameGeo = [&](size_t f) -> const Geometry& { return frames[f] ? *frames[f] : kEmpty; };

    // Counts: num_samples = all rows; num_points = unique ids (or num_samples without ids).
    size_t numSamples = 0;
    std::set<int64_t> ids;
    bool hasId = !attrs.empty() && attrs[0].name == "id";
    for (size_t f = 0; f < frames.size(); ++f) {
        const Geometry& g = frameGeo(f);
        numSamples += g.pointCount();
        if (hasId) {
            double v[4];
            for (size_t i = 0; i < g.pointCount(); ++i) { pointValues(g, attrs[0], i, v); ids.insert((int64_t)v[0]); }
        }
    }
    const size_t numPoints = hasId ? ids.size() : numSamples;

    if (opt.format == PointCacheFormat::HCSV) {
        // Title row then one row per point per frame, time-ordered; every value is a float.
        std::string out;
        std::vector<std::string> titles;
        auto addTitles = [&](const CacheAttrib& a) { for (int k = 0; k < a.size; ++k) titles.push_back(componentName(a, k)); };
        // Column order follows the HoudiniNiagara example: P, v, time, then the rest.
        std::vector<const CacheAttrib*> order;
        for (const char* n : {"P", "v"})
            for (const CacheAttrib& a : attrs)
                if (a.name == n) order.push_back(&a);
        const size_t timeColumnAfter = order.size();
        for (const CacheAttrib& a : attrs)
            if (a.name != "P" && a.name != "v") order.push_back(&a);
        for (size_t k = 0; k < order.size(); ++k) {
            if (k == timeColumnAfter) titles.push_back("time");
            addTitles(*order[k]);
        }
        if (timeColumnAfter == order.size()) titles.push_back("time");
        for (size_t k = 0; k < titles.size(); ++k) out += (k ? "," : "") + titles[k];
        out += "\n";
        for (size_t f = 0; f < frames.size(); ++f) {
            const Geometry& g = frameGeo(f);
            const std::string time = csvNum(frameNumbers[f] / fps);
            for (size_t i = 0; i < g.pointCount(); ++i) {
                bool first = true;
                for (size_t k = 0; k <= order.size(); ++k) {
                    if (k == timeColumnAfter) { out += (first ? "" : ",") + time; first = false; }
                    if (k == order.size()) break;
                    double v[4];
                    pointValues(g, *order[k], i, v);
                    for (int c = 0; c < order[k]->size; ++c) { out += (first ? "" : ",") + csvNum(v[c]); first = false; }
                }
                out += "\n";
            }
        }
        return std::vector<uint8_t>(out.begin(), out.end());
    }

    if (opt.format == PointCacheFormat::HJSON) {
        json header = json::object();
        header["version"] = "1.0";
        header["num_samples"] = numSamples;
        header["num_frames"] = frames.size();
        header["num_points"] = numPoints;
        header["num_attrib"] = attrs.size();
        json names = json::array(), sizes = json::array(), types = json::array();
        for (const CacheAttrib& a : attrs) {
            names.push_back(a.name);
            sizes.push_back(a.size);
            for (int k = 0; k < a.size; ++k) types.push_back(a.isInt ? "l" : "f");
        }
        header["attrib_name"] = names;
        header["attrib_size"] = sizes;
        header["attrib_data_type"] = types;
        header["data_type"] = "linear";
        json jframes = json::array();
        for (size_t f = 0; f < frames.size(); ++f) {
            const Geometry& g = frameGeo(f);
            json fr = json::object();
            fr["number"] = (int64_t)std::llround(frameNumbers[f]);
            fr["time"] = frameNumbers[f] / fps;
            fr["num_points"] = g.pointCount();
            json data = json::array();
            for (size_t i = 0; i < g.pointCount(); ++i) {
                json row = json::array();
                for (const CacheAttrib& a : attrs) {
                    double v[4];
                    pointValues(g, a, i, v);
                    for (int k = 0; k < a.size; ++k) {
                        if (a.isInt) row.push_back((int64_t)v[k]);
                        else row.push_back((float)v[k]);
                    }
                }
                data.push_back(std::move(row));
            }
            fr["frame_data"] = std::move(data);
            jframes.push_back(std::move(fr));
        }
        json root = json::object();
        root["header"] = header;
        json cache = json::object();
        cache["frames"] = std::move(jframes);
        root["cache_data"] = std::move(cache);
        const std::string s = root.dump();
        return std::vector<uint8_t>(s.begin(), s.end());
    }

    // HBJSON: binary JSON-like stream, keys in exactly this order, values untagged.
    if (attrs.size() > 0xFFFF) throw std::runtime_error("point cache: too many attributes");
    BinWriter w;
    w.ch('{');
    w.str("header");
    w.ch('{');
    w.str("version");
    w.str("1.0");
    w.str("num_samples");
    w.u32((uint32_t)numSamples);
    w.str("num_frames");
    w.u32((uint32_t)frames.size());
    w.str("num_points");
    w.u32((uint32_t)numPoints);
    w.str("num_attrib");
    w.u16((uint16_t)attrs.size());
    w.str("attrib_name");
    w.ch('[');
    for (const CacheAttrib& a : attrs) w.str(a.name);
    w.ch(']');
    w.str("attrib_size");
    w.ch('[');
    for (const CacheAttrib& a : attrs) w.u8((uint8_t)a.size);
    w.ch(']');
    w.str("attrib_data_type");
    w.ch('[');
    for (const CacheAttrib& a : attrs)
        for (int k = 0; k < a.size; ++k) w.ch(a.isInt ? 'l' : 'f');
    w.ch(']');
    w.str("data_type");
    w.str("linear");
    w.ch('}');
    w.str("cache_data");
    w.ch('{');
    w.str("frames");
    w.ch('[');
    for (size_t f = 0; f < frames.size(); ++f) {
        const Geometry& g = frameGeo(f);
        w.ch('{');
        w.str("number");
        w.u32((uint32_t)std::max<int64_t>(0, std::llround(frameNumbers[f])));
        w.str("time");
        w.f32((float)(frameNumbers[f] / fps));
        w.str("num_points");
        w.u32((uint32_t)g.pointCount());
        w.str("frame_data");
        w.ch('[');
        for (size_t i = 0; i < g.pointCount(); ++i) {
            w.ch('[');
            for (const CacheAttrib& a : attrs) {
                double v[4];
                pointValues(g, a, i, v);
                for (int k = 0; k < a.size; ++k) {
                    if (a.isInt) w.i32((int32_t)v[k]);
                    else w.f32((float)v[k]);
                }
            }
            w.ch(']');
        }
        w.ch(']');
        w.ch('}');
    }
    w.ch(']');
    w.ch('}');
    w.ch('}');
    return std::move(w.b);
}

} // namespace exportutil

bool parsePointCacheFormat(std::string_view s, PointCacheFormat& out) {
    if (s == "hbjson") { out = PointCacheFormat::HBJSON; return true; }
    if (s == "hjson") { out = PointCacheFormat::HJSON; return true; }
    if (s == "hcsv") { out = PointCacheFormat::HCSV; return true; }
    return false;
}

std::vector<uint8_t> encodePointCache(const std::vector<GeometryPtr>& frames, const PointCacheOptions& opt) {
    // Without explicit frame numbers the frames are numbered 0, 1, 2, ... (time = index / fps).
    std::vector<double> numbers(frames.size());
    for (size_t k = 0; k < numbers.size(); ++k) numbers[k] = (double)k;
    return exportutil::encodePointCacheFrames(frames, numbers, opt);
}

} // namespace vfx

// geo.curve — polyline / Catmull-Rom / Bezier curve from a list of control points.
// Spec: docs/spec/06-nodes-geometry.md §A1 REQ-GEO-018
#include "geo_common.h"

#include <cctype>
#include <cstdlib>

namespace vfx {
namespace {

// "x y z, x y z, ..." (',' ';' or newline separate points; whitespace separates components).
bool parsePoints(const std::string& s, std::vector<Vec3>& out, std::string& err) {
    std::string item;
    auto flush = [&]() -> bool {
        float c[3];
        int n = 0;
        const char* p = item.c_str();
        while (true) {
            while (*p && std::isspace((unsigned char)*p)) ++p;
            if (!*p) break;
            char* end = nullptr;
            const float v = std::strtof(p, &end);
            if (end == p || n >= 3 || !std::isfinite(v)) { err = "cannot parse point '" + item + "'"; return false; }
            c[n++] = v;
            p = end;
        }
        if (n == 0) { item.clear(); return true; } // allow empty entries (trailing comma)
        if (n != 3) { err = "point '" + item + "' needs 3 numbers (x y z)"; return false; }
        out.emplace_back(c[0], c[1], c[2]);
        item.clear();
        return true;
    };
    for (char ch : s) {
        if (ch == ',' || ch == ';' || ch == '\n') { if (!flush()) return false; }
        else item += ch;
    }
    return flush();
}

Vec3 catmullRom(Vec3 p0, Vec3 p1, Vec3 p2, Vec3 p3, float t) {
    const float t2 = t * t, t3 = t2 * t;
    return ((p1 * 2.0f) + (p2 - p0) * t + (p0 * 2.0f - p1 * 5.0f + p2 * 4.0f - p3) * t2 + (p1 * 3.0f - p0 - p2 * 3.0f + p3) * t3) * 0.5f;
}

Vec3 bezier(std::vector<Vec3> c, float t) { // de Casteljau over all control points
    for (size_t n = c.size(); n > 1; --n)
        for (size_t k = 0; k + 1 < n; ++k) c[k] = lerp(c[k], c[k + 1], t);
    return c[0];
}

void cookCurve(CookContext& ctx) {
    std::vector<Vec3> cp;
    std::string err;
    if (!parsePoints(ctx.s("points"), cp, err)) ctx.fail("points: " + err + " (expected \"x y z, x y z, ...\")");
    if (cp.size() < 2) ctx.fail("points: at least 2 control points are required (\"x y z, x y z, ...\")");
    const int segs = clampT(ctx.i("segments"), 1, 1024);
    const bool closed = ctx.b("closed");
    const int n = (int)cp.size();

    std::vector<Vec3> out;
    if (ctx.menuIs("interpolation", "polyline")) {
        out = cp;
    } else if (ctx.menuIs("interpolation", "bezier")) {
        // One Bezier curve of degree n-1 through the end points (closed: back to the first point).
        if (n > 256) ctx.fail("bezier: at most 256 control points (the curve has degree n-1); use catmull_rom for long lists");
        std::vector<Vec3> c = cp;
        if (closed) c.push_back(cp[0]);
        const int total = segs * ((int)c.size() - 1);
        for (int k = 0; k <= total; ++k) out.push_back(bezier(c, (float)k / total));
        if (closed) out.pop_back(); // the end equals the first point
    } else {
        const int spans = closed ? n : n - 1;
        auto at = [&](int i) -> Vec3 {
            if (closed) return cp[wrapi(i, n)];
            if (i < 0) return cp[0] * 2.0f - cp[1]; // mirrored phantom end points
            if (i >= n) return cp[n - 1] * 2.0f - cp[n - 2];
            return cp[i];
        };
        for (int s = 0; s < spans; ++s)
            for (int k = 0; k < segs; ++k) out.push_back(catmullRom(at(s - 1), at(s), at(s + 1), at(s + 2), (float)k / segs));
        if (!closed) out.push_back(cp[n - 1]);
    }

    auto g = std::make_shared<Geometry>();
    std::vector<int> pts(out.size());
    for (size_t k = 0; k < out.size(); ++k) pts[k] = g->addPoint(out[k]);
    g->addPrim(pts, closed);
    geoutil::writeCurveu(*g, pts, closed);
    ctx.setOutput(g);
}

NodeTypeDef makeCurve() {
    NodeTypeDef d;
    d.name = "geo.curve";
    d.label = "Curve";
    d.category = "Geometry/Curve";
    d.description = "Curve from typed control points \"x y z, x y z, ...\": polyline (as is), catmull_rom (passes through every "
                    "point) or bezier (one Bezier curve through the end points). Writes curveu.";
    d.outputs = {geoOut()};
    d.params = {
        P::String("points", "0 0 0, 0 1 0, 1 1 0").tip("Control points as \"x y z\" triples separated by commas."),
        P::Menu("interpolation", {"polyline", "catmull_rom", "bezier"}, 1)
            .tip("polyline: control points as is; catmull_rom: smooth through all points; bezier: smooth, through the end points."),
        P::Int("segments", 8).hardRange(1, 1024).tip("Output segments per span between two control points."),
        P::Bool("closed", false).tip("Close the curve (outputs a closed primitive)."),
    };
    d.cook = cookCurve;
    return d;
}
VFX_REGISTER_NODE(makeCurve);

} // namespace
} // namespace vfx

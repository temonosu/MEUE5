// geo.attribpromote — convert an attribute between classes. Spec: docs/spec/06-nodes-geometry.md (REQ-GEO-076)
#include "geoattr_common.h"

#include <cmath>

namespace vfx {
namespace {

using namespace geoattr;

// For every destination element, the list of source elements that contribute to it (CSR layout).
struct Sources {
    std::vector<int32_t> start{0}, idx;
};

Sources buildSources(const Geometry& g, AttribOwner from, AttribOwner to) {
    Sources s;
    const size_t nDst = g.attribs(to).size(), nSrc = g.attribs(from).size();
    std::vector<std::vector<int32_t>> lists;
    auto push = [&](size_t dst, size_t src) { lists[dst].push_back((int32_t)src); };
    lists.resize(nDst);
    if (to == AttribOwner::Detail) {
        for (size_t i = 0; i < nSrc; ++i) push(0, i);
    } else if (from == AttribOwner::Detail) {
        for (size_t i = 0; i < nDst; ++i) push(i, 0);
    } else {
        for (size_t r = 0; r < g.primCount(); ++r)
            for (int v = g.primStart[r]; v < g.primStart[r + 1]; ++v) {
                const size_t pt = (size_t)g.vertexPoint[(size_t)v];
                auto elem = [&](AttribOwner o) { return o == AttribOwner::Point ? pt : o == AttribOwner::Vertex ? (size_t)v : r; };
                const size_t d = elem(to), src = elem(from);
                // A point used twice by one prim (or a prim touching a point twice) counts once.
                if (lists[d].empty() || lists[d].back() != (int32_t)src) push(d, src);
            }
    }
    for (auto& l : lists) {
        s.idx.insert(s.idx.end(), l.begin(), l.end());
        s.start.push_back((int32_t)s.idx.size());
    }
    return s;
}

void cookAttribPromote(CookContext& ctx) {
    GeometryPtr in = ctx.geo(0);
    const std::string& name = ctx.s("name");
    const AttribOwner from = ownerFromMenu(ctx.menu("from")), to = ownerFromMenu(ctx.menu("to"));
    const int method = ctx.menu("method"); // average, min, max, sum, first
    if (name.empty()) { ctx.warn("no attribute name given; geometry passed through"); ctx.setOutput(in); return; }
    const Attribute* srcA = in->attribs(from).find(name);
    if (!srcA) ctx.fail(std::string("no ") + attribOwnerName(from) + " attribute '" + name + "' to promote");
    if (from == to) { ctx.warn("'from' and 'to' are the same class; nothing to do"); ctx.setOutput(in); return; }
    if (name == "P" && to == AttribOwner::Point) ctx.fail("promoting onto the point attribute 'P' would overwrite positions; rename the attribute first");

    auto g = cloneGeo(in);
    const Attribute src = *g->attribs(from).find(name); // copy: the destination may be added to the same deque
    const Sources s = buildSources(*g, from, to);
    AttributeSet& dstSet = g->attribs(to);
    Attribute& dst = dstSet.add(name, src.type, src.tupleSize, src.defF);
    const size_t n = dstSet.size();
    if (src.type == AttribType::String) {
        if (method != 4) ctx.warn("string attributes can only use 'first'; using the first value");
        for (size_t d = 0; d < n; ++d) dst.s[d] = s.start[d] < s.start[d + 1] ? src.s[(size_t)s.idx[(size_t)s.start[d]]] : std::string();
    } else {
        const int ts = src.tupleSize;
        auto val = [&](size_t e, int c) { return src.type == AttribType::Int ? (double)src.i[e] : (double)src.f[e * ts + c]; };
        for (size_t d = 0; d < n; ++d) {
            const int b = s.start[d], e = s.start[d + 1];
            for (int c = 0; c < ts; ++c) {
                double acc = 0;
                if (b == e) {
                    acc = src.type == AttribType::Int ? src.defI : src.defF[c]; // nothing contributes: default value
                } else if (method == 4) {
                    acc = val((size_t)s.idx[(size_t)b], c);
                } else {
                    acc = method == 1 ? 1e300 : method == 2 ? -1e300 : 0.0;
                    for (int k = b; k < e; ++k) {
                        const double x = val((size_t)s.idx[(size_t)k], c);
                        acc = method == 1 ? std::min(acc, x) : method == 2 ? std::max(acc, x) : acc + x;
                    }
                    if (method == 0) acc /= (double)(e - b);
                }
                if (src.type == AttribType::Int) dst.i[d] = (int32_t)std::llround(clampT(acc, -2.0e9, 2.0e9));
                else dst.f[d * ts + c] = (float)acc;
            }
        }
    }
    if (!ctx.b("keep_original") && !(from == AttribOwner::Point && name == "P")) g->attribs(from).remove(name);
    ctx.setOutput(g);
}

NodeTypeDef makeAttribPromote() {
    NodeTypeDef d;
    d.name = "geo.attribpromote";
    d.label = "Attribute Promote";
    d.category = "Geometry/Attribute";
    d.description =
        "Convert an attribute to another class. point->primitive aggregates the prim's points, primitive->point aggregates the prims "
        "using each point, vertex<->point via shared points, ->detail aggregates everything, detail-> broadcasts.";
    d.inputs = {geoIn()};
    d.outputs = {geoOut()};
    const std::vector<std::string> classes = {"point", "vertex", "primitive", "detail"};
    d.params = {
        P::String("name", "").tip("Attribute to promote."),
        P::Menu("from", classes, 0).tip("Current class of the attribute."),
        P::Menu("to", classes, 2).tip("Destination class."),
        P::Menu("method", {"average", "min", "max", "sum", "first"}, 0).tip("How several source values are combined (per component)."),
        P::Bool("keep_original", false).tip("Keep the source attribute (otherwise it is deleted; P is always kept)."),
    };
    d.cook = cookAttribPromote;
    return d;
}
VFX_REGISTER_NODE(makeAttribPromote);

} // namespace
} // namespace vfx

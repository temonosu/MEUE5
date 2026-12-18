// flow.repeat (repeat with feedback) and flow.foreach (per piece / per point / per number).
// Spec: docs/spec/16-subnets-assets-loops.md §2, §5
#include "core/graph.h"
#include "core/impact.h"
#include "core/node.h"
#include "core/timeline.h"
#include "nodes/base/geo_accumulator.h"

#include <algorithm>
#include <functional>
#include <map>
#include <numeric>

namespace vfx {
namespace {

// ---------------------------------------------------------------- port wiring

// §5.2: which inner input nodes are the piece / feedback / plain inputs.
LoopPlan makePlan(const Node& c, bool wantPiece, bool feedbackLoop, const char* noPieceReason) {
    LoopPlan plan;
    const size_t np = c.inputPorts.size(), no = c.outputPorts.size();
    plan.modes.assign(np, LoopInputMode::Plain);
    plan.feedbackOutput.assign(np, -1);
    plan.feedbackInput.assign(no, -1);
    std::vector<std::string> want(np, "auto");
    for (size_t p = 0; p < np; ++p) {
        const Node* in = c.sub ? c.sub->find(c.inputPorts[p]) : nullptr;
        const int k = in ? in->def->paramIndex("loop") : -1;
        if (k >= 0) want[p] = in->params[(size_t)k].s;
    }
    auto portName = [&](size_t p) { return c.def->inputs[p].name; };
    if (wantPiece) {
        for (size_t p = 0; p < np; ++p) {
            if (want[p] != "piece") continue;
            if (c.def->inputs[p].type != DataType::Geometry) {
                plan.error = "input '" + portName(p) + "' has loop = piece but is not a geometry input: pieces are geometry";
            } else if (plan.piecePort >= 0) {
                plan.error = "inputs '" + portName((size_t)plan.piecePort) + "' and '" + portName(p) + "' both have loop = piece: only one input receives the pieces";
            } else {
                plan.piecePort = (int)p;
            }
        }
        for (size_t p = 0; p < np && plan.piecePort < 0; ++p)
            if (want[p] == "auto" && c.def->inputs[p].type == DataType::Geometry) plan.piecePort = (int)p;
        if (plan.piecePort < 0 && plan.error.empty())
            plan.error = "the loop has no geometry input to take pieces from: add a flow.input_geo node inside and connect the geometry to split "
                         "(or set method to number to loop a fixed number of times)";
    } else {
        for (size_t p = 0; p < np; ++p)
            if (want[p] == "piece" && plan.error.empty())
                plan.error = "input '" + portName(p) + "' has loop = piece, but " + noPieceReason + ": set its loop parameter to auto, input or feedback";
    }
    size_t slot = 0; // position among the inputs that can feed back
    for (size_t p = 0; p < np; ++p) {
        if ((int)p == plan.piecePort || want[p] == "input" || want[p] == "piece") continue;
        const size_t out = slot++;
        const bool pair = feedbackLoop && out < no && c.def->outputs[out].type == c.def->inputs[p].type;
        if (want[p] == "feedback" && plan.error.empty()) {
            if (!feedbackLoop)
                plan.error = "input '" + portName(p) + "' has loop = feedback, but the loop gathers with merge: set gather to feedback (or the input's loop parameter to auto)";
            else if (!pair)
                plan.error = "input '" + portName(p) + "' has loop = feedback, but " +
                             (out < no ? "output '" + c.def->outputs[out].name + "' at the same position has another data type"
                                       : std::string("there is no output at the same position")) +
                             ": the previous iteration's result comes from the output with the same position and data type";
        }
        if (!pair) continue;
        plan.modes[p] = LoopInputMode::Feedback;
        plan.feedbackOutput[p] = (int)out;
        plan.feedbackInput[out] = (int)p;
    }
    if (plan.piecePort >= 0) plan.modes[(size_t)plan.piecePort] = LoopInputMode::Piece;
    return plan;
}

// The outer value of every feedback input before the first iteration.
std::vector<DataPtr> initialFeedback(CookContext& ctx, const LoopPlan& plan) {
    const Node& n = ctx.node();
    std::vector<DataPtr> carried(n.inputPorts.size());
    for (size_t p = 0; p < carried.size(); ++p) {
        if (plan.modes[p] != LoopInputMode::Feedback) continue;
        if (ctx.hasInput((int)p)) {
            carried[p] = ctx.input((int)p);
        } else if (n.def->inputs[p].type == DataType::Geometry) {
            carried[p] = std::make_shared<Geometry>(); // an unconnected geometry feedback starts empty
        } else {
            ctx.fail("feedback input '" + n.def->inputs[p].name + "' is not connected: the first iteration needs a starting " +
                     dataTypeName(n.def->inputs[p].type));
        }
    }
    return carried;
}

void checkCount(CookContext& ctx, long long count, const std::string& why) {
    const long long cap = std::max(0, ctx.i("max_iterations"));
    if (count > cap)
        ctx.fail("the loop would run " + std::to_string(count) + " iterations (" + why + "), more than max_iterations = " + std::to_string(cap) +
                 ": lower the count / use coarser pieces, or raise max_iterations if that many iterations are intended");
}

// Zero iterations of a feedback loop: outputs that have a feedback input pass the outer value through.
void passThrough(CookContext& ctx, const LoopPlan& plan, const std::vector<DataPtr>& carried) {
    const Node& n = ctx.node();
    for (size_t j = 0; j < n.outputPorts.size(); ++j) {
        const int in = plan.feedbackInput[j];
        if (in < 0)
            ctx.fail("the loop runs 0 iterations and output '" + n.def->outputs[j].name + "' has no feedback input whose value could be passed through");
        ctx.setOutput((int)j, carried[(size_t)in]);
    }
}

// One feedback loop: `count` iterations, `pieces` (may be empty) go to the piece port.
void runFeedback(CookContext& ctx, const LoopPlan& plan, int count, const std::vector<GeometryPtr>& pieces, const std::vector<double>& values) {
    const Node& n = ctx.node();
    const size_t no = n.outputPorts.size();
    std::vector<DataPtr> carried = initialFeedback(ctx, plan);
    if (count <= 0) {
        passThrough(ctx, plan, carried);
        return;
    }
    std::vector<DataPtr> outs(no);
    for (int k = 0; k < count; ++k) {
        for (size_t p = 0; p < carried.size(); ++p)
            if (plan.modes[p] == LoopInputMode::Feedback) ctx.setCarried((int)p, carried[p]);
        if (plan.piecePort >= 0) ctx.setCarried(plan.piecePort, pieces[(size_t)k]);
        ctx.beginIteration(k, count, values.empty() ? (double)k : values[(size_t)k]);
        const bool last = k + 1 == count;
        for (size_t j = 0; j < no; ++j)
            if (last || plan.feedbackInput[j] >= 0) outs[j] = ctx.cookInner((int)j);
        for (size_t j = 0; j < no; ++j)
            if (plan.feedbackInput[j] >= 0) carried[(size_t)plan.feedbackInput[j]] = outs[j];
    }
    for (size_t j = 0; j < no; ++j) ctx.setOutput((int)j, outs[j]);
}

// ---------------------------------------------------------------- flow.repeat

void cookRepeat(CookContext& ctx) {
    const LoopPlan& plan = ctx.loopPlan();
    const int count = std::max(0, ctx.i("iterations"));
    checkCount(ctx, count, "iterations = " + std::to_string(count));
    if (count > 1 && std::none_of(plan.modes.begin(), plan.modes.end(), [](LoopInputMode m) { return m == LoopInputMode::Feedback; }))
        ctx.warn("no input feeds back, so every iteration computes the same thing: give the loop an input and an output of the same data type at the "
                 "same position (the output becomes the input of the next iteration), or use $ITER with flow.foreach (method = number) to gather the iterations");
    runFeedback(ctx, plan, count, {}, {});
}

NodeTypeDef makeRepeat() {
    NodeTypeDef d;
    d.name = "flow.repeat";
    d.label = "Repeat (Feedback Loop)";
    d.category = "Flow/Loop";
    d.description =
        "Runs its inner graph `iterations` times. An input and an output of the same data type at the same position form a feedback pair: the "
        "first iteration gets the outer input, every later one the previous iteration's output; the result is the last iteration. Other inputs are "
        "the same every time. Inner expressions can use $ITER (0-based), $NUMITER and $VALUE.";
    d.params = {
        P::Int("iterations", 4).range(0, 32).minHard(0).tip("Number of iterations. 0 passes the feedback inputs through."),
        P::Int("max_iterations", 1000).range(1, 10000).minHard(0).tip("Safety limit: the loop fails before it starts when it would run more iterations than this."),
    };
    d.container = ContainerKind::Loop;
    d.loopPlan = [](const Node& c, const std::function<const ParamValue&(std::string_view)>&) {
        return makePlan(c, false, true, "flow.repeat has no pieces (use flow.foreach)");
    };
    d.cook = cookRepeat;
    return d;
}

// ---------------------------------------------------------------- flow.foreach: pieces

struct Pieces {
    std::vector<GeometryPtr> geo;
    std::vector<double> values;
};

// Builds one geometry per piece from element -> piece maps (-1 = in no piece). Linear in the input size.
std::vector<GeometryPtr> buildPieces(const Geometry& src, const std::vector<int>& pointPiece, const std::vector<int>& primPiece, size_t count) {
    std::vector<std::vector<int>> piecePoints(count), piecePrims(count);
    for (size_t i = 0; i < pointPiece.size(); ++i)
        if (pointPiece[i] >= 0) piecePoints[(size_t)pointPiece[i]].push_back((int)i);
    for (size_t r = 0; r < primPiece.size(); ++r)
        if (primPiece[r] >= 0) piecePrims[(size_t)primPiece[r]].push_back((int)r);
    struct Copy {
        Attribute* to;
        const Attribute* from;
    };
    auto pair = [](AttributeSet& to, const AttributeSet& from) {
        to.matchAttributes(from);
        std::vector<Copy> out;
        for (auto& a : to.all())
            if (const Attribute* o = from.find(a.name)) out.push_back({&a, o});
        return out;
    };
    std::vector<int> remap(src.pointCount(), -1);
    std::vector<int> corners;
    std::vector<GeometryPtr> out(count);
    for (size_t k = 0; k < count; ++k) {
        auto g = std::make_shared<Geometry>();
        const std::vector<int>& pts = piecePoints[k];
        const auto pc = pair(g->points, src.points);
        g->addPoints(pts.size());
        for (size_t i = 0; i < pts.size(); ++i) {
            remap[(size_t)pts[i]] = (int)i;
            for (const Copy& c : pc) c.to->copyFrom(*c.from, (size_t)pts[i], i);
        }
        const auto vc = pair(g->vertices, src.vertices);
        const auto rc = pair(g->prims, src.prims);
        for (int r : piecePrims[k]) {
            const int n = src.primVertexCount((size_t)r), start = src.primVertexStart((size_t)r);
            corners.resize((size_t)n);
            for (int c = 0; c < n; ++c) corners[(size_t)c] = remap[(size_t)src.vertexPoint[(size_t)(start + c)]];
            const int nr = g->addPrim(corners, src.primClosed[(size_t)r] != 0);
            const int nstart = g->primVertexStart((size_t)nr);
            for (const Copy& c : rc) c.to->copyFrom(*c.from, (size_t)r, (size_t)nr);
            for (int cnr = 0; cnr < n; ++cnr)
                for (const Copy& c : vc) c.to->copyFrom(*c.from, (size_t)(start + cnr), (size_t)(nstart + cnr));
        }
        g->detail.matchAttributes(src.detail);
        if (g->detail.size() > 0 && src.detail.size() > 0) g->detail.copyElement(src.detail, 0, 0);
        for (int p : pts) remap[(size_t)p] = -1;
        out[k] = std::move(g);
    }
    return out;
}

std::string intStringAttributes(const Geometry& g) {
    std::string names;
    auto list = [&](const AttributeSet& set, const char* owner) {
        for (const auto& a : set.all())
            if (a.type != AttribType::Float) names += (names.empty() ? "" : ", ") + a.name + " (" + owner + ")";
    };
    list(g.prims, "primitive");
    list(g.points, "point");
    return names.empty() ? "none" : names;
}

// `checkCount(n)` runs once the number of pieces is known and before any piece is built: a request over
// max_iterations fails without allocating the pieces (spec 16 §5.4).
Pieces splitByAttribute(CookContext& ctx, const Geometry& g, const std::string& name, const std::function<void(size_t)>& checkCount) {
    const Attribute* prim = g.prims.find(name);
    const Attribute* point = g.points.find(name);
    const Attribute* a = prim && prim->type != AttribType::Float ? prim : point && point->type != AttribType::Float ? point : nullptr;
    if (!a) {
        if (prim || point)
            ctx.fail("attribute '" + name + "' is a float attribute; for-each needs an int or string attribute to tell pieces apart (int / string attributes here: " +
                     intStringAttributes(g) + ")");
        ctx.fail("the piece input has no attribute '" + name + "' (int / string attributes here: " + intStringAttributes(g) +
                 "); set attribute to one of them, or use method = connected to split by connectivity");
    }
    const bool byPrim = a == prim;
    const size_t n = byPrim ? g.primCount() : g.pointCount();
    std::vector<int> elemPiece(n, -1);
    Pieces out;
    size_t count = 0;
    if (a->type == AttribType::Int) {
        std::map<int32_t, int> ids;
        for (size_t i = 0; i < n; ++i) ids.emplace(a->i[i], 0);
        for (auto& [value, id] : ids) {
            id = (int)count++;
            out.values.push_back((double)value);
        }
        for (size_t i = 0; i < n; ++i) elemPiece[i] = ids[a->i[i]];
    } else {
        std::map<std::string, int> ids;
        for (size_t i = 0; i < n; ++i) ids.emplace(a->s[i], 0);
        for (auto& [value, id] : ids) {
            id = (int)count;
            out.values.push_back((double)count++);
        }
        for (size_t i = 0; i < n; ++i) elemPiece[i] = ids[a->s[i]];
    }
    checkCount(count);
    std::vector<int> pointPiece(g.pointCount(), -1), primPiece(g.primCount(), -1);
    if (byPrim) {
        primPiece = elemPiece;
        // A point shared by prims of two pieces goes to each of them: collect per piece below instead of one id per point.
        std::vector<int> mark(g.pointCount(), -1);
        std::vector<std::vector<int>> prims(count);
        for (size_t r = 0; r < g.primCount(); ++r) prims[(size_t)primPiece[r]].push_back((int)r);
        bool shared = false;
        for (size_t r = 0; r < g.primCount() && !shared; ++r)
            for (int c = 0; c < g.primVertexCount(r); ++c) {
                const int p = g.primPoint(r, c);
                if (mark[(size_t)p] >= 0 && mark[(size_t)p] != primPiece[r]) shared = true;
                mark[(size_t)p] = primPiece[r];
            }
        if (!shared) {
            pointPiece = mark;
            out.geo = buildPieces(g, pointPiece, primPiece, count);
        } else {
            // Rare (pieces sharing points): build each piece on its own.
            out.geo.resize(count);
            for (size_t k = 0; k < count; ++k) {
                std::vector<int> pp(g.pointCount(), -1), rp(g.primCount(), -1);
                for (int r : prims[k]) {
                    rp[(size_t)r] = 0;
                    for (int c = 0; c < g.primVertexCount((size_t)r); ++c) pp[(size_t)g.primPoint((size_t)r, c)] = 0;
                }
                out.geo[k] = buildPieces(g, pp, rp, 1)[0];
            }
        }
    } else {
        pointPiece = elemPiece;
        for (size_t r = 0; r < g.primCount(); ++r) {
            const int nv = g.primVertexCount(r);
            if (nv == 0) continue;
            int piece = pointPiece[(size_t)g.primPoint(r, 0)];
            for (int c = 1; c < nv && piece >= 0; ++c)
                if (pointPiece[(size_t)g.primPoint(r, c)] != piece) piece = -1;
            primPiece[r] = piece; // a primitive spanning two pieces belongs to neither
        }
        out.geo = buildPieces(g, pointPiece, primPiece, count);
    }
    return out;
}

Pieces splitConnected(const Geometry& g, const std::function<void(size_t)>& checkCount) {
    const size_t np = g.pointCount();
    std::vector<int> parent(np);
    std::iota(parent.begin(), parent.end(), 0);
    auto find = [&](int x) {
        while (parent[(size_t)x] != x) {
            parent[(size_t)x] = parent[(size_t)parent[(size_t)x]];
            x = parent[(size_t)x];
        }
        return x;
    };
    for (size_t r = 0; r < g.primCount(); ++r) {
        const int nv = g.primVertexCount(r);
        if (nv == 0) continue;
        int a = find(g.primPoint(r, 0));
        for (int c = 1; c < nv; ++c) {
            const int b = find(g.primPoint(r, c));
            if (a == b) continue;
            const int lo = std::min(a, b), hi = std::max(a, b);
            parent[(size_t)hi] = lo; // the smallest point of a part is its root
            a = lo;
        }
    }
    // Parts are numbered in the order of their first (smallest) point.
    std::vector<int> pieceOfRoot(np, -1), pointPiece(np, -1), primPiece(g.primCount(), -1);
    size_t count = 0;
    for (size_t i = 0; i < np; ++i) {
        const int root = find((int)i);
        if (pieceOfRoot[(size_t)root] < 0) pieceOfRoot[(size_t)root] = (int)count++;
        pointPiece[i] = pieceOfRoot[(size_t)root];
    }
    for (size_t r = 0; r < g.primCount(); ++r)
        if (g.primVertexCount(r) > 0) primPiece[r] = pointPiece[(size_t)g.primPoint(r, 0)];
    checkCount(count);
    Pieces out;
    out.geo = buildPieces(g, pointPiece, primPiece, count);
    for (size_t k = 0; k < count; ++k) out.values.push_back((double)k);
    return out;
}

Pieces splitPoints(const Geometry& g) {
    std::vector<int> pointPiece(g.pointCount());
    std::iota(pointPiece.begin(), pointPiece.end(), 0);
    Pieces out;
    out.geo = buildPieces(g, pointPiece, std::vector<int>(g.primCount(), -1), g.pointCount());
    for (size_t k = 0; k < g.pointCount(); ++k) out.values.push_back((double)k);
    return out;
}

// ---------------------------------------------------------------- flow.foreach: gathering

enum class Combine { Add, Max, Min, Average, Multiply, Over };

void combineFloats(std::vector<float>& acc, const std::vector<float>& in, Combine op) {
    const size_t n = acc.size();
    switch (op) {
        case Combine::Max:
            for (size_t i = 0; i < n; ++i) acc[i] = std::max(acc[i], in[i]);
            break;
        case Combine::Min:
            for (size_t i = 0; i < n; ++i) acc[i] = std::min(acc[i], in[i]);
            break;
        case Combine::Multiply:
            for (size_t i = 0; i < n; ++i) acc[i] *= in[i];
            break;
        default: // Add, Average (divided at the end)
            for (size_t i = 0; i < n; ++i) acc[i] += in[i];
            break;
    }
}

struct Gather {
    DataType type = DataType::Geometry;
    std::string port;
    GeoAccumulator geo;
    std::shared_ptr<Image> image;
    std::shared_ptr<Volume> volume;
    std::shared_ptr<Scene> scene;
    int count = 0;

    void add(CookContext& ctx, const DataPtr& d, Combine op) {
        ++count;
        if (type == DataType::Geometry) {
            geo.add(std::make_shared<Geometry>(*std::static_pointer_cast<const Geometry>(d)));
        } else if (type == DataType::Image) {
            const auto in = std::static_pointer_cast<const Image>(d);
            if (!image) {
                image = std::make_shared<Image>(*in);
                return;
            }
            if (in->width != image->width || in->height != image->height)
                ctx.fail("output '" + port + "': iteration " + std::to_string(count - 1) + " produced a " + std::to_string(in->width) + "x" + std::to_string(in->height) +
                         " image but the earlier ones are " + std::to_string(image->width) + "x" + std::to_string(image->height) +
                         "; images are combined pixel by pixel and must have one size");
            if (op == Combine::Over) {
                for (size_t i = 0; i < image->pixelCount(); ++i) {
                    float* dst = &image->data[i * 4];
                    const float* src = &in->data[i * 4];
                    const float a = std::clamp(src[3], 0.0f, 1.0f);
                    for (int c = 0; c < 3; ++c) dst[c] = dst[c] * (1 - a) + src[c] * a;
                    dst[3] = a + dst[3] * (1 - a);
                }
            } else {
                combineFloats(image->data, in->data, op);
            }
        } else if (type == DataType::Volume) {
            const auto in = std::static_pointer_cast<const Volume>(d);
            if (op == Combine::Over) ctx.fail("output '" + port + "': combine = over works on images only; use add, max, min, average or multiply for volumes");
            if (!volume) {
                volume = std::make_shared<Volume>(*in);
                return;
            }
            if (in->nx != volume->nx || in->ny != volume->ny || in->nz != volume->nz || in->components != volume->components)
                ctx.fail("output '" + port + "': iteration " + std::to_string(count - 1) + " produced a volume of another resolution or component count; "
                         "volumes are combined voxel by voxel and must have one layout");
            combineFloats(volume->data, in->data, op);
        } else {
            const auto in = std::static_pointer_cast<const Scene>(d);
            if (!scene) {
                scene = std::make_shared<Scene>(*in);
                return;
            }
            scene->items.insert(scene->items.end(), in->items.begin(), in->items.end());
            scene->lights.insert(scene->lights.end(), in->lights.begin(), in->lights.end());
            addImpactEvents(scene->impact.events, in->impact.events); // docs/spec/29-impact.md §3.3, evaluated in finish()
            appendMarkers(scene->markers, in->markers); // docs/spec/28-timeline.md REQ-TL-002
            if (!scene->hasEnvironment && in->hasEnvironment) {
                scene->environment = in->environment;
                scene->post = in->post;
                scene->camera = in->camera;
                scene->hasEnvironment = true;
            }
        }
    }

    DataPtr finish(CookContext& ctx, Combine op) {
        if (type == DataType::Geometry) {
            auto out = std::make_shared<Geometry>();
            geo.finishInto(*out);
            return out;
        }
        if (count == 0)
            ctx.fail("the loop ran 0 iterations, so there is nothing to combine for output '" + port + "' (" + dataTypeName(type) +
                     "): give it at least one piece / iteration");
        if (op == Combine::Average && count > 1) {
            const float inv = 1.0f / (float)count;
            if (image)
                for (float& v : image->data) v *= inv;
            if (volume)
                for (float& v : volume->data) v *= inv;
        }
        if (type == DataType::Image) return image;
        if (type == DataType::Volume) return volume;
        if (count > 1 && !scene->impact.events.empty()) {
            scene->impact = evaluateImpactEvents(scene->impact.events, ctx.fps());
            if (const std::string w = impactFlashWarning(impactFlashesPerSecond(scene->impact.events, ctx.fps())); !w.empty()) ctx.warn(w);
        }
        return scene;
    }
};

void cookForeach(CookContext& ctx) {
    const Node& n = ctx.node();
    const LoopPlan& plan = ctx.loopPlan();
    const bool byNumber = ctx.menuIs("method", "number");
    Pieces pieces;
    int count = 0;
    std::string why;
    if (byNumber) {
        count = std::max(0, ctx.i("count"));
        why = "count = " + std::to_string(count);
    } else {
        GeometryPtr src = ctx.geo(plan.piecePort);
        if (!src) ctx.fail("the piece input '" + n.def->inputs[(size_t)plan.piecePort].name + "' is not connected: connect the geometry to split into pieces");
        if (ctx.menuIs("method", "attribute")) {
            pieces = splitByAttribute(ctx, *src, ctx.s("attribute"), [&](size_t k) {
                checkCount(ctx, (long long)k, std::to_string(k) + " values of attribute '" + ctx.s("attribute") + "'");
            });
            why = std::to_string(pieces.geo.size()) + " values of attribute '" + ctx.s("attribute") + "'";
        } else if (ctx.menuIs("method", "connected")) {
            pieces = splitConnected(*src, [&](size_t k) { checkCount(ctx, (long long)k, std::to_string(k) + " connected pieces"); });
            why = std::to_string(pieces.geo.size()) + " connected pieces";
        } else {
            if (src->pointCount() > (size_t)std::max(0, ctx.i("max_iterations")))
                checkCount(ctx, (long long)src->pointCount(), std::to_string(src->pointCount()) + " points");
            pieces = splitPoints(*src);
            why = std::to_string(pieces.geo.size()) + " points";
        }
        count = (int)pieces.geo.size();
    }
    checkCount(ctx, count, why);

    if (ctx.menuIs("gather", "feedback")) {
        runFeedback(ctx, plan, count, pieces.geo, pieces.values);
        return;
    }
    const Combine op = (Combine)ctx.menu("combine");
    const size_t no = n.outputPorts.size();
    std::vector<Gather> gather(no);
    for (size_t j = 0; j < no; ++j) {
        gather[j].type = n.def->outputs[j].type;
        gather[j].port = n.def->outputs[j].name;
    }
    for (int k = 0; k < count; ++k) {
        if (plan.piecePort >= 0) ctx.setCarried(plan.piecePort, pieces.geo[(size_t)k]);
        ctx.beginIteration(k, count, pieces.values.empty() ? (double)k : pieces.values[(size_t)k]);
        for (size_t j = 0; j < no; ++j) gather[j].add(ctx, ctx.cookInner((int)j), op);
    }
    for (size_t j = 0; j < no; ++j) ctx.setOutput((int)j, gather[j].finish(ctx, op));
}

NodeTypeDef makeForeach() {
    NodeTypeDef d;
    d.name = "flow.foreach";
    d.label = "For Each";
    d.category = "Flow/Loop";
    d.description =
        "Runs its inner graph once per piece of a geometry (per value of an int / string attribute such as piece or name, per connected part, "
        "per point) or a fixed number of times, and gathers the results: geometry is merged, images and volumes are combined. Inside, the first "
        "flow.input_geo yields the current piece; $ITER is the iteration, $NUMITER the count and $VALUE the piece's attribute value.";
    d.params = {
        P::Menu("method", {"attribute", "connected", "point", "number"}, 0)
            .tip("attribute = one iteration per value of an int or string attribute; connected = per connected part; point = per point; "
                 "number = `count` iterations without a piece input."),
        P::String("attribute", "piece").showIf("method==attribute").tip("Int or string attribute that tells the pieces apart (primitive attribute first, then point)."),
        P::Int("count", 4).range(0, 32).minHard(0).showIf("method==number").tip("Number of iterations for method = number."),
        P::Menu("gather", {"merge", "feedback"}, 0)
            .tip("merge = combine the results of all iterations; feedback = like flow.repeat: an input with a matching output receives the previous "
                 "iteration's result and the output is the last iteration."),
        P::Menu("combine", {"add", "max", "min", "average", "multiply", "over"}, 0)
            .showIf("gather==merge")
            .tip("How image and volume results of the iterations are combined (geometry is always merged). over composites each iteration over the previous ones by alpha (images only)."),
        P::Int("max_iterations", 1000).range(1, 10000).minHard(0).tip("Safety limit: the loop fails before it starts when it would run more iterations than this."),
    };
    d.container = ContainerKind::Loop;
    d.loopPlan = [](const Node& c, const std::function<const ParamValue&(std::string_view)>& param) {
        const bool byNumber = param("method").s == "number";
        return makePlan(c, !byNumber, param("gather").s == "feedback", "method = number has no pieces");
    };
    d.cook = cookForeach;
    return d;
}

VFX_REGISTER_NODE(makeRepeat);
VFX_REGISTER_NODE(makeForeach);

} // namespace
} // namespace vfx

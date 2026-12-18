#include "core/evaluator.h"

#include "core/hash.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>

namespace vfx {

namespace {

uint64_t frameBitsOf(double frame) {
    if (frame == 0) frame = 0; // -0 -> +0
    uint64_t b;
    std::memcpy(&b, &frame, sizeof(b));
    return b;
}
constexpr uint64_t kStaticFrame = 0x7ff8dead00000000ull; // key for time-independent results

bool hasToken(const std::string& src, std::initializer_list<const char*> tokens) {
    auto isIdent = [](char c) { return std::isalnum((unsigned char)c) || c == '_'; };
    for (const char* tok : tokens) {
        const size_t len = std::strlen(tok);
        for (size_t pos = src.find(tok); pos != std::string::npos; pos = src.find(tok, pos + 1))
            if (pos + len >= src.size() || !isIdent(src[pos + len])) return true;
    }
    return false;
}

// Lexical check for time variables in a snippet (Code parameter). False positives (e.g. inside a
// comment) only cost extra cooks; false negatives would produce stale results.
bool snippetUsesTime(const std::string& src) { return hasToken(src, {"$F", "$T", "$TN", "@Frame", "@Time"}); }
bool snippetUsesLoopVar(const std::string& src) { return hasToken(src, {"$ITER", "$NUMITER", "$VALUE"}); }
bool isLoopVar(const std::string& name) { return name == "ITER" || name == "NUMITER" || name == "VALUE"; }

uint64_t bit(size_t index) { return 1ull << std::min<size_t>(index, 63); }

// Conservative: could anything in this graph (at any depth) change with time by itself?
bool mayVaryWithTime(const Graph& g) {
    for (const auto& n : g.nodes()) {
        if (n->def->time == TimeBehavior::Dependent || n->def->timeDependent) return true;
        for (size_t k = 0; k < n->params.size(); ++k) {
            const ParamValue& pv = n->params[k];
            if (n->def->params[k].type == ParamType::Code && snippetUsesTime(pv.s)) return true;
            for (const std::string& e : pv.expr)
                if (!e.empty() && snippetUsesTime(e)) return true;
        }
        if (n->sub && mayVaryWithTime(*n->sub)) return true;
    }
    return false;
}

bool isTextType(ParamType t) { return t == ParamType::String || t == ParamType::Code || t == ParamType::File; }

// Nodes that may be cooking at once along one chain of inputs, counted over all nesting levels (REQ-SUBNET-009).
constexpr size_t kMaxCookDepth = 2000;

// Calls fn(text) for every string literal of a snippet that starts with "../" (ch("../name") or
// ch('../name'): the lexer accepts both quotes). Lexical: extra matches only cost cooks.
template <class Fn>
void forEachOuterLiteral(const std::string& src, Fn&& fn) {
    for (size_t pos = 0; pos + 4 <= src.size(); ++pos) {
        const char q = src[pos];
        if ((q != '"' && q != '\'') || src.compare(pos + 1, 3, "../") != 0) continue;
        const size_t end = src.find(q, pos + 1);
        if (end == std::string::npos) break;
        fn(std::string_view(src).substr(pos + 1, end - pos - 1));
    }
}

} // namespace

// A request to stop inside a container and cook one of its inner nodes (cookPath).
struct Evaluator::Probe {
    NodeId node = 0; // the container being cooked for the probe
    const std::vector<NodeId>* path = nullptr;
    size_t pos = 0;
    int output = 0;
    double frame = 0;
    const std::vector<int>* iterations = nullptr;
    size_t iterPos = 0;
    int iteration = 0;
    bool fired = false;
    DataPtr result;
};

Evaluator::Evaluator(const Graph* graph) : graph_(graph) {}
Evaluator::~Evaluator() = default;

// ---------------------------------------------------------------- analysis (signature / time dependence)

void Evaluator::clearStamps() {
    stamped_.clear();
    for (auto& [id, ch] : children_) ch->clearStamps();
}

uint64_t Evaluator::evalContentStamp(const Node& n) const {
    if (!n.def->contentStamp) return 0;
    try {
        return n.def->contentStamp(n, [&](std::string_view name) -> const ParamValue& {
            const int k = n.def->paramIndex(name);
            if (k < 0) throw std::logic_error("internal error: contentStamp read unknown parameter '" + std::string(name) + "'");
            return rawResolved(n, (size_t)k);
        });
    } catch (...) {
        return 0;
    }
}

bool Evaluator::externalChanged() const {
    for (const auto& [id, prev] : stamped_) {
        const Node* n = graph_->find(id);
        if (!n || !n->def->contentStamp) return true;
        if (evalContentStamp(*n) != prev) return true;
    }
    for (const auto& [id, ch] : children_)
        if (ch->externalChanged()) return true;
    return false;
}

void Evaluator::resetAnalysis() {
    analysis_.clear();
    clearStamps();
    analysedRevision_ = graph_->revision();
    analysedUid_ = graph_->uid();
    // Drop status/state of nodes that no longer exist.
    for (auto it = status_.begin(); it != status_.end();) it = graph_->find(it->first) ? std::next(it) : status_.erase(it);
    for (auto it = state_.begin(); it != state_.end();) it = graph_->find(it->first) ? std::next(it) : state_.erase(it);
    for (auto it = children_.begin(); it != children_.end();) {
        const Node* n = graph_->find(it->first);
        it = n && n->sub ? std::next(it) : children_.erase(it);
    }
}

void Evaluator::refreshAnalysis() {
    if (analysedRevision_ == graph_->revision() && analysedUid_ == graph_->uid() && !externalChanged()) return;
    resetAnalysis();
}

const std::vector<Link>& Evaluator::links(const Node& n, size_t port, std::vector<Link>& scratch) const {
    const std::vector<Link>& raw = n.inputs[port];
    if (!scope_.anyAbsent || raw.empty()) return raw;
    auto absent = [&](const Link& l) {
        auto it = scope_.portOf.find(l.node);
        return it != scope_.portOf.end() && (size_t)it->second < scope_.absent.size() && scope_.absent[(size_t)it->second];
    };
    if (std::none_of(raw.begin(), raw.end(), absent)) return raw;
    scratch.clear();
    for (const Link& l : raw)
        if (!absent(l)) scratch.push_back(l);
    return scratch;
}

Evaluator::ParamInfo Evaluator::paramInfo(const Node& n, size_t k) {
    ParamInfo pi;
    const ParamDef& pd = n.def->params[k];
    const ParamValue& pv = n.params[k];
    auto outerRef = [&](std::string_view ref) {
        int levels = 0;
        while (ref.rfind("../", 0) == 0) {
            ref.remove_prefix(3);
            ++levels;
        }
        if (levels > 1) {
            pi.deep = true;
        } else if (levels == 1 && scope_.container) {
            int idx = scope_.container->def->paramIndex(ref);
            if (idx < 0)
                if (const size_t dot = ref.rfind('.'); dot != std::string_view::npos) idx = scope_.container->def->paramIndex(ref.substr(0, dot));
            if (idx >= 0) pi.params |= bit((size_t)idx);
        }
    };
    // A snippet runs in this node, whichever parameter its text comes from: its time variables, loop
    // variables and ch("../name") references count relative to this node.
    auto snippet = [&](const std::string& src) {
        pi.time = pi.time || snippetUsesTime(src);
        pi.iter = pi.iter || (scope_.loop && snippetUsesLoopVar(src));
        forEachOuterLiteral(src, outerRef);
    };
    if (!pv.link.empty()) {
        outerRef(pv.link);
        if (pd.type == ParamType::Code) {
            const ParamValue& rv = rawResolved(n, k);
            if (rv.link.empty()) snippet(rv.s);
        }
        return pi;
    }
    if (pd.type == ParamType::Code) snippet(pv.s);
    for (int c = 0; c < pd.components(); ++c) {
        if (pv.expr[c].empty()) continue;
        try {
            auto prog = program(pv.expr[c]);
            if (prog->usesTime()) pi.time = true;
            for (const std::string& u : prog->uniforms()) {
                if (scope_.loop && isLoopVar(u)) pi.iter = true;
                else if (u.rfind("ch:../", 0) == 0) outerRef(std::string_view(u).substr(3));
            }
        } catch (const ExprError&) {
            // reported when the node cooks
        }
    }
    return pi;
}

const Evaluator::Analysis& Evaluator::analyse(NodeId id, int depth) {
    auto it = analysis_.find(id);
    if (it != analysis_.end()) return it->second;
    const Node* n = graph_->find(id);
    Analysis a;
    if (!n || depth > 4096) return analysis_[id] = a;
    Hasher h;
    h.str(n->def->name).i32(n->bypass ? 1 : 0);
    // Scenes carry node names (the layer's own and those of its sources): equal nodes with other names are not the same.
    const bool named = !n->def->outputs.empty() && n->def->outputs[0].type == DataType::Scene;
    if (named) h.str(n->name);
    bool exprTime = false, baseTime = false;
    std::vector<ParamInfo> pinfo(n->sub ? n->params.size() : 0);
    for (size_t k = 0; k < n->params.size(); ++k) {
        n->params[k].hash(n->def->params[k], h);
        ParamInfo pi = paramInfo(*n, k);
        a.iter = a.iter || pi.iter;
        a.deep = a.deep || pi.deep;
        a.params |= pi.params;
        // What the parameter reads from outside decides whether it changes with time.
        pi.time = pi.time || (pi.params & scope_.paramTime) != 0 || (pi.deep && scope_.deepTime) || (pi.iter && scope_.loop && scope_.loop->scope_.iterTime);
        if (n->sub) {
            pinfo[k] = pi;
            // A promoted parameter matters only through the inner nodes that read it.
            if (k < n->baseParamCount) baseTime = baseTime || pi.time;
        } else {
            exprTime = exprTime || pi.time;
        }
    }
    bool inputTime = false;
    if (n->def->interfaceRole == InterfaceRole::Input && scope_.container) {
        auto pit = scope_.portOf.find(n->id);
        if (pit != scope_.portOf.end()) {
            const int port = pit->second;
            const LoopInputMode mode = scope_.mode(port);
            h.i32(0x1f00).i32(port).i32((int)mode);
            if (mode == LoopInputMode::Piece) {
                a.iter = true;
                inputTime = scope_.iterTime;
            } else if (mode == LoopInputMode::Feedback) {
                a.fb = true;
                inputTime = scope_.loopTime;
            } else {
                a.ports |= bit((size_t)port);
                inputTime = (scope_.portTime & bit((size_t)port)) != 0;
            }
        }
    }
    std::vector<Link> scratch;
    for (size_t p = 0; p < n->inputs.size(); ++p) {
        const std::vector<Link> ls = links(*n, p, scratch); // copied: the recursion below reuses nothing of it
        h.u64(ls.size());
        for (const Link& l : ls) {
            const Analysis up = analyse(l.node, depth + 1);
            h.u64(up.sig).i32(l.output);
            if (const Node* src = named ? graph_->find(l.node) : nullptr) h.str(src->name);
            inputTime = inputTime || up.timeDependent;
            a.iter = a.iter || up.iter;
            a.fb = a.fb || up.fb;
            a.deep = a.deep || up.deep;
            a.loopDep = a.loopDep || up.loopDep;
            a.ports |= up.ports;
            a.params |= up.params;
        }
    }
    if (n->def->contentStamp) {
        const uint64_t stamp = evalContentStamp(*n);
        h.u64(stamp);
        stamped_.emplace_back(n->id, stamp);
    }
    const ProjectSettings& s = graph_->projectSettings();
    h.f64(s.fps).i32(s.frameStart).i32(s.frameEnd);
    for (const auto& [k, v] : s.globals) h.str(k).f64(v);
    a.osig = a.sig = h.value();

    bool innerTime = false;
    if (n->sub) {
        // The inner graph: the signature covers what the outputs depend on, time dependence comes from it.
        Evaluator& ch = bindChild(*n, pinfo, baseTime);
        Hasher hs;
        hs.u64(a.osig).u64(n->outputPorts.size());
        for (NodeId oid : n->outputPorts) {
            const Analysis oa = ch.analyse(oid, depth + 1);
            hs.u64(oa.sig);
            innerTime = innerTime || oa.timeDependent;
            if (!ch.scope_.isLoop) a.iter = a.iter || oa.iter; // loop variables are visible through subnets
            if (oa.deep) {
                a.deep = true;
                a.params = ~0ull;
            }
        }
        a.sig = hs.value();
        if (ch.scope_.isLoop) innerTime = innerTime || ch.scope_.iterTime;
    }

    // Must match the pass-through test in cookNode: a bypassed node hands on input 0 of the requested
    // frame, whatever the node type would do with time.
    const bool passThrough = n->bypass && !n->def->inputs.empty() && !n->def->outputs.empty() &&
                             n->def->inputs[0].type == n->def->outputs[0].type && !links(*n, 0, scratch).empty();
    if (passThrough) {
        a.timeDependent = inputTime;
    } else if (n->sub) {
        a.timeDependent = baseTime || innerTime || n->def->time == TimeBehavior::Dependent;
    } else {
        switch (n->def->time) {
            case TimeBehavior::Dependent: a.timeDependent = true; break;
            case TimeBehavior::Independent: a.timeDependent = exprTime; break;
            default: a.timeDependent = exprTime || inputTime; break;
        }
    }
    if (!passThrough && !a.timeDependent && n->def->timeDependent) {
        try {
            a.timeDependent = n->def->timeDependent(*n);
        } catch (...) {
            // counts as "not time dependent"
        }
    }
    a.loopDep = a.loopDep || a.fb || (a.iter && scope_.loop) || (a.ports & scope_.portLoop) != 0 || (a.params & scope_.paramLoop) != 0 ||
                (a.deep && scope_.deepLoop);
    return analysis_[id] = a;
}

const ParamValue& Evaluator::rawResolved(const Node& n, size_t k) const {
    const ParamValue* pv = &n.params[k];
    const Evaluator* e = this;
    try {
        for (int hop = 0; hop < 32 && !pv->link.empty(); ++hop) {
            const ParamRef r = e->resolveOuter(pv->link);
            pv = &r.node->params[(size_t)r.index];
            e = r.owner;
        }
    } catch (const ExprError&) {
        // a broken link is reported when the node cooks
    }
    return *pv;
}

Evaluator& Evaluator::bindChild(const Node& c, const std::vector<ParamInfo>& pinfo, bool baseTime) {
    auto& slot = children_[c.id];
    if (!slot) slot = std::make_unique<Evaluator>(c.sub.get());
    Evaluator& ch = *slot;
    ch.graph_ = c.sub.get();
    ch.cacheLimit_ = std::max<size_t>(cacheLimit_ / 4, (size_t)1 << 20);
    ch.resetAnalysis();
    Scope& s = ch.scope_;
    s.parent = this;
    s.container = &c;
    s.isLoop = c.baseDef->container == ContainerKind::Loop;
    s.loop = s.isLoop ? &ch : scope_.loop;
    s.portOf.clear();
    const size_t np = c.inputPorts.size();
    for (size_t p = 0; p < np; ++p) s.portOf[c.inputPorts[p]] = (int)p;
    s.plan = LoopPlan();
    if (s.isLoop && c.baseDef->loopPlan) {
        try {
            s.plan = c.baseDef->loopPlan(c, [&](std::string_view name) -> const ParamValue& {
                const int k = c.def->paramIndex(name);
                if (k < 0) throw std::logic_error("internal error: loop plan read unknown parameter '" + std::string(name) + "'");
                return rawResolved(c, (size_t)k);
            });
        } catch (const std::exception& e) {
            s.plan = LoopPlan();
            s.plan.error = e.what();
        }
    }
    s.plan.modes.resize(np, LoopInputMode::Plain);
    s.plan.feedbackOutput.resize(np, -1);
    s.plan.feedbackInput.resize(c.outputPorts.size(), -1);
    if (s.plan.piecePort >= (int)np) s.plan.piecePort = -1;

    s.absent.assign(np, 0);
    s.anyAbsent = false;
    s.portTime = s.portLoop = 0;
    std::vector<Link> scratch;
    for (size_t p = 0; p < np && p < c.inputs.size(); ++p) {
        const std::vector<Link>& ls = links(c, p, scratch);
        if (ls.empty()) {
            if (s.plan.modes[p] == LoopInputMode::Plain) {
                s.absent[p] = 1;
                s.anyAbsent = true;
            }
            continue;
        }
        const Analysis up = analyse(ls[0].node, 0);
        if (up.timeDependent) s.portTime |= bit(p);
        if (up.loopDep) s.portLoop |= bit(p);
    }
    s.paramTime = s.paramLoop = s.paramCtx = 0;
    for (size_t k = 0; k < pinfo.size(); ++k) {
        const ParamInfo& pi = pinfo[k];
        if (pi.time) s.paramTime |= bit(k);
        if ((pi.iter && scope_.loop) || (pi.params & scope_.paramLoop) != 0 || (pi.deep && scope_.deepLoop)) s.paramLoop |= bit(k);
        if (pi.iter || pi.params || pi.deep) s.paramCtx |= bit(k);
    }
    s.deepTime = scope_.paramTime != 0 || scope_.deepTime;
    s.deepLoop = scope_.paramLoop != 0 || scope_.deepLoop;
    s.iterTime = s.loopTime = false;
    if (s.isLoop) {
        s.iterTime = baseTime || (s.plan.piecePort >= 0 && (s.portTime & bit((size_t)s.plan.piecePort)) != 0);
        s.loopTime = s.iterTime || s.portTime != 0 || s.paramTime != 0 || s.deepTime || mayVaryWithTime(*c.sub);
    }
    return ch;
}

Evaluator* Evaluator::child(NodeId container) const {
    auto it = children_.find(container);
    return it == children_.end() ? nullptr : it->second.get();
}

// Cache keys of what the inner graph reads from outside, for the context the container cooks in now.
void Evaluator::prepareChild(const Node& c) {
    const Analysis a = analyse(c.id, 0); // binds the child when needed
    Evaluator* ch = child(c.id);
    if (!ch) return;
    Scope& s = ch->scope_;
    s.fullEff = effSig(a, false);
    s.outerEff = effSig(a, true);
    const size_t np = c.inputPorts.size();
    s.portKey.assign(np, 0);
    std::vector<Link> scratch;
    for (size_t p = 0; p < np && p < c.inputs.size(); ++p) {
        const std::vector<Link>& ls = links(c, p, scratch);
        if (ls.empty()) continue;
        const Link l = ls[0];
        s.portKey[p] = Hasher().u64(effSig(analyse(l.node, 0))).i32(l.output).value();
    }
    s.paramKey.assign(c.params.size(), 0);
    for (size_t k = 0; k < c.params.size(); ++k) {
        Hasher h;
        c.params[k].hash(c.def->params[k], h);
        // A value that itself reads the context (an expression with $ITER, a link further out) is
        // identified by the context of the container.
        if (s.paramCtx & bit(k)) h.u64(s.outerEff);
        s.paramKey[k] = h.value();
    }
    Hasher hd;
    for (uint64_t k : scope_.paramKey) hd.u64(k);
    s.deepKey = hd.u64(scope_.deepKey).value();
    s.carried.assign(np, nullptr);
    s.iterating = false;
    if (s.isLoop) s.iterKey = s.fbKey = 0;
}

uint64_t Evaluator::effSig(const Analysis& a, bool outer) const {
    const uint64_t sig = outer ? a.osig : a.sig;
    if (!scope_.container || !(a.iter || a.fb || a.deep || a.ports || a.params)) return sig;
    Hasher h;
    h.u64(sig);
    if (a.iter && scope_.loop) h.u64(scope_.loop->scope_.iterKey);
    if (a.fb) h.u64(scope_.fbKey);
    if (a.ports)
        for (size_t p = 0; p < scope_.portKey.size(); ++p)
            if (a.ports & bit(p)) h.u64(p).u64(scope_.portKey[p]);
    if (a.params)
        for (size_t k = 0; k < scope_.paramKey.size(); ++k)
            if (a.params & bit(k)) h.u64(k).u64(scope_.paramKey[k]);
    if (a.deep) h.u64(scope_.deepKey);
    return h.value();
}

uint64_t Evaluator::signature(NodeId node) {
    refreshAnalysis();
    return effSig(analyse(node, 0));
}

bool Evaluator::isTimeDependent(NodeId node) {
    refreshAnalysis();
    return analyse(node, 0).timeDependent;
}

Evaluator::CacheKey Evaluator::keyFor(const Node& node, double frame) {
    const Analysis& a = analyse(node.id, 0);
    return {effSig(a), a.timeDependent ? frameBitsOf(frame) : kStaticFrame};
}

Evaluator* Evaluator::scopeOf(const Graph& g) {
    if (&g == graph_) return this;
    std::vector<const Node*> chain; // containers from `g` outwards
    for (const Graph* x = &g; x != graph_; x = x->parent()) {
        if (!x || !x->owner()) return nullptr;
        chain.push_back(x->owner());
    }
    Evaluator* e = this;
    for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
        e->refreshAnalysis();
        e->analyse((*it)->id, 0);
        e = e->child((*it)->id);
        if (!e) return nullptr;
    }
    return e;
}

// ---------------------------------------------------------------- parameter expressions

Evaluator::ParamRef Evaluator::resolveOuter(std::string_view ref) const {
    const std::string full(ref);
    int levels = 0;
    while (ref.rfind("../", 0) == 0) {
        ref.remove_prefix(3);
        ++levels;
    }
    ParamRef r;
    const Evaluator* e = this;
    for (int l = 0; l < levels; ++l) {
        if (!e->scope_.container)
            throw ExprError("\"" + full + "\" reads a parameter of the enclosing subnet, but " +
                            (l == 0 ? std::string("this node is not inside a subnet, loop or asset")
                                    : "there are only " + std::to_string(l) + " container(s) around this node"));
        r.node = e->scope_.container;
        r.owner = e->scope_.parent;
        e = r.owner;
    }
    if (!r.node) throw ExprError("\"" + full + "\" is not a reference to a container parameter (write \"../name\")");
    r.index = r.node->def->paramIndex(ref);
    if (r.index < 0) {
        const size_t dot = ref.rfind('.');
        if (dot != std::string_view::npos && dot + 2 == ref.size()) {
            const int base = r.node->def->paramIndex(ref.substr(0, dot));
            const size_t c = std::string_view("xyzwrgba").find(ref.back());
            if (base >= 0 && c != std::string_view::npos && (int)(c % 4) < r.node->def->params[(size_t)base].components()) {
                r.index = base;
                r.comp = (int)(c % 4);
            }
        }
    }
    if (r.index < 0) {
        std::string names;
        for (const auto& p : r.node->def->params) names += (names.empty() ? "" : ", ") + p.name;
        throw ExprError("'" + r.node->name + "' has no parameter '" + std::string(ref) + "' (\"" + full + "\"; parameters: " + (names.empty() ? "none" : names) + ")");
    }
    return r;
}

int Evaluator::outerDim(std::string_view ref) const {
    const ParamRef r = resolveOuter(ref);
    const ParamDef& pd = r.node->def->params[(size_t)r.index];
    if (!pd.isNumeric())
        throw ExprError("ch(\"" + std::string(ref) + "\"): '" + pd.name + "' is a " + paramTypeName(pd.type) +
                        " parameter and ch() reads numbers; give the inner parameter the value {\"link\": \"" + std::string(ref) + "\"} instead");
    return r.comp >= 0 ? 1 : std::max(1, pd.components());
}

std::shared_ptr<const ExprProgram> Evaluator::program(const std::string& src) {
    if (src.find("../") == std::string::npos) {
        auto it = programs_.find(src);
        if (it != programs_.end()) return it->second;
        ExprCompileOptions opt;
        opt.expressionMode = true;
        auto p = std::make_shared<const ExprProgram>(ExprProgram::compile(src, opt));
        if (!p->bindings().empty()) throw ExprError("@attributes cannot be used in parameter expressions (found @" + p->bindings()[0].name + ")");
        if (programs_.size() > 4096) programs_.clear();
        programs_[src] = p;
        return p;
    }
    // ch("../name") reads a container parameter whose size (float / vector) is part of the compiled
    // program, so a cached program is reused only while those sizes are the same.
    std::vector<RelProgram>& have = relPrograms_[src];
    for (const RelProgram& rp : have) {
        bool same = true;
        for (const auto& [name, dim] : rp.dims) {
            try {
                same = same && outerDim(name) == dim;
            } catch (const ExprError&) {
                same = false;
            }
        }
        if (same) return rp.program;
    }
    RelProgram rp;
    ExprCompileOptions opt;
    opt.expressionMode = true;
    opt.channelDim = [&](std::string_view name) {
        if (name.rfind("../", 0) != 0) return 0;
        const int d = outerDim(name);
        rp.dims.emplace_back(std::string(name), d);
        return d;
    };
    rp.program = std::make_shared<const ExprProgram>(ExprProgram::compile(src, opt));
    if (!rp.program->bindings().empty())
        throw ExprError("@attributes cannot be used in parameter expressions (found @" + rp.program->bindings()[0].name + ")");
    if (relPrograms_.size() > 1024 || have.size() > 16) {
        auto keep = rp;
        relPrograms_.clear();
        relPrograms_[src].push_back(keep);
        return keep.program;
    }
    have.push_back(rp);
    return rp.program;
}

Vec4 Evaluator::uniformValue(const std::string& name, double frame, const Node* node) {
    const ProjectSettings& s = graph_->projectSettings();
    auto sp = [](double d) { float f = (float)d; return Vec4(f, f, f, f); };
    if (name == "F") return sp(frame);
    if (name == "T") return sp(s.fps > 0 ? frame / s.fps : 0.0);
    if (name == "FPS") return sp(s.fps);
    if (name == "FSTART") return sp(s.frameStart);
    if (name == "FEND") return sp(s.frameEnd);
    if (name == "NFRAMES") return sp(s.frameEnd - s.frameStart + 1);
    if (name == "TN") {
        double span = s.frameEnd - s.frameStart;
        return sp(span > 0 ? (frame - s.frameStart) / span : 0.0);
    }
    if (name == "TINC") return sp(s.fps > 0 ? 1.0 / s.fps : 0.0);
    if (name == "PI") return sp(3.14159265358979323846);
    if (name.rfind("ch:../", 0) == 0) {
        const std::string ref = name.substr(3);
        const ParamRef r = resolveOuter(ref);
        const ParamDef& pd = r.node->def->params[(size_t)r.index];
        if (!pd.isNumeric()) throw ExprError("ch(\"" + ref + "\"): '" + pd.name + "' is not a numeric parameter");
        EvalParams::Entry e;
        try {
            r.owner->evalOne(*r.node, (size_t)r.index, frame, e, 1);
        } catch (const CookError& ex) {
            throw ExprError("ch(\"" + ref + "\"): " + ex.what());
        }
        if (r.comp >= 0) return sp(e.v[r.comp]);
        if (pd.components() <= 1) return sp(e.v[0]);
        return Vec4((float)e.v[0], (float)e.v[1], (float)e.v[2], (float)e.v[3]);
    }
    if (isLoopVar(name) && scope_.loop) {
        const Scope& ls = scope_.loop->scope_;
        return sp(name == "ITER" ? ls.iter : name == "NUMITER" ? ls.numIter : ls.value);
    }
    auto it = s.globals.find(name);
    if (it != s.globals.end()) return sp(it->second);
    if (isLoopVar(name)) throw ExprError("$" + name + " is only defined inside a loop (flow.repeat / flow.foreach)");
    (void)node;
    throw ExprError("unknown variable $" + name +
                    " (built-ins: $F $T $TN $FPS $FSTART $FEND $NFRAMES $TINC $PI; add project globals with set_project_settings)");
}

void Evaluator::evalOne(const Node& node, size_t k, double frame, EvalParams::Entry& e, int depth) {
    const ParamDef& pd = node.def->params[k];
    const ParamValue& pv = node.params[k];
    e.def = &pd;
    e.raw = &pv;
    for (int c = 0; c < 4; ++c) e.v[c] = pv.v[c];
    auto finish = [&](double d, int) {
        if (pd.type == ParamType::Int) d = std::round(d);
        if (pd.type == ParamType::Bool) d = d != 0 ? 1 : 0;
        if (pd.hardMin && d < pd.min) d = pd.min;
        if (pd.hardMax && d > pd.max) d = pd.max;
        return d;
    };
    if (!pv.link.empty()) {
        // The value follows a parameter of an enclosing container.
        if (depth > 32) throw CookError(node.name, "parameter '" + pd.name + "': the chain of links is too long");
        ParamRef r;
        try {
            r = resolveOuter(pv.link);
        } catch (const ExprError& ex) {
            throw CookError(node.name, "parameter '" + pd.name + "' is linked to \"" + pv.link + "\": " + ex.what());
        }
        EvalParams::Entry o;
        try {
            r.owner->evalOne(*r.node, (size_t)r.index, frame, o, depth + 1);
        } catch (const CookError& ex) {
            throw CookError(node.name, "parameter '" + pd.name + "' (linked to \"" + pv.link + "\"): " + ex.what());
        }
        const ParamDef& od = *o.def;
        const bool ok = pd.isNumeric() ? od.isNumeric() && (od.components() == pd.components() || od.components() == 1)
                                       : isTextType(pd.type) ? isTextType(od.type) : od.type == pd.type;
        if (!ok)
            throw CookError(node.name, "parameter '" + pd.name + "' (" + paramTypeName(pd.type) + ") is linked to '" + pv.link + "' (" + paramTypeName(od.type) +
                                           ") which is not compatible: link parameters of the same kind (numbers with the same number of components, or a single number)");
        e.raw = o.raw;
        for (int c = 0; c < 4; ++c) e.v[c] = od.components() == 1 && pd.components() > 1 ? o.v[0] : o.v[c];
        for (int c = 0; c < pd.components(); ++c) e.v[c] = finish(e.v[c], c);
        if (pd.type == ParamType::Menu && std::find(pd.menu.begin(), pd.menu.end(), o.raw->s) == pd.menu.end()) {
            std::string items;
            for (const auto& m : pd.menu) items += (items.empty() ? "" : ", ") + m;
            throw CookError(node.name, "parameter '" + pd.name + "' is linked to '" + pv.link + "' whose value '" + o.raw->s + "' is not an item of this menu (" + items + ")");
        }
        return;
    }
    for (int c = 0; c < pd.components(); ++c) {
        if (pv.expr[c].empty()) continue;
        try {
            auto prog = program(pv.expr[c]);
            ExprRun run;
            run.program = prog.get();
            for (const auto& u : prog->uniforms()) run.uniforms.push_back(uniformValue(u, frame, &node));
            double d = run.eval().x;
            // NaN passes every range test below, so it is refused here instead of reaching the node.
            if (!std::isfinite(d)) throw ExprError(std::isnan(d) ? "the result is not a number (NaN)" : "the result is infinite");
            e.v[c] = finish(d, c);
        } catch (const ExprError& ex) {
            throw CookError(node.name, "parameter '" + pd.name + "' expression \"" + pv.expr[c] + "\": " + ex.what());
        }
    }
}

EvalParams Evaluator::evalParams(const Node& node, double frame) {
    EvalParams ep;
    ep.entries.resize(node.params.size());
    for (size_t k = 0; k < node.params.size(); ++k) evalOne(node, k, frame, ep.entries[k], 0);
    return ep;
}

double Evaluator::evalExpression(const std::string& source, double frame) {
    auto prog = program(source);
    ExprRun run;
    run.program = prog.get();
    for (const auto& u : prog->uniforms()) run.uniforms.push_back(uniformValue(u, frame, nullptr));
    return run.eval().x;
}

// ---------------------------------------------------------------- cooking

const NodeStatus* Evaluator::status(NodeId node) const {
    auto it = status_.find(node);
    return it == status_.end() ? nullptr : &it->second;
}

void Evaluator::clearCache() {
    cache_.clear();
    cacheBytes_ = 0;
    for (auto& [id, ch] : children_) ch->clearCache();
}

void Evaluator::clearState() {
    clearCache();
    state_.clear();
    status_.clear();
    for (auto& [id, ch] : children_) ch->clearState();
}

size_t Evaluator::cacheBytes() const {
    size_t n = cacheBytes_;
    for (const auto& [id, ch] : children_) n += ch->cacheBytes();
    return n;
}

size_t Evaluator::cacheEntries() const {
    size_t n = cache_.size();
    for (const auto& [id, ch] : children_) n += ch->cacheEntries();
    return n;
}

uint64_t Evaluator::totalCookCount() const {
    uint64_t n = cookCount_;
    for (const auto& [id, ch] : children_) n += ch->totalCookCount();
    return n;
}

size_t& Evaluator::activeCooks() {
    Evaluator* e = this;
    while (e->scope_.parent) e = e->scope_.parent;
    return e->activeCooks_;
}

bool Evaluator::isCancelled() const {
    for (const Evaluator* e = this; e; e = e->scope_.parent)
        if (e->cancelCheck && e->cancelCheck()) return true;
    return false;
}

void Evaluator::evict() {
    while (cacheBytes_ > cacheLimit_ && cache_.size() > 1) {
        auto oldest = cache_.begin();
        for (auto it = cache_.begin(); it != cache_.end(); ++it)
            if (it->second.lastUse < oldest->second.lastUse) oldest = it;
        if (oldest->second.lastUse == tick_) break; // never evict what was just produced
        cacheBytes_ -= std::min(cacheBytes_, oldest->second.bytes);
        cache_.erase(oldest);
    }
}

DataPtr Evaluator::cook(NodeId id, int output, double frame) {
    refreshAnalysis();
    const Node* node = graph_->find(id);
    if (!node) throw CookError("?", "no node with id " + std::to_string(id));
    if (output < 0 || output >= (int)node->def->outputs.size())
        throw CookError(node->name, node->def->outputs.empty() && node->sub
                                        ? "'" + node->name + "' has no outputs yet: add a flow.output_* node inside it"
                                        : "node has no output " + std::to_string(output));
    const std::vector<DataPtr>& outs = cookNode(*node, frame);
    DataPtr d = (size_t)output < outs.size() ? outs[(size_t)output] : nullptr;
    if (!d) throw CookError(node->name, "node did not produce output '" + node->def->outputs[(size_t)output].name + "'");
    return d;
}

// An error leaving a container: names of inner nodes get the container's name in front; an error that
// entered through an input node ("../name") is outside again.
CookError Evaluator::innerError(const Node& c, const CookError& e) const {
    if (e.nodeName.rfind("../", 0) == 0) return CookError(e.nodeName.substr(3), e.what());
    return CookError(c.name + "/" + e.nodeName, e.what());
}

void Evaluator::collectInnerWarnings(const Node& c, std::vector<std::string>& out) {
    Evaluator* ch = child(c.id);
    if (!ch) return;
    constexpr size_t kMaxInherited = 16;
    size_t added = 0;
    std::vector<NodeId> todo(c.outputPorts.begin(), c.outputPorts.end());
    std::unordered_map<NodeId, bool> seen;
    std::vector<Link> scratch;
    std::vector<const Node*> order;
    while (!todo.empty()) {
        const NodeId id = todo.back();
        todo.pop_back();
        if (seen[id]) continue;
        seen[id] = true;
        const Node* n = ch->graph_->find(id);
        if (!n) continue;
        order.push_back(n);
        for (size_t p = 0; p < n->inputs.size(); ++p)
            for (const Link& l : ch->links(*n, p, scratch))
                if (!seen[l.node]) todo.push_back(l.node);
    }
    std::sort(order.begin(), order.end(), [](const Node* a, const Node* b) { return a->id < b->id; });
    for (const Node* n : order) {
        auto st = ch->status_.find(n->id);
        if (st == ch->status_.end()) continue;
        for (const std::string& w : st->second.warnings) {
            // "in 'inner': message"; a warning that already came from further inside keeps its path.
            const std::string text = w.rfind("in '", 0) == 0 ? "in '" + n->name + "/" + w.substr(4) : "in '" + n->name + "': " + w;
            if (std::find(out.begin(), out.end(), text) != out.end()) continue;
            if (added++ >= kMaxInherited) return;
            out.push_back(text);
        }
    }
}

const std::vector<DataPtr>& Evaluator::cookNode(const Node& node, double frame) {
    CacheKey key = keyFor(node, frame);
    ++tick_;
    if (auto it = cache_.find(key); it != cache_.end()) {
        it->second.lastUse = tick_;
        NodeStatus& st = status_[node.id];
        st.cooked = true;
        st.error.clear();
        st.warnings = it->second.warnings;
        st.frame = frame;
        return it->second.outputs;
    }
    for (const auto& s : stack_)
        if (s.first == node.id && s.second == key.frameBits) throw CookError(node.name, "cyclic dependency while cooking");
    size_t& active = activeCooks();
    if (active >= kMaxCookDepth) throw CookError(node.name, "graph is too deep to cook");
    if (isCancelled()) throw CookError(node.name, "cancelled");

    NodeStatus& stInit = status_[node.id];
    stInit.frame = frame;
    stack_.emplace_back(node.id, key.frameBits);
    ++active;
    struct Pop {
        std::vector<std::pair<NodeId, uint64_t>>& s;
        size_t& active;
        ~Pop() {
            s.pop_back();
            --active;
        }
    } pop{stack_, active};

    CookContext ctx;
    ctx.eval_ = this;
    ctx.node_ = &node;
    ctx.frame_ = frame;
    ctx.signature_ = key.sig;
    ctx.outputs_.resize(node.def->outputs.size());
    std::vector<Link> scratch;
    auto t0 = std::chrono::steady_clock::now();
    try {
        if (node.bypass && !node.def->inputs.empty() && !node.def->outputs.empty() &&
            node.def->inputs[0].type == node.def->outputs[0].type && !links(node, 0, scratch).empty()) {
            ctx.outputs_[0] = ctx.input(0);
        } else {
            ctx.params_ = evalParams(node, frame);
            if (node.sub) prepareChild(node);
            node.def->cook(ctx);
            if (node.sub) collectInnerWarnings(node, ctx.warnings_);
        }
    } catch (const CookError& e) {
        NodeStatus& st = status_[node.id];
        st.cooked = false;
        // Record the message on the failing node; mark downstream nodes as blocked by it.
        if (e.nodeName == node.name) st.error = e.what();
        else if (node.sub && e.nodeName.rfind(node.name + "/", 0) == 0) st.error = "error in '" + e.nodeName + "': " + e.what();
        else st.error = "input error in '" + e.nodeName + "': " + e.what();
        st.warnings = ctx.warnings_;
        throw;
    } catch (const ExprError& e) {
        NodeStatus& st = status_[node.id];
        st.cooked = false;
        st.error = e.what();
        throw CookError(node.name, e.what());
    } catch (const std::exception& e) {
        NodeStatus& st = status_[node.id];
        st.cooked = false;
        st.error = e.what();
        throw CookError(node.name, e.what());
    }
    double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    ++cookCount_;

    CacheEntry entry;
    entry.outputs = std::move(ctx.outputs_);
    entry.warnings = ctx.warnings_;
    for (const auto& o : entry.outputs)
        if (o) entry.bytes += o->memoryUsage();
    entry.lastUse = ++tick_;
    NodeStatus& st = status_[node.id];
    st.cooked = true;
    st.error.clear();
    st.warnings = entry.warnings;
    st.cookMs = ms;
    st.frame = frame;
    cacheBytes_ += entry.bytes;
    if (auto old = cache_.find(key); old != cache_.end()) cacheBytes_ -= std::min(cacheBytes_, old->second.bytes);
    auto [it, inserted] = cache_.insert_or_assign(key, std::move(entry));
    (void)inserted;
    evict();
    // `it` stays valid: evict() never removes the entry with the newest tick.
    return cache_.find(key)->second.outputs;
}

// Runs a container's cook function without touching the cache or its status (used by cookPath: the
// probe stops the cook once the wanted inner node has been cooked).
void Evaluator::cookUncached(const Node& node, double frame) {
    size_t& active = activeCooks();
    if (active >= kMaxCookDepth) throw CookError(node.name, "graph is too deep to cook");
    if (isCancelled()) throw CookError(node.name, "cancelled");
    stack_.emplace_back(node.id, ~frameBitsOf(frame));
    ++active;
    struct Pop {
        std::vector<std::pair<NodeId, uint64_t>>& s;
        size_t& active;
        ~Pop() {
            s.pop_back();
            --active;
        }
    } pop{stack_, active};
    CookContext ctx;
    ctx.eval_ = this;
    ctx.node_ = &node;
    ctx.frame_ = frame;
    ctx.signature_ = keyFor(node, frame).sig;
    ctx.outputs_.resize(node.def->outputs.size());
    try {
        ctx.params_ = evalParams(node, frame);
        prepareChild(node);
        node.def->cook(ctx);
    } catch (const CookError&) {
        throw;
    } catch (const ProbeDone&) {
        throw;
    } catch (const std::exception& e) {
        throw CookError(node.name, e.what());
    }
}

DataPtr Evaluator::cookPath(const std::vector<NodeId>& path, int output, double frame, const std::vector<int>& iterations) {
    if (path.empty()) throw CookError("?", "empty node path");
    return cookPathAt(path, 0, output, frame, iterations, 0);
}

DataPtr Evaluator::cookPathAt(const std::vector<NodeId>& path, size_t pos, int output, double frame, const std::vector<int>& iterations, size_t iterPos) {
    refreshAnalysis();
    if (pos + 1 >= path.size()) return cook(path[pos], output, frame);
    const Node* c = graph_->find(path[pos]);
    if (!c) throw CookError("?", "no node with id " + std::to_string(path[pos]));
    if (!c->sub) throw CookError(c->name, "'" + c->name + "' is not a subnet, loop or asset: it has no inner nodes");
    analyse(c->id, 0);
    Evaluator* ch = child(c->id);
    if (!ch) throw CookError(c->name, "internal error: the inner graph is not bound");
    if (!ch->scope_.isLoop) {
        prepareChild(*c);
        try {
            return ch->cookPathAt(path, pos + 1, output, frame, iterations, iterPos);
        } catch (const CookError& e) {
            throw innerError(*c, e);
        }
    }
    // Loops: run the loop until the wanted iteration starts cooking its inner graph, then cook the node.
    Probe pr;
    pr.node = c->id;
    pr.path = &path;
    pr.pos = pos;
    pr.output = output;
    pr.frame = frame;
    pr.iterations = &iterations;
    pr.iterPos = iterPos;
    pr.iteration = iterPos < iterations.size() ? iterations[iterPos] : 0;
    if (pr.iteration < 0) throw CookError(c->name, "iteration " + std::to_string(pr.iteration) + " does not exist: iterations count from 0");
    struct Restore {
        Probe*& slot;
        Probe* saved;
        ~Restore() { slot = saved; }
    } restore{probe_, probe_};
    probe_ = &pr;
    try {
        cookUncached(*c, frame);
    } catch (const ProbeDone&) {
        return pr.result;
    }
    const long long ran = ch->scope_.iterating ? (long long)ch->scope_.numIter : 0;
    throw CookError(c->name, "iteration " + std::to_string(pr.iteration) + " does not exist: the loop ran " + std::to_string(ran) + " iteration" + (ran == 1 ? "" : "s") +
                                 " at frame " + std::to_string((long long)std::llround(frame)) + (ran > 0 ? " (0 to " + std::to_string(ran - 1) + ")" : ""));
}

void Evaluator::runExport(NodeId id, double frame, ExportSink& sink) {
    refreshAnalysis();
    const Node* node = graph_->find(id);
    if (!node) throw CookError("?", "no node with id " + std::to_string(id));
    if (!node->def->exportFn) throw CookError(node->name, "node type '" + node->def->name + "' is not an export node");
    CookContext ctx;
    ctx.eval_ = this;
    ctx.node_ = node;
    ctx.frame_ = frame;
    ctx.signature_ = effSig(analyse(id, 0));
    ctx.outputs_.resize(node->def->outputs.size());
    try {
        ctx.params_ = evalParams(*node, frame);
        node->def->exportFn(ctx, sink);
    } catch (const CookError&) {
        throw;
    } catch (const std::exception& e) {
        throw CookError(node->name, e.what());
    }
    NodeStatus& st = status_[id];
    for (auto& w : ctx.warnings_) st.warnings.push_back(w);
}

// ---------------------------------------------------------------- CookContext

double CookContext::fps() const { return eval_->graph_->projectSettings().fps; }
double CookContext::time() const { double r = fps(); return r > 0 ? frame_ / r : 0.0; }
int CookContext::frameStart() const { return eval_->graph_->projectSettings().frameStart; }
int CookContext::frameEnd() const { return eval_->graph_->projectSettings().frameEnd; }
const Graph& CookContext::graph() const { return *eval_->graph_; }
const ProjectSettings& CookContext::settings() const { return eval_->graph_->projectSettings(); }
EvalParams CookContext::paramsAt(double frame) const { return eval_->evalParams(*node_, frame); }

Vec4 CookContext::exprUniform(const std::string& name) const {
    if (name.rfind("ch:../", 0) == 0) return eval_->uniformValue(name, frame_, node_);
    if (name.rfind("ch:", 0) == 0) {
        std::string pn = name.substr(3);
        for (const auto& e : params_.entries)
            if (e.def->name == pn) {
                if (e.def->components() <= 1) return Vec4((float)e.v[0]); // scalars fill every lane
                return Vec4((float)e.v[0], (float)e.v[1], (float)e.v[2], (float)e.v[3]);
            }
        throw ExprError("ch(\"" + pn + "\"): this node has no such parameter");
    }
    return eval_->uniformValue(name, frame_, node_);
}

int CookContext::channelDim(std::string_view name) const {
    if (name.rfind("../", 0) == 0) {
        try {
            return eval_->outerDim(name);
        } catch (const ExprError&) {
            return 0;
        }
    }
    const ParamDef* pd = node_->def->findParam(name);
    return pd && pd->isNumeric() ? pd->components() : 0;
}

int CookContext::inputCount(int port) const {
    if (port < 0 || port >= (int)node_->inputs.size()) return 0;
    std::vector<Link> scratch;
    return (int)eval_->links(*node_, (size_t)port, scratch).size();
}

bool CookContext::inputTimeDependent(int port, int index) const {
    if (port < 0 || port >= (int)node_->inputs.size()) return false;
    std::vector<Link> scratch;
    const auto& ls = eval_->links(*node_, (size_t)port, scratch);
    if (index < 0 || index >= (int)ls.size()) return false;
    return eval_->analyse(ls[(size_t)index].node, 0).timeDependent;
}

DataPtr CookContext::inputAt(int port, double frame, int index) {
    if (port < 0 || port >= (int)node_->def->inputs.size()) fail("internal error: input port " + std::to_string(port) + " does not exist");
    const PortDef& pd = node_->def->inputs[(size_t)port];
    std::vector<Link> scratch;
    const auto& ls = eval_->links(*node_, (size_t)port, scratch);
    if (index < 0 || index >= (int)ls.size()) {
        if (pd.optional || pd.multi || index > 0) return nullptr;
        fail("required input '" + pd.name + "' is not connected");
    }
    const Link l = ls[(size_t)index];
    return eval_->cook(l.node, l.output, frame);
}

GeometryPtr CookContext::geoAt(int port, double frame, int index) {
    DataPtr d = inputAt(port, frame, index);
    if (!d) return nullptr;
    if (d->type() != DataType::Geometry) fail("input " + std::to_string(port) + " is not geometry");
    return std::static_pointer_cast<const Geometry>(d);
}
ImagePtr CookContext::imageAt(int port, double frame, int index) {
    DataPtr d = inputAt(port, frame, index);
    if (!d) return nullptr;
    if (d->type() != DataType::Image) fail("input " + std::to_string(port) + " is not an image");
    return std::static_pointer_cast<const Image>(d);
}
VolumePtr CookContext::volumeAt(int port, double frame, int index) {
    DataPtr d = inputAt(port, frame, index);
    if (!d) return nullptr;
    if (d->type() != DataType::Volume) fail("input " + std::to_string(port) + " is not a volume");
    return std::static_pointer_cast<const Volume>(d);
}
ScenePtr CookContext::sceneAt(int port, double frame, int index) {
    DataPtr d = inputAt(port, frame, index);
    if (!d) return nullptr;
    if (d->type() != DataType::Scene) fail("input " + std::to_string(port) + " is not a scene");
    return std::static_pointer_cast<const Scene>(d);
}

void CookContext::setOutput(int index, DataPtr data) {
    if (index < 0 || index >= (int)outputs_.size()) fail("internal error: output " + std::to_string(index) + " does not exist");
    if (data && data->type() != node_->def->outputs[(size_t)index].type) fail("internal error: output " + std::to_string(index) + " has the wrong data type");
    outputs_[(size_t)index] = std::move(data);
}

void CookContext::warn(std::string message) { warnings_.push_back(std::move(message)); }
void CookContext::fail(const std::string& message) const { throw CookError(node_->name, message); }
bool CookContext::cancelled() const { return eval_->isCancelled(); }

std::shared_ptr<void>& CookContext::state() {
    if (eval_->analyse(node_->id, 0).loopDep)
        fail("simulations cannot depend on a loop iteration: this node reads the piece, the feedback or a loop variable of an enclosing loop, "
             "and a node keeps one state for all iterations. Move the simulation outside the loop, or give it only inputs that are the same in every iteration");
    return eval_->state_[node_->id];
}

// ---------------------------------------------------------------- CookContext: containers

DataPtr CookContext::cookInner(int output, double frame) {
    Evaluator* ch = node_->sub ? eval_->child(node_->id) : nullptr;
    if (!ch) fail("internal error: cookInner() needs a node with an inner graph");
    if (output < 0 || output >= (int)node_->outputPorts.size()) fail("internal error: inner output " + std::to_string(output) + " does not exist");
    try {
        return ch->cook(node_->outputPorts[(size_t)output], 0, frame);
    } catch (const CookError& e) {
        throw eval_->innerError(*node_, e);
    }
}

void CookContext::beginIteration(int index, int count, double value) {
    Evaluator* ch = node_->sub ? eval_->child(node_->id) : nullptr;
    if (!ch || !ch->scope_.isLoop) fail("internal error: beginIteration() needs a loop container");
    if (cancelled()) fail("cancelled");
    Evaluator::Scope& s = ch->scope_;
    s.iter = index;
    s.numIter = count;
    s.value = value;
    s.loopFrame = frame_;
    s.iterating = true;
    // Piece / loop-variable readers do not depend on the inner graph, feedback does.
    s.iterKey = Hasher().u64(s.outerEff).i32(index).value();
    s.fbKey = Hasher().u64(s.fullEff).i32(index).value();
    // cookPath: this is the iteration whose inner node was asked for.
    if (Evaluator::Probe* pr = eval_->probe_; pr && pr->node == node_->id && !pr->fired && index == pr->iteration) {
        pr->fired = true;
        try {
            pr->result = ch->cookPathAt(*pr->path, pr->pos + 1, pr->output, pr->frame, *pr->iterations, pr->iterPos + 1);
        } catch (const CookError& e) {
            throw eval_->innerError(*node_, e);
        }
        throw Evaluator::ProbeDone{};
    }
}

void CookContext::setCarried(int inputPort, DataPtr data) {
    Evaluator* ch = node_->sub ? eval_->child(node_->id) : nullptr;
    if (!ch || inputPort < 0 || inputPort >= (int)ch->scope_.carried.size()) fail("internal error: setCarried() port " + std::to_string(inputPort) + " does not exist");
    ch->scope_.carried[(size_t)inputPort] = std::move(data);
}

const LoopPlan& CookContext::loopPlan() const {
    Evaluator* ch = node_->sub ? eval_->child(node_->id) : nullptr;
    if (!ch) fail("internal error: loopPlan() needs a loop container");
    if (!ch->scope_.plan.error.empty()) fail(ch->scope_.plan.error);
    return ch->scope_.plan;
}

DataPtr CookContext::outerInput() {
    Evaluator::Scope& s = eval_->scope_;
    auto it = s.portOf.find(node_->id);
    if (!s.container || it == s.portOf.end()) fail("this node only works inside a subnet, loop or asset (it stands for one of the container's inputs)");
    const int port = it->second;
    if (s.mode(port) != LoopInputMode::Plain) {
        if (!s.iterating) fail("the loop has not started an iteration");
        if (frame_ != s.loopFrame)
            fail("a loop's feedback / piece input cannot be read at another frame (frame " + std::to_string(frame_) + " requested while the loop cooks frame " +
                 std::to_string(s.loopFrame) + "): shift time outside the loop");
        DataPtr d = (size_t)port < s.carried.size() ? s.carried[(size_t)port] : nullptr;
        if (!d) fail("the loop did not provide a value for this input in iteration " + std::to_string((long long)s.iter));
        return d;
    }
    std::vector<Link> scratch;
    const auto& ls = s.parent->links(*s.container, (size_t)port, scratch);
    if (ls.empty()) fail("input '" + node_->name + "' of '" + s.container->name + "' is not connected");
    const Link l = ls[0];
    try {
        return s.parent->cook(l.node, l.output, frame_);
    } catch (const CookError& e) {
        throw CookError("../" + e.nodeName, e.what()); // a node outside this graph
    }
}

} // namespace vfx

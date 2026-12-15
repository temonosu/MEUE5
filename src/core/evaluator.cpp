#include "core/evaluator.h"

#include "core/hash.h"

#include <chrono>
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

// Lexical check for time variables in a snippet (Code parameter). False positives (e.g. inside a
// comment) only cost extra cooks; false negatives would produce stale results.
bool snippetUsesTime(const std::string& src) {
    auto isIdent = [](char c) { return std::isalnum((unsigned char)c) || c == '_'; };
    for (const char* tok : {"$F", "$T", "$TN", "@Frame", "@Time"}) {
        const size_t len = std::strlen(tok);
        for (size_t pos = src.find(tok); pos != std::string::npos; pos = src.find(tok, pos + 1))
            if (pos + len >= src.size() || !isIdent(src[pos + len])) return true;
    }
    return false;
}

} // namespace

// ---------------------------------------------------------------- analysis (signature / time dependence)

void Evaluator::refreshAnalysis() {
    if (analysedRevision_ == graph_->revision()) return;
    analysis_.clear();
    analysedRevision_ = graph_->revision();
    // Drop status/state of nodes that no longer exist.
    for (auto it = status_.begin(); it != status_.end();) it = graph_->find(it->first) ? std::next(it) : status_.erase(it);
    for (auto it = state_.begin(); it != state_.end();) it = graph_->find(it->first) ? std::next(it) : state_.erase(it);
}

const Evaluator::Analysis& Evaluator::analyse(NodeId id, int depth) {
    auto it = analysis_.find(id);
    if (it != analysis_.end()) return it->second;
    const Node* n = graph_->find(id);
    Analysis a;
    if (!n || depth > 4096) return analysis_[id] = a;
    Hasher h;
    h.str(n->def->name).i32(n->bypass ? 1 : 0);
    bool exprTime = false;
    for (size_t k = 0; k < n->params.size(); ++k) {
        const ParamDef& pd = n->def->params[k];
        const ParamValue& pv = n->params[k];
        pv.hash(pd, h);
        if (pd.type == ParamType::Code && snippetUsesTime(pv.s)) exprTime = true;
        for (int c = 0; c < pd.components(); ++c)
            if (!pv.expr[c].empty()) {
                try {
                    if (program(pv.expr[c])->usesTime()) exprTime = true;
                } catch (const ExprError&) {
                    // reported when the node cooks
                }
            }
    }
    bool inputTime = false;
    for (size_t p = 0; p < n->inputs.size(); ++p) {
        h.u64(n->inputs[p].size());
        for (const Link& l : n->inputs[p]) {
            const Analysis& up = analyse(l.node, depth + 1);
            h.u64(up.sig).i32(l.output);
            inputTime = inputTime || up.timeDependent;
        }
    }
    const ProjectSettings& s = graph_->settings;
    h.f64(s.fps).i32(s.frameStart).i32(s.frameEnd);
    for (const auto& [k, v] : s.globals) h.str(k).f64(v);
    a.sig = h.value();
    // Must match the pass-through test in cookNode: a bypassed node hands on input 0 of the requested
    // frame, whatever the node type would do with time.
    const bool passThrough = n->bypass && !n->def->inputs.empty() && !n->def->outputs.empty() &&
                             n->def->inputs[0].type == n->def->outputs[0].type && !n->inputs[0].empty();
    if (passThrough) {
        a.timeDependent = inputTime;
    } else {
        switch (n->def->time) {
            case TimeBehavior::Dependent: a.timeDependent = true; break;
            case TimeBehavior::Independent: a.timeDependent = exprTime; break;
            default: a.timeDependent = exprTime || inputTime; break;
        }
    }
    return analysis_[id] = a;
}

uint64_t Evaluator::signature(NodeId node) {
    refreshAnalysis();
    return analyse(node, 0).sig;
}

bool Evaluator::isTimeDependent(NodeId node) {
    refreshAnalysis();
    return analyse(node, 0).timeDependent;
}

Evaluator::CacheKey Evaluator::keyFor(const Node& node, double frame) {
    const Analysis& a = analyse(node.id, 0);
    return {a.sig, a.timeDependent ? frameBitsOf(frame) : kStaticFrame};
}

// ---------------------------------------------------------------- parameter expressions

std::shared_ptr<const ExprProgram> Evaluator::program(const std::string& src) {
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

Vec4 Evaluator::uniformValue(const std::string& name, double frame, const Node* node) const {
    const ProjectSettings& s = graph_->settings;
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
    auto it = s.globals.find(name);
    if (it != s.globals.end()) return sp(it->second);
    throw ExprError("unknown variable $" + name +
                    " (built-ins: $F $T $TN $FPS $FSTART $FEND $NFRAMES $TINC $PI; add project globals with set_project_settings)");
}

EvalParams Evaluator::evalParams(const Node& node, double frame) {
    EvalParams ep;
    ep.entries.resize(node.params.size());
    for (size_t k = 0; k < node.params.size(); ++k) {
        const ParamDef& pd = node.def->params[k];
        const ParamValue& pv = node.params[k];
        EvalParams::Entry& e = ep.entries[k];
        e.def = &pd;
        e.raw = &pv;
        for (int c = 0; c < 4; ++c) e.v[c] = pv.v[c];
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
                if (pd.type == ParamType::Int) d = std::round(d);
                if (pd.type == ParamType::Bool) d = d != 0 ? 1 : 0;
                if (pd.hardMin && d < pd.min) d = pd.min;
                if (pd.hardMax && d > pd.max) d = pd.max;
                e.v[c] = d;
            } catch (const ExprError& ex) {
                throw CookError(node.name, "parameter '" + pd.name + "' expression \"" + pv.expr[c] + "\": " + ex.what());
            }
        }
    }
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
}

void Evaluator::clearState() {
    clearCache();
    state_.clear();
    status_.clear();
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
        throw CookError(node->name, "node has no output " + std::to_string(output));
    const std::vector<DataPtr>& outs = cookNode(*node, frame);
    DataPtr d = (size_t)output < outs.size() ? outs[(size_t)output] : nullptr;
    if (!d) throw CookError(node->name, "node did not produce output '" + node->def->outputs[(size_t)output].name + "'");
    return d;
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
    if (stack_.size() > 2000) throw CookError(node.name, "graph is too deep to cook");
    if (cancelCheck && cancelCheck()) throw CookError(node.name, "cancelled");

    NodeStatus& stInit = status_[node.id];
    stInit.frame = frame;
    stack_.emplace_back(node.id, key.frameBits);
    struct Pop {
        std::vector<std::pair<NodeId, uint64_t>>& s;
        ~Pop() { s.pop_back(); }
    } pop{stack_};

    CookContext ctx;
    ctx.eval_ = this;
    ctx.node_ = &node;
    ctx.frame_ = frame;
    ctx.signature_ = key.sig;
    ctx.outputs_.resize(node.def->outputs.size());
    auto t0 = std::chrono::steady_clock::now();
    try {
        if (node.bypass && !node.def->inputs.empty() && !node.def->outputs.empty() &&
            node.def->inputs[0].type == node.def->outputs[0].type && !node.inputs[0].empty()) {
            ctx.outputs_[0] = ctx.input(0);
        } else {
            ctx.params_ = evalParams(node, frame);
            node.def->cook(ctx);
        }
    } catch (const CookError& e) {
        NodeStatus& st = status_[node.id];
        st.cooked = false;
        // Record the message on the failing node; mark downstream nodes as blocked by it.
        st.error = e.nodeName == node.name ? std::string(e.what()) : "input error in '" + e.nodeName + "': " + e.what();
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
    auto [it, inserted] = cache_.insert_or_assign(key, std::move(entry));
    (void)inserted;
    evict();
    // `it` stays valid: evict() never removes the entry with the newest tick.
    return cache_.find(key)->second.outputs;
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
    ctx.signature_ = analyse(id, 0).sig;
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

double CookContext::fps() const { return eval_->graph_->settings.fps; }
double CookContext::time() const { double r = fps(); return r > 0 ? frame_ / r : 0.0; }
int CookContext::frameStart() const { return eval_->graph_->settings.frameStart; }
int CookContext::frameEnd() const { return eval_->graph_->settings.frameEnd; }
const Graph& CookContext::graph() const { return *eval_->graph_; }
const ProjectSettings& CookContext::settings() const { return eval_->graph_->settings; }
EvalParams CookContext::paramsAt(double frame) const { return eval_->evalParams(*node_, frame); }

Vec4 CookContext::exprUniform(const std::string& name) const {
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

int CookContext::inputCount(int port) const {
    if (port < 0 || port >= (int)node_->inputs.size()) return 0;
    return (int)node_->inputs[(size_t)port].size();
}

bool CookContext::inputTimeDependent(int port, int index) const {
    if (port < 0 || port >= (int)node_->inputs.size()) return false;
    const auto& links = node_->inputs[(size_t)port];
    if (index < 0 || index >= (int)links.size()) return false;
    return eval_->analyse(links[(size_t)index].node, 0).timeDependent;
}

DataPtr CookContext::inputAt(int port, double frame, int index) {
    if (port < 0 || port >= (int)node_->def->inputs.size()) fail("internal error: input port " + std::to_string(port) + " does not exist");
    const PortDef& pd = node_->def->inputs[(size_t)port];
    const auto& links = node_->inputs[(size_t)port];
    if (index < 0 || index >= (int)links.size()) {
        if (pd.optional || pd.multi || index > 0) return nullptr;
        fail("required input '" + pd.name + "' is not connected");
    }
    const Link& l = links[(size_t)index];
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

void CookContext::setOutput(int index, DataPtr data) {
    if (index < 0 || index >= (int)outputs_.size()) fail("internal error: output " + std::to_string(index) + " does not exist");
    if (data && data->type() != node_->def->outputs[(size_t)index].type) fail("internal error: output " + std::to_string(index) + " has the wrong data type");
    outputs_[(size_t)index] = std::move(data);
}

void CookContext::warn(std::string message) { warnings_.push_back(std::move(message)); }
void CookContext::fail(const std::string& message) const { throw CookError(node_->name, message); }
bool CookContext::cancelled() const { return eval_->cancelCheck && eval_->cancelCheck(); }
std::shared_ptr<void>& CookContext::state() { return eval_->state_[node_->id]; }

} // namespace vfx

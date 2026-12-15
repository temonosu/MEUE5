// Pull-based graph evaluator with a content-addressed cook cache. See docs/spec/04-graph-eval.md.
#pragma once
#include "core/expr.h"
#include "core/graph.h"

#include <functional>
#include <memory>
#include <unordered_map>

namespace vfx {

struct NodeStatus {
    bool cooked = false;
    std::string error;                 // empty when the last cook succeeded
    std::vector<std::string> warnings;
    double cookMs = 0;                 // duration of the last actual cook (not cache hits)
    double frame = 0;                  // frame of the last cook
};

class Evaluator {
public:
    explicit Evaluator(const Graph* graph) : graph_(graph) {}

    // Cook `node` at `frame` and return output `output`. Throws CookError (the originating node's
    // status also records the message). Results are cached by (signature, frame-if-time-dependent).
    DataPtr cook(NodeId node, int output, double frame);
    // Run an export node's exportFn at `frame` (not cached).
    void runExport(NodeId node, double frame, ExportSink& sink);

    // Hash of the node's type, parameters and whole upstream graph (frame-independent).
    uint64_t signature(NodeId node);
    // Whether the node's output changes with the current frame.
    bool isTimeDependent(NodeId node);
    // Evaluate all parameters of `node` at `frame`. Throws CookError on expression errors.
    EvalParams evalParams(const Node& node, double frame);
    // Evaluate a standalone parameter-style expression (used by tools and tests).
    double evalExpression(const std::string& source, double frame);

    const NodeStatus* status(NodeId node) const;
    void clearCache();
    void clearState(); // also drops simulation state
    size_t cacheBytes() const { return cacheBytes_; }
    size_t cacheEntries() const { return cache_.size(); }
    void setCacheLimit(size_t bytes) { cacheLimit_ = bytes; }
    uint64_t cookCount() const { return cookCount_; } // number of real (non-cached) cooks so far

    // Polled during cooks; return true to abort with a CookError("cancelled").
    std::function<bool()> cancelCheck;

    const Graph& graph() const { return *graph_; }

private:
    friend class CookContext;
    struct CacheKey {
        uint64_t sig;
        uint64_t frameBits;
        bool operator==(const CacheKey& o) const { return sig == o.sig && frameBits == o.frameBits; }
    };
    struct CacheKeyHash {
        size_t operator()(const CacheKey& k) const { return (size_t)(k.sig ^ (k.frameBits * 0x9e3779b97f4a7c15ull)); }
    };
    struct CacheEntry {
        std::vector<DataPtr> outputs;
        std::vector<std::string> warnings;
        size_t bytes = 0;
        uint64_t lastUse = 0;
    };
    struct Analysis {
        uint64_t sig = 0;
        bool timeDependent = false;
    };

    void refreshAnalysis();
    const Analysis& analyse(NodeId id, int depth);
    const std::vector<DataPtr>& cookNode(const Node& node, double frame);
    std::shared_ptr<const ExprProgram> program(const std::string& src);
    Vec4 uniformValue(const std::string& name, double frame, const Node* node) const;
    void evict();
    CacheKey keyFor(const Node& node, double frame);

    const Graph* graph_;
    uint64_t analysedRevision_ = 0;
    std::unordered_map<NodeId, Analysis> analysis_;
    std::unordered_map<CacheKey, CacheEntry, CacheKeyHash> cache_;
    std::unordered_map<NodeId, NodeStatus> status_;
    std::unordered_map<NodeId, std::shared_ptr<void>> state_;
    std::unordered_map<std::string, std::shared_ptr<const ExprProgram>> programs_;
    std::vector<std::pair<NodeId, uint64_t>> stack_; // nodes currently cooking (cycle guard)
    size_t cacheBytes_ = 0;
    size_t cacheLimit_ = (size_t)3 << 30;
    uint64_t tick_ = 0;
    uint64_t cookCount_ = 0;
};

} // namespace vfx

// Pull-based graph evaluator with a content-addressed cook cache. See docs/spec/04-graph-eval.md and,
// for containers (subnets, loops, assets), docs/spec/16-subnets-assets-loops.md.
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
    explicit Evaluator(const Graph* graph);
    ~Evaluator();
    Evaluator(const Evaluator&) = delete;
    Evaluator& operator=(const Evaluator&) = delete;

    // Cook `node` at `frame` and return output `output`. Throws CookError (the originating node's
    // status also records the message). Results are cached by (signature, frame-if-time-dependent).
    DataPtr cook(NodeId node, int output, double frame);
    // Cook a node inside containers in the context of those containers (outer inputs, promoted
    // parameters, loop iteration). `path` holds the ids of the containers from this graph inwards and
    // ends with the node. `iterations` picks the iteration of each loop on the path, outermost first
    // (missing entries = 0). A path of one id is the same as cook().
    DataPtr cookPath(const std::vector<NodeId>& path, int output, double frame, const std::vector<int>& iterations = {});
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
    // The evaluator of an inner graph at any depth below this one, bound to the present state of its
    // containers (use it for status(), isTimeDependent(), cookCount() of inner nodes). The pointer is
    // valid until the graph changes. Null when `g` is not this graph or below it.
    Evaluator* scopeOf(const Graph& g);

    void clearCache();
    void clearState(); // also drops simulation state
    size_t cacheBytes() const;   // including inner graphs
    size_t cacheEntries() const; // including inner graphs
    void setCacheLimit(size_t bytes) { cacheLimit_ = bytes; }
    uint64_t cookCount() const { return cookCount_; } // number of real (non-cached) cooks of this graph's nodes so far
    uint64_t totalCookCount() const;                  // ... including the nodes of inner graphs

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
    // Result of analysing one node. `sig` is structural: it does not contain anything from outside the
    // node's own graph. What a node inside a container reads from outside is recorded in the flags, and
    // effSig() mixes the matching keys of the scope into the cache key.
    struct Analysis {
        uint64_t sig = 0;
        uint64_t osig = 0; // containers: without the inner graph (== sig for other nodes)
        bool timeDependent = false;
        bool iter = false;    // reads a loop variable or the piece of the nearest enclosing loop
        bool fb = false;      // downstream of a feedback input of this graph's loop
        bool deep = false;    // reads a parameter further out than the container around this graph
        bool loopDep = false; // differs between iterations of some enclosing loop (no persistent state)
        uint64_t ports = 0;   // container input ports it depends on (bit min(port, 63))
        uint64_t params = 0;  // container parameters it depends on (bit min(index, 63))
    };
    struct ParamInfo {
        bool time = false, iter = false, deep = false;
        uint64_t params = 0;
    };
    // What an inner graph's evaluator knows about its container. The first block is fixed when the parent
    // analyses the container (bindChild), the second is set each time the container cooks (prepareChild).
    struct Scope {
        Evaluator* parent = nullptr;
        const Node* container = nullptr;
        bool isLoop = false;
        Evaluator* loop = nullptr; // nearest enclosing loop's evaluator (this one for a loop), null outside loops
        std::unordered_map<NodeId, int> portOf; // inner input node -> container input port
        LoopPlan plan;
        std::vector<char> absent; // plain input ports with nothing connected outside
        bool anyAbsent = false;
        uint64_t portTime = 0, portLoop = 0, paramTime = 0, paramLoop = 0, paramCtx = 0;
        bool deepTime = false, deepLoop = false;
        bool iterTime = false; // loops: the number or content of iterations changes with time
        bool loopTime = false; // loops: feedback values may change with time

        std::vector<uint64_t> portKey, paramKey;
        uint64_t deepKey = 0, iterKey = 0, fbKey = 0;
        uint64_t outerEff = 0, fullEff = 0; // effective signature of the container without / with its inner graph
        double iter = 0, numIter = 0, value = 0, loopFrame = 0;
        bool iterating = false;
        std::vector<DataPtr> carried; // per input port: piece / feedback value of the current iteration

        LoopInputMode mode(int port) const {
            return port >= 0 && port < (int)plan.modes.size() ? plan.modes[(size_t)port] : LoopInputMode::Plain;
        }
    };
    struct ParamRef {
        Evaluator* owner = nullptr; // evaluator of the graph the container lives in
        const Node* node = nullptr; // the container
        int index = -1;
        int comp = -1; // component selected with ".x" etc., or -1
    };
    struct Probe;
    struct ProbeDone {};
    struct RelProgram {
        std::vector<std::pair<std::string, int>> dims;
        std::shared_ptr<const ExprProgram> program;
    };

    void refreshAnalysis();
    void resetAnalysis();
    void clearStamps();
    bool externalChanged() const;
    uint64_t evalContentStamp(const Node& n) const;
    const Analysis& analyse(NodeId id, int depth);
    ParamInfo paramInfo(const Node& n, size_t k);
    Evaluator& bindChild(const Node& c, const std::vector<ParamInfo>& pinfo, bool baseTime);
    void prepareChild(const Node& c);
    Evaluator* child(NodeId container) const;
    uint64_t effSig(const Analysis& a, bool outer = false) const;
    const std::vector<Link>& links(const Node& n, size_t port, std::vector<Link>& scratch) const;
    const std::vector<DataPtr>& cookNode(const Node& node, double frame);
    void cookUncached(const Node& node, double frame);
    DataPtr cookPathAt(const std::vector<NodeId>& path, size_t pos, int output, double frame, const std::vector<int>& iterations, size_t iterPos);
    void collectInnerWarnings(const Node& c, std::vector<std::string>& out);
    CookError innerError(const Node& c, const CookError& e) const;
    std::shared_ptr<const ExprProgram> program(const std::string& src);
    Vec4 uniformValue(const std::string& name, double frame, const Node* node);
    ParamRef resolveOuter(std::string_view ref) const;
    int outerDim(std::string_view ref) const;
    const ParamValue& rawResolved(const Node& n, size_t k) const;
    void evalOne(const Node& node, size_t k, double frame, EvalParams::Entry& e, int depth);
    bool isCancelled() const;
    void evict();
    CacheKey keyFor(const Node& node, double frame);

    const Graph* graph_;
    uint64_t analysedRevision_ = 0;
    uint64_t analysedUid_ = 0;
    std::unordered_map<NodeId, Analysis> analysis_;
    std::vector<std::pair<NodeId, uint64_t>> stamped_; // nodes with NodeTypeDef::contentStamp analysed in this revision
    std::unordered_map<CacheKey, CacheEntry, CacheKeyHash> cache_;
    std::unordered_map<NodeId, NodeStatus> status_;
    std::unordered_map<NodeId, std::shared_ptr<void>> state_;
    std::unordered_map<std::string, std::shared_ptr<const ExprProgram>> programs_;
    std::unordered_map<std::string, std::vector<RelProgram>> relPrograms_; // sources that read ch("../...")
    std::unordered_map<NodeId, std::unique_ptr<Evaluator>> children_;      // evaluators of the inner graphs
    Scope scope_;
    Probe* probe_ = nullptr;
    std::vector<std::pair<NodeId, uint64_t>> stack_; // nodes currently cooking (cycle guard)
    // Nodes cooking right now in this evaluator and every evaluator of its inner graphs (only the root's
    // counter is used): the depth limit covers the whole nesting, whichever graph the recursion runs in.
    size_t activeCooks_ = 0;
    size_t& activeCooks();
    size_t cacheBytes_ = 0;
    size_t cacheLimit_ = (size_t)3 << 30;
    uint64_t tick_ = 0;
    uint64_t cookCount_ = 0;
};

} // namespace vfx

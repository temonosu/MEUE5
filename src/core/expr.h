// VEXpr: a small VEX-like expression / snippet language used for parameter expressions and wrangle
// nodes. Language reference: docs/spec/05-expression-language.md.
#pragma once
#include "core/math.h"

#include <functional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace vfx {

struct Ramp;

struct ExprError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// An @attribute referenced by a program.
struct ExprBinding {
    std::string name;
    int dim = 1;        // 1..4 (float, vec2, vec3, vec4)
    bool isInt = false; // declared with i@ or bound to an int attribute
    bool read = false;
    bool written = false;
    bool explicitType = false; // had a type prefix (f@ u@ v@ p@ i@)
};

struct ExprCompileOptions {
    // true: the source is one expression and eval() returns its value. false: statement list (wrangle).
    bool expressionMode = false;
    // Dimension of an attribute that already exists on the data (0 = unknown).
    std::function<int(std::string_view)> attribDim;
    std::function<bool(std::string_view)> attribIsInt;
    // Dimension of a ch("name") channel (0 = no such channel -> compile error).
    std::function<int(std::string_view)> channelDim;
    // Dimension of a chramp("name", t) ramp: 1 = float ramp, 4 = colour ramp, 0 = unknown.
    std::function<int(std::string_view)> rampDim;
    // Number of image inputs available to tex(index, u, v).
    int texInputs = 0;
};

struct ExprInstr {
    uint8_t op = 0;
    uint8_t aux = 0;
    uint16_t dst = 0, a = 0, b = 0, c = 0;
    int32_t imm = 0;
};

class ExprProgram {
public:
    // Throws ExprError("line L, col C: message") on a syntax or type error.
    static ExprProgram compile(std::string_view source, const ExprCompileOptions& opt = {});

    const std::vector<ExprBinding>& bindings() const { return bindings_; }
    // Uniform names: "$F" is "F", ch("x") is "ch:x". The host supplies one value per name.
    const std::vector<std::string>& uniforms() const { return uniforms_; }
    const std::vector<std::string>& ramps() const { return ramps_; }
    // True when the program reads a time-varying uniform (F, T, TN or @Frame/@Time).
    bool usesTime() const { return usesTime_; }
    int resultDim() const { return resultDim_; }
    bool empty() const { return code_.empty() && resultReg_ < 0; }

private:
    friend struct ExprRun;
    friend class ExprCompiler;
    std::vector<ExprInstr> code_;
    std::vector<Vec4> initialRegs_; // register file template (constants pre-filled)
    std::vector<ExprBinding> bindings_;
    std::vector<std::string> uniforms_;
    std::vector<uint8_t> uniformScalar_; // 1 = replicate the supplied x into all lanes
    std::vector<std::string> ramps_;
    int uniformBase_ = 0, indexReg_ = 0;
    int resultReg_ = -1, resultDim_ = 1;
    bool usesTime_ = false;
};

// Storage bound to one ExprBinding for a run. Leave both pointers null for "attribute does not exist"
// (reads yield 0, writes are dropped).
struct ExprAttrib {
    float* f = nullptr;
    int32_t* i = nullptr;
    int tuple = 1;        // floats per element in `f`
    bool uniform = false; // true: the same single element is used for every index (host constants)
};

struct ExprRun {
    const ExprProgram* program = nullptr;
    std::vector<ExprAttrib> attribs; // one per program->bindings()
    std::vector<Vec4> uniforms;      // one per program->uniforms()
    std::vector<const Ramp*> ramps;  // one per program->ramps()
    std::function<Vec4(int input, float u, float v)> tex;
    // Added to the element index for @elemnum/@ptnum (lets hosts run row-relative chunks).
    int64_t indexOffset = 0;
    // Expression mode with exec(): the per-element result is written here (resultTuple floats each).
    float* resultOut = nullptr;
    int resultTuple = 1;

    // Execute for elements [begin, end). Safe to call concurrently on disjoint ranges.
    void exec(size_t begin, size_t end) const;
    // Expression mode: evaluate once and return the value (scalars are replicated to all components).
    Vec4 eval() const;
};

// Names of every built-in function (for documentation and editor completion).
std::vector<std::string> exprBuiltinFunctions();
// Default dimension for well-known attribute names (P, N, v, Cd -> 3; uv -> 2; orient -> 4; else 1).
int exprWellKnownAttribDim(std::string_view name);

} // namespace vfx

#include "core/expr.h"

#include "core/hash.h"
#include "core/image.h"
#include "core/noise.h"
#include "core/ramp.h"

#include <cstring>
#include <unordered_map>

namespace vfx {
namespace {

// ------------------------------------------------------------------ opcodes

enum Op : uint8_t {
    OpMove, OpAdd, OpSub, OpMul, OpDiv, OpMod, OpNeg, OpNot,
    OpLt, OpLe, OpGt, OpGe, OpEq, OpNe, OpAnd, OpOr, OpSelect,
    OpSplat,   // dst = splat(a[aux])
    OpSetComp, // dst[aux] = a.x
    OpMakeVec, // dst = (r[a].x, r[a+1].x, ...) for aux components, rest 0
    OpCall,    // dst = fn[imm](r[a] .. r[a+aux-1]), b = operand dimension
    OpRamp,    // dst = ramp[imm](r[a].x), aux = ramp dim
    OpTex,     // dst = tex(imm, r[a].x, r[a+1].x)
    OpJmp,     // pc = imm
    OpJz,      // if (r[a].x == 0) pc = imm
};

// X(name, minArgs, maxArgs, resultDim) ; resultDim: 0 = max arg dim, -1 = dim of arg 0, 1..4 = fixed
#define VFX_EXPR_FUNCS(X) \
    X(sin, 1, 1, -1) X(cos, 1, 1, -1) X(tan, 1, 1, -1) X(asin, 1, 1, -1) X(acos, 1, 1, -1) X(atan, 1, 1, -1) \
    X(atan2, 2, 2, 0) X(exp, 1, 1, -1) X(log, 1, 1, -1) X(sqrt, 1, 1, -1) X(abs, 1, 1, -1) X(floor, 1, 1, -1) \
    X(ceil, 1, 1, -1) X(round, 1, 1, -1) X(frac, 1, 1, -1) X(sign, 1, 1, -1) X(radians, 1, 1, -1) X(degrees, 1, 1, -1) \
    X(saturate, 1, 1, -1) X(trunc, 1, 1, -1) X(pow, 2, 2, 0) X(min, 2, 4, 0) X(max, 2, 4, 0) X(mod, 2, 2, 0) \
    X(step, 2, 2, 0) X(clamp, 3, 3, 0) X(lerp, 3, 3, 0) X(smoothstep, 3, 3, 0) X(fit, 5, 5, 0) X(fit01, 3, 3, 0) \
    X(fit11, 3, 3, 0) X(select, 3, 3, 0) X(length, 1, 1, 1) X(length2, 1, 1, 1) X(distance, 2, 2, 1) X(dot, 2, 2, 1) \
    X(normalize, 1, 1, -1) X(cross, 2, 2, 3) X(luminance, 1, 1, 1) X(hsvtorgb, 1, 1, 3) X(rgbtohsv, 1, 1, 3) \
    X(rotate, 3, 3, 3) X(rotate2d, 2, 2, 2) X(rand, 1, 2, 1) X(rand3, 1, 2, 3) X(noise, 1, 1, 1) X(snoise, 1, 1, 1) \
    X(vnoise, 1, 1, 3) X(curlnoise, 1, 1, 3) X(fbm, 1, 4, 1) X(turb, 1, 4, 1) X(ridged, 1, 4, 1) X(worley, 1, 1, 1) \
    X(worleyedge, 1, 1, 1) X(cellnoise, 1, 1, 1) X(pnoise, 2, 2, 1) X(easein, 1, 1, -1) X(easeout, 1, 1, -1) \
    X(easeinout, 1, 1, -1) X(pingpong, 1, 1, -1)

enum Fn : int {
#define X(name, mn, mx, rd) Fn_##name,
    VFX_EXPR_FUNCS(X)
#undef X
    Fn_count
};

struct FnInfo {
    const char* name;
    int minArgs, maxArgs, resultDim;
};
const FnInfo kFns[] = {
#define X(name, mn, mx, rd) {#name, mn, mx, rd},
    VFX_EXPR_FUNCS(X)
#undef X
};

int findFn(std::string_view n) {
    if (n == "mix") n = "lerp";
    else if (n == "fract") n = "frac";
    else if (n == "int") n = "trunc";
    else if (n == "len") n = "length";
    for (int i = 0; i < Fn_count; ++i)
        if (n == kFns[i].name) return i;
    return -1;
}

inline Vec4 splat(float f) { return Vec4(f, f, f, f); }
template <class F> inline Vec4 map1(Vec4 a, F f) { return {f(a.x), f(a.y), f(a.z), f(a.w)}; }
template <class F> inline Vec4 map2(Vec4 a, Vec4 b, F f) { return {f(a.x, b.x), f(a.y, b.y), f(a.z, b.z), f(a.w, b.w)}; }
template <class F> inline Vec4 map3(Vec4 a, Vec4 b, Vec4 c, F f) {
    return {f(a.x, b.x, c.x), f(a.y, b.y, c.y), f(a.z, b.z, c.z), f(a.w, b.w, c.w)};
}
inline float dotN(Vec4 a, Vec4 b, int dim) {
    float s = a.x * b.x;
    if (dim > 1) s += a.y * b.y;
    if (dim > 2) s += a.z * b.z;
    if (dim > 3) s += a.w * b.w;
    return s;
}
inline Vec3 posOf(Vec4 p, int dim) {
    if (dim <= 1) return {p.x, 0, 0};
    if (dim == 2) return {p.x, p.y, 0};
    if (dim == 3) return {p.x, p.y, p.z};
    return {p.x + p.w * 0.731f, p.y + p.w * 1.213f, p.z + p.w * 0.917f};
}
inline uint32_t seedOf(Vec4 s, int dim) {
    uint32_t h = hashU32(floatBits(s.x));
    if (dim > 1) h = hashCombine(h, floatBits(s.y));
    if (dim > 2) h = hashCombine(h, floatBits(s.z));
    if (dim > 3) h = hashCombine(h, floatBits(s.w));
    return h;
}

Vec4 callFn(int fn, const Vec4* a, int argc, int dim) {
    switch (fn) {
        case Fn_sin: return map1(a[0], [](float x) { return std::sin(x); });
        case Fn_cos: return map1(a[0], [](float x) { return std::cos(x); });
        case Fn_tan: return map1(a[0], [](float x) { return std::tan(x); });
        case Fn_asin: return map1(a[0], [](float x) { return std::asin(clampT(x, -1.0f, 1.0f)); });
        case Fn_acos: return map1(a[0], [](float x) { return std::acos(clampT(x, -1.0f, 1.0f)); });
        case Fn_atan: return map1(a[0], [](float x) { return std::atan(x); });
        case Fn_atan2: return map2(a[0], a[1], [](float y, float x) { return std::atan2(y, x); });
        case Fn_exp: return map1(a[0], [](float x) { return std::exp(x); });
        case Fn_log: return map1(a[0], [](float x) { return std::log(std::max(x, 1e-30f)); });
        case Fn_sqrt: return map1(a[0], [](float x) { return std::sqrt(std::max(x, 0.0f)); });
        case Fn_abs: return map1(a[0], [](float x) { return std::abs(x); });
        case Fn_floor: return map1(a[0], [](float x) { return std::floor(x); });
        case Fn_ceil: return map1(a[0], [](float x) { return std::ceil(x); });
        case Fn_round: return map1(a[0], [](float x) { return std::round(x); });
        case Fn_frac: return map1(a[0], [](float x) { return x - std::floor(x); });
        case Fn_sign: return map1(a[0], [](float x) { return x > 0 ? 1.0f : (x < 0 ? -1.0f : 0.0f); });
        case Fn_radians: return a[0] * kDegToRad;
        case Fn_degrees: return a[0] * kRadToDeg;
        case Fn_saturate: return map1(a[0], [](float x) { return saturate(x); });
        case Fn_trunc: return map1(a[0], [](float x) { return std::trunc(x); });
        case Fn_pow: return map2(a[0], a[1], [](float x, float y) { return std::pow(x, y); });
        case Fn_min: {
            Vec4 r = a[0];
            for (int i = 1; i < argc; ++i) r = map2(r, a[i], [](float x, float y) { return std::min(x, y); });
            return r;
        }
        case Fn_max: {
            Vec4 r = a[0];
            for (int i = 1; i < argc; ++i) r = map2(r, a[i], [](float x, float y) { return std::max(x, y); });
            return r;
        }
        case Fn_mod: return map2(a[0], a[1], [](float x, float y) { return y != 0 ? x - y * std::floor(x / y) : 0.0f; });
        case Fn_step: return map2(a[0], a[1], [](float e, float x) { return x < e ? 0.0f : 1.0f; });
        case Fn_clamp: return map3(a[0], a[1], a[2], [](float x, float lo, float hi) { return clampT(x, lo, hi); });
        case Fn_lerp: return map3(a[0], a[1], a[2], [](float x, float y, float t) { return x + (y - x) * t; });
        case Fn_smoothstep: return map3(a[0], a[1], a[2], [](float e0, float e1, float x) { return smoothstep(e0, e1, x); });
        case Fn_fit: {
            Vec4 r;
            for (int c = 0; c < 4; ++c) r[c] = fit(a[0][c], a[1][c], a[2][c], a[3][c], a[4][c]);
            return r;
        }
        case Fn_fit01: return map3(a[0], a[1], a[2], [](float x, float lo, float hi) { return lo + (hi - lo) * saturate(x); });
        case Fn_fit11: return map3(a[0], a[1], a[2], [](float x, float lo, float hi) { return lo + (hi - lo) * saturate(x * 0.5f + 0.5f); });
        case Fn_select: return a[0].x != 0 ? a[1] : a[2];
        case Fn_length: return splat(std::sqrt(dotN(a[0], a[0], dim)));
        case Fn_length2: return splat(dotN(a[0], a[0], dim));
        case Fn_distance: { Vec4 d = a[0] - a[1]; return splat(std::sqrt(dotN(d, d, dim))); }
        case Fn_dot: return splat(dotN(a[0], a[1], dim));
        case Fn_normalize: {
            float l = std::sqrt(dotN(a[0], a[0], dim));
            return l > 1e-20f ? a[0] / l : Vec4(0);
        }
        case Fn_cross: return Vec4(cross(a[0].xyz(), a[1].xyz()), 0);
        case Fn_luminance: return splat(luminance(a[0]));
        case Fn_hsvtorgb: return Vec4(hsvToRgb(a[0].xyz()), 0);
        case Fn_rgbtohsv: return Vec4(rgbToHsv(a[0].xyz()), 0);
        case Fn_rotate: return Vec4(rotateAround(a[0].xyz(), normalize(a[1].xyz()), a[2].x), 0);
        case Fn_rotate2d: {
            float c = std::cos(a[1].x), s = std::sin(a[1].x);
            return Vec4(a[0].x * c - a[0].y * s, a[0].x * s + a[0].y * c, 0, 0);
        }
        case Fn_rand: {
            uint32_t h = seedOf(a[0], dim);
            if (argc > 1) h = hashCombine(h, floatBits(a[1].x));
            return splat(hashToFloat(h));
        }
        case Fn_rand3: {
            uint32_t h = seedOf(a[0], dim);
            if (argc > 1) h = hashCombine(h, floatBits(a[1].x));
            uint32_t h2 = hashU32(h + 0x68bc21ebu), h3 = hashU32(h2 + 0x02e5be93u);
            return Vec4(hashToFloat(h), hashToFloat(h2), hashToFloat(h3), 0);
        }
        case Fn_noise:
        case Fn_snoise: {
            float n = dim >= 4 ? perlin4(a[0].x, a[0].y, a[0].z, a[0].w) : (dim == 2 ? perlin2(a[0].x, a[0].y) : [&] {
                Vec3 p = posOf(a[0], dim);
                return perlin3(p.x, p.y, p.z);
            }());
            return splat(fn == Fn_noise ? n * 0.5f + 0.5f : n);
        }
        case Fn_vnoise: {
            Vec3 p = posOf(a[0], dim);
            return Vec4(perlin3(p.x, p.y, p.z, 0, 0, 0, 0), perlin3(p.x, p.y, p.z, 0, 0, 0, 7919u), perlin3(p.x, p.y, p.z, 0, 0, 0, 104729u), 0);
        }
        case Fn_curlnoise: {
            NoiseParams np;
            np.octaves = 1;
            return Vec4(curlNoise3(np, posOf(a[0], dim)), 0);
        }
        case Fn_fbm:
        case Fn_turb:
        case Fn_ridged: {
            NoiseParams np;
            np.fractal = fn == Fn_fbm ? FractalMode::FBM : fn == Fn_turb ? FractalMode::Turbulence : FractalMode::Ridged;
            np.octaves = argc > 1 ? (int)a[1].x : 4;
            np.lacunarity = argc > 2 ? a[2].x : 2.0f;
            np.gain = argc > 3 ? a[3].x : 0.5f;
            return splat(fractalNoise3(np, posOf(a[0], dim)));
        }
        case Fn_worley: {
            Vec3 p = posOf(a[0], dim);
            return splat(dim == 2 ? worley2(p.x, p.y).f1 : worley3(p.x, p.y, p.z).f1);
        }
        case Fn_worleyedge: {
            Vec3 p = posOf(a[0], dim);
            WorleyResult w = dim == 2 ? worley2(p.x, p.y) : worley3(p.x, p.y, p.z);
            return splat(w.f2 - w.f1);
        }
        case Fn_cellnoise: {
            Vec3 p = posOf(a[0], dim);
            WorleyResult w = dim == 2 ? worley2(p.x, p.y) : worley3(p.x, p.y, p.z);
            return splat(hashToFloat(hashU32(w.id)));
        }
        case Fn_pnoise: {
            Vec3 p = posOf(a[0], dim);
            int px = std::max(0, (int)a[1].x), py = std::max(0, (int)a[1].y), pz = std::max(0, (int)a[1].z);
            return splat(perlin3(p.x, p.y, p.z, px, dim > 1 ? py : 0, dim > 2 ? pz : 0) * 0.5f + 0.5f);
        }
        case Fn_easein: return map1(a[0], [](float t) { t = saturate(t); return t * t; });
        case Fn_easeout: return map1(a[0], [](float t) { t = saturate(t); return 1 - (1 - t) * (1 - t); });
        case Fn_easeinout: return map1(a[0], [](float t) { t = saturate(t); return t * t * (3 - 2 * t); });
        case Fn_pingpong: return map1(a[0], [](float t) { float f = t - 2.0f * std::floor(t * 0.5f); return f <= 1.0f ? f : 2.0f - f; });
        default: return Vec4(0);
    }
}

// ------------------------------------------------------------------ lexer

enum class Tok { End, Number, Ident, Attr, Dollar, String, Punct };

struct Token {
    Tok type = Tok::End;
    std::string text; // identifier / punct / string contents
    double number = 0;
    char attrPrefix = 0; // f u v p i or 0
    int line = 1, col = 1;
};

class Lexer {
public:
    explicit Lexer(std::string_view s) : s_(s) {}
    Token next() {
        skipSpace();
        Token t;
        t.line = line_;
        t.col = col_;
        if (pos_ >= s_.size()) return t;
        char c = s_[pos_];
        if (std::isdigit((unsigned char)c) || (c == '.' && pos_ + 1 < s_.size() && std::isdigit((unsigned char)s_[pos_ + 1]))) {
            size_t start = pos_;
            while (pos_ < s_.size() && (std::isdigit((unsigned char)s_[pos_]) || s_[pos_] == '.')) adv();
            if (pos_ < s_.size() && (s_[pos_] == 'e' || s_[pos_] == 'E')) {
                size_t save = pos_;
                adv();
                if (pos_ < s_.size() && (s_[pos_] == '+' || s_[pos_] == '-')) adv();
                if (pos_ < s_.size() && std::isdigit((unsigned char)s_[pos_])) {
                    while (pos_ < s_.size() && std::isdigit((unsigned char)s_[pos_])) adv();
                } else {
                    col_ -= (int)(pos_ - save);
                    pos_ = save;
                }
            }
            t.type = Tok::Number;
            t.number = std::strtod(std::string(s_.substr(start, pos_ - start)).c_str(), nullptr);
            if (pos_ < s_.size() && (s_[pos_] == 'f' || s_[pos_] == 'F')) adv();
            return t;
        }
        if (std::isalpha((unsigned char)c) || c == '_') {
            size_t start = pos_;
            while (pos_ < s_.size() && (std::isalnum((unsigned char)s_[pos_]) || s_[pos_] == '_')) adv();
            std::string id(s_.substr(start, pos_ - start));
            if (pos_ < s_.size() && s_[pos_] == '@' && id.size() == 1 && std::strchr("fuvpi", id[0])) {
                adv();
                t.attrPrefix = id[0];
                t.type = Tok::Attr;
                t.text = readIdent(t);
                return t;
            }
            t.type = Tok::Ident;
            t.text = std::move(id);
            return t;
        }
        if (c == '@') {
            adv();
            t.type = Tok::Attr;
            t.text = readIdent(t);
            return t;
        }
        if (c == '$') {
            adv();
            t.type = Tok::Dollar;
            t.text = readIdent(t);
            return t;
        }
        if (c == '"' || c == '\'') {
            char q = c;
            adv();
            size_t start = pos_;
            while (pos_ < s_.size() && s_[pos_] != q) adv();
            if (pos_ >= s_.size()) fail(t, "unterminated string");
            t.type = Tok::String;
            t.text = std::string(s_.substr(start, pos_ - start));
            adv();
            return t;
        }
        static const char* two[] = {"==", "!=", "<=", ">=", "&&", "||", "+=", "-=", "*=", "/=", "++", "--"};
        for (const char* op : two)
            if (pos_ + 1 < s_.size() && s_[pos_] == op[0] && s_[pos_ + 1] == op[1]) {
                adv();
                adv();
                t.type = Tok::Punct;
                t.text = op;
                return t;
            }
        if (std::strchr("+-*/%<>=!?:;,.(){}", c)) {
            adv();
            t.type = Tok::Punct;
            t.text = std::string(1, c);
            return t;
        }
        fail(t, std::string("unexpected character '") + c + "'");
    }
    [[noreturn]] static void fail(const Token& t, const std::string& msg) {
        throw ExprError("line " + std::to_string(t.line) + ", col " + std::to_string(t.col) + ": " + msg);
    }

private:
    void adv() {
        if (s_[pos_] == '\n') { ++line_; col_ = 1; } else ++col_;
        ++pos_;
    }
    std::string readIdent(const Token& t) {
        size_t start = pos_;
        while (pos_ < s_.size() && (std::isalnum((unsigned char)s_[pos_]) || s_[pos_] == '_')) adv();
        if (pos_ == start) fail(t, "expected a name after '@' or '$'");
        return std::string(s_.substr(start, pos_ - start));
    }
    void skipSpace() {
        for (;;) {
            while (pos_ < s_.size() && std::isspace((unsigned char)s_[pos_])) adv();
            if (pos_ + 1 < s_.size() && s_[pos_] == '/' && s_[pos_ + 1] == '/') {
                while (pos_ < s_.size() && s_[pos_] != '\n') adv();
                continue;
            }
            if (pos_ + 1 < s_.size() && s_[pos_] == '/' && s_[pos_ + 1] == '*') {
                adv();
                adv();
                while (pos_ + 1 < s_.size() && !(s_[pos_] == '*' && s_[pos_ + 1] == '/')) adv();
                if (pos_ + 1 < s_.size()) { adv(); adv(); } else pos_ = s_.size();
                continue;
            }
            break;
        }
    }
    std::string_view s_;
    size_t pos_ = 0;
    int line_ = 1, col_ = 1;
};

// Register classes used while compiling; remapped to a flat register file at the end.
constexpr int kAttrBase = 0x00000, kUniformBase = 0x10000, kConstBase = 0x20000, kIndexReg = 0x30000, kTempBase = 0x40000;

struct CInstr {
    Op op;
    int aux = 0, dst = 0, a = 0, b = 0, c = 0, imm = 0;
};

struct Val {
    int reg = 0;
    int dim = 1;
};

} // namespace

int exprWellKnownAttribDim(std::string_view n) {
    if (n == "P" || n == "N" || n == "v" || n == "Cd" || n == "up" || n == "force" || n == "rest" || n == "scale" || n == "w" ||
        n == "vel" || n == "accel" || n == "pivot")
        return 3;
    if (n == "uv" || n == "uv2" || n == "uv3" || n == "uv4") return 2;
    if (n == "orient" || n == "C") return 4;
    return 1;
}

std::vector<std::string> exprBuiltinFunctions() {
    std::vector<std::string> r;
    for (const auto& f : kFns) r.emplace_back(f.name);
    for (const char* extra : {"set", "vec2", "vec3", "vec4", "ch", "chramp", "tex", "mix", "fract", "int", "float"}) r.emplace_back(extra);
    return r;
}

// ------------------------------------------------------------------ compiler

class ExprCompiler {
public:
    ExprCompiler(std::string_view src, const ExprCompileOptions& opt) : lex_(src), opt_(opt) { advance(); }

    ExprProgram run() {
        Val result;
        if (opt_.expressionMode) {
            result = expression();
            if (tok_.type != Tok::End) fail("unexpected '" + tokText() + "' after expression");
        } else {
            while (tok_.type != Tok::End) statement();
        }
        return finish(result);
    }

private:
    static constexpr int kMaxNesting = 256; // counted in ternary(), unary() and statement()
    int nesting_ = 0;
    struct Local {
        std::string name;
        int reg, dim;
        bool isInt = false; // declared `int`: values are truncated towards zero when stored
    };

    // --- token helpers
    void advance() { tok_ = lex_.next(); }
    std::string tokText() const {
        switch (tok_.type) {
            case Tok::End: return "end of input";
            case Tok::Number: return std::to_string(tok_.number);
            case Tok::Attr: return "@" + tok_.text;
            case Tok::Dollar: return "$" + tok_.text;
            default: return tok_.text;
        }
    }
    [[noreturn]] void fail(const std::string& m) const { Lexer::fail(tok_, m); }
    bool isPunct(const char* p) const { return tok_.type == Tok::Punct && tok_.text == p; }
    bool accept(const char* p) {
        if (isPunct(p)) { advance(); return true; }
        return false;
    }
    void expect(const char* p) {
        if (!accept(p)) fail(std::string("expected '") + p + "' but found '" + tokText() + "'");
    }

    // --- emission
    int newTemp() { return kTempBase + tempTop_++; }
    void emit(Op op, int dst, int a = 0, int b = 0, int c = 0, int aux = 0, int imm = 0) {
        CInstr i;
        i.op = op; i.dst = dst; i.a = a; i.b = b; i.c = c; i.aux = aux; i.imm = imm;
        code_.push_back(i);
    }
    int constReg(float v) {
        for (size_t k = 0; k < consts_.size(); ++k)
            if (std::memcmp(&consts_[k], &v, sizeof(float)) == 0) return kConstBase + (int)k;
        consts_.push_back(v);
        return kConstBase + (int)consts_.size() - 1;
    }
    // `scalar` uniforms are replicated into all four lanes when a run starts, whatever the host
    // supplies in y/z/w (a scalar register must hold the same value in every lane).
    int uniformReg(const std::string& name, bool scalar = true) {
        if (name == "F" || name == "T" || name == "TN") usesTime_ = true;
        for (size_t k = 0; k < uniforms_.size(); ++k)
            if (uniforms_[k] == name) return kUniformBase + (int)k;
        uniforms_.push_back(name);
        uniformScalar_.push_back(scalar ? 1 : 0);
        return kUniformBase + (int)uniforms_.size() - 1;
    }
    static int typeDim(const std::string& t) {
        if (t == "float" || t == "int") return 1;
        if (t == "vector2" || t == "vec2") return 2;
        if (t == "vector" || t == "vec3") return 3;
        if (t == "vector4" || t == "vec4") return 4;
        return 0;
    }
    const Local* findLocal(const std::string& n) const {
        for (size_t k = locals_.size(); k-- > 0;)
            if (locals_[k].name == n) return &locals_[k];
        return nullptr;
    }

    // Resolve an @name token to a register and dimension.
    Val attribute(bool forWrite) {
        std::string name = tok_.text;
        char prefix = tok_.attrPrefix;
        if (name == "Frame" || name == "Time") {
            if (forWrite) fail("@" + name + " is read-only");
            return {uniformReg(name == "Frame" ? "F" : "T"), 1};
        }
        if (name == "ptnum" || name == "elemnum" || name == "primnum" || name == "vtxnum") {
            if (forWrite) fail("@" + name + " is read-only");
            return {kIndexReg, 1};
        }
        if (name == "numpt" || name == "numelem" || name == "numprim" || name == "numvtx") {
            if (forWrite) fail("@" + name + " is read-only");
            return {uniformReg("NUMELEM"), 1};
        }
        int dim = 0;
        bool isInt = false;
        switch (prefix) {
            case 'f': dim = 1; break;
            case 'i': dim = 1; isInt = true; break;
            case 'u': dim = 2; break;
            case 'v': dim = 3; break;
            case 'p': dim = 4; break;
            default: break;
        }
        for (size_t k = 0; k < bindings_.size(); ++k)
            if (bindings_[k].name == name) {
                ExprBinding& b = bindings_[k];
                if (prefix && b.explicitType && b.dim != dim) fail("@" + name + " used with conflicting types");
                if (prefix && !b.explicitType) { b.dim = dim; b.isInt = isInt; b.explicitType = true; }
                (forWrite ? b.written : b.read) = true;
                return {kAttrBase + (int)k, b.dim};
            }
        ExprBinding b;
        b.name = name;
        if (prefix) {
            b.dim = dim;
            b.isInt = isInt;
            b.explicitType = true;
        } else {
            int d = opt_.attribDim ? opt_.attribDim(name) : 0;
            b.dim = d > 0 ? clampT(d, 1, 4) : exprWellKnownAttribDim(name);
            b.isInt = opt_.attribIsInt ? opt_.attribIsInt(name) : (name == "id");
        }
        (forWrite ? b.written : b.read) = true;
        bindings_.push_back(b);
        return {kAttrBase + (int)bindings_.size() - 1, b.dim};
    }

    static int compIndex(char c) {
        switch (c) {
            case 'x': case 'r': case 'u': return 0;
            case 'y': case 'g': case 'v': return 1;
            case 'z': case 'b': return 2;
            case 'w': case 'a': return 3;
            default: return -1;
        }
    }

    // Convert `v` so it can be stored in a variable of dimension `dim`.
    Val convert(Val v, int dim) {
        if (v.dim == dim || v.dim == 1) return {v.reg, dim}; // scalars are replicated in all lanes
        if (v.dim > dim && dim == 1) {
            // A scalar is read from every lane, so the first component has to be copied into all of them.
            int t = newTemp();
            emit(OpSplat, t, v.reg, 0, 0, 0);
            return {t, 1};
        }
        if (v.dim > dim) return {v.reg, dim}; // truncation: extra lanes are ignored
        int t = newTemp();
        emit(OpMove, t, v.reg);
        for (int c = v.dim; c < dim; ++c) emit(OpSetComp, t, constReg(0.0f), 0, 0, c);
        return {t, dim};
    }

    Val binary(Op op, Val a, Val b) {
        if (a.dim != b.dim && a.dim != 1 && b.dim != 1)
            fail("cannot combine a " + std::to_string(a.dim) + "-component and a " + std::to_string(b.dim) + "-component value");
        int t = newTemp();
        emit(op, t, a.reg, b.reg);
        return {t, std::max(a.dim, b.dim)};
    }
    Val scalarOnly(Val v, const char* what) {
        if (v.dim != 1) fail(std::string(what) + " requires scalar operands");
        return v;
    }

    // --- expressions
    Val expression() { return ternary(); }

    // The parser is recursive; this bounds its stack use (and the size of what it accepts).
    struct Nest {
        ExprCompiler& c;
        explicit Nest(ExprCompiler& comp) : c(comp) {
            if (++c.nesting_ > kMaxNesting) c.fail("expression is nested too deeply (limit " + std::to_string(kMaxNesting / 2) + " levels)");
        }
        ~Nest() { --c.nesting_; }
    };

    Val ternary() {
        Nest nest(*this);
        Val c = logicOr();
        if (!accept("?")) return c;
        scalarOnly(c, "'?:' condition");
        Val a = expression();
        expect(":");
        Val b = ternary();
        if (a.dim != b.dim && a.dim != 1 && b.dim != 1) fail("'?:' branches have different dimensions");
        int t = newTemp();
        emit(OpSelect, t, c.reg, a.reg, b.reg);
        return {t, std::max(a.dim, b.dim)};
    }
    Val logicOr() {
        Val a = logicAnd();
        while (isPunct("||")) {
            advance();
            Val b = logicAnd();
            scalarOnly(a, "'||'");
            scalarOnly(b, "'||'");
            a = binary(OpOr, a, b);
        }
        return a;
    }
    Val logicAnd() {
        Val a = equality();
        while (isPunct("&&")) {
            advance();
            Val b = equality();
            scalarOnly(a, "'&&'");
            scalarOnly(b, "'&&'");
            a = binary(OpAnd, a, b);
        }
        return a;
    }
    Val equality() {
        Val a = relational();
        while (isPunct("==") || isPunct("!=")) {
            Op op = tok_.text == "==" ? OpEq : OpNe;
            advance();
            Val b = relational();
            if (a.dim != b.dim && a.dim != 1 && b.dim != 1) fail("cannot compare values of different dimensions");
            int t = newTemp();
            emit(op, t, a.reg, b.reg, 0, std::max(a.dim, b.dim));
            a = {t, 1};
        }
        return a;
    }
    Val relational() {
        Val a = additive();
        while (isPunct("<") || isPunct("<=") || isPunct(">") || isPunct(">=")) {
            Op op = tok_.text == "<" ? OpLt : tok_.text == "<=" ? OpLe : tok_.text == ">" ? OpGt : OpGe;
            advance();
            Val b = additive();
            scalarOnly(a, "comparison");
            scalarOnly(b, "comparison");
            a = binary(op, a, b);
        }
        return a;
    }
    Val additive() {
        Val a = multiplicative();
        while (isPunct("+") || isPunct("-")) {
            Op op = tok_.text == "+" ? OpAdd : OpSub;
            advance();
            a = binary(op, a, multiplicative());
        }
        return a;
    }
    Val multiplicative() {
        Val a = unary();
        while (isPunct("*") || isPunct("/") || isPunct("%")) {
            Op op = tok_.text == "*" ? OpMul : tok_.text == "/" ? OpDiv : OpMod;
            advance();
            a = binary(op, a, unary());
        }
        return a;
    }
    Val unary() {
        Nest nest(*this);
        if (accept("-")) {
            Val v = unary();
            int t = newTemp();
            emit(OpNeg, t, v.reg);
            return {t, v.dim};
        }
        if (accept("+")) return unary();
        if (accept("!")) {
            Val v = scalarOnly(unary(), "'!'");
            int t = newTemp();
            emit(OpNot, t, v.reg);
            return {t, 1};
        }
        return postfix();
    }
    Val postfix() {
        Val v = primary();
        while (isPunct(".")) {
            advance();
            if (tok_.type != Tok::Ident) fail("expected a component name after '.'");
            const std::string sw = tok_.text;
            if (sw.empty() || sw.size() > 4) fail("invalid swizzle '." + sw + "'");
            int comps[4];
            for (size_t k = 0; k < sw.size(); ++k) {
                comps[k] = compIndex(sw[k]);
                if (comps[k] < 0) fail("invalid component '." + sw + "'");
                if (comps[k] >= v.dim && v.dim != 1) fail("component '." + sw + "' is out of range for this value");
            }
            advance();
            if (sw.size() == 1) {
                int t = newTemp();
                emit(OpSplat, t, v.reg, 0, 0, comps[0]);
                v = {t, 1};
            } else {
                int base = kTempBase + tempTop_;
                tempTop_ += (int)sw.size();
                for (size_t k = 0; k < sw.size(); ++k) emit(OpSplat, base + (int)k, v.reg, 0, 0, comps[k]);
                int t = newTemp();
                emit(OpMakeVec, t, base, 0, 0, (int)sw.size());
                v = {t, (int)sw.size()};
            }
        }
        return v;
    }

    // Build a vector from a list of values (scalars and vectors are concatenated).
    Val makeVector(const std::vector<Val>& parts, int wantDim) {
        std::vector<std::pair<int, int>> comps; // (reg, component) ; component -1 = scalar
        for (const Val& p : parts) {
            if (p.dim == 1) comps.emplace_back(p.reg, -1);
            else for (int c = 0; c < p.dim; ++c) comps.emplace_back(p.reg, c);
        }
        if (wantDim > 0 && comps.size() == 1 && parts[0].dim == 1) return {parts[0].reg, wantDim}; // vec3(1) -> (1,1,1)
        if (comps.size() < 2 || comps.size() > 4) fail("a vector needs 2 to 4 components");
        if (wantDim > 0 && (int)comps.size() != wantDim) fail("expected " + std::to_string(wantDim) + " components");
        int base = kTempBase + tempTop_;
        tempTop_ += (int)comps.size();
        for (size_t k = 0; k < comps.size(); ++k) {
            if (comps[k].second < 0) emit(OpMove, base + (int)k, comps[k].first);
            else emit(OpSplat, base + (int)k, comps[k].first, 0, 0, comps[k].second);
        }
        int t = newTemp();
        emit(OpMakeVec, t, base, 0, 0, (int)comps.size());
        return {t, (int)comps.size()};
    }

    std::string stringArg() {
        if (tok_.type != Tok::String) fail("expected a string literal");
        std::string s = tok_.text;
        advance();
        return s;
    }

    Val call(const std::string& name) {
        // '(' already consumed
        if (name == "ch") {
            std::string chan = stringArg();
            expect(")");
            int d = opt_.channelDim ? opt_.channelDim(chan) : 0;
            if (d <= 0) fail("unknown channel \"" + chan + "\" in ch()");
            return {uniformReg("ch:" + chan, d <= 1), clampT(d, 1, 4)};
        }
        if (name == "chramp") {
            std::string rn = stringArg();
            expect(",");
            Val t = scalarOnly(expression(), "chramp() position");
            expect(")");
            int d = opt_.rampDim ? opt_.rampDim(rn) : 0;
            if (d <= 0) fail("unknown ramp \"" + rn + "\" in chramp()");
            int idx = -1;
            for (size_t k = 0; k < ramps_.size(); ++k)
                if (ramps_[k] == rn) idx = (int)k;
            if (idx < 0) { ramps_.push_back(rn); idx = (int)ramps_.size() - 1; }
            int r = newTemp();
            emit(OpRamp, r, t.reg, 0, 0, d, idx);
            return {r, d == 1 ? 1 : 4};
        }
        std::vector<Val> args;
        if (!accept(")")) {
            do args.push_back(expression());
            while (accept(","));
            expect(")");
        }
        if (name == "tex") {
            if (args.empty() || args.size() > 3) fail("tex(input, u, v) or tex(input, uv)");
            if (tok_.type == Tok::End && false) {}
            // The input index must be a literal constant.
            int idxReg = args[0].reg;
            if (idxReg < kConstBase || idxReg >= kIndexReg) fail("tex(): the input index must be a number literal");
            int input = (int)consts_[(size_t)(idxReg - kConstBase)];
            if (input < 0 || input >= opt_.texInputs) fail("tex(): input " + std::to_string(input) + " is not available here");
            int base = kTempBase + tempTop_;
            tempTop_ += 2;
            if (args.size() == 2 && args[1].dim >= 2) {
                emit(OpSplat, base, args[1].reg, 0, 0, 0);
                emit(OpSplat, base + 1, args[1].reg, 0, 0, 1);
            } else if (args.size() == 3) {
                emit(OpMove, base, scalarOnly(args[1], "tex() u").reg);
                emit(OpMove, base + 1, scalarOnly(args[2], "tex() v").reg);
            } else {
                fail("tex(input, u, v) or tex(input, uv)");
            }
            int r = newTemp();
            emit(OpTex, r, base, 0, 0, 0, input);
            return {r, 4};
        }
        if (name == "set" || name == "vec2" || name == "vec3" || name == "vec4" || name == "vector" || name == "vector2" || name == "vector4") {
            int want = name == "set" ? 0 : typeDim(name);
            if (args.empty()) fail(name + "() needs arguments");
            return makeVector(args, want);
        }
        if (name == "float") {
            if (args.size() != 1) fail("float() takes one argument");
            return scalarOnly(args[0], "float()");
        }
        int fn = findFn(name);
        if (fn < 0) fail("unknown function '" + name + "'");
        const FnInfo& info = kFns[fn];
        if ((int)args.size() < info.minArgs || (int)args.size() > info.maxArgs)
            fail(name + "() takes " + (info.minArgs == info.maxArgs ? std::to_string(info.minArgs) : std::to_string(info.minArgs) + " to " + std::to_string(info.maxArgs)) + " argument(s)");
        int maxDim = 1;
        for (const Val& a : args) maxDim = std::max(maxDim, a.dim);
        if (info.resultDim == 0)
            for (const Val& a : args)
                if (a.dim != 1 && a.dim != maxDim) fail(name + "(): arguments have incompatible dimensions");
        int opDim = maxDim;
        if (fn == Fn_noise || fn == Fn_snoise || fn == Fn_vnoise || fn == Fn_curlnoise || fn == Fn_fbm || fn == Fn_turb || fn == Fn_ridged ||
            fn == Fn_worley || fn == Fn_worleyedge || fn == Fn_cellnoise || fn == Fn_pnoise || fn == Fn_rand || fn == Fn_rand3)
            opDim = args[0].dim;
        int base = kTempBase + tempTop_;
        tempTop_ += (int)args.size();
        for (size_t k = 0; k < args.size(); ++k) emit(OpMove, base + (int)k, args[k].reg);
        int r = newTemp();
        emit(OpCall, r, base, opDim, 0, (int)args.size(), fn);
        int rd = info.resultDim == 0 ? maxDim : info.resultDim == -1 ? args[0].dim : info.resultDim;
        return {r, rd};
    }

    Val primary() {
        if (tok_.type == Tok::Number) {
            int r = constReg((float)tok_.number);
            advance();
            return {r, 1};
        }
        if (tok_.type == Tok::Attr) {
            Val v = attribute(false);
            advance();
            return v;
        }
        if (tok_.type == Tok::Dollar) {
            int r = uniformReg(tok_.text);
            advance();
            return {r, 1};
        }
        if (tok_.type == Tok::Ident) {
            std::string name = tok_.text;
            advance();
            if (accept("(")) return call(name);
            if (const Local* l = findLocal(name)) return {l->reg, l->dim};
            if (name == "PI") return {constReg(kPi), 1};
            if (name == "TAU") return {constReg(kTwoPi), 1};
            if (name == "E") return {constReg(2.718281828f), 1};
            if (name == "true") return {constReg(1.0f), 1};
            if (name == "false") return {constReg(0.0f), 1};
            fail("unknown identifier '" + name + "'");
        }
        if (accept("(")) {
            Val v = expression();
            expect(")");
            return v;
        }
        if (accept("{")) {
            std::vector<Val> parts;
            do parts.push_back(expression());
            while (accept(","));
            expect("}");
            return makeVector(parts, 0);
        }
        fail("unexpected '" + tokText() + "'");
    }

    // --- statements
    void endStatement() { tempTop_ = localTop_; }

    // trunc(v) for storing into an `int` local.
    Val truncated(Val v) {
        const int arg = newTemp();
        emit(OpMove, arg, v.reg);
        const int r = newTemp();
        emit(OpCall, r, arg, 1, 0, 1, findFn("trunc"));
        return {r, 1};
    }

    void declaration(int dim, bool isInt) {
        do {
            if (tok_.type != Tok::Ident) fail("expected a variable name");
            std::string name = tok_.text;
            advance();
            Val init{constReg(0.0f), 1};
            if (accept("=")) {
                init = convert(expression(), dim);
                if (isInt) init = truncated(scalarOnly(init, "an int variable"));
            }
            int reg = kTempBase + localTop_++;
            if (tempTop_ < localTop_) tempTop_ = localTop_;
            emit(OpMove, reg, init.reg);
            locals_.push_back({name, reg, dim, isInt});
            tempTop_ = localTop_;
        } while (accept(","));
    }

    // Parses "<lvalue> op= expr", "<lvalue>++" or a bare expression (no trailing ';').
    void simpleStatement() {
        bool isLocal = tok_.type == Tok::Ident && findLocal(tok_.text) != nullptr;
        if (tok_.type == Tok::Attr || isLocal) {
            Token save = tok_;
            Val target;
            std::string targetName = tok_.text;
            bool isAttr = tok_.type == Tok::Attr;
            bool targetIsInt = false;
            if (isAttr) {
                // Decide read/write after seeing the operator: bind for write, mark read when needed.
                target = attribute(true);
            } else {
                const Local* l = findLocal(tok_.text);
                target = {l->reg, l->dim};
                targetIsInt = l->isInt;
            }
            advance();
            int comp = -1;
            if (isPunct(".")) {
                advance();
                if (tok_.type != Tok::Ident || tok_.text.size() != 1 || compIndex(tok_.text[0]) < 0)
                    fail("only a single component (.x .y .z .w) can be assigned");
                comp = compIndex(tok_.text[0]);
                if (comp >= target.dim) fail("component out of range for '" + targetName + "'");
                advance();
            }
            auto markRead = [&] {
                if (isAttr) bindings_[(size_t)(target.reg - kAttrBase)].read = true;
            };
            static const std::pair<const char*, Op> compound[] = {{"+=", OpAdd}, {"-=", OpSub}, {"*=", OpMul}, {"/=", OpDiv}};
            if (accept("=")) {
                Val v = expression();
                if (comp >= 0) {
                    scalarOnly(v, "component assignment");
                    markRead();
                    emit(OpSetComp, target.reg, v.reg, 0, 0, comp);
                } else {
                    Val cv = convert(v, target.dim);
                    if (targetIsInt) cv = truncated(scalarOnly(cv, "an int variable"));
                    emit(OpMove, target.reg, cv.reg);
                }
                return;
            }
            for (auto& [text, op] : compound)
                if (accept(text)) {
                    markRead();
                    Val v = expression();
                    if (comp >= 0) {
                        scalarOnly(v, "component assignment");
                        int cur = newTemp();
                        emit(OpSplat, cur, target.reg, 0, 0, comp);
                        int res = newTemp();
                        emit(op, res, cur, v.reg);
                        emit(OpSetComp, target.reg, res, 0, 0, comp);
                    } else {
                        if (v.dim != 1 && v.dim != target.dim) fail("dimension mismatch in compound assignment");
                        emit(op, target.reg, target.reg, v.reg);
                        if (targetIsInt) emit(OpMove, target.reg, truncated({target.reg, 1}).reg);
                    }
                    return;
                }
            if (isPunct("++") || isPunct("--")) {
                Op op = tok_.text == "++" ? OpAdd : OpSub;
                advance();
                markRead();
                if (comp >= 0) fail("'++' on a component is not supported");
                emit(op, target.reg, target.reg, constReg(1.0f));
                return;
            }
            (void)save;
            fail("expected an assignment to '" + targetName + "'");
        }
        fail("expected a statement but found '" + tokText() + "'");
    }

    void block() {
        size_t scope = locals_.size();
        int savedLocalTop = localTop_;
        while (!isPunct("}")) {
            if (tok_.type == Tok::End) fail("missing '}'");
            statement();
        }
        advance();
        locals_.resize(scope);
        (void)savedLocalTop; // registers are not reused across scopes (keeps loop bodies simple and safe)
    }

    void statement() {
        Nest nest(*this);
        if (accept(";")) return;
        if (accept("{")) { block(); return; }
        if (tok_.type == Tok::Ident) {
            if (int d = typeDim(tok_.text); d > 0 && !findLocal(tok_.text)) {
                const bool isInt = tok_.text == "int";
                advance();
                declaration(d, isInt);
                expect(";");
                endStatement();
                return;
            }
            if (tok_.text == "if") {
                advance();
                expect("(");
                Val c = scalarOnly(expression(), "if condition");
                expect(")");
                size_t jz = code_.size();
                emit(OpJz, 0, c.reg);
                endStatement();
                statement();
                if (tok_.type == Tok::Ident && tok_.text == "else") {
                    advance();
                    size_t jmp = code_.size();
                    emit(OpJmp, 0);
                    code_[jz].imm = (int)code_.size();
                    statement();
                    code_[jmp].imm = (int)code_.size();
                } else {
                    code_[jz].imm = (int)code_.size();
                }
                return;
            }
            if (tok_.text == "while") {
                advance();
                expect("(");
                size_t top = code_.size();
                Val c = scalarOnly(expression(), "while condition");
                expect(")");
                size_t jz = code_.size();
                emit(OpJz, 0, c.reg);
                endStatement();
                statement();
                emit(OpJmp, 0, 0, 0, 0, 0, (int)top);
                code_[jz].imm = (int)code_.size();
                return;
            }
            if (tok_.text == "for") {
                advance();
                expect("(");
                size_t scope = locals_.size();
                if (!accept(";")) {
                    if (int d = tok_.type == Tok::Ident ? typeDim(tok_.text) : 0; d > 0) {
                        const bool isInt = tok_.text == "int";
                        advance();
                        declaration(d, isInt);
                    } else {
                        simpleStatement();
                    }
                    expect(";");
                    endStatement();
                }
                size_t top = code_.size();
                size_t jz = SIZE_MAX;
                if (!isPunct(";")) {
                    Val c = scalarOnly(expression(), "for condition");
                    jz = code_.size();
                    emit(OpJz, 0, c.reg);
                }
                expect(";");
                endStatement();
                // The increment is compiled now but must run after the body: stash and re-append it.
                size_t incStart = code_.size();
                if (!isPunct(")")) simpleStatement();
                expect(")");
                endStatement();
                std::vector<CInstr> inc(code_.begin() + (long)incStart, code_.end());
                code_.resize(incStart);
                statement();
                for (const CInstr& i : inc) code_.push_back(i);
                emit(OpJmp, 0, 0, 0, 0, 0, (int)top);
                if (jz != SIZE_MAX) code_[jz].imm = (int)code_.size();
                locals_.resize(scope);
                return;
            }
        }
        simpleStatement();
        expect(";");
        endStatement();
    }

    ExprProgram finish(Val result) {
        ExprProgram p;
        const int nAttr = (int)bindings_.size(), nUni = (int)uniforms_.size(), nConst = (int)consts_.size();
        const int uniBase = nAttr, constBase = uniBase + nUni, indexReg = constBase + nConst, tempBase = indexReg + 1;
        int maxTemp = 0;
        auto remap = [&](int r) -> uint16_t {
            int out;
            if (r >= kTempBase) { out = tempBase + (r - kTempBase); maxTemp = std::max(maxTemp, r - kTempBase + 1); }
            else if (r >= kIndexReg) out = indexReg;
            else if (r >= kConstBase) out = constBase + (r - kConstBase);
            else if (r >= kUniformBase) out = uniBase + (r - kUniformBase);
            else out = r;
            if (out > 65000) throw ExprError("expression is too large");
            return (uint16_t)out;
        };
        p.code_.reserve(code_.size());
        for (const CInstr& ci : code_) {
            ExprInstr i;
            i.op = (uint8_t)ci.op;
            i.aux = (uint8_t)ci.aux;
            i.imm = ci.imm;
            switch (ci.op) {
                case OpJmp: break;
                case OpJz: i.a = remap(ci.a); break;
                case OpCall:
                    i.dst = remap(ci.dst);
                    i.a = remap(ci.a);
                    if (ci.aux > 1) remap(ci.a + ci.aux - 1);
                    i.b = (uint16_t)ci.b; // operand dimension, not a register
                    break;
                case OpMakeVec:
                    i.dst = remap(ci.dst);
                    i.a = remap(ci.a);
                    remap(ci.a + ci.aux - 1);
                    break;
                case OpTex:
                    i.dst = remap(ci.dst);
                    i.a = remap(ci.a);
                    remap(ci.a + 1);
                    break;
                case OpRamp:
                case OpMove: case OpNeg: case OpNot: case OpSplat: case OpSetComp:
                    i.dst = remap(ci.dst);
                    i.a = remap(ci.a);
                    break;
                case OpSelect:
                    i.dst = remap(ci.dst);
                    i.a = remap(ci.a);
                    i.b = remap(ci.b);
                    i.c = remap(ci.c);
                    break;
                default:
                    i.dst = remap(ci.dst);
                    i.a = remap(ci.a);
                    i.b = remap(ci.b);
                    break;
            }
            p.code_.push_back(i);
        }
        if (opt_.expressionMode) {
            p.resultReg_ = remap(result.reg);
            p.resultDim_ = result.dim;
        }
        maxTemp = std::max(maxTemp, tempTop_);
        p.initialRegs_.assign((size_t)(tempBase + maxTemp), Vec4(0));
        for (int k = 0; k < nConst; ++k) p.initialRegs_[(size_t)(constBase + k)] = splat(consts_[(size_t)k]);
        p.bindings_ = std::move(bindings_);
        p.uniforms_ = std::move(uniforms_);
        p.uniformScalar_ = std::move(uniformScalar_);
        p.ramps_ = std::move(ramps_);
        p.uniformBase_ = uniBase;
        p.indexReg_ = indexReg;
        p.usesTime_ = usesTime_;
        return p;
    }

    Lexer lex_;
    const ExprCompileOptions& opt_;
    Token tok_;
    std::vector<CInstr> code_;
    std::vector<float> consts_;
    std::vector<ExprBinding> bindings_;
    std::vector<std::string> uniforms_;
    std::vector<uint8_t> uniformScalar_;
    std::vector<std::string> ramps_;
    std::vector<Local> locals_;
    int localTop_ = 0, tempTop_ = 0;
    bool usesTime_ = false;
};

ExprProgram ExprProgram::compile(std::string_view source, const ExprCompileOptions& opt) {
    ExprCompiler c(source, opt);
    return c.run();
}

// ------------------------------------------------------------------ VM

namespace {

constexpr int kMaxBackJumps = 100000;

inline void execCode(const std::vector<ExprInstr>& code, Vec4* r, const ExprRun& run) {
    const ExprInstr* ins = code.data();
    const int n = (int)code.size();
    int backJumps = 0;
    for (int pc = 0; pc < n;) {
        const ExprInstr& i = ins[pc];
        switch ((Op)i.op) {
            case OpMove: r[i.dst] = r[i.a]; break;
            case OpAdd: r[i.dst] = r[i.a] + r[i.b]; break;
            case OpSub: r[i.dst] = r[i.a] - r[i.b]; break;
            case OpMul: r[i.dst] = r[i.a] * r[i.b]; break;
            case OpDiv: r[i.dst] = map2(r[i.a], r[i.b], [](float x, float y) { return y != 0 ? x / y : 0.0f; }); break;
            case OpMod: r[i.dst] = map2(r[i.a], r[i.b], [](float x, float y) { return y != 0 ? std::fmod(x, y) : 0.0f; }); break;
            case OpNeg: r[i.dst] = -r[i.a]; break;
            case OpNot: r[i.dst] = splat(r[i.a].x == 0 ? 1.0f : 0.0f); break;
            case OpLt: r[i.dst] = splat(r[i.a].x < r[i.b].x ? 1.0f : 0.0f); break;
            case OpLe: r[i.dst] = splat(r[i.a].x <= r[i.b].x ? 1.0f : 0.0f); break;
            case OpGt: r[i.dst] = splat(r[i.a].x > r[i.b].x ? 1.0f : 0.0f); break;
            case OpGe: r[i.dst] = splat(r[i.a].x >= r[i.b].x ? 1.0f : 0.0f); break;
            case OpEq:
            case OpNe: {
                bool eq = true;
                for (int c = 0; c < i.aux; ++c) eq = eq && r[i.a][c] == r[i.b][c];
                r[i.dst] = splat(((Op)i.op == OpEq) == eq ? 1.0f : 0.0f);
                break;
            }
            case OpAnd: r[i.dst] = splat(r[i.a].x != 0 && r[i.b].x != 0 ? 1.0f : 0.0f); break;
            case OpOr: r[i.dst] = splat(r[i.a].x != 0 || r[i.b].x != 0 ? 1.0f : 0.0f); break;
            case OpSelect: r[i.dst] = r[i.a].x != 0 ? r[i.b] : r[i.c]; break;
            case OpSplat: r[i.dst] = splat(r[i.a][i.aux]); break;
            case OpSetComp: r[i.dst][i.aux] = r[i.a].x; break;
            case OpMakeVec: {
                Vec4 v(0);
                for (int c = 0; c < i.aux; ++c) v[c] = r[i.a + c].x;
                r[i.dst] = v;
                break;
            }
            case OpCall: r[i.dst] = callFn(i.imm, &r[i.a], i.aux, i.b); break;
            case OpRamp: {
                const Ramp* rp = (size_t)i.imm < run.ramps.size() ? run.ramps[(size_t)i.imm] : nullptr;
                Vec4 v = rp ? rp->eval(r[i.a].x) : Vec4(0);
                r[i.dst] = i.aux == 1 ? splat(v.x) : v;
                break;
            }
            case OpTex: r[i.dst] = run.tex ? run.tex(i.imm, r[i.a].x, r[i.a + 1].x) : Vec4(0); break;
            case OpJmp:
                if (i.imm <= pc && ++backJumps > kMaxBackJumps) throw ExprError("loop iteration limit exceeded (100000)");
                pc = i.imm;
                continue;
            case OpJz:
                if (r[i.a].x == 0) { pc = i.imm; continue; }
                break;
        }
        ++pc;
    }
}

} // namespace

void ExprRun::exec(size_t begin, size_t end) const {
    const ExprProgram& p = *program;
    std::vector<Vec4> regs = p.initialRegs_;
    Vec4* r = regs.data();
    for (size_t k = 0; k < p.uniforms_.size(); ++k) {
        const Vec4 u = k < uniforms.size() ? uniforms[k] : Vec4(0);
        r[(size_t)p.uniformBase_ + k] = p.uniformScalar_[k] ? Vec4(u.x, u.x, u.x, u.x) : u;
    }
    const size_t nb = p.bindings_.size();
    for (size_t e = begin; e < end; ++e) {
        for (size_t b = 0; b < nb; ++b) {
            const ExprBinding& bd = p.bindings_[b];
            const ExprAttrib& at = b < attribs.size() ? attribs[b] : ExprAttrib{};
            Vec4 v(0);
            const size_t ei = at.uniform ? 0 : e;
            if (at.f) {
                const float* s = at.f + ei * (size_t)at.tuple;
                if (bd.dim == 1) v = splat(s[0]);
                else for (int c = 0; c < bd.dim && c < at.tuple; ++c) v[c] = s[c];
            } else if (at.i) {
                v = splat((float)at.i[ei]);
            }
            r[b] = v;
        }
        r[p.indexReg_] = splat((float)((int64_t)e + indexOffset));
        execCode(p.code_, r, *this);
        if (resultOut && p.resultReg_ >= 0)
            for (int c = 0; c < resultTuple; ++c) resultOut[e * (size_t)resultTuple + (size_t)c] = r[p.resultReg_][c];
        for (size_t b = 0; b < nb; ++b) {
            const ExprBinding& bd = p.bindings_[b];
            if (!bd.written || b >= attribs.size()) continue;
            const ExprAttrib& at = attribs[b];
            if (at.uniform) continue;
            if (at.f) {
                float* d = at.f + e * (size_t)at.tuple;
                for (int c = 0; c < bd.dim && c < at.tuple; ++c) d[c] = r[b][c];
            } else if (at.i) {
                at.i[e] = (int32_t)std::lround(r[b].x);
            }
        }
    }
}

Vec4 ExprRun::eval() const {
    const ExprProgram& p = *program;
    if (p.resultReg_ < 0) throw ExprError("program is not an expression");
    std::vector<Vec4> regs = p.initialRegs_;
    Vec4* r = regs.data();
    for (size_t k = 0; k < p.uniforms_.size(); ++k) {
        const Vec4 u = k < uniforms.size() ? uniforms[k] : Vec4(0);
        r[(size_t)p.uniformBase_ + k] = p.uniformScalar_[k] ? Vec4(u.x, u.x, u.x, u.x) : u;
    }
    for (size_t b = 0; b < p.bindings_.size(); ++b) {
        const ExprBinding& bd = p.bindings_[b];
        const ExprAttrib& at = b < attribs.size() ? attribs[b] : ExprAttrib{};
        Vec4 v(0);
        if (at.f) {
            const float* s = at.f + (size_t)indexOffset * (size_t)at.tuple;
            if (bd.dim == 1) v = splat(s[0]);
            else for (int c = 0; c < bd.dim && c < at.tuple; ++c) v[c] = s[c];
        } else if (at.i) {
            v = splat((float)at.i[(size_t)indexOffset]);
        }
        r[b] = v;
    }
    r[p.indexReg_] = splat((float)indexOffset);
    execCode(p.code_, r, *this);
    return r[p.resultReg_];
}

} // namespace vfx

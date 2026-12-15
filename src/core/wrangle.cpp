#include "core/wrangle.h"

#include "core/expr.h"
#include "core/graph.h"
#include "core/parallel.h"

namespace vfx {
namespace {

// ch("name") reads one of this node's numeric parameters; ch("../name") / ch("../../name") a
// parameter of an enclosing container, exactly like parameter expressions (REQ-EXPR-011).
// 0 -> "unknown channel" compile error.
int channelDimOf(const CookContext& ctx, std::string_view name) { return ctx.channelDim(name); }
int rampDimOf(const CookContext& ctx, std::string_view name) {
    const ParamDef* pd = ctx.node().def->findParam(name);
    if (!pd) return 0;
    return pd->type == ParamType::Ramp ? 1 : pd->type == ParamType::ColorRamp ? 4 : 0;
}

// Fills the run's uniforms and ramps from the cook context. `numElem` backs @numpt/@numelem.
void bindUniforms(const CookContext& ctx, const ExprProgram& prog, ExprRun& run, size_t numElem) {
    run.uniforms.clear();
    for (const std::string& u : prog.uniforms()) {
        if (u == "NUMELEM") { float n = (float)numElem; run.uniforms.push_back(Vec4(n, n, n, n)); }
        else run.uniforms.push_back(ctx.exprUniform(u));
    }
    run.ramps.clear();
    for (const std::string& r : prog.ramps()) run.ramps.push_back(&ctx.ramp(r));
}

ExprCompileOptions baseOptions(const CookContext& ctx) {
    ExprCompileOptions opt;
    opt.channelDim = [&ctx](std::string_view n) { return channelDimOf(ctx, n); };
    opt.rampDim = [&ctx](std::string_view n) { return rampDimOf(ctx, n); };
    return opt;
}

ExprProgram compileOrFail(const CookContext& ctx, const std::string& code, const ExprCompileOptions& opt) {
    try {
        return ExprProgram::compile(code, opt);
    } catch (const ExprError& e) {
        ctx.fail(std::string("snippet error: ") + e.what());
    }
}

// Binds program attributes to an AttributeSet, creating written attributes that are missing.
void bindAttribs(const CookContext& ctx, const ExprProgram& prog, AttributeSet& set, ExprRun& run, bool allowCreate) {
    for (const ExprBinding& b : prog.bindings()) {
        Attribute* a = set.find(b.name);
        if (!a && b.written && allowCreate) {
            if (b.isInt) set.addInt(b.name, 0);
            else set.addFloat(b.name, b.dim, 0.0f);
        } else if (a && a->type == AttribType::String) {
            ctx.fail("@" + b.name + " is a string attribute; snippets only support float, vector and int attributes");
        }
    }
    run.attribs.clear();
    for (const ExprBinding& b : prog.bindings()) {
        ExprAttrib ea;
        if (Attribute* a = set.find(b.name)) {
            if (a->type == AttribType::Float) { ea.f = a->f.data(); ea.tuple = a->tupleSize; }
            else ea.i = a->i.data();
        }
        run.attribs.push_back(ea);
    }
}

ExprCompileOptions attribOptions(const CookContext& ctx, const AttributeSet& set) {
    ExprCompileOptions opt = baseOptions(ctx);
    opt.attribDim = [&set](std::string_view n) {
        const Attribute* a = set.find(n);
        return a ? (a->type == AttribType::Float ? a->tupleSize : 1) : 0;
    };
    opt.attribIsInt = [&set](std::string_view n) {
        const Attribute* a = set.find(n);
        return a ? a->type == AttribType::Int : n == "id";
    };
    return opt;
}

void runParallel(const CookContext& ctx, const ExprRun& run, size_t count) {
    try {
        parallelFor(0, (int64_t)count, 2048, [&](int64_t b, int64_t e) { run.exec((size_t)b, (size_t)e); });
    } catch (const ExprError& e) {
        ctx.fail(std::string("snippet error: ") + e.what());
    }
}

} // namespace

void runAttribWrangle(CookContext& ctx, Geometry& geo, AttribOwner owner, const std::string& code) {
    AttributeSet& set = geo.attribs(owner);
    ExprProgram prog = compileOrFail(ctx, code, attribOptions(ctx, set));
    if (prog.empty()) return;
    ExprRun run;
    run.program = &prog;
    try {
        bindUniforms(ctx, prog, run, set.size());
    } catch (const ExprError& e) {
        ctx.fail(std::string("snippet error: ") + e.what());
    }
    bindAttribs(ctx, prog, set, run, true);
    runParallel(ctx, run, set.size());
}

std::vector<float> evalAttribExpression(CookContext& ctx, const Geometry& geo, AttribOwner owner, const std::string& expression) {
    const AttributeSet& set = geo.attribs(owner);
    ExprCompileOptions opt = attribOptions(ctx, set);
    opt.expressionMode = true;
    ExprProgram prog = compileOrFail(ctx, expression, opt);
    std::vector<float> result(set.size(), 0.0f);
    ExprRun run;
    run.program = &prog;
    try {
        bindUniforms(ctx, prog, run, set.size());
    } catch (const ExprError& e) {
        ctx.fail(std::string("expression error: ") + e.what());
    }
    for (const ExprBinding& b : prog.bindings())
        if (b.written) ctx.fail("expression must not assign to @" + b.name);
    bindAttribs(ctx, prog, const_cast<AttributeSet&>(set), run, false);
    run.resultOut = result.data();
    run.resultTuple = 1;
    runParallel(ctx, run, set.size());
    return result;
}

void runImageWrangle(CookContext& ctx, Image& img, const std::string& code, const std::vector<const Image*>& inputs) {
    if (img.empty()) return;
    ExprCompileOptions opt = baseOptions(ctx);
    opt.texInputs = (int)inputs.size();
    opt.attribDim = [](std::string_view n) { return n == "C" ? 4 : n == "uv" ? 2 : 1; };
    ExprProgram prog = compileOrFail(ctx, code, opt);
    if (prog.empty()) return;
    for (const ExprBinding& b : prog.bindings()) {
        const std::string& n = b.name;
        if (n != "C" && n != "uv" && n != "x" && n != "y" && n != "resx" && n != "resy")
            ctx.fail("@" + n + " is not available in a pixel snippet (use @C @uv @x @y @resx @resy and local variables)");
        if (b.written && n != "C") ctx.fail("@" + n + " is read-only in a pixel snippet (assign to @C)");
    }
    ExprRun base;
    base.program = &prog;
    try {
        bindUniforms(ctx, prog, base, img.pixelCount());
    } catch (const ExprError& e) {
        ctx.fail(std::string("snippet error: ") + e.what());
    }
    base.tex = [&inputs](int i, float u, float v) {
        const Image* im = (size_t)i < inputs.size() ? inputs[(size_t)i] : nullptr;
        return im && !im->empty() ? im->sample(u, v, WrapMode::Repeat, FilterMode::Bilinear) : Vec4(0);
    };
    const int w = img.width, h = img.height;
    float res[2] = {(float)w, (float)h};
    try {
        parallelFor(0, h, 4, [&](int64_t y0, int64_t y1) {
            ExprRun run = base;
            std::vector<float> uv((size_t)w * 2), xs((size_t)w), ys((size_t)w);
            for (int x = 0; x < w; ++x) { xs[(size_t)x] = (float)x; uv[(size_t)x * 2] = ((float)x + 0.5f) / (float)w; }
            for (int y = (int)y0; y < (int)y1; ++y) {
                for (int x = 0; x < w; ++x) { ys[(size_t)x] = (float)y; uv[(size_t)x * 2 + 1] = ((float)y + 0.5f) / (float)h; }
                run.attribs.clear();
                for (const ExprBinding& b : prog.bindings()) {
                    ExprAttrib ea;
                    if (b.name == "C") { ea.f = img.px(0, y); ea.tuple = 4; }
                    else if (b.name == "uv") { ea.f = uv.data(); ea.tuple = 2; }
                    else if (b.name == "x") { ea.f = xs.data(); }
                    else if (b.name == "y") { ea.f = ys.data(); }
                    else if (b.name == "resx") { ea.f = &res[0]; ea.uniform = true; }
                    else if (b.name == "resy") { ea.f = &res[1]; ea.uniform = true; }
                    run.attribs.push_back(ea);
                }
                run.indexOffset = (int64_t)y * w;
                run.exec(0, (size_t)w);
            }
        });
    } catch (const ExprError& e) {
        ctx.fail(std::string("snippet error: ") + e.what());
    }
}

void runVolumeWrangle(CookContext& ctx, Volume& vol, const std::string& code) {
    if (vol.empty()) return;
    const bool vec = vol.components >= 3;
    ExprCompileOptions opt = baseOptions(ctx);
    opt.attribDim = [vec](std::string_view n) { return (n == "P" || (vec && n == "v")) ? 3 : 1; };
    ExprProgram prog = compileOrFail(ctx, code, opt);
    if (prog.empty()) return;
    const char* valueName = vec ? "v" : "density";
    for (const ExprBinding& b : prog.bindings()) {
        const std::string& n = b.name;
        if (n != "P" && n != valueName && n != "ix" && n != "iy" && n != "iz")
            ctx.fail("@" + n + " is not available in a " + (vec ? "vector" : "scalar") + " volume snippet (use @P @ix @iy @iz and @" + valueName + ")");
        if (b.written && n != valueName) ctx.fail("@" + n + " is read-only in a volume snippet (assign to @" + std::string(valueName) + ")");
    }
    ExprRun base;
    base.program = &prog;
    try {
        bindUniforms(ctx, prog, base, vol.voxelCount());
    } catch (const ExprError& e) {
        ctx.fail(std::string("snippet error: ") + e.what());
    }
    const int nx = vol.nx, ny = vol.ny, nz = vol.nz;
    try {
        parallelFor(0, (int64_t)ny * nz, 4, [&](int64_t r0, int64_t r1) {
            ExprRun run = base;
            std::vector<float> P((size_t)nx * 3), ix((size_t)nx);
            float iyz[2];
            for (int x = 0; x < nx; ++x) ix[(size_t)x] = (float)x;
            for (int64_t r = r0; r < r1; ++r) {
                int y = (int)(r % ny), z = (int)(r / ny);
                iyz[0] = (float)y;
                iyz[1] = (float)z;
                for (int x = 0; x < nx; ++x) {
                    Vec3 c = vol.cellCenter(x, y, z);
                    P[(size_t)x * 3] = c.x; P[(size_t)x * 3 + 1] = c.y; P[(size_t)x * 3 + 2] = c.z;
                }
                run.attribs.clear();
                for (const ExprBinding& b : prog.bindings()) {
                    ExprAttrib ea;
                    if (b.name == "P") { ea.f = P.data(); ea.tuple = 3; }
                    else if (b.name == valueName) { ea.f = &vol.data[vol.index(0, y, z)]; ea.tuple = vol.components; }
                    else if (b.name == "ix") { ea.f = ix.data(); }
                    else if (b.name == "iy") { ea.f = &iyz[0]; ea.uniform = true; }
                    else if (b.name == "iz") { ea.f = &iyz[1]; ea.uniform = true; }
                    run.attribs.push_back(ea);
                }
                run.indexOffset = ((int64_t)z * ny + y) * nx;
                run.exec(0, (size_t)nx);
            }
        });
    } catch (const ExprError& e) {
        ctx.fail(std::string("snippet error: ") + e.what());
    }
}

} // namespace vfx

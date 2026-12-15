// VEXpr tests. Requirement IDs refer to docs/spec/01-requirements.md.
#include <doctest.h>

#include "core/expr.h"
#include "core/ramp.h"

using namespace vfx;

static Vec4 evalExpr(const std::string& src, std::vector<std::pair<std::string, float>> vars = {}) {
    ExprCompileOptions o;
    o.expressionMode = true;
    ExprProgram p = ExprProgram::compile(src, o);
    ExprRun r;
    r.program = &p;
    for (const auto& u : p.uniforms()) {
        float v = 0;
        for (auto& [k, val] : vars)
            if (k == u) v = val;
        r.uniforms.push_back(Vec4(v, v, v, v));
    }
    return r.eval();
}
static float evalF(const std::string& src, std::vector<std::pair<std::string, float>> vars = {}) { return evalExpr(src, vars).x; }

TEST_CASE("REQ-EXPR-001: arithmetic, precedence, comparison and logic") {
    CHECK(evalF("1 + 2 * 3") == doctest::Approx(7));
    CHECK(evalF("(1 + 2) * 3") == doctest::Approx(9));
    CHECK(evalF("-2 * -3") == doctest::Approx(6));
    CHECK(evalF("7 % 4") == doctest::Approx(3));
    CHECK(evalF("10 / 4") == doctest::Approx(2.5));
    CHECK(evalF("1 / 0") == 0.0f); // division by zero yields 0, never inf/NaN
    CHECK(evalF("3 > 2 && 2 >= 2 && 1 < 2 && 1 <= 1") == 1.0f);
    CHECK(evalF("1 == 2 || 2 != 2") == 0.0f);
    CHECK(evalF("!0") == 1.0f);
    CHECK(evalF("2 > 1 ? 10 : 20") == 10.0f);
    CHECK(evalF("1.5e2 + .5 + 2.0f") == doctest::Approx(152.5));
    CHECK(evalF("PI") == doctest::Approx(3.14159265f));
    CHECK(evalF("2 /* comment */ + 3 // trailing") == 5.0f);
}

TEST_CASE("REQ-EXPR-002: vectors, swizzles and broadcasting") {
    CHECK(evalExpr("{1, 2, 3} + {10, 20, 30}").y == doctest::Approx(22));
    CHECK(evalExpr("{1, 2, 3} * 2").z == doctest::Approx(6));
    CHECK(evalF("{1, 2, 3}.y") == 2.0f);
    CHECK(evalF("set(1, 2, 3, 4).w") == 4.0f);
    CHECK(evalF("{1, 2, 3}.zyx.x") == 3.0f);
    CHECK(evalF("vec4({1, 2, 3}, 9).w") == 9.0f);
    CHECK(evalF("vec3(5).z") == 5.0f);
    CHECK(evalF("length({3, 4, 0})") == doctest::Approx(5));
    CHECK(evalF("length({3, 4})") == doctest::Approx(5));
    CHECK(evalF("dot({1, 2, 3}, {4, 5, 6})") == doctest::Approx(32));
    CHECK(evalExpr("cross({1, 0, 0}, {0, 1, 0})").z == doctest::Approx(1));
    CHECK(evalExpr("normalize({0, 5, 0})").y == doctest::Approx(1));
    CHECK(evalF("{1, 2, 3} == {1, 2, 3}") == 1.0f);
    CHECK(evalF("{1, 2, 3} != {1, 2, 4}") == 1.0f);
    CHECK_THROWS_AS(evalExpr("{1, 2} + {1, 2, 3}"), ExprError);
    CHECK_THROWS_AS(evalExpr("{1, 2}.z"), ExprError);
}

TEST_CASE("REQ-EXPR-005: built-in functions") {
    CHECK(evalF("clamp(5, 0, 1)") == 1.0f);
    CHECK(evalF("lerp(0, 10, 0.25)") == doctest::Approx(2.5));
    CHECK(evalF("mix(0, 10, 0.25)") == doctest::Approx(2.5));
    CHECK(evalF("fit(5, 0, 10, 100, 200)") == doctest::Approx(150));
    CHECK(evalF("fit(50, 0, 10, 100, 200)") == doctest::Approx(200)); // clamped
    CHECK(evalF("fit01(0.5, 2, 4)") == doctest::Approx(3));
    CHECK(evalF("smoothstep(0, 1, 0.5)") == doctest::Approx(0.5));
    CHECK(evalF("min(3, 1, 2)") == 1.0f);
    CHECK(evalF("max(3, 1, 7, 2)") == 7.0f);
    CHECK(evalF("abs(-2) + floor(1.7) + ceil(1.2) + round(2.5) + frac(1.25)") == doctest::Approx(2 + 1 + 2 + 3 + 0.25));
    CHECK(evalF("pow(2, 10)") == doctest::Approx(1024));
    CHECK(evalF("sin(0) + cos(0)") == doctest::Approx(1));
    CHECK(evalF("atan2(1, 1)") == doctest::Approx(0.785398f));
    CHECK(evalF("degrees(PI)") == doctest::Approx(180));
    CHECK(evalF("mod(-1, 4)") == doctest::Approx(3)); // floored modulo
    CHECK(evalF("step(0.5, 0.7)") == 1.0f);
    CHECK(evalF("sign(-3)") == -1.0f);
    CHECK(evalF("int(3.9)") == 3.0f);
    CHECK(evalExpr("hsvtorgb({0, 1, 1})").x == doctest::Approx(1));
    CHECK(evalExpr("rotate({1, 0, 0}, {0, 0, 1}, PI / 2)").y == doctest::Approx(1));
    float r1 = evalF("rand(1)"), r2 = evalF("rand(2)");
    CHECK(r1 >= 0.0f);
    CHECK(r1 < 1.0f);
    CHECK(r1 != r2);
    CHECK(r1 == evalF("rand(1)"));
    float n = evalF("noise({0.3, 0.7, 1.1})");
    CHECK(n >= 0.0f);
    CHECK(n <= 1.0f);
    CHECK(evalF("fbm({0.3, 0.7, 1.1}, 3)") >= 0.0f);
    CHECK(std::abs(evalExpr("curlnoise({0.3, 0.7, 1.1})").x) < 20.0f);
    CHECK(evalF("pingpong(1.25)") == doctest::Approx(0.75));
    CHECK_THROWS_AS(evalExpr("nosuchfn(1)"), ExprError);
    CHECK_THROWS_AS(evalExpr("clamp(1)"), ExprError);
    CHECK(exprBuiltinFunctions().size() > 50);
}

TEST_CASE("REQ-EXPR-006: errors report line and column") {
    try {
        ExprProgram::compile("float a = 1;\nfloat b = a +;\n");
        FAIL("expected a compile error");
    } catch (const ExprError& e) {
        std::string m = e.what();
        CHECK(m.find("line 2") != std::string::npos);
        CHECK(m.find("col") != std::string::npos);
    }
    CHECK_THROWS_AS(ExprProgram::compile("x = 1;"), ExprError);          // undeclared local
    CHECK_THROWS_AS(ExprProgram::compile("@ptnum = 1;"), ExprError);     // read-only
    CHECK_THROWS_AS(ExprProgram::compile("float a = \"s\";"), ExprError);
    CHECK_THROWS_AS(ExprProgram::compile("if (1) { @a = 1;"), ExprError); // missing brace
}

TEST_CASE("REQ-EXPR-007: uniforms and time dependence detection") {
    CHECK(evalF("$F * 2 + $T", {{"F", 10}, {"T", 0.5f}}) == doctest::Approx(20.5));
    ExprCompileOptions o;
    o.expressionMode = true;
    CHECK(ExprProgram::compile("$F + 1", o).usesTime());
    CHECK(ExprProgram::compile("sin($T)", o).usesTime());
    CHECK(ExprProgram::compile("$TN", o).usesTime());
    CHECK(!ExprProgram::compile("$FPS * 2", o).usesTime());
    CHECK(!ExprProgram::compile("1 + 2", o).usesTime());
    CHECK(ExprProgram::compile("@P.y = @Frame;").usesTime());
}

TEST_CASE("REQ-EXPR-003: attributes are bound, typed, read and written per element") {
    ExprProgram p = ExprProgram::compile("@P.y = @P.x * 2 + @ptnum; v@Cd = {1, 0, 0} * f@mask; i@id = @ptnum + 10; @count = @numpt;");
    REQUIRE(p.bindings().size() == 5);
    CHECK(p.bindings()[0].name == "P");
    CHECK(p.bindings()[0].dim == 3);
    CHECK(p.bindings()[0].read);
    CHECK(p.bindings()[0].written);
    CHECK(p.bindings()[1].name == "Cd");
    CHECK(p.bindings()[1].written);
    CHECK(!p.bindings()[1].read);
    CHECK(p.bindings()[2].name == "mask");
    CHECK(!p.bindings()[2].written);
    CHECK(p.bindings()[3].isInt);
    CHECK(p.bindings()[4].dim == 1);
    std::vector<float> P = {1, 0, 0, 2, 0, 0, 3, 0, 0}, Cd(9, 0.5f), mask = {1, 0.5f, 0}, count(3, 0);
    std::vector<int32_t> id(3, 0);
    ExprRun r;
    r.program = &p;
    r.attribs = {{P.data(), nullptr, 3}, {Cd.data(), nullptr, 3}, {mask.data(), nullptr, 1}, {nullptr, id.data(), 1}, {count.data(), nullptr, 1}};
    for (const auto& u : p.uniforms()) {
        CHECK(u == "NUMELEM");
        r.uniforms.push_back(Vec4(3));
    }
    r.exec(0, 3);
    CHECK(P[1] == doctest::Approx(2));  // 1*2 + 0
    CHECK(P[4] == doctest::Approx(5));  // 2*2 + 1
    CHECK(P[7] == doctest::Approx(8));  // 3*2 + 2
    CHECK(P[0] == 1.0f);                // x untouched
    CHECK(Cd[0] == 1.0f);
    CHECK(Cd[3] == 0.5f);
    CHECK(Cd[6] == 0.0f);
    CHECK(Cd[1] == 0.0f);
    CHECK(id[2] == 12);
    CHECK(count[1] == 3.0f);
    // Unbound attributes read as zero and writes are dropped.
    ExprRun r2;
    r2.program = &p;
    r2.attribs.resize(5);
    r2.uniforms.push_back(Vec4(3));
    r2.exec(0, 3);
}

TEST_CASE("REQ-EXPR-004: locals, control flow and the loop limit") {
    ExprProgram p = ExprProgram::compile(R"(
        float sum = 0;
        for (int i = 0; i < 5; i++) { sum += i; }
        vector v = {1, 2, 3};
        v.y = 10;
        v *= 2;
        float w = 0;
        while (w < 3) w += 1;
        if (sum > 5) { @out = sum + v.y + w; } else { @out = -1; }
        if (sum > 100) @other = 1; else @other = 2;
    )");
    std::vector<float> out(2, 0), other(2, 0);
    ExprRun r;
    r.program = &p;
    r.attribs = {{out.data(), nullptr, 1}, {other.data(), nullptr, 1}};
    r.exec(0, 2);
    CHECK(out[0] == doctest::Approx(10 + 20 + 3));
    CHECK(out[1] == doctest::Approx(33));
    CHECK(other[0] == 2.0f);
    {
        // `int` locals hold whole numbers: values are truncated towards zero whenever they are stored.
        ExprProgram ti = ExprProgram::compile("int a = 3.7; int b = -2.5; b -= 0.75; int c = 7; c /= 2; float f = 3.7; @x = a * 100 + c * 10 + b; @y = f;");
        std::vector<float> xi(1, 0), yi(1, 0);
        ExprRun ri;
        ri.program = &ti;
        ri.attribs = {{xi.data(), nullptr, 1}, {yi.data(), nullptr, 1}};
        ri.exec(0, 1);
        CHECK(xi[0] == doctest::Approx(300 + 30 - 2));
        CHECK(yi[0] == doctest::Approx(3.7f));
    }
    ExprProgram inf = ExprProgram::compile("float a = 0; while (1) { a += 1; } @x = a;");
    std::vector<float> x(1, 0);
    ExprRun r2;
    r2.program = &inf;
    r2.attribs = {{x.data(), nullptr, 1}};
    CHECK_THROWS_AS(r2.exec(0, 1), ExprError);
}

TEST_CASE("REQ-EXPR-008: ch() channels, chramp() ramps and tex() are resolved by the host") {
    ExprCompileOptions o;
    o.channelDim = [](std::string_view n) { return n == "amp" ? 1 : n == "dir" ? 3 : 0; };
    o.rampDim = [](std::string_view n) { return n == "falloff" ? 1 : n == "grad" ? 4 : 0; };
    o.texInputs = 1;
    ExprProgram p = ExprProgram::compile("@a = ch(\"amp\") * ch(\"dir\").y + chramp(\"falloff\", 0.5); v@c = chramp(\"grad\", 1).xyz; @t = tex(0, 0.25, 0.75).y;", o);
    Ramp falloff = Ramp::linear01(), grad = Ramp::blackWhite();
    std::vector<float> a(1), c(3), t(1);
    ExprRun r;
    r.program = &p;
    r.attribs = {{a.data(), nullptr, 1}, {c.data(), nullptr, 3}, {t.data(), nullptr, 1}};
    REQUIRE(p.uniforms().size() == 2);
    CHECK(p.uniforms()[0] == "ch:amp");
    r.uniforms = {Vec4(2), Vec4(0, 3, 0, 0)};
    REQUIRE(p.ramps().size() == 2);
    r.ramps = {&falloff, &grad};
    r.tex = [](int, float u, float v) { return Vec4(u, v, 0, 1); };
    r.exec(0, 1);
    CHECK(a[0] == doctest::Approx(2 * 3 + 0.5));
    CHECK(c[2] == doctest::Approx(1));
    CHECK(t[0] == doctest::Approx(0.75));
    CHECK_THROWS_AS(ExprProgram::compile("@a = ch(\"nope\");", o), ExprError);
    CHECK_THROWS_AS(ExprProgram::compile("@a = tex(1, 0, 0).x;", o), ExprError);

    // A scalar channel is a scalar in every lane, even when the host only fills x: it must scale
    // all components of a vector, directly and through a float local.
    ExprProgram q = ExprProgram::compile("float s = ch(\"amp\"); vector k = set(1, 1, 1) * s; v@c = k; v@d = set(1, 2, 3) * ch(\"amp\");", o);
    std::vector<float> c2(3), d2(3);
    ExprRun rq;
    rq.program = &q;
    rq.attribs = {{c2.data(), nullptr, 3}, {d2.data(), nullptr, 3}};
    rq.uniforms = {Vec4(0.5f, 0, 0, 0)};
    rq.exec(0, 1);
    CHECK(c2[0] == doctest::Approx(0.5));
    CHECK(c2[1] == doctest::Approx(0.5));
    CHECK(c2[2] == doctest::Approx(0.5));
    CHECK(d2[1] == doctest::Approx(1.0));
    CHECK(d2[2] == doctest::Approx(1.5));
}

TEST_CASE("REQ-EXPR-006: deeply nested input is rejected with an error instead of overflowing the stack") {
    const std::string open(200000, '('), close(200000, ')');
    CHECK_THROWS_WITH_AS(evalExpr(open + "1" + close), doctest::Contains("nested too deeply"), ExprError);
    std::string minus;
    for (int i = 0; i < 100000; ++i) minus += "- ";
    CHECK_THROWS_WITH_AS(evalExpr(minus + "1"), doctest::Contains("nested too deeply"), ExprError);
    std::string blocks;
    for (int i = 0; i < 100000; ++i) blocks += "{";
    CHECK_THROWS_WITH_AS(ExprProgram::compile(blocks), doctest::Contains("nested too deeply"), ExprError);
    // Ordinary nesting still works.
    CHECK(evalF(std::string(100, '(') + "1 + 2" + std::string(100, ')')) == doctest::Approx(3));
    std::string chain = "0";
    for (int i = 0; i < 5000; ++i) chain += " + 1"; // long, but not nested
    CHECK(evalF(chain) == doctest::Approx(5000));
}

TEST_CASE("REQ-EXPR-004: a float or int local keeps only the first component of a vector") {
    auto run3 = [](const std::string& body) {
        ExprProgram p = ExprProgram::compile(body + " v@out = v;");
        ExprRun r;
        r.program = &p;
        std::vector<float> out(3, 0);
        REQUIRE(p.bindings().size() == 1);
        r.attribs = {{out.data(), nullptr, 3}};
        r.exec(0, 1);
        return Vec4(out[0], out[1], out[2], 0);
    };
    Vec4 a = run3("float a = {0.1, 0.2, 0.3}; vector v = a;");
    CHECK(a.x == doctest::Approx(0.1));
    CHECK(a.y == doctest::Approx(0.1));
    CHECK(a.z == doctest::Approx(0.1));
    Vec4 b = run3("int a = {1.5, 2.5, 3.5}; vector v = a;");
    CHECK(b.y == doctest::Approx(1));
    CHECK(b.z == doctest::Approx(1));
    Vec4 c = run3("float a = {0.1, 0.2, 0.3}.zy; vector v = {1, 1, 1}; v *= a;");
    CHECK(c.x == doctest::Approx(0.3));
    CHECK(c.y == doctest::Approx(0.3));
    CHECK(c.z == doctest::Approx(0.3));
}

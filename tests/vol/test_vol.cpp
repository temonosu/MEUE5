// Tests for the volume / vector field nodes in src/nodes/vol (docs/spec/08-nodes-sim-volume.md §C2).
#include "test_util.h"

#include "core/parallel.h"

using namespace vfxtest;

namespace {

json v3(double x, double y, double z) { return json::array({x, y, z}); }

// Visits every voxel: fn(x, y, z).
template <class F> void each(const Volume& v, F&& fn) {
    for (int z = 0; z < v.nz; ++z)
        for (int y = 0; y < v.ny; ++y)
            for (int x = 0; x < v.nx; ++x) fn(x, y, z);
}

float maxAbsDiff(const Volume& v, Vec3 expected) {
    float m = 0;
    each(v, [&](int x, int y, int z) {
        Vec3 d = v.vector(x, y, z) - expected;
        m = std::max(m, std::max(std::abs(d.x), std::max(std::abs(d.y), std::abs(d.z))));
    });
    return m;
}

// A geo.grid collapsed to a point: 4 coincident points at `p`.
Node& pointAt(TestGraph& t, Vec3 p) {
    return t.add("geo.grid", {{"rows", 1}, {"columns", 1}, {"size", json::array({0, 0})}, {"center", v3(p.x, p.y, p.z)}});
}

} // namespace

TEST_CASE("REQ-VOL-001: vol.curlnoise is divergence-free, reproducible and tileable") {
    TestGraph t;
    Node& n = t.add("vol.curlnoise", {{"resolution", 24}, {"frequency", 1}});
    auto v = t.volume(n);
    REQUIRE(v->components == 3);
    CHECK(v->nx == 24);
    CHECK(v->ny == 24);
    // Mean |div| against the mean magnitude of the velocity derivatives (interior central differences).
    const Vec3 cs = v->cellSize();
    double div = 0, jac = 0, mag = 0;
    int cnt = 0;
    for (int z = 1; z < v->nz - 1; ++z)
        for (int y = 1; y < v->ny - 1; ++y)
            for (int x = 1; x < v->nx - 1; ++x) {
                Vec3 dx = (v->vector(x + 1, y, z) - v->vector(x - 1, y, z)) / (2 * cs.x);
                Vec3 dy = (v->vector(x, y + 1, z) - v->vector(x, y - 1, z)) / (2 * cs.y);
                Vec3 dz = (v->vector(x, y, z + 1) - v->vector(x, y, z - 1)) / (2 * cs.z);
                div += std::abs(dx.x + dy.y + dz.z);
                jac += std::sqrt(length2(dx) + length2(dy) + length2(dz));
                mag += length(v->vector(x, y, z));
                ++cnt;
            }
    div /= cnt;
    jac /= cnt;
    mag /= cnt;
    CHECK(mag > 0.01);
    CHECK(div < 0.05 * jac);
    CHECK(div * cs.x < 0.03 * mag); // per-cell change from divergence is tiny compared with |v|

    // Same parameters -> identical field; another seed -> different field; amplitude scales linearly.
    Node& same = t.add("vol.curlnoise", {{"resolution", 24}, {"frequency", 1}});
    CHECK(t.volume(same)->data == v->data);
    t.set(same, "seed", 5);
    CHECK(t.volume(same)->data != v->data);
    Node& amp = t.add("vol.curlnoise", {{"resolution", 24}, {"frequency", 1}, {"amplitude", 3}});
    CHECK(t.volume(amp)->vector(3, 4, 5).x == doctest::Approx(3 * v->vector(3, 4, 5).x).epsilon(1e-4));

    // Determinism independent of the thread count (fresh graph: no cache).
    {
        TestGraph t1;
        Node& st = t1.add("vol.curlnoise", {{"resolution", 24}, {"frequency", 1}});
        setParallelThreadLimit(1);
        auto single = t1.volume(st);
        setParallelThreadLimit(0);
        CHECK(single->data == v->data);
    }

    // Tileable: the jump across opposite faces is like the jump between interior neighbours.
    Node& tile = t.add("vol.curlnoise", {{"resolution", 24}, {"frequency", 1.3}, {"size", v3(2, 1.5, 2)}, {"tileable", true}, {"octaves", 1}});
    auto tv = t.volume(tile);
    for (int axis = 0; axis < 3; ++axis) {
        CAPTURE(axis);
        const int n3[3] = {tv->nx, tv->ny, tv->nz};
        double face = 0, inner = 0;
        int nf = 0, ni = 0;
        each(*tv, [&](int x, int y, int z) {
            int c[3] = {x, y, z};
            if (c[axis] == 0) {
                int o[3] = {x, y, z};
                o[axis] = n3[axis] - 1;
                face += length(tv->vector(x, y, z) - tv->vector(o[0], o[1], o[2]));
                ++nf;
            } else {
                int o[3] = {x, y, z};
                o[axis] -= 1;
                inner += length(tv->vector(x, y, z) - tv->vector(o[0], o[1], o[2]));
                ++ni;
            }
        });
        CHECK(face / nf < 1.5 * inner / ni);
    }
}

TEST_CASE("REQ-VOL-002: vol.vortex swirls counter-clockwise, pulls to and lifts along the axis") {
    TestGraph t;
    Node& n = t.add("vol.vortex", {{"resolution", 16}, {"size", v3(4, 4, 4)}});
    auto v = t.volume(n);
    REQUIRE(v->components == 3);
    int checked = 0;
    each(*v, [&](int x, int y, int z) {
        Vec3 p = v->cellCenter(x, y, z);
        Vec3 d(p.x, 0, p.z);
        if (length(d) < 0.2f) return;
        Vec3 vel = v->vector(x, y, z);
        CHECK(std::abs(dot(normalize(vel), normalize(d))) < 1e-4); // perpendicular to the radius
        CHECK(std::abs(vel.y) < 1e-6);
        CHECK(dot(cross(Vec3(0, 1, 0), d), vel) > 0); // counter-clockwise seen from +Y
        ++checked;
    });
    CHECK(checked > 100);
    // Explicit direction: at +X, seen from +Y (x right, z down) CCW means -Z.
    CHECK(v->sampleVector(Vec3(0.5f, 0, 0)).z < 0);
    // Solid-body core (speed = strength * r / radius), Rankine 1/r decay outside.
    t.set(n, "resolution", 40);
    t.set(n, "size", v3(10, 10, 10));
    auto w = t.volume(n);
    for (float x : {0.625f, 1.125f, 4.125f}) {
        const float r = length(Vec3(x, 0, 0.125f));
        const float speed = length(w->sampleVector(Vec3(x, 0.125f, 0.125f))); // cell centres: exact voxel values
        CHECK(speed == doctest::Approx(r < 1 ? r : 1 / r).epsilon(1e-4));
    }

    Node& pull = t.add("vol.vortex", {{"resolution", 16}, {"size", v3(4, 4, 4)}, {"strength", 0}, {"pull", 1}});
    auto pv = t.volume(pull);
    each(*pv, [&](int x, int y, int z) {
        Vec3 p = pv->cellCenter(x, y, z);
        Vec3 d(p.x, 0, p.z);
        CHECK(dot(normalize(pv->vector(x, y, z)), normalize(d)) == doctest::Approx(-1).epsilon(1e-4));
    });
    Node& lift = t.add("vol.vortex", {{"resolution", 8}, {"strength", 0}, {"lift", 2}, {"axis", "z"}, {"radius", 5}});
    CHECK(maxAbsDiff(*t.volume(lift), Vec3(0, 0, 2)) < 1e-6);
    // Axis x: a point at +Y swirls towards +Z (CCW seen from +X).
    Node& ax = t.add("vol.vortex", {{"resolution", 16}, {"axis", "x"}});
    Vec3 s = t.volume(ax)->sampleVector(Vec3(0.3f, 0.5f, 0));
    CHECK(s.z > 0.1);
    CHECK(std::abs(s.y) < 1e-5);
}

TEST_CASE("REQ-VOL-003: vol.radial points away from the origin and decays with falloff") {
    TestGraph t;
    Node& n = t.add("vol.radial", {{"resolution", 16}, {"origin", v3(0.25, 0, 0)}});
    auto v = t.volume(n);
    each(*v, [&](int x, int y, int z) {
        Vec3 d = v->cellCenter(x, y, z) - Vec3(0.25f, 0, 0);
        Vec3 vel = v->vector(x, y, z);
        CHECK(length(vel) == doctest::Approx(1).epsilon(1e-4));
        CHECK(dot(vel, normalize(d)) == doctest::Approx(1).epsilon(1e-4));
    });
    t.set(n, "strength", -2);
    t.set(n, "falloff", 2);
    auto w = t.volume(n);
    each(*w, [&](int x, int y, int z) {
        Vec3 d = w->cellCenter(x, y, z) - Vec3(0.25f, 0, 0);
        Vec3 vel = w->vector(x, y, z);
        CHECK(dot(normalize(vel), normalize(d)) == doctest::Approx(-1).epsilon(1e-4)); // inwards
        CHECK(length(vel) * length2(d) == doctest::Approx(2).epsilon(1e-3));             // inverse square
    });
}

TEST_CASE("REQ-VOL-004: vol.uniform fills the grid and follows the grid rule") {
    TestGraph t;
    Node& n = t.add("vol.uniform", {{"size", v3(2, 1, 0.5)}, {"center", v3(1, 2, 3)}});
    auto v = t.volume(n);
    CHECK(v->components == 3);
    CHECK(v->nx == 32);
    CHECK(v->ny == 16);
    CHECK(v->nz == 8);
    CHECK(v->bmin.x == doctest::Approx(0));
    CHECK(v->bmax.y == doctest::Approx(2.5));
    CHECK(v->bmin.z == doctest::Approx(2.75));
    CHECK(maxAbsDiff(*v, Vec3(0, 1, 0)) == 0);
    t.set(n, "type", "scalar");
    t.set(n, "value", v3(0.7, 9, 9));
    t.set(n, "resolution", 1000); // clamped to 256
    t.set(n, "size", v3(1, 0.001, 1));
    auto s = t.volume(n);
    CHECK(s->components == 1);
    CHECK(s->nx == 256);
    CHECK(s->ny == 1);
    CHECK(maxAbsDiff(*s, Vec3(0.7f)) < 1e-6);
}

TEST_CASE("REQ-VOL-005: vol.shape builds soft SDF densities") {
    TestGraph t;
    Node& n = t.add("vol.shape", {{"resolution", 64}, {"density", 2}});
    auto v = t.volume(n);
    CHECK(v->components == 1);
    CHECK(v->sampleScalar(Vec3(0)) == doctest::Approx(2));
    CHECK(v->scalar(0, 0, 0) == 0);
    CHECK(v->sampleScalar(Vec3(0.95f, 0, 0)) == 0);
    auto integral = [](const Volume& vol) {
        double s = 0;
        for (float d : vol.data) s += d;
        Vec3 c = vol.cellSize();
        return s * c.x * c.y * c.z;
    };
    CHECK(integral(*v) / 2 == doctest::Approx(4.0 / 3.0 * kPi * 0.8 * 0.8 * 0.8).epsilon(0.02));
    t.set(n, "density", 1);
    t.set(n, "shape", "box");
    t.set(n, "radius", 0.5);
    CHECK(integral(*t.volume(n)) == doctest::Approx(1.0).epsilon(0.02));
    t.set(n, "shape", "cylinder");
    CHECK(integral(*t.volume(n)) == doctest::Approx(kPi * 0.25).epsilon(0.02));
    t.set(n, "shape", "torus");
    t.set(n, "radius", 0.6);
    t.set(n, "softness", 0.1);
    auto tor = t.volume(n);
    CHECK(tor->sampleScalar(Vec3(0)) == 0);                     // hole
    CHECK(tor->sampleScalar(Vec3(0.6f, 0, 0)) == doctest::Approx(1)); // inside the tube
    CHECK(integral(*tor) == doctest::Approx(2 * kPi * kPi * 0.6 * 0.2 * 0.2).epsilon(0.03));
}

TEST_CASE("REQ-VOL-006: vol.noise generates 0-1 density and combines with an input") {
    TestGraph t;
    Node& n = t.add("vol.noise", {{"resolution", 16}});
    auto v = t.volume(n);
    float lo = 1e9f, hi = -1e9f;
    for (float d : v->data) { lo = std::min(lo, d); hi = std::max(hi, d); }
    CHECK(lo >= 0);
    CHECK(hi <= 1);
    CHECK(hi - lo > 0.1);
    Node& again = t.add("vol.noise", {{"resolution", 16}});
    CHECK(t.volume(again)->data == v->data);
    t.set(again, "seed", 3);
    CHECK(t.volume(again)->data != v->data);
    t.set(again, "seed", 0);
    t.set(again, "contrast", 100);
    int saturated = 0;
    for (float d : t.volume(again)->data) saturated += (d == 0 || d == 1);
    CHECK(saturated > (int)v->data.size() / 2); // high contrast pushes most voxels to 0 or 1

    Node& mask = t.add("vol.shape", {{"resolution", 16}, {"softness", 0}, {"radius", 0.6}, {"density", 0.5}});
    Node& mul = t.add("vol.noise", {{"mode", "multiply"}, {"resolution", 4}});
    t.link(mask, mul);
    auto m = t.volume(mul);
    auto mk = t.volume(mask);
    CHECK(m->nx == 16); // the input grid wins over the node's own resolution
    for (size_t i = 0; i < m->data.size(); ++i) {
        if (mk->data[i] == 0) CHECK(m->data[i] == 0);
        else CHECK(m->data[i] == doctest::Approx(0.5f * v->data[i]));
    }
    t.set(mul, "mode", "add");
    auto a = t.volume(mul);
    for (size_t i = 0; i < a->data.size(); ++i) CHECK(a->data[i] == doctest::Approx(mk->data[i] + v->data[i]));
    t.set(mul, "mode", "erode");
    auto e = t.volume(mul);
    for (size_t i = 0; i < e->data.size(); ++i) CHECK(e->data[i] == doctest::Approx(std::max(0.0f, mk->data[i] - v->data[i])));
    Node& vec = t.add("vol.uniform");
    Node& bad = t.add("vol.noise");
    t.link(vec, bad);
    CHECK(t.cookError(bad).find("scalar") != std::string::npos);
}

TEST_CASE("REQ-VOL-007: vol.wrangle evaluates snippets per voxel") {
    TestGraph t;
    Node& n = t.add("vol.wrangle", {{"resolution", 8}, {"code", "@density = @P.x * 2 + @iz;"}});
    auto v = t.volume(n);
    CHECK(v->components == 1);
    each(*v, [&](int x, int y, int z) { CHECK(v->scalar(x, y, z) == doctest::Approx(v->cellCenter(x, y, z).x * 2 + z)); });
    // Default code.
    Node& def = t.add("vol.wrangle", {{"resolution", 8}});
    auto dv = t.volume(def);
    CHECK(dv->scalar(0, 0, 0) == doctest::Approx(1 - length(dv->cellCenter(0, 0, 0))));
    // Vector volumes.
    Node& vec = t.add("vol.wrangle", {{"resolution", 8}, {"type", "vector"}, {"code", "@v = set(-@P.z, ch(\"a\"), @P.x);"}, {"a", 0.5}});
    auto vv = t.volume(vec);
    CHECK(vv->components == 3);
    Vec3 c = vv->cellCenter(1, 2, 3);
    Vec3 val = vv->vector(1, 2, 3);
    CHECK(val.x == doctest::Approx(-c.z));
    CHECK(val.y == doctest::Approx(0.5));
    CHECK(val.z == doctest::Approx(c.x));
    // Time dependence.
    Node& tf = t.add("vol.wrangle", {{"resolution", 2}, {"code", "@density = $F;"}});
    CHECK(t.volume(tf, 3)->scalar(1, 1, 1) == doctest::Approx(3));
    CHECK(t.volume(tf, 7)->scalar(0, 0, 0) == doctest::Approx(7));
    CHECK(t.eval.isTimeDependent(tf.id));
    CHECK(!t.eval.isTimeDependent(n.id));
    // Editing an input keeps its grid and type.
    Node& edit = t.add("vol.wrangle", {{"code", "@density = @density * 2;"}, {"type", "vector"}});
    t.link(n, edit);
    auto ev = t.volume(edit);
    CHECK(ev->components == 1);
    CHECK(ev->scalar(5, 1, 2) == doctest::Approx(2 * v->scalar(5, 1, 2)));
    CHECK(t.volume(n)->scalar(5, 1, 2) == v->scalar(5, 1, 2)); // input untouched
    // Errors.
    t.set(def, "code", "@density = ;");
    CHECK(!t.cookError(def).empty());
    t.set(def, "code", "@v = set(1, 2, 3);");
    CHECK(!t.cookError(def).empty());
}

TEST_CASE("REQ-VOL-008: vol.frompoints splats density and averages velocity") {
    TestGraph t;
    Node& pt = pointAt(t, Vec3(0.3f, -0.2f, 0.1f));
    Node& fp = t.add("vol.frompoints", {{"resolution", 16}, {"padding", 0.5}});
    t.link(pt, fp);
    auto v = t.volume(fp);
    CHECK(v->components == 1);
    CHECK(v->bmin.x == doctest::Approx(-0.2));
    CHECK(v->bmax.y == doctest::Approx(0.3));
    CHECK(v->nx == 16);
    // The density peak and centroid are at the point.
    double s = 0;
    Vec3 cen(0);
    float best = -1;
    Vec3 bestP;
    each(*v, [&](int x, int y, int z) {
        float d = v->scalar(x, y, z);
        s += d;
        cen += v->cellCenter(x, y, z) * d;
        if (d > best) { best = d; bestP = v->cellCenter(x, y, z); }
    });
    REQUIRE(s > 0);
    cen /= (float)s;
    CHECK(cen.x == doctest::Approx(0.3).epsilon(1e-3));
    CHECK(cen.y == doctest::Approx(-0.2).epsilon(1e-3));
    CHECK(cen.z == doctest::Approx(0.1).epsilon(1e-3));
    CHECK(length(bestP - Vec3(0.3f, -0.2f, 0.1f)) <= length(v->cellSize()) * 0.5f + 1e-5f);

    // Bounds of a point cloud + padding; velocity = attribute value.
    Node& grid = t.add("geo.grid", {{"rows", 4}, {"columns", 4}, {"size", json::array({2, 1})}});
    Node& w = t.add("geo.wrangle", {{"code", "@v = set(1, 2, 3); @pscale = 0.3;"}});
    Node& fv = t.add("vol.frompoints", {{"mode", "velocity"}, {"padding", 0.2}, {"resolution", 12}});
    t.link(grid, w);
    t.link(w, fv);
    auto vv = t.volume(fv);
    CHECK(vv->components == 3);
    CHECK(vv->bmin.x == doctest::Approx(-1.2));
    CHECK(vv->bmax.z == doctest::Approx(0.7));
    CHECK(vv->bmin.y == doctest::Approx(-0.2));
    int filled = 0;
    each(*vv, [&](int x, int y, int z) {
        Vec3 val = vv->vector(x, y, z);
        if (length(val) == 0) return;
        ++filled;
        CHECK(val.x == doctest::Approx(1));
        CHECK(val.y == doctest::Approx(2));
        CHECK(val.z == doctest::Approx(3));
    });
    CHECK(filled > 0);
    t.set(fv, "attribute", "nope");
    CHECK(t.cookError(fv).find("nope") != std::string::npos);
    // Determinism independent of the thread count (fresh graphs: no cache).
    auto build = [&](int threads) {
        TestGraph g2;
        Node& gr = g2.add("geo.grid", {{"rows", 9}, {"columns", 7}});
        Node& wr = g2.add("geo.wrangle", {{"code", "@pscale = 0.2 + 0.1 * @P.x; @Alpha = 0.5 + 0.2 * @P.z;"}});
        Node& f = g2.add("vol.frompoints", {{"resolution", 24}});
        g2.link(gr, wr);
        g2.link(wr, f);
        setParallelThreadLimit(threads);
        auto r = g2.volume(f);
        setParallelThreadLimit(0);
        return r;
    };
    CHECK(build(1)->data == build(0)->data);
}

TEST_CASE("REQ-VOL-009: vol.combine resamples b onto a and applies the operation") {
    TestGraph t;
    Node& a = t.add("vol.uniform", {{"type", "scalar"}, {"value", v3(2, 0, 0)}, {"resolution", 8}});
    Node& b = t.add("vol.uniform", {{"value", v3(1, 2, 3)}, {"resolution", 5}, {"size", v3(3, 3, 3)}});
    Node& c = t.add("vol.combine", {{"weight", 0.5}});
    t.link(a, c, 0);
    t.link(b, c, 1);
    auto v = t.volume(c);
    CHECK(v->components == 3); // scalar a broadcast against vector b
    CHECK(v->nx == 8);
    CHECK(v->bmin.x == doctest::Approx(-1));
    CHECK(maxAbsDiff(*v, Vec3(2.5f, 3, 3.5f)) < 1e-5);
    t.set(c, "operation", "subtract");
    CHECK(maxAbsDiff(*t.volume(c), Vec3(1.5f, 1, 0.5f)) < 1e-5);
    t.set(c, "operation", "multiply");
    CHECK(maxAbsDiff(*t.volume(c), Vec3(1, 2, 3)) < 1e-5);
    t.set(c, "operation", "max");
    CHECK(maxAbsDiff(*t.volume(c), Vec3(2, 2, 2)) < 1e-5);
    t.set(c, "operation", "min");
    CHECK(maxAbsDiff(*t.volume(c), Vec3(0.5f, 1, 1.5f)) < 1e-5);
    t.set(c, "operation", "blend");
    t.set(c, "weight", 0.25);
    CHECK(maxAbsDiff(*t.volume(c), Vec3(1.75f, 2, 2.25f)) < 1e-5);
    // vector * vector is component-wise.
    Node& a2 = t.add("vol.uniform", {{"value", v3(2, 3, 4)}, {"resolution", 4}});
    Node& m = t.add("vol.combine", {{"operation", "multiply"}});
    t.link(a2, m, 0);
    t.link(b, m, 1);
    CHECK(maxAbsDiff(*t.volume(m), Vec3(2, 6, 12)) < 1e-5);
    // A smaller b contributes nothing outside its bounds.
    Node& small = t.add("vol.uniform", {{"type", "scalar"}, {"value", v3(1, 0, 0)}, {"size", v3(1, 1, 1)}, {"resolution", 4}});
    Node& add = t.add("vol.combine");
    t.link(a, add, 0);
    t.link(small, add, 1);
    auto s = t.volume(add);
    CHECK(s->components == 1);
    CHECK(s->sampleScalar(Vec3(0)) == doctest::Approx(3));
    CHECK(s->scalar(0, 0, 0) == doctest::Approx(2));
}

TEST_CASE("REQ-VOL-010: vol.math applies unary operations") {
    TestGraph t;
    Node& vec = t.add("vol.uniform", {{"value", v3(3, -4, 0)}, {"resolution", 4}});
    Node& sc = t.add("vol.uniform", {{"type", "scalar"}, {"value", v3(0.25, 0, 0)}, {"resolution", 4}});
    Node& mv = t.add("vol.math", {{"operation", "length"}});
    Node& ms = t.add("vol.math", {{"operation", "power"}, {"value", 2}});
    t.link(vec, mv);
    t.link(sc, ms);
    auto l = t.volume(mv);
    CHECK(l->components == 1);
    CHECK(maxAbsDiff(*l, Vec3(5)) < 1e-5);
    auto check = [&](Node& n, const char* op, Vec3 expected, int comps) {
        CAPTURE(op);
        t.set(n, "operation", op);
        auto r = t.volume(n);
        CHECK(r->components == comps);
        CHECK(maxAbsDiff(*r, expected) < 1e-5);
    };
    check(mv, "normalize", Vec3(0.6f, -0.8f, 0), 3);
    t.set(mv, "value", 2);
    check(mv, "multiply", Vec3(6, -8, 0), 3);
    check(mv, "add", Vec3(5, -2, 2), 3);
    check(mv, "abs", Vec3(3, 4, 0), 3);
    check(mv, "invert", Vec3(-3, 4, 0), 3);
    t.set(mv, "min", -1);
    t.set(mv, "max", 1);
    check(mv, "clamp", Vec3(1, -1, 0), 3);
    t.set(mv, "max", 10); // ramp (default 0 -> 1 linear, clamped) remaps the speed 5 -> 1
    check(mv, "ramp", Vec3(0.6f, -0.8f, 0), 3);
    check(ms, "power", Vec3(0.0625f), 1);
    check(ms, "invert", Vec3(0.75f), 1);
    check(ms, "abs", Vec3(0.25f), 1);
    check(ms, "ramp", Vec3(0.25f), 1);
    check(ms, "length", Vec3(0.25f), 1);
    t.set(ms, "max", 0.5);
    check(ms, "fit", Vec3(0.5f), 1);
    t.set(ms, "operation", "normalize");
    CHECK(t.cookError(ms).find("vector") != std::string::npos);
}

TEST_CASE("REQ-VOL-011: vol.resample changes resolution and bounds") {
    TestGraph t;
    Node& u = t.add("vol.uniform", {{"value", v3(1, 2, 3)}, {"resolution", 8}, {"size", v3(2, 1, 1)}, {"center", v3(0, 1, 0)}});
    Node& r = t.add("vol.resample", {{"resolution", 16}});
    t.link(u, r);
    auto v = t.volume(r);
    CHECK(v->nx == 16);
    CHECK(v->ny == 8);
    CHECK(v->nz == 8);
    CHECK(v->bmin.y == doctest::Approx(0.5));
    CHECK(maxAbsDiff(*v, Vec3(1, 2, 3)) < 1e-6);
    t.set(r, "scale_bounds", 2);
    t.set(r, "resolution", 5);
    auto w = t.volume(r);
    CHECK(w->nx == 5);
    CHECK(w->ny == 3); // round(5 * 2 / 4) = 2.5 -> 3
    CHECK(w->bmin.x == doctest::Approx(-2));
    CHECK(w->bmax.y == doctest::Approx(2));
    CHECK(length(w->vector(2, 1, 1) - Vec3(1, 2, 3)) < 1e-6); // centre voxel inside the original box
    CHECK(length(w->vector(0, 1, 1)) == 0);                   // outside the original box
    // A linear field is preserved by trilinear resampling.
    Node& lin = t.add("vol.wrangle", {{"resolution", 8}, {"code", "@density = @P.x + 2 * @P.y;"}});
    Node& r2 = t.add("vol.resample", {{"resolution", 11}});
    t.link(lin, r2);
    auto lv = t.volume(r2);
    each(*lv, [&](int x, int y, int z) {
        Vec3 p = lv->cellCenter(x, y, z);
        if (std::abs(p.x) < 0.875f && std::abs(p.y) < 0.875f) CHECK(lv->scalar(x, y, z) == doctest::Approx(p.x + 2 * p.y).epsilon(1e-4));
    });
}

TEST_CASE("REQ-VOL-012: vol.gradient of density = x is (1, 0, 0)") {
    TestGraph t;
    Node& w = t.add("vol.wrangle", {{"resolution", 8}, {"size", v3(2, 1, 1)}, {"code", "@density = @P.x;"}});
    Node& g = t.add("vol.gradient");
    t.link(w, g);
    auto v = t.volume(g);
    CHECK(v->components == 3);
    CHECK(v->nx == 8);
    CHECK(maxAbsDiff(*v, Vec3(1, 0, 0)) < 1e-4);
    t.set(w, "code", "@density = 3 * @P.y - 2 * @P.z;");
    CHECK(maxAbsDiff(*t.volume(g), Vec3(0, 3, -2)) < 1e-4);
    t.set(g, "normalize", true);
    CHECK(maxAbsDiff(*t.volume(g), normalize(Vec3(0, 3, -2))) < 1e-4);
    Node& vec = t.add("vol.uniform");
    Node& bad = t.add("vol.gradient");
    t.link(vec, bad);
    CHECK(t.cookError(bad).find("scalar") != std::string::npos);
}

TEST_CASE("REQ-VOL-013: vol.curl of a rigid rotation is (0, -2, 0)") {
    TestGraph t;
    Node& w = t.add("vol.wrangle", {{"resolution", 8}, {"type", "vector"}, {"code", "@v = set(-@P.z, 0, @P.x);"}});
    Node& c = t.add("vol.curl");
    t.link(w, c);
    auto v = t.volume(c);
    CHECK(v->components == 3);
    CHECK(maxAbsDiff(*v, Vec3(0, -2, 0)) < 1e-4);
    t.set(w, "code", "@v = set(0.3, -1, 2);");
    CHECK(maxAbsDiff(*t.volume(c), Vec3(0)) < 1e-6);
    t.set(w, "code", "@v = set(@P.y, 0, 0);"); // shear: curl = (0, 0, -1)
    CHECK(maxAbsDiff(*t.volume(c), Vec3(0, 0, -1)) < 1e-4);
    Node& sc = t.add("vol.uniform", {{"type", "scalar"}});
    Node& bad = t.add("vol.curl");
    t.link(sc, bad);
    CHECK(t.cookError(bad).find("vector") != std::string::npos);
}

TEST_CASE("REQ-VOL-014: geo.streamlines traces straight lines and vortex circles") {
    TestGraph t;
    Node& field = t.add("vol.uniform", {{"value", v3(2, 0, 0)}, {"resolution", 8}});
    Node& seeds = pointAt(t, Vec3(-0.9f, 0.1f, 0.2f));
    Node& sl = t.add("geo.streamlines", {{"steps", 10}, {"step_size", 0.05}});
    t.link(seeds, sl, 0);
    t.link(field, sl, 1);
    auto g = t.geo(sl);
    CHECK(g->primCount() == 4);
    CHECK(g->primVertexCount(0) == 11);
    const Attribute* cu = g->points.find("curveu");
    const Attribute* sp = g->points.find("speed");
    REQUIRE(cu);
    REQUIRE(sp);
    for (int k = 0; k < 11; ++k) {
        Vec3 p = g->P((size_t)g->primPoint(0, k));
        CHECK(p.x == doctest::Approx(-0.9 + 0.05 * k));
        CHECK(p.y == doctest::Approx(0.1));
        CHECK(p.z == doctest::Approx(0.2));
        CHECK(cu->getFloat((size_t)g->primPoint(0, k)) == doctest::Approx(k / 10.0));
        CHECK(sp->getFloat((size_t)g->primPoint(0, k)) == doctest::Approx(2));
    }
    CHECK(g->primClosed[0] == 0);
    // Long lines stop exactly at the field boundary.
    t.set(sl, "steps", 64);
    g = t.geo(sl);
    const int last = g->primVertexCount(0) - 1;
    CHECK(g->P((size_t)g->primPoint(0, last)).x == doctest::Approx(1));
    CHECK(last == 38); // 1.9 m in 0.05 m steps
    CHECK(g->points.find("curveu")->getFloat((size_t)g->primPoint(0, last)) == doctest::Approx(1));

    // Vortex: distance from the axis stays constant.
    Node& vort = t.add("vol.vortex", {{"resolution", 32}, {"size", v3(4, 4, 4)}});
    Node& vs = pointAt(t, Vec3(0.5f, 0.3f, 0));
    Node& vl = t.add("geo.streamlines", {{"steps", 100}, {"step_size", 0.03}});
    t.link(vs, vl, 0);
    t.link(vort, vl, 1);
    auto vg = t.geo(vl);
    REQUIRE(vg->primCount() == 4);
    CHECK(vg->primVertexCount(0) == 101);
    for (size_t i = 0; i < vg->pointCount(); ++i) {
        Vec3 p = vg->P(i);
        CHECK(std::sqrt(p.x * p.x + p.z * p.z) == doctest::Approx(0.5).epsilon(0.02));
        CHECK(p.y == doctest::Approx(0.3));
    }
    // Random seeds inside the field when no seeds are connected; deterministic.
    Node& rs = t.add("geo.streamlines", {{"count", 20}, {"steps", 5}});
    t.link(field, rs, 1);
    auto r1 = t.geo(rs);
    CHECK(r1->primCount() == 20);
    BBox b = r1->bounds();
    CHECK(b.min.x >= -1);
    CHECK(b.max.z <= 1);
    Node& rs2 = t.add("geo.streamlines", {{"count", 20}, {"steps", 5}});
    t.link(field, rs2, 1);
    CHECK(t.geo(rs2)->Pattr().f == r1->Pattr().f);
    t.set(rs2, "seed", 9);
    CHECK(t.geo(rs2)->Pattr().f != r1->Pattr().f);
    Node& scalar = t.add("vol.uniform", {{"type", "scalar"}});
    Node& bad = t.add("geo.streamlines");
    t.link(scalar, bad, 1);
    CHECK(!t.cookError(bad).empty());
}

TEST_CASE("REQ-VOL-015: geo.advect moves points by v * time") {
    TestGraph t;
    Node& field = t.add("vol.uniform", {{"value", v3(0.5, -0.25, 0)}, {"resolution", 8}, {"size", v3(6, 6, 6)}});
    Node& grid = t.add("geo.grid", {{"rows", 2}, {"columns", 2}});
    Node& ad = t.add("geo.advect", {{"time", 2}});
    t.link(grid, ad, 0);
    t.link(field, ad, 1);
    auto in = t.geo(grid);
    auto g = t.geo(ad);
    REQUIRE(g->pointCount() == in->pointCount());
    for (size_t i = 0; i < g->pointCount(); ++i) {
        CHECK(g->P(i).x == doctest::Approx(in->P(i).x + 1));
        CHECK(g->P(i).y == doctest::Approx(in->P(i).y - 0.5));
        CHECK(g->P(i).z == doctest::Approx(in->P(i).z));
    }
    CHECK(g->primCount() == in->primCount());
    t.set(ad, "time", 0);
    CHECK(t.geo(ad)->Pattr().f == in->Pattr().f);
    t.set(ad, "time", "=$T");
    CHECK(t.geo(ad, 30)->P(0).x == doctest::Approx(in->P(0).x + 0.5));
    // Rigid rotation: RK2 keeps points close to their circle.
    Node& rot = t.add("vol.wrangle", {{"resolution", 24}, {"size", v3(4, 4, 4)}, {"type", "vector"}, {"code", "@v = set(-@P.z, 0, @P.x);"}});
    Node& ad2 = t.add("geo.advect", {{"time", kPi}, {"substeps", 32}});
    t.link(grid, ad2, 0);
    t.link(rot, ad2, 1);
    auto r = t.geo(ad2);
    for (size_t i = 0; i < r->pointCount(); ++i) { // half a turn: (x, z) -> (-x, -z)
        CHECK(r->P(i).x == doctest::Approx(-in->P(i).x).epsilon(0.02));
        CHECK(r->P(i).z == doctest::Approx(-in->P(i).z).epsilon(0.02));
    }
}

TEST_CASE("REQ-VOL-016: img.volumeslices lays slices out as an atlas") {
    TestGraph t;
    Node& w = t.add("vol.wrangle", {{"resolution", 4}, {"code", "@density = @ix + 10 * @iy + 100 * @iz;"}});
    Node& sl = t.add("img.volumeslices");
    t.link(w, sl);
    auto img = t.image(sl);
    REQUIRE(img->width == 8); // 4 slices -> 2 x 2 tiles of 4 x 4
    REQUIRE(img->height == 8);
    for (int k = 0; k < 4; ++k)
        for (int ty = 0; ty < 4; ++ty)
            for (int tx = 0; tx < 4; ++tx) {
                Vec4 c = img->at((k % 2) * 4 + tx, (k / 2) * 4 + ty);
                CHECK(c.x == doctest::Approx(tx + 10 * k + 100 * ty)); // y slices: x right, z down
                CHECK(c.y == c.x);
                CHECK(c.w == 1);
            }
    t.set(sl, "axis", "z");
    t.set(sl, "columns", 4);
    img = t.image(sl);
    REQUIRE(img->width == 16);
    REQUIRE(img->height == 4);
    for (int k = 0; k < 4; ++k)
        for (int ty = 0; ty < 4; ++ty)
            for (int tx = 0; tx < 4; ++tx) CHECK(img->at(k * 4 + tx, ty).x == doctest::Approx(tx + 10 * (3 - ty) + 100 * k));
    t.set(sl, "columns", 3); // 4 slices in 3 columns: the last row has empty tiles
    img = t.image(sl);
    CHECK(img->width == 12);
    CHECK(img->height == 8);
    CHECK(img->at(11, 7).w == 0);
    t.set(sl, "mode", "slice");
    t.set(sl, "position", 0.625); // centre of slice 2
    img = t.image(sl);
    REQUIRE(img->width == 4);
    CHECK(img->at(1, 0).x == doctest::Approx(1 + 30 + 200));
    t.set(sl, "axis", "x");
    t.set(sl, "position", 0.125);
    img = t.image(sl);
    CHECK(img->at(3, 3).x == doctest::Approx(0 + 0 + 300)); // x slices: z right, y up
    t.set(sl, "mode", "atlas");
    t.set(sl, "cell_size", 8);
    t.set(sl, "columns", 0);
    img = t.image(sl);
    CHECK(img->width == 16);
    CHECK(img->height == 16);
    // Vector volumes: RGB = 0.5 + 0.5 v.
    Node& vec = t.add("vol.uniform", {{"value", v3(1, -1, 0.5)}, {"resolution", 2}});
    Node& vs = t.add("img.volumeslices");
    t.link(vec, vs);
    Vec4 c = t.image(vs)->at(1, 1);
    CHECK(c.x == doctest::Approx(1));
    CHECK(c.y == doctest::Approx(0));
    CHECK(c.z == doctest::Approx(0.75));
}

TEST_CASE("REQ-VOL-001/006: vol.noise and vol.curlnoise stay finite for extreme gain, frequency and offset") {
    TestGraph t;
    const NodeTypeDef* def = NodeRegistry::instance().find("vol.noise");
    REQUIRE(def != nullptr);
    CHECK(def->findParam("gain")->hardMin);
    CHECK(def->findParam("gain")->hardMax);
    CHECK(def->findParam("gain")->max == 1);
    for (const char* type : {"vol.noise", "vol.curlnoise"}) {
        CAPTURE(type);
        for (bool tile : {false, true}) {
            CAPTURE(tile);
            Node& n = t.add(type, {{"resolution", 8}, {"frequency", 1e9}, {"octaves", 12}, {"offset", v3(1e6, -1e6, 1e6)}, {"tileable", tile}});
            if (std::string(type) == "vol.noise") t.set(n, "gain", 1e6); // limited to 1 (the amplitude sum used to overflow)
            for (float d : t.volume(n)->data) REQUIRE(std::isfinite(d)); // octaves beyond the lattice range are dropped
            t.set(n, "offset", v3(0, 1e30, 0)); // beyond the noise lattice: a clear error instead of NaN voxels
            CHECK(t.cookError(n).find("frequency or offset is too large") != std::string::npos);
            t.set(n, "offset", v3(0, 0, 0));
            CHECK(t.cookError(n).empty());
        }
    }
}

TEST_CASE("REQ-VOL-008: volume nodes survive empty inputs and extreme parameters") {
    TestGraph t;
    Node& empty = t.add("geo.merge");
    Node& fp = t.add("vol.frompoints");
    t.link(empty, fp);
    auto v = t.volume(fp);
    CHECK(v->voxelCount() == 1);
    CHECK(v->data[0] == 0);
    Node& ad = t.add("geo.advect");
    Node& field = t.add("vol.curlnoise", {{"resolution", 0}, {"size", v3(-3, 0, 1e9)}, {"frequency", -5}});
    t.link(empty, ad, 0);
    t.link(field, ad, 1);
    CHECK(t.geo(ad)->pointCount() == 0);
    auto f = t.volume(field);
    CHECK(f->voxelCount() >= 1);
    for (float d : f->data) CHECK(std::isfinite(d));
    Node& sl = t.add("geo.streamlines", {{"step_size", 0}});
    t.link(field, sl, 1);
    CHECK(t.cookError(sl).find("step_size") != std::string::npos);
    Node& big = t.add("vol.uniform", {{"resolution", 256}, {"size", v3(1, 1, 0.01)}});
    Node& atlas = t.add("img.volumeslices", {{"axis", "x"}, {"cell_size", 4096}});
    t.link(big, atlas);
    CHECK(t.cookError(atlas).find("8192") != std::string::npos);
    Node& vx = t.add("vol.vortex", {{"resolution", 4}, {"radius", 0}, {"falloff", 100}});
    for (float d : t.volume(vx)->data) CHECK(std::isfinite(d));
}

TEST_CASE("REQ-NFR-004: every volume node documents itself") {
    checkNodeMetadata("vol.");
    for (const char* type : {"vol.curlnoise", "vol.vortex", "vol.radial", "vol.uniform", "vol.shape", "vol.noise", "vol.wrangle", "vol.frompoints",
                             "vol.combine", "vol.math", "vol.resample", "vol.gradient", "vol.curl", "geo.streamlines", "geo.advect", "img.volumeslices"}) {
        CAPTURE(type);
        const NodeTypeDef* d = NodeRegistry::instance().find(type);
        REQUIRE(d != nullptr);
        CHECK(d->description.size() >= 20);
        for (const ParamDef& p : d->params) {
            CAPTURE(p.name);
            CHECK(!p.help.empty());
        }
    }
    checkNodeMetadata("geo.streamlines");
    checkNodeMetadata("geo.advect");
    checkNodeMetadata("img.volumeslices");
}

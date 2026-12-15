#include "core/ramp.h"

#include <cmath>

#include "core/hash.h"

#include <stdexcept>

namespace vfx {

void Ramp::sort() {
    std::stable_sort(keys.begin(), keys.end(), [](const Key& a, const Key& b) { return a.pos < b.pos; });
}

Vec4 Ramp::eval(float t) const {
    if (keys.empty()) return Vec4(0, 0, 0, 1);
    if (t <= keys.front().pos || keys.size() == 1) return keys.front().value;
    if (t >= keys.back().pos) return keys.back().value;
    size_t hi = 1;
    while (hi < keys.size() && keys[hi].pos < t) ++hi;
    const Key& a = keys[hi - 1];
    const Key& b = keys[hi];
    float span = b.pos - a.pos;
    float u = span > 1e-12f ? (t - a.pos) / span : 0.0f;
    switch (interp) {
        case Interp::Constant: return a.value;
        case Interp::Smooth: {
            // Monotone cubic (Fritsch-Carlson): C1 through the keys and never beyond the two keys it
            // runs between, so a 0..1 ramp stays 0..1 however uneven the key spacing is.
            const Key* p0 = hi >= 2 ? &keys[hi - 2] : nullptr;
            const Key* p3 = hi + 1 < keys.size() ? &keys[hi + 1] : nullptr;
            const float u2 = u * u, u3 = u2 * u;
            const float h00 = 2 * u3 - 3 * u2 + 1, h10 = u3 - 2 * u2 + u, h01 = -2 * u3 + 3 * u2, h11 = u3 - u2;
            Vec4 r;
            for (int c = 0; c < 4; ++c) {
                const float v1 = a.value[c], v2 = b.value[c];
                if (span <= 1e-12f) { r[c] = v1; continue; }
                const float d = (v2 - v1) / span;
                auto tangent = [&](const Key* outer, const Key& inner, bool before) {
                    if (!outer) return d; // end segment: follow the secant
                    const float w = before ? inner.pos - outer->pos : outer->pos - inner.pos;
                    if (w <= 1e-12f) return 0.0f;
                    const float dn = before ? (inner.value[c] - outer->value[c]) / w : (outer->value[c] - inner.value[c]) / w;
                    return dn * d <= 0 ? 0.0f : 0.5f * (dn + d); // a local extremum gets a flat tangent
                };
                float m1 = tangent(p0, a, true), m2 = tangent(p3, b, false);
                if (d == 0) m1 = m2 = 0;
                else {
                    const float al = m1 / d, be = m2 / d, s2 = al * al + be * be;
                    if (s2 > 9.0f) {
                        const float tau = 3.0f / std::sqrt(s2);
                        m1 = tau * al * d;
                        m2 = tau * be * d;
                    }
                }
                r[c] = h00 * v1 + h10 * span * m1 + h01 * v2 + h11 * span * m2;
            }
            return r;
        }
        default: return lerp(a.value, b.value, u);
    }
}

void Ramp::hash(Hasher& h) const {
    h.i32((int)interp).u64(keys.size());
    for (const Key& k : keys) {
        h.f64(k.pos);
        for (int c = 0; c < 4; ++c) h.f64(k.value[c]);
    }
}

json Ramp::toJson(bool color) const {
    json j;
    j["interp"] = interp == Interp::Linear ? "linear" : interp == Interp::Constant ? "constant" : "smooth";
    json arr = json::array();
    for (const Key& k : keys) {
        json e;
        e["pos"] = jsonFloat(k.pos);
        if (color) e["value"] = {jsonFloat(k.value.x), jsonFloat(k.value.y), jsonFloat(k.value.z), jsonFloat(k.value.w)};
        else e["value"] = jsonFloat(k.value.x);
        arr.push_back(std::move(e));
    }
    j["keys"] = std::move(arr);
    return j;
}

Ramp Ramp::fromJson(const json& j) {
    Ramp r;
    if (!j.is_object() || !j.contains("keys") || !j["keys"].is_array())
        throw std::runtime_error("ramp must be an object {\"interp\":..., \"keys\":[{\"pos\":p,\"value\":v},...]}");
    std::string in = j.value("interp", "linear");
    if (in == "linear") r.interp = Interp::Linear;
    else if (in == "constant") r.interp = Interp::Constant;
    else if (in == "smooth" || in == "catmull-rom" || in == "cubic") r.interp = Interp::Smooth;
    else throw std::runtime_error("ramp interp must be one of linear|constant|smooth");
    for (const auto& e : j["keys"]) {
        if (!e.is_object() || !e.contains("pos") || !e.contains("value")) throw std::runtime_error("ramp key needs \"pos\" and \"value\"");
        Key k;
        k.pos = e["pos"].get<float>();
        const auto& v = e["value"];
        if (v.is_number()) {
            float f = v.get<float>();
            k.value = Vec4(f, f, f, 1);
        } else if (v.is_array() && v.size() >= 3) {
            k.value = Vec4(v[0].get<float>(), v[1].get<float>(), v[2].get<float>(), v.size() > 3 ? v[3].get<float>() : 1.0f);
        } else {
            throw std::runtime_error("ramp key value must be a number or [r,g,b(,a)]");
        }
        r.keys.push_back(k);
    }
    if (r.keys.empty()) throw std::runtime_error("ramp needs at least one key");
    r.sort();
    return r;
}

Ramp Ramp::linear01() { return floatKeys({{0.0f, 0.0f}, {1.0f, 1.0f}}); }
Ramp Ramp::constant(float v) { return floatKeys({{0.0f, v}}); }
Ramp Ramp::floatKeys(std::initializer_list<std::pair<float, float>> k, Interp i) {
    Ramp r;
    r.interp = i;
    for (auto& p : k) r.keys.push_back({p.first, Vec4(p.second, p.second, p.second, 1)});
    r.sort();
    return r;
}
Ramp Ramp::colorKeys(std::initializer_list<std::pair<float, Vec4>> k, Interp i) {
    Ramp r;
    r.interp = i;
    for (auto& p : k) r.keys.push_back({p.first, p.second});
    r.sort();
    return r;
}
Ramp Ramp::blackWhite() { return colorKeys({{0.0f, Vec4(0, 0, 0, 1)}, {1.0f, Vec4(1, 1, 1, 1)}}); }

} // namespace vfx

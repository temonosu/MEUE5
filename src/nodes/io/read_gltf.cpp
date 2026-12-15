// glTF 2.0 reader (.gltf with external or data-URI buffers, .glb) on top of cgltf, including node
// animation, skinning and morph targets. Spec: docs/spec/15-mesh-import.md REQ-MESHIO-002 / 008
#include "nodes/io/mesh_import.h"

#include <cgltf/cgltf.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <functional>

namespace vfx::meshio {
namespace {

// ---------------------------------------------------------------- math helpers (glTF conventions)
struct Quat {
    float x = 0, y = 0, z = 0, w = 1;
};
Quat qnormalize(Quat q) {
    const float l = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    if (!(l > 1e-20f)) return Quat{};
    return {q.x / l, q.y / l, q.z / l, q.w / l};
}
Quat qslerp(Quat a, Quat b, float t) {
    float d = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
    if (d < 0) { b = {-b.x, -b.y, -b.z, -b.w}; d = -d; }
    if (d > 0.9995f) return qnormalize({a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t, a.w + (b.w - a.w) * t});
    const float th = std::acos(std::min(1.0f, d));
    const float s = std::sin(th);
    const float wa = std::sin((1 - t) * th) / s, wb = std::sin(t * th) / s;
    return {a.x * wa + b.x * wb, a.y * wa + b.y * wb, a.z * wa + b.z * wb, a.w * wa + b.w * wb};
}
Mat4 trsMatrix(Vec3 t, Quat q, Vec3 s) {
    q = qnormalize(q);
    const float x = q.x, y = q.y, z = q.z, w = q.w;
    Mat4 m;
    m.m[0] = (1 - 2 * (y * y + z * z)) * s.x;
    m.m[1] = (2 * (x * y + z * w)) * s.x;
    m.m[2] = (2 * (x * z - y * w)) * s.x;
    m.m[3] = 0;
    m.m[4] = (2 * (x * y - z * w)) * s.y;
    m.m[5] = (1 - 2 * (x * x + z * z)) * s.y;
    m.m[6] = (2 * (y * z + x * w)) * s.y;
    m.m[7] = 0;
    m.m[8] = (2 * (x * z + y * w)) * s.z;
    m.m[9] = (2 * (y * z - x * w)) * s.z;
    m.m[10] = (1 - 2 * (x * x + y * y)) * s.z;
    m.m[11] = 0;
    m.m[12] = t.x;
    m.m[13] = t.y;
    m.m[14] = t.z;
    m.m[15] = 1;
    return m;
}

// ---------------------------------------------------------------- parsed data
struct GPrim {
    int material = -1;
    std::vector<Vec3> P, N;
    std::vector<Vec2> uv, uv2;
    std::vector<Vec4> cd;
    bool alpha = false;
    std::vector<std::array<uint16_t, 4>> joints;
    std::vector<Vec4> weights;
    std::vector<std::vector<Vec3>> dP, dN; // morph target deltas
    std::vector<int32_t> primStart{0};
    std::vector<uint8_t> closed;
    std::vector<int32_t> corner;
};
struct GMesh {
    std::string name;
    std::vector<GPrim> prims;
    std::vector<float> weights;
    size_t vertexCount = 0;
};
struct GNode {
    std::string name;
    int parent = -1;
    Vec3 t{0, 0, 0}, s{1, 1, 1};
    Quat r;
    bool hasMatrix = false;
    Mat4 matrix;
    int mesh = -1, skin = -1;
    std::vector<float> weights;
};
struct GSkin {
    std::vector<int> joints;
    std::vector<Mat4> ibm;
};
enum class Path { T, R, S, W };
enum class Interp { Linear, Step, Cubic };
struct GChannel {
    int node = -1;
    Path path = Path::T;
    Interp interp = Interp::Linear;
    int comps = 3;
    std::vector<float> times, values;
};
struct GAnim {
    std::vector<GChannel> channels;
};

// Accessors without a buffer view are implicit zeros (optionally sparse). Their declared count is not
// backed by file data, so the elements of all such accessors together are bounded by the bytes of the
// buffers whose data was actually loaded (no allocations from a forged count or a forged byteLength).
// The decoded totals across every primitive are bounded as well, so many primitives sharing one
// accessor cannot multiply the memory past the import limits.
struct DecodeBudget {
    uint64_t implicitLeft = 1u << 20;
    uint64_t verticesLeft = kMaxPoints;
    uint64_t cornersLeft = kMaxCorners;
    uint64_t morphLeft = kMaxCorners;
};
thread_local DecodeBudget tlBudget;
void spend(uint64_t& left, uint64_t n, const char* what) {
    if (n > left) throw ImportError(std::string("the glTF file decodes more ") + what + " in total than the import limit allows");
    left -= n;
}

std::vector<float> readFloats(const cgltf_accessor* a, size_t comps) {
    if (!a) return {};
    if (a->count > kMaxCorners) throw ImportError("glTF accessor has " + std::to_string(a->count) + " elements, above the import limit");
    if (!a->buffer_view) {
        if (a->count > tlBudget.implicitLeft)
            throw ImportError("glTF accessor without a buffer view declares " + std::to_string(a->count) + " elements, more than the file's buffers can describe");
        tlBudget.implicitLeft -= a->count;
    }
    const size_t n = cgltf_num_components(a->type);
    if (n != comps) throw ImportError("glTF accessor has " + std::to_string(n) + " components where " + std::to_string(comps) + " are required");
    std::vector<float> out(a->count * n);
    if (!out.empty() && cgltf_accessor_unpack_floats(a, out.data(), out.size()) != out.size())
        throw ImportError("glTF accessor data could not be read (unsupported component type or out-of-range data)");
    for (float f : out)
        if (!std::isfinite(f)) throw ImportError("glTF accessor contains non-finite values");
    return out;
}

// Samples a channel at time t (seconds). Writes `comps` values.
void sampleChannel(const GChannel& c, double t, float* out) {
    const size_t n = c.times.size();
    const int k = c.comps;
    const int stride = c.interp == Interp::Cubic ? 3 * k : k;
    const int valueOff = c.interp == Interp::Cubic ? k : 0;
    auto value = [&](size_t key, int comp) { return c.values[key * (size_t)stride + (size_t)valueOff + (size_t)comp]; };
    if (n == 0) return;
    if (n == 1 || t <= c.times[0]) { for (int j = 0; j < k; ++j) out[j] = value(0, j); return; }
    if (t >= c.times[n - 1]) { for (int j = 0; j < k; ++j) out[j] = value(n - 1, j); return; }
    size_t i1 = (size_t)(std::upper_bound(c.times.begin(), c.times.end(), (float)t) - c.times.begin());
    i1 = std::clamp<size_t>(i1, 1, n - 1); // (float)t may round onto the last key
    const size_t i0 = i1 - 1;
    const double t0 = c.times[i0], t1 = c.times[i1], dt = t1 - t0;
    const float u = dt > 0 ? (float)std::clamp((t - t0) / dt, 0.0, 1.0) : 0.0f;
    if (c.interp == Interp::Step) { for (int j = 0; j < k; ++j) out[j] = value(i0, j); return; }
    if (c.interp == Interp::Cubic) {
        const float u2 = u * u, u3 = u2 * u;
        const float h00 = 2 * u3 - 3 * u2 + 1, h10 = u3 - 2 * u2 + u, h01 = -2 * u3 + 3 * u2, h11 = u3 - u2;
        for (int j = 0; j < k; ++j) {
            const float p0 = value(i0, j), p1 = value(i1, j);
            const float m0 = c.values[i0 * (size_t)stride + 2 * (size_t)k + (size_t)j] * (float)dt; // out-tangent of key 0
            const float m1 = c.values[i1 * (size_t)stride + (size_t)j] * (float)dt;                 // in-tangent of key 1
            out[j] = h00 * p0 + h10 * m0 + h01 * p1 + h11 * m1;
        }
        if (c.path == Path::R) { Quat q = qnormalize({out[0], out[1], out[2], out[3]}); out[0] = q.x; out[1] = q.y; out[2] = q.z; out[3] = q.w; }
        return;
    }
    if (c.path == Path::R) {
        Quat a{value(i0, 0), value(i0, 1), value(i0, 2), value(i0, 3)}, b{value(i1, 0), value(i1, 1), value(i1, 2), value(i1, 3)};
        Quat q = qslerp(a, b, u);
        out[0] = q.x; out[1] = q.y; out[2] = q.z; out[3] = q.w;
        return;
    }
    for (int j = 0; j < k; ++j) out[j] = value(i0, j) + (value(i1, j) - value(i0, j)) * u;
}

class ParsedGltf final : public ParsedFile {
public:
    std::vector<GNode> nodes;
    std::vector<GMesh> meshes;
    std::vector<GSkin> skins;
    std::vector<GAnim> anims;
    std::vector<std::string> materials;
    std::vector<int> instances; // nodes with meshes, in scene traversal order

    ImportedMesh evaluate(size_t clip, double time) const override { return evaluateAt(clip < anims.size() ? (int)clip : -1, time); }

    ImportedMesh evaluateAt(int anim, double time) const {
        std::vector<Vec3> T(nodes.size()), S(nodes.size());
        std::vector<Quat> R(nodes.size());
        std::vector<std::vector<float>> W(nodes.size());
        for (size_t i = 0; i < nodes.size(); ++i) { T[i] = nodes[i].t; R[i] = nodes[i].r; S[i] = nodes[i].s; W[i] = nodes[i].weights; }
        if (anim >= 0) {
            for (const GChannel& c : anims[(size_t)anim].channels) {
                float v[4] = {0, 0, 0, 1};
                if (c.path == Path::W) {
                    std::vector<float> w((size_t)c.comps);
                    sampleChannel(c, time, w.data());
                    W[(size_t)c.node] = std::move(w);
                    continue;
                }
                sampleChannel(c, time, v);
                if (c.path == Path::T) T[(size_t)c.node] = Vec3(v[0], v[1], v[2]);
                else if (c.path == Path::S) S[(size_t)c.node] = Vec3(v[0], v[1], v[2]);
                else R[(size_t)c.node] = Quat{v[0], v[1], v[2], v[3]};
            }
        }
        // World matrices (parents first; the hierarchy was checked to be acyclic).
        std::vector<Mat4> world(nodes.size());
        std::vector<uint8_t> done(nodes.size(), 0);
        std::function<const Mat4&(size_t)> getWorld = [&](size_t i) -> const Mat4& {
            if (done[i]) return world[i];
            const Mat4 local = nodes[i].hasMatrix ? nodes[i].matrix : trsMatrix(T[i], R[i], S[i]);
            world[i] = nodes[i].parent >= 0 ? getWorld((size_t)nodes[i].parent) * local : local;
            done[i] = 1;
            return world[i];
        };
        for (size_t i = 0; i < nodes.size(); ++i) getWorld(i);

        ImportedMesh out;
        for (int ni : instances) {
            const GNode& node = nodes[(size_t)ni];
            const GMesh& mesh = meshes[(size_t)node.mesh];
            MeshObject o;
            o.name = !node.name.empty() ? node.name : !mesh.name.empty() ? mesh.name : "mesh" + std::to_string(out.objects.size());
            o.materials = materials;
            const std::vector<float>& weights = !W[(size_t)ni].empty() ? W[(size_t)ni] : mesh.weights;
            const GSkin* skin = node.skin >= 0 ? &skins[(size_t)node.skin] : nullptr;
            std::vector<Mat4> jointMats;
            if (skin) {
                jointMats.resize(skin->joints.size());
                for (size_t j = 0; j < skin->joints.size(); ++j) jointMats[j] = world[(size_t)skin->joints[j]] * skin->ibm[j];
            }
            const Mat4& M = world[(size_t)ni];
            const Mat4 NM = M.normalMatrix();
            bool anyN = false, anyUv = false, anyUv2 = false, anyCd = false;
            for (const GPrim& p : mesh.prims) {
                anyN |= !p.N.empty();
                anyUv |= !p.uv.empty();
                anyUv2 |= !p.uv2.empty();
                anyCd |= !p.cd.empty();
                o.hasAlpha |= p.alpha;
            }
            o.P.reserve(mesh.vertexCount);
            for (const GPrim& p : mesh.prims) {
                const size_t base = o.P.size();
                for (size_t v = 0; v < p.P.size(); ++v) {
                    Vec3 pos = p.P[v];
                    Vec3 nrm = p.N.empty() ? Vec3(0) : p.N[v];
                    for (size_t k = 0; k < p.dP.size() && k < weights.size(); ++k)
                        if (weights[k] != 0) pos += p.dP[k][v] * weights[k];
                    for (size_t k = 0; k < p.dN.size() && k < weights.size(); ++k)
                        if (weights[k] != 0 && !p.dN[k].empty()) nrm += p.dN[k][v] * weights[k];
                    if (skin && !p.joints.empty()) {
                        Mat4 sm;
                        for (int c = 0; c < 16; ++c) sm.m[c] = 0;
                        const Vec4 w = p.weights[v];
                        float wsum = 0;
                        for (int c = 0; c < 4; ++c) {
                            const float wc = w[c];
                            if (wc == 0) continue;
                            const Mat4& jm = jointMats[p.joints[v][c]];
                            for (int e = 0; e < 16; ++e) sm.m[e] += jm.m[e] * wc;
                            wsum += wc;
                        }
                        if (wsum <= 0) sm = M;
                        pos = sm.transformPoint(pos);
                        nrm = normalize(sm.transformDir(nrm));
                    } else {
                        pos = M.transformPoint(pos);
                        nrm = normalize(NM.transformDir(nrm));
                    }
                    o.P.push_back(pos);
                    if (anyN) o.vN.push_back(p.N.empty() ? Vec3(0) : nrm);
                    if (anyUv) o.vUv.push_back(p.uv.empty() ? Vec2(0, 0) : p.uv[v]);
                    if (anyUv2) o.vUv2.push_back(p.uv2.empty() ? Vec2(0, 0) : p.uv2[v]);
                    if (anyCd) o.vCd.push_back(p.cd.empty() ? Vec4(1, 1, 1, 1) : p.cd[v]);
                }
                for (size_t r = 0; r + 1 < p.primStart.size(); ++r) {
                    for (int32_t c = p.primStart[r]; c < p.primStart[r + 1]; ++c) o.corner.push_back((int32_t)base + p.corner[(size_t)c]);
                    o.addPrim(p.closed[r] != 0, p.material);
                }
            }
            if (o.materials.empty()) o.primMaterial.clear();
            out.objects.push_back(std::move(o));
        }
        return out;
    }
};

const char* resultText(cgltf_result r) {
    switch (r) {
        case cgltf_result_data_too_short: return "the file is truncated";
        case cgltf_result_unknown_format: return "not a glTF file";
        case cgltf_result_invalid_json: return "the JSON is invalid";
        case cgltf_result_invalid_gltf: return "the glTF structure is invalid";
        case cgltf_result_invalid_options: return "invalid options";
        case cgltf_result_file_not_found: return "a referenced buffer file was not found";
        case cgltf_result_io_error: return "a referenced buffer file could not be read";
        case cgltf_result_out_of_memory: return "out of memory";
        case cgltf_result_legacy_gltf: return "glTF 1.0 is not supported (convert it to glTF 2.0)";
        default: return "unknown error";
    }
}

struct DataDeleter {
    void operator()(cgltf_data* d) const { cgltf_free(d); }
};

int unhex(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// Percent-decodes exactly the way cgltf_decode_uri does before it opens the file, so the checks below
// see the path that is actually opened.
std::string decodeUri(const std::string& u) {
    std::string out;
    out.reserve(u.size());
    for (size_t i = 0; i < u.size(); ++i) {
        if (u[i] == '%' && i + 2 < u.size()) {
            const int h = unhex(u[i + 1]), l = unhex(u[i + 2]);
            if (h >= 0 && l >= 0) { out.push_back((char)(h * 16 + l)); i += 2; continue; }
        }
        out.push_back(u[i]);
    }
    return out;
}

// External buffer URIs: plain relative paths below the glTF's directory only. The checks run on the
// percent-decoded path (cgltf decodes it before opening), so encoded forms such as '.%2E' are caught.
void checkUri(const char* uri) {
    const std::string u(uri);
    if (u.rfind("data:", 0) == 0) return;
    if (u.find("://") != std::string::npos) throw ImportError("glTF buffer URI '" + u + "' is not a local file; only relative file names and data URIs are supported");
    const std::string p = decodeUri(u);
    if (p.find('\0') != std::string::npos || p.find('\\') != std::string::npos)
        throw ImportError("glTF buffer URI '" + u + "' contains a backslash or NUL character; use '/' separated relative file names");
    if (p.empty()) throw ImportError("glTF buffer URI is empty");
    if (p[0] == '/' || (p.size() > 1 && p[1] == ':'))
        throw ImportError("glTF buffer URI '" + u + "' is an absolute path; buffers must be stored next to the .gltf file");
    std::string seg;
    for (size_t i = 0; i <= p.size(); ++i) {
        if (i == p.size() || p[i] == '/') {
            if (seg == "..") throw ImportError("glTF buffer URI '" + u + "' leaves the .gltf file's directory ('..' is not allowed)");
            seg.clear();
        } else seg.push_back(p[i]);
    }
}

void readPrimitive(const cgltf_primitive& cp, const cgltf_data* d, GPrim& g) {
    if (cp.has_draco_mesh_compression) throw ImportError("the glTF uses Draco mesh compression, which is not supported; re-export it without compression");
    const cgltf_accessor* pos = nullptr;
    for (size_t a = 0; a < cp.attributes_count; ++a) {
        const cgltf_attribute& at = cp.attributes[a];
        if (at.type == cgltf_attribute_type_position && at.index == 0) pos = at.data;
    }
    if (!pos) return; // no positions: nothing to import
    const size_t nv = pos->count;
    if (nv > kMaxPoints) throw ImportError("glTF primitive has " + std::to_string(nv) + " vertices, above the import limit");
    spend(tlBudget.verticesLeft, nv, "vertices");
    auto vec3s = [&](const cgltf_accessor* a) {
        std::vector<float> f = readFloats(a, 3);
        std::vector<Vec3> v(f.size() / 3);
        for (size_t i = 0; i < v.size(); ++i) v[i] = Vec3(f[i * 3], f[i * 3 + 1], f[i * 3 + 2]);
        return v;
    };
    g.P = vec3s(pos);
    for (size_t a = 0; a < cp.attributes_count; ++a) {
        const cgltf_attribute& at = cp.attributes[a];
        if (!at.data) continue;
        if (at.data->count != nv) throw ImportError("glTF primitive attributes have different element counts");
        if (at.type == cgltf_attribute_type_normal && at.index == 0) g.N = vec3s(at.data);
        else if (at.type == cgltf_attribute_type_texcoord && (at.index == 0 || at.index == 1)) {
            std::vector<float> f = readFloats(at.data, 2);
            auto& dst = at.index == 0 ? g.uv : g.uv2;
            dst.resize(nv);
            for (size_t i = 0; i < nv; ++i) dst[i] = Vec2(f[i * 2], f[i * 2 + 1]); // glTF UV origin is top-left, like ours
        } else if (at.type == cgltf_attribute_type_color && at.index == 0) {
            const size_t nc = cgltf_num_components(at.data->type);
            if (nc != 3 && nc != 4) throw ImportError("glTF COLOR_0 must be VEC3 or VEC4");
            std::vector<float> f = readFloats(at.data, nc);
            g.cd.resize(nv);
            for (size_t i = 0; i < nv; ++i) g.cd[i] = Vec4(f[i * nc], f[i * nc + 1], f[i * nc + 2], nc == 4 ? f[i * nc + 3] : 1.0f);
            g.alpha = nc == 4;
        } else if (at.type == cgltf_attribute_type_joints && at.index == 0) {
            std::vector<float> f = readFloats(at.data, 4);
            g.joints.resize(nv);
            for (size_t i = 0; i < nv * 4; ++i) {
                if (f[i] < 0 || f[i] > 65535) throw ImportError("glTF JOINTS_0 has an invalid joint index");
                g.joints[i / 4][i % 4] = (uint16_t)f[i];
            }
        } else if (at.type == cgltf_attribute_type_weights && at.index == 0) {
            std::vector<float> f = readFloats(at.data, 4);
            g.weights.resize(nv);
            for (size_t i = 0; i < nv; ++i) g.weights[i] = Vec4(f[i * 4], f[i * 4 + 1], f[i * 4 + 2], f[i * 4 + 3]);
        }
    }
    if (g.joints.size() != g.weights.size()) { g.joints.clear(); g.weights.clear(); }
    if (cp.targets_count > 0) {
        if ((uint64_t)cp.targets_count * nv > kMaxCorners) throw ImportError("glTF morph targets are too large to import");
        spend(tlBudget.morphLeft, (uint64_t)cp.targets_count * nv, "morph target vertices");
        for (size_t t = 0; t < cp.targets_count; ++t) {
            std::vector<Vec3> dp(nv, Vec3(0)), dn;
            for (size_t a = 0; a < cp.targets[t].attributes_count; ++a) {
                const cgltf_attribute& at = cp.targets[t].attributes[a];
                if (!at.data || at.data->count != nv) continue;
                if (at.type == cgltf_attribute_type_position) dp = vec3s(at.data);
                else if (at.type == cgltf_attribute_type_normal) dn = vec3s(at.data);
            }
            g.dP.push_back(std::move(dp));
            g.dN.push_back(std::move(dn));
        }
    }
    g.material = cp.material ? (int)(cp.material - d->materials) : -1;

    // Indices
    std::vector<uint32_t> idx;
    if (cp.indices) {
        if (cp.indices->count > kMaxCorners) throw ImportError("glTF index accessor is too large");
        spend(tlBudget.cornersLeft, cp.indices->count, "indices");
        idx.resize(cp.indices->count);
        for (size_t i = 0; i < idx.size(); ++i) {
            const size_t v = cgltf_accessor_read_index(cp.indices, i);
            if (v >= nv) throw ImportError("glTF index " + std::to_string(v) + " is out of range (" + std::to_string(nv) + " vertices)");
            idx[i] = (uint32_t)v;
        }
    } else {
        idx.resize(nv);
        for (size_t i = 0; i < nv; ++i) idx[i] = (uint32_t)i;
    }
    auto tri = [&](uint32_t a, uint32_t b, uint32_t c) {
        if (a == b || b == c || a == c) return; // degenerate
        g.corner.insert(g.corner.end(), {(int32_t)a, (int32_t)b, (int32_t)c});
        g.primStart.push_back((int32_t)g.corner.size());
        g.closed.push_back(1);
    };
    auto line = [&](std::initializer_list<uint32_t> l) {
        for (uint32_t v : l) g.corner.push_back((int32_t)v);
        g.primStart.push_back((int32_t)g.corner.size());
        g.closed.push_back(0);
    };
    switch (cp.type) {
        case cgltf_primitive_type_triangles:
            for (size_t i = 0; i + 2 < idx.size(); i += 3) tri(idx[i], idx[i + 1], idx[i + 2]);
            break;
        case cgltf_primitive_type_triangle_strip:
            for (size_t i = 0; i + 2 < idx.size(); ++i) {
                if (i % 2 == 0) tri(idx[i], idx[i + 1], idx[i + 2]);
                else tri(idx[i + 1], idx[i], idx[i + 2]);
            }
            break;
        case cgltf_primitive_type_triangle_fan:
            for (size_t i = 1; i + 1 < idx.size(); ++i) tri(idx[0], idx[i], idx[i + 1]);
            break;
        case cgltf_primitive_type_lines:
            for (size_t i = 0; i + 1 < idx.size(); i += 2) line({idx[i], idx[i + 1]});
            break;
        case cgltf_primitive_type_line_strip:
        case cgltf_primitive_type_line_loop:
            if (idx.size() >= 2) {
                for (uint32_t v : idx) g.corner.push_back((int32_t)v);
                if (cp.type == cgltf_primitive_type_line_loop) g.corner.push_back((int32_t)idx[0]);
                g.primStart.push_back((int32_t)g.corner.size());
                g.closed.push_back(0);
            }
            break;
        default: // points: vertices only
            break;
    }
}

} // namespace

std::shared_ptr<ParsedFile> readGltf(const char* data, size_t size, const std::string& path) {
    cgltf_options opts{};
    cgltf_data* raw = nullptr;
    cgltf_result r = cgltf_parse(&opts, data, size, &raw);
    std::unique_ptr<cgltf_data, DataDeleter> d(raw);
    if (r != cgltf_result_success) throw ImportError(std::string("cannot parse glTF: ") + resultText(r));
    for (size_t i = 0; i < d->extensions_required_count; ++i) {
        const std::string ext = d->extensions_required[i] ? d->extensions_required[i] : "";
        if (ext == "KHR_mesh_quantization" || ext == "KHR_materials_unlit" || ext == "KHR_texture_transform") continue;
        throw ImportError("the glTF requires extension '" + ext + "', which is not supported; re-export it without that extension (for example without Draco or meshopt compression)");
    }
    for (size_t i = 0; i < d->buffers_count; ++i) {
        const cgltf_buffer& b = d->buffers[i];
        if (b.size > kMaxFileBytes) throw ImportError("glTF buffer " + std::to_string(i) + " declares " + std::to_string(b.size) + " bytes, above the 2 GiB limit");
        if (!b.uri) continue;
        checkUri(b.uri);
        if (std::strncmp(b.uri, "data:", 5) == 0) {
            const char* comma = std::strchr(b.uri, ',');
            const size_t payload = comma ? std::strlen(comma + 1) : 0;
            if (b.size > payload / 4 * 3 + 3) throw ImportError("glTF buffer " + std::to_string(i) + " declares more bytes than its data URI holds: the file is truncated or corrupt");
        }
    }
    // Hierarchy depth in O(nodes) before anything walks it per node (cgltf_validate's cycle check is
    // O(depth) per node): rejects cycles and hierarchies deeper than kMaxDepth levels.
    {
        constexpr int kMaxDepth = 1000;
        std::vector<int> depth(d->nodes_count, -1); // -1 unknown, -2 on the current walk
        std::vector<size_t> chain;
        for (size_t i = 0; i < d->nodes_count; ++i) {
            chain.clear();
            const cgltf_node* n = &d->nodes[i];
            int base = 0;
            while (n) {
                const size_t ni = (size_t)(n - d->nodes);
                if (depth[ni] >= 0) { base = depth[ni] + 1; break; }
                if (depth[ni] == -2) throw ImportError("the glTF node hierarchy has a cycle");
                depth[ni] = -2;
                chain.push_back(ni);
                if (chain.size() > (size_t)kMaxDepth + 1) throw ImportError("the glTF node hierarchy is deeper than 1000 levels");
                n = n->parent;
            }
            for (size_t k = chain.size(); k-- > 0;) {
                depth[chain[k]] = base + (int)(chain.size() - 1 - k);
                if (depth[chain[k]] > kMaxDepth) throw ImportError("the glTF node hierarchy is deeper than 1000 levels");
            }
        }
    }
    r = cgltf_load_buffers(&opts, d.get(), path.c_str());
    if (r != cgltf_result_success) throw ImportError(std::string("cannot load glTF buffers: ") + resultText(r) + " (buffers must be next to the .gltf file)");
    // Only buffers whose bytes were actually loaded (external file, data URI or GLB BIN chunk) count.
    uint64_t bufferBytes = 0;
    for (size_t i = 0; i < d->buffers_count; ++i)
        if (d->buffers[i].data) bufferBytes += d->buffers[i].size;
    tlBudget = DecodeBudget{};
    tlBudget.implicitLeft = std::max<uint64_t>(1u << 20, bufferBytes);
    r = cgltf_validate(d.get());
    if (r != cgltf_result_success) throw ImportError(std::string("the glTF file is invalid: ") + resultText(r) + " (an accessor or buffer view is out of range)");

    auto f = std::make_shared<ParsedGltf>();
    f->format = "gltf";
    auto nodeIndex = [&](const cgltf_node* n) { return n ? (int)(n - d->nodes) : -1; };
    for (size_t i = 0; i < d->materials_count; ++i)
        f->materials.push_back(d->materials[i].name ? d->materials[i].name : "material" + std::to_string(i));
    for (size_t i = 0; i < d->nodes_count; ++i) {
        const cgltf_node& cn = d->nodes[i];
        GNode n;
        n.name = cn.name ? cn.name : "";
        n.parent = nodeIndex(cn.parent);
        if (cn.has_translation) n.t = Vec3(cn.translation[0], cn.translation[1], cn.translation[2]);
        if (cn.has_rotation) n.r = Quat{cn.rotation[0], cn.rotation[1], cn.rotation[2], cn.rotation[3]};
        if (cn.has_scale) n.s = Vec3(cn.scale[0], cn.scale[1], cn.scale[2]);
        if (cn.has_matrix) { n.hasMatrix = true; for (int k = 0; k < 16; ++k) n.matrix.m[k] = cn.matrix[k]; }
        n.mesh = cn.mesh ? (int)(cn.mesh - d->meshes) : -1;
        n.skin = cn.skin ? (int)(cn.skin - d->skins) : -1;
        n.weights.assign(cn.weights, cn.weights + cn.weights_count);
        f->nodes.push_back(std::move(n));
    }
    // Instances: scene traversal order (scene, else scene 0, else every root node). The hierarchy is a
    // forest (checked above), so each node is visited at most once even when a scene lists a root twice.
    const cgltf_scene* scene = d->scene ? d->scene : d->scenes_count ? &d->scenes[0] : nullptr;
    std::vector<size_t> meshVerts(d->meshes_count, 0);
    for (size_t i = 0; i < d->meshes_count; ++i)
        for (size_t p = 0; p < d->meshes[i].primitives_count; ++p) {
            const cgltf_primitive& cp = d->meshes[i].primitives[p];
            for (size_t a = 0; a < cp.attributes_count; ++a)
                if (cp.attributes[a].type == cgltf_attribute_type_position && cp.attributes[a].index == 0 && cp.attributes[a].data) {
                    meshVerts[i] += cp.attributes[a].data->count;
                    break;
                }
        }
    {
        uint64_t totalVerts = 0;
        std::vector<uint8_t> visited(d->nodes_count, 0);
        std::vector<const cgltf_node*> stack;
        auto visitRoot = [&](const cgltf_node* root) {
            stack.assign(1, root);
            while (!stack.empty()) {
                const cgltf_node* n = stack.back();
                stack.pop_back();
                const int ni = nodeIndex(n);
                if (visited[(size_t)ni]) continue;
                visited[(size_t)ni] = 1;
                if (f->nodes[(size_t)ni].mesh >= 0) {
                    f->instances.push_back(ni);
                    totalVerts += meshVerts[(size_t)f->nodes[(size_t)ni].mesh];
                    if (totalVerts > kMaxPoints) throw ImportError("the glTF scene instantiates more than 50,000,000 vertices, above the import limit");
                }
                for (size_t c = n->children_count; c-- > 0;) stack.push_back(n->children[c]); // keep child order
            }
        };
        if (scene) {
            for (size_t i = 0; i < scene->nodes_count; ++i) visitRoot(scene->nodes[i]);
        } else {
            for (size_t i = 0; i < d->nodes_count; ++i)
                if (!d->nodes[i].parent) visitRoot(&d->nodes[i]);
        }
    }
    // Meshes: only those the scene instantiates are decoded (others stay empty).
    std::vector<uint8_t> meshUsed(d->meshes_count, 0);
    for (int ni : f->instances) meshUsed[(size_t)f->nodes[(size_t)ni].mesh] = 1;
    for (size_t i = 0; i < d->meshes_count; ++i) {
        const cgltf_mesh& cm = d->meshes[i];
        GMesh m;
        m.name = cm.name ? cm.name : "";
        m.weights.assign(cm.weights, cm.weights + cm.weights_count);
        if (meshUsed[i])
            for (size_t p = 0; p < cm.primitives_count; ++p) {
                GPrim g;
                readPrimitive(cm.primitives[p], d.get(), g);
                m.vertexCount += g.P.size();
                m.prims.push_back(std::move(g));
            }
        f->meshes.push_back(std::move(m));
    }
    for (size_t i = 0; i < d->skins_count; ++i) {
        const cgltf_skin& cs = d->skins[i];
        GSkin s;
        for (size_t j = 0; j < cs.joints_count; ++j) s.joints.push_back(nodeIndex(cs.joints[j]));
        std::vector<float> ibm = readFloats(cs.inverse_bind_matrices, 16);
        s.ibm.resize(cs.joints_count);
        for (size_t j = 0; j < cs.joints_count && (j + 1) * 16 <= ibm.size(); ++j)
            for (int k = 0; k < 16; ++k) s.ibm[j].m[k] = ibm[j * 16 + (size_t)k];
        f->skins.push_back(std::move(s));
    }
    // Validate joint indices against the skins that use the meshes.
    for (const GNode& n : f->nodes) {
        if (n.mesh < 0 || n.skin < 0) continue;
        for (const GPrim& p : f->meshes[(size_t)n.mesh].prims)
            for (const auto& j : p.joints)
                for (int c = 0; c < 4; ++c)
                    if (j[c] >= f->skins[(size_t)n.skin].joints.size()) throw ImportError("glTF JOINTS_0 references joint " + std::to_string(j[c]) + " outside the skin");
    }
    // Animations.
    for (size_t a = 0; a < d->animations_count; ++a) {
        const cgltf_animation& ca = d->animations[a];
        GAnim ga;
        double t0 = 1e300, t1 = -1e300;
        for (size_t c = 0; c < ca.channels_count; ++c) {
            const cgltf_animation_channel& ch = ca.channels[c];
            if (!ch.target_node || !ch.sampler || !ch.sampler->input || !ch.sampler->output) continue;
            GChannel g;
            g.node = nodeIndex(ch.target_node);
            switch (ch.target_path) {
                case cgltf_animation_path_type_translation: g.path = Path::T; g.comps = 3; break;
                case cgltf_animation_path_type_rotation: g.path = Path::R; g.comps = 4; break;
                case cgltf_animation_path_type_scale: g.path = Path::S; g.comps = 3; break;
                case cgltf_animation_path_type_weights: g.path = Path::W; g.comps = 0; break;
                default: continue;
            }
            g.interp = ch.sampler->interpolation == cgltf_interpolation_type_step ? Interp::Step
                       : ch.sampler->interpolation == cgltf_interpolation_type_cubic_spline ? Interp::Cubic
                                                                                           : Interp::Linear;
            g.times = readFloats(ch.sampler->input, 1);
            if (g.times.empty()) continue;
            for (size_t k = 1; k < g.times.size(); ++k)
                if (g.times[k] < g.times[k - 1]) throw ImportError("glTF animation '" + std::string(ca.name ? ca.name : "") + "' has decreasing key times");
            const size_t outComps = cgltf_num_components(ch.sampler->output->type);
            g.values = readFloats(ch.sampler->output, outComps);
            const size_t per = g.interp == Interp::Cubic ? 3 : 1;
            if (g.path == Path::W) {
                if (outComps != 1) throw ImportError("glTF morph weight animation must use scalar outputs");
                g.comps = (int)(g.values.size() / (g.times.size() * per));
                if (g.comps <= 0) continue;
            } else if ((int)outComps != g.comps) throw ImportError("glTF animation output has the wrong number of components");
            if (g.values.size() != g.times.size() * per * (size_t)g.comps) throw ImportError("glTF animation output count does not match its key count");
            t0 = std::min(t0, (double)g.times.front());
            t1 = std::max(t1, (double)g.times.back());
            ga.channels.push_back(std::move(g));
        }
        if (ga.channels.empty()) continue;
        ClipInfo ci;
        ci.name = ca.name ? ca.name : "animation" + std::to_string(a);
        ci.start = t0;
        ci.end = t1;
        f->anims.push_back(std::move(ga));
        f->clips.push_back(ci);
    }
    f->rest = f->evaluateAt(f->anims.empty() ? -1 : 0, f->clips.empty() ? 0.0 : f->clips[0].start);
    f->bytes = f->rest.memoryUsage() * 2;
    return f;
}

} // namespace vfx::meshio

// Mesh writers: glTF 2.0 binary (GLB), ASCII FBX 7.4 and Wavefront OBJ.
// Spec: docs/spec/10-export-ue5.md REQ-EXPORT-001..003; conventions: docs/research/ue5-formats.md §5.
#include "export/export.h"

#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <sstream>
#include <unordered_map>

namespace vfx {
namespace {

// A float attribute looked up per polygon corner (vertex class preferred over point class).
struct CornerAttr {
    const Attribute* a = nullptr;
    bool vertex = false;
    explicit operator bool() const { return a != nullptr; }
    Vec4 get(size_t vtx, size_t pt) const { return a->getVec4(vertex ? vtx : pt); }
};

CornerAttr findCorner(const Geometry& g, std::string_view name) {
    AttribOwner o = AttribOwner::Point;
    const Attribute* a = g.findPointOrVertex(name, &o, true);
    if (!a || a->type != AttribType::Float || a->size() == 0) return {};
    return {a, o == AttribOwner::Vertex};
}

// Returns the geometry to read normals from: the input itself when it has N (or normals are not
// wanted), otherwise a copy with computed point normals kept alive by `holder`.
const Geometry& withNormals(const Geometry& geo, bool compute, std::unique_ptr<Geometry>& holder) {
    if (!compute || findCorner(geo, "N") || geo.triangleCount() == 0) return geo;
    holder = std::make_unique<Geometry>(geo);
    holder->computePointNormals();
    return *holder;
}

Vec3 unitNormal(Vec4 n) {
    Vec3 v = normalize(n.xyz());
    return length2(v) > 0.5f ? v : Vec3(0, 1, 0);
}

// Linear vertex colour: Cd (rgb, default white) and Alpha (default 1, or Cd.w for vec4 Cd).
Vec4 cornerColor(const CornerAttr& cd, const CornerAttr& alpha, size_t vtx, size_t pt) {
    Vec4 c(1, 1, 1, 1);
    if (cd) {
        Vec4 v = cd.get(vtx, pt);
        c.x = v.x;
        c.y = cd.a->tupleSize > 1 ? v.y : v.x;
        c.z = cd.a->tupleSize > 2 ? v.z : v.x;
        if (cd.a->tupleSize > 3) c.w = v.w;
    }
    if (alpha) c.w = alpha.get(vtx, pt).x;
    return c;
}

std::string num(double v) {
    if (v == 0) v = 0; // no "-0"
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.9g", v);
    return buf;
}

// Writes `a: v0,v1,...` wrapped every `perLine` values (the layout the FBX SDK itself writes).
template <class T, class Fmt> void fbxArray(std::ostringstream& o, const char* indent, const char* key, const std::vector<T>& v, Fmt fmt) {
    o << indent << key << ": *" << v.size() << " {\n" << indent << "\ta: ";
    for (size_t i = 0; i < v.size(); ++i) {
        if (i) o << ',';
        if (i && i % 24 == 0) o << '\n' << indent << '\t';
        o << fmt(v[i]);
    }
    o << '\n' << indent << "}\n";
}

void appendBytes(std::vector<uint8_t>& out, const void* p, size_t n) {
    const auto* b = static_cast<const uint8_t*>(p);
    out.insert(out.end(), b, b + n);
}
void appendU32(std::vector<uint8_t>& out, uint32_t v) {
    uint8_t b[4] = {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24)};
    appendBytes(out, b, 4);
}

} // namespace

// ---------------------------------------------------------------- GLB

std::vector<uint8_t> encodeGlb(const Geometry& input, const MeshWriteOptions& opt) {
    std::unique_ptr<Geometry> holder;
    const Geometry& geo = withNormals(input, opt.computeNormals, holder);
    const CornerAttr N = findCorner(geo, "N");
    const CornerAttr uv0 = findCorner(geo, "uv");
    const CornerAttr uv1 = opt.uv2Attribute.empty() ? CornerAttr{} : findCorner(geo, opt.uv2Attribute);
    const CornerAttr cd = opt.vertexColors ? findCorner(geo, "Cd") : CornerAttr{};
    const CornerAttr alpha = opt.vertexColors ? findCorner(geo, "Alpha") : CornerAttr{};
    const bool hasColor = cd || alpha;

    std::vector<int32_t> triVerts;
    geo.triangleVertices(triVerts);

    // Split glTF vertices: one per distinct (point, vertex-class attribute values) combination, in
    // order of first use (deterministic). Without vertex-class attributes this is one per used point.
    std::vector<const CornerAttr*> vertexClass;
    for (const CornerAttr* c : {&N, &uv0, &uv1, &cd, &alpha})
        if (*c && c->vertex) vertexClass.push_back(c);

    std::vector<Vec3> pos, nrm;
    std::vector<Vec2> t0, t1;
    std::vector<Vec4> col;
    std::vector<uint32_t> indices;
    indices.reserve(triVerts.size());
    std::vector<int64_t> pointToOut(geo.pointCount(), -1);
    std::map<std::vector<uint32_t>, uint32_t> keyToOut;
    std::vector<int64_t> cornerToOut(geo.vertexCount(), -1);

    auto emit = [&](size_t vtx, size_t pt) {
        pos.push_back(geo.P(pt));
        if (N) nrm.push_back(unitNormal(N.get(vtx, pt)));
        if (uv0) { Vec4 t = uv0.get(vtx, pt); t0.push_back(Vec2(t.x, t.y)); } // glTF UV origin is top-left, like ours
        if (uv1) { Vec4 t = uv1.get(vtx, pt); t1.push_back(Vec2(t.x, t.y)); }
        if (hasColor) col.push_back(cornerColor(cd, alpha, vtx, pt));
        return (uint32_t)(pos.size() - 1);
    };

    for (int32_t vtx : triVerts) {
        if (cornerToOut[vtx] >= 0) { indices.push_back((uint32_t)cornerToOut[vtx]); continue; }
        const size_t pt = (size_t)geo.vertexPoint[vtx];
        uint32_t out;
        if (vertexClass.empty()) {
            if (pointToOut[pt] < 0) pointToOut[pt] = emit(vtx, pt);
            out = (uint32_t)pointToOut[pt];
        } else {
            std::vector<uint32_t> key{(uint32_t)pt};
            for (const CornerAttr* c : vertexClass) {
                const float* f = &c->a->f[(size_t)vtx * c->a->tupleSize];
                for (int k = 0; k < c->a->tupleSize; ++k) {
                    uint32_t bits;
                    std::memcpy(&bits, &f[k], 4);
                    key.push_back(bits);
                }
            }
            auto it = keyToOut.find(key);
            if (it == keyToOut.end()) it = keyToOut.emplace(std::move(key), emit(vtx, pt)).first;
            out = it->second;
        }
        cornerToOut[vtx] = out;
        indices.push_back(out);
    }

    // ---- binary buffer: one tightly packed bufferView per attribute, then the indices.
    std::vector<uint8_t> bin;
    json bufferViews = json::array(), accessors = json::array(), attributes = json::object();
    auto addView = [&](const void* data, size_t bytes, int target) {
        const size_t offset = bin.size();
        appendBytes(bin, data, bytes);
        while (bin.size() % 4) bin.push_back(0);
        json v = json::object();
        v["buffer"] = 0;
        v["byteOffset"] = offset;
        v["byteLength"] = bytes;
        v["target"] = target;
        bufferViews.push_back(v);
        return (int)bufferViews.size() - 1;
    };
    auto addAccessor = [&](int view, int componentType, size_t count, const char* type) {
        json a = json::object();
        a["bufferView"] = view;
        a["componentType"] = componentType;
        a["count"] = count;
        a["type"] = type;
        accessors.push_back(a);
        return (int)accessors.size() - 1;
    };
    constexpr int kFloat = 5126, kUint = 5125, kArray = 34962, kElements = 34963;

    json gltf = json::object();
    json asset = json::object();
    asset["version"] = "2.0";
    asset["generator"] = "VFXTool";
    gltf["asset"] = asset;
    gltf["scene"] = 0;
    json scene = json::object();
    scene["nodes"] = json::array();

    if (!indices.empty()) {
        Vec3 mn(1e30f), mx(-1e30f);
        for (const Vec3& p : pos) { mn = vmin(mn, p); mx = vmax(mx, p); }
        int acc = addAccessor(addView(pos.data(), pos.size() * 12, kArray), kFloat, pos.size(), "VEC3");
        accessors[acc]["min"] = json::array({mn.x, mn.y, mn.z});
        accessors[acc]["max"] = json::array({mx.x, mx.y, mx.z});
        attributes["POSITION"] = acc;
        if (N) attributes["NORMAL"] = addAccessor(addView(nrm.data(), nrm.size() * 12, kArray), kFloat, nrm.size(), "VEC3");
        if (uv0) attributes["TEXCOORD_0"] = addAccessor(addView(t0.data(), t0.size() * 8, kArray), kFloat, t0.size(), "VEC2");
        if (uv1) attributes["TEXCOORD_1"] = addAccessor(addView(t1.data(), t1.size() * 8, kArray), kFloat, t1.size(), "VEC2");
        if (hasColor) attributes["COLOR_0"] = addAccessor(addView(col.data(), col.size() * 16, kArray), kFloat, col.size(), "VEC4");
        const int idx = addAccessor(addView(indices.data(), indices.size() * 4, kElements), kUint, indices.size(), "SCALAR");

        json prim = json::object();
        prim["attributes"] = attributes;
        prim["indices"] = idx;
        prim["mode"] = 4; // TRIANGLES
        json mesh = json::object();
        mesh["name"] = opt.name;
        mesh["primitives"] = json::array({prim});
        gltf["meshes"] = json::array({mesh});
        json node = json::object();
        node["name"] = opt.name;
        node["mesh"] = 0;
        gltf["nodes"] = json::array({node});
        scene["nodes"].push_back(0);
    }
    gltf["scenes"] = json::array({scene});
    if (!bin.empty()) {
        gltf["accessors"] = accessors;
        gltf["bufferViews"] = bufferViews;
        json buffer = json::object();
        buffer["byteLength"] = bin.size();
        gltf["buffers"] = json::array({buffer});
    }

    // ---- container: 12-byte header, JSON chunk (space padded), BIN chunk (zero padded).
    std::string js = gltf.dump();
    while (js.size() % 4) js += ' ';
    std::vector<uint8_t> out;
    const size_t total = 12 + 8 + js.size() + (bin.empty() ? 0 : 8 + bin.size());
    appendU32(out, 0x46546C67u); // "glTF"
    appendU32(out, 2);
    appendU32(out, (uint32_t)total);
    appendU32(out, (uint32_t)js.size());
    appendU32(out, 0x4E4F534Au); // "JSON"
    appendBytes(out, js.data(), js.size());
    if (!bin.empty()) {
        appendU32(out, (uint32_t)bin.size());
        appendU32(out, 0x004E4942u); // "BIN\0"
        appendBytes(out, bin.data(), bin.size());
    }
    return out;
}

// ---------------------------------------------------------------- FBX (ASCII 7.4)

namespace {
// Internal (x, y, z) metres -> FBX file space (Z-up, right-handed, -Y front, cm): (U.x, -U.y, U.z).
Vec3 toFbxPosition(Vec3 p) { Vec3 u = toUnrealPosition(p); return {u.x, -u.y, u.z}; }
Vec3 toFbxDirection(Vec3 d) { Vec3 u = toUnrealDirection(d); return {u.x, -u.y, u.z}; }
} // namespace

std::string encodeFbxAscii(const Geometry& input, const MeshWriteOptions& opt) {
    std::unique_ptr<Geometry> holder;
    const Geometry& geo = withNormals(input, opt.computeNormals, holder);
    const CornerAttr N = findCorner(geo, "N");
    const CornerAttr uv0 = findCorner(geo, "uv");
    const CornerAttr uv1 = opt.uv2Attribute.empty() ? CornerAttr{} : findCorner(geo, opt.uv2Attribute);
    const CornerAttr cd = opt.vertexColors ? findCorner(geo, "Cd") : CornerAttr{};
    const CornerAttr alpha = opt.vertexColors ? findCorner(geo, "Alpha") : CornerAttr{};

    std::vector<double> verts;
    verts.reserve(geo.pointCount() * 3);
    for (size_t i = 0; i < geo.pointCount(); ++i) {
        Vec3 p = toFbxPosition(geo.P(i));
        verts.insert(verts.end(), {p.x, p.y, p.z});
    }
    // Polygons (closed, >= 3 corners) keep their original corner order: the axis change is a proper
    // rotation, so counter-clockwise winding is preserved.
    std::vector<int64_t> polyIndex;
    std::vector<double> normals, uvA, uvB, colors;
    for (size_t r = 0; r < geo.primCount(); ++r) {
        if (!geo.primClosed[r] || geo.primVertexCount(r) < 3) continue;
        const int s = geo.primVertexStart(r), c = geo.primVertexCount(r);
        for (int k = 0; k < c; ++k) {
            const size_t vtx = (size_t)(s + k), pt = (size_t)geo.vertexPoint[vtx];
            polyIndex.push_back(k == c - 1 ? -(int64_t)pt - 1 : (int64_t)pt);
            if (N) { Vec3 n = toFbxDirection(unitNormal(N.get(vtx, pt))); normals.insert(normals.end(), {n.x, n.y, n.z}); }
            if (uv0) { Vec4 t = uv0.get(vtx, pt); uvA.insert(uvA.end(), {t.x, 1.0 - t.y}); }
            if (uv1) { Vec4 t = uv1.get(vtx, pt); uvB.insert(uvB.end(), {t.x, 1.0 - t.y}); }
            if (cd || alpha) {
                // UE truncates 255*c when it quantises FBX colours; write bin centres so it gets round(255*c).
                Vec4 col = cornerColor(cd, alpha, vtx, pt);
                for (int ch = 0; ch < 4; ++ch) colors.push_back((std::round(saturate(col[ch]) * 255.0f) + 0.5) / 255.0);
            }
        }
    }

    const std::string name = opt.name.empty() ? "Mesh" : opt.name;
    auto dfmt = [](double v) { return num(v); };
    auto ifmt = [](int64_t v) { return std::to_string(v); };
    std::ostringstream o;
    o << "; FBX 7.4.0 project file\n"
         "; Written by VFXTool (Unreal convention: Z-up, right-handed, -Y front, centimetres)\n"
         "; ----------------------------------------------------\n\n";
    o << "FBXHeaderExtension:  {\n"
         "\tFBXHeaderVersion: 1003\n"
         "\tFBXVersion: 7400\n"
         "\tCreator: \"VFXTool\"\n"
         "}\n";
    o << "GlobalSettings:  {\n"
         "\tVersion: 1000\n"
         "\tProperties70:  {\n"
         "\t\tP: \"UpAxis\", \"int\", \"Integer\", \"\",2\n"
         "\t\tP: \"UpAxisSign\", \"int\", \"Integer\", \"\",1\n"
         "\t\tP: \"FrontAxis\", \"int\", \"Integer\", \"\",1\n"
         "\t\tP: \"FrontAxisSign\", \"int\", \"Integer\", \"\",-1\n"
         "\t\tP: \"CoordAxis\", \"int\", \"Integer\", \"\",0\n"
         "\t\tP: \"CoordAxisSign\", \"int\", \"Integer\", \"\",1\n"
         "\t\tP: \"OriginalUpAxis\", \"int\", \"Integer\", \"\",2\n"
         "\t\tP: \"OriginalUpAxisSign\", \"int\", \"Integer\", \"\",1\n"
         "\t\tP: \"UnitScaleFactor\", \"double\", \"Number\", \"\",1\n"
         "\t\tP: \"OriginalUnitScaleFactor\", \"double\", \"Number\", \"\",1\n"
         "\t}\n"
         "}\n";
    o << "Definitions:  {\n"
         "\tVersion: 100\n"
         "\tCount: 4\n"
         "\tObjectType: \"GlobalSettings\" {\n\t\tCount: 1\n\t}\n"
         "\tObjectType: \"Model\" {\n\t\tCount: 1\n\t}\n"
         "\tObjectType: \"Geometry\" {\n\t\tCount: 1\n\t}\n"
         "\tObjectType: \"Material\" {\n\t\tCount: 1\n\t}\n"
         "}\n";
    o << "Objects:  {\n";
    o << "\tGeometry: 1000000, \"Geometry::" << name << "\", \"Mesh\" {\n";
    fbxArray(o, "\t\t", "Vertices", verts, dfmt);
    fbxArray(o, "\t\t", "PolygonVertexIndex", polyIndex, ifmt);
    o << "\t\tGeometryVersion: 124\n";
    auto layerElement = [&](const char* type, int index, const char* layerName, const char* key, const std::vector<double>& data) {
        o << "\t\t" << type << ": " << index << " {\n"
          << "\t\t\tVersion: 101\n"
          << "\t\t\tName: \"" << layerName << "\"\n"
          << "\t\t\tMappingInformationType: \"ByPolygonVertex\"\n"
          << "\t\t\tReferenceInformationType: \"Direct\"\n";
        fbxArray(o, "\t\t\t", key, data, dfmt);
        o << "\t\t}\n";
    };
    if (N) layerElement("LayerElementNormal", 0, "", "Normals", normals);
    if (!colors.empty()) layerElement("LayerElementColor", 0, "Col", "Colors", colors);
    if (uv0) layerElement("LayerElementUV", 0, "UVMap", "UV", uvA);
    if (uv1) layerElement("LayerElementUV", uv0 ? 1 : 0, opt.uv2Attribute.c_str(), "UV", uvB);
    // Smoothing groups: the shading comes from the explicit normals above, but UE's FBX importer
    // warns (and, in a commandlet, crashes opening the message log) when the element is missing.
    {
        std::vector<int64_t> smoothing;
        for (int64_t idx : polyIndex)
            if (idx < 0) smoothing.push_back(1);
        o << "\t\tLayerElementSmoothing: 0 {\n"
             "\t\t\tVersion: 102\n"
             "\t\t\tName: \"\"\n"
             "\t\t\tMappingInformationType: \"ByPolygon\"\n"
             "\t\t\tReferenceInformationType: \"Direct\"\n";
        fbxArray(o, "\t\t\t", "Smoothing", smoothing, ifmt);
        o << "\t\t}\n";
    }
    o << "\t\tLayerElementMaterial: 0 {\n"
         "\t\t\tVersion: 101\n"
         "\t\t\tName: \"\"\n"
         "\t\t\tMappingInformationType: \"AllSame\"\n"
         "\t\t\tReferenceInformationType: \"IndexToDirect\"\n"
         "\t\t\tMaterials: *1 {\n\t\t\t\ta: 0\n\t\t\t}\n"
         "\t\t}\n";
    // Layer 0 holds normals, colours, the first UV set and the material; layer 1 the second UV set.
    o << "\t\tLayer: 0 {\n\t\t\tVersion: 100\n";
    auto layerRef = [&](const char* type, int typedIndex) {
        o << "\t\t\tLayerElement:  {\n\t\t\t\tType: \"" << type << "\"\n\t\t\t\tTypedIndex: " << typedIndex << "\n\t\t\t}\n";
    };
    if (N) layerRef("LayerElementNormal", 0);
    if (!colors.empty()) layerRef("LayerElementColor", 0);
    layerRef("LayerElementSmoothing", 0);
    layerRef("LayerElementMaterial", 0);
    if (uv0 || uv1) layerRef("LayerElementUV", 0);
    o << "\t\t}\n";
    if (uv0 && uv1) {
        o << "\t\tLayer: 1 {\n\t\t\tVersion: 100\n";
        layerRef("LayerElementUV", 1);
        o << "\t\t}\n";
    }
    o << "\t}\n";
    o << "\tModel: 2000000, \"Model::" << name << "\", \"Mesh\" {\n"
         "\t\tVersion: 232\n"
         "\t\tProperties70:  {\n"
         "\t\t\tP: \"DefaultAttributeIndex\", \"int\", \"Integer\", \"\",0\n"
         "\t\t\tP: \"Lcl Translation\", \"Lcl Translation\", \"\", \"A\",0,0,0\n"
         "\t\t\tP: \"Lcl Rotation\", \"Lcl Rotation\", \"\", \"A\",0,0,0\n"
         "\t\t\tP: \"Lcl Scaling\", \"Lcl Scaling\", \"\", \"A\",1,1,1\n"
         "\t\t}\n"
         "\t\tShading: T\n"
         "\t\tCulling: \"CullingOff\"\n"
         "\t}\n";
    o << "\tMaterial: 3000000, \"Material::M_" << name << "\", \"\" {\n"
         "\t\tVersion: 102\n"
         "\t\tShadingModel: \"lambert\"\n"
         "\t\tMultiLayer: 0\n"
         "\t\tProperties70:  {\n"
         "\t\t\tP: \"DiffuseColor\", \"Color\", \"\", \"A\",0.8,0.8,0.8\n"
         "\t\t}\n"
         "\t}\n";
    o << "}\n";
    o << "Connections:  {\n"
         "\tC: \"OO\",2000000,0\n"
         "\tC: \"OO\",1000000,2000000\n"
         "\tC: \"OO\",3000000,2000000\n"
         "}\n";
    return o.str();
}

// ---------------------------------------------------------------- OBJ

std::string encodeObj(const Geometry& input, const MeshWriteOptions& opt) {
    std::unique_ptr<Geometry> holder;
    const Geometry& geo = withNormals(input, opt.computeNormals, holder);
    const CornerAttr N = findCorner(geo, "N");
    const CornerAttr uv = findCorner(geo, "uv");

    std::ostringstream o;
    o << "# Wavefront OBJ written by VFXTool (Y-up, metres, V flipped)\n";
    o << "o " << (opt.name.empty() ? "Mesh" : opt.name) << "\n";
    for (size_t i = 0; i < geo.pointCount(); ++i) {
        Vec3 p = geo.P(i);
        o << "v " << num(p.x) << ' ' << num(p.y) << ' ' << num(p.z) << '\n';
    }
    // Texture coordinates and normals are written once per point (point attributes) or once per
    // polygon corner (vertex attributes); the face index tables below follow the same choice.
    auto writeTable = [&](const CornerAttr& a, const char* tag, bool isUv) {
        if (!a) return;
        const size_t n = a.vertex ? geo.vertexCount() : geo.pointCount();
        for (size_t i = 0; i < n; ++i) {
            Vec4 v = a.a->getVec4(i);
            if (isUv) o << tag << ' ' << num(v.x) << ' ' << num(1.0 - v.y) << '\n';
            else { Vec3 d = unitNormal(v); o << tag << ' ' << num(d.x) << ' ' << num(d.y) << ' ' << num(d.z) << '\n'; }
        }
    };
    writeTable(uv, "vt", true);
    writeTable(N, "vn", false);
    for (size_t r = 0; r < geo.primCount(); ++r) {
        const int s = geo.primVertexStart(r), c = geo.primVertexCount(r);
        const bool closed = geo.primClosed[r] != 0;
        if (closed && c < 3) continue;
        if (!closed && c < 2) continue;
        o << (closed ? 'f' : 'l');
        for (int k = 0; k < c; ++k) {
            const size_t vtx = (size_t)(s + k), pt = (size_t)geo.vertexPoint[vtx];
            o << ' ' << pt + 1;
            if (!closed) continue;
            const bool hasT = (bool)uv, hasN = (bool)N;
            if (hasT || hasN) {
                o << '/';
                if (hasT) o << (uv.vertex ? vtx : pt) + 1;
                if (hasN) o << '/' << (N.vertex ? vtx : pt) + 1;
            }
        }
        o << '\n';
    }
    return o.str();
}

} // namespace vfx

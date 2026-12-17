// GLSL shared by the GPU volume renderers: img.rendervolume (src/gpu/gpu_volume.cpp, program "vol.march") and the
// fx.volume scene layers (src/gpu/gpu_scene_volume.cpp). The text was moved here unchanged from gpu_volume.cpp, so
// "vol.march" compiles the same source as before (docs/spec/26-fx-volume.md §4.9).
//
// kVolCommonGLSL: version line, the density sampler (uDen, uBmin, uBmax) and the ray / box intersection.
// kVolLibGLSL: pure helpers. The including shader declares the uniforms they read, with these names:
//   uTemp, uTempBmin, uTempBmax (temperature), uRamp, uRampMin, uRampRange, uRampN (emission ramp table),
//   uBB, uBBK, uBBI, uBBa, uBBb (black-body table), uOct (detail octaves), uMS, uG, uTinted, uInvTint (light model).
// The C++ twins are in src/render/volume_march.h and src/render/volume_render.cpp (volq::), bit for bit where the
// arithmetic allows.
#pragma once

namespace vfx::gpu {

inline constexpr const char* kVolCommonGLSL = R"(#version 410 core
uniform sampler3D uDen;
uniform vec3 uBmin, uBmax;
float denAt(vec3 p) { return texture(uDen, (p - uBmin) / (uBmax - uBmin)).r; }
bool intersectBox(vec3 o, vec3 d, vec3 bmin, vec3 bmax, out float t0, out float t1) {
    t0 = 0.0;
    t1 = 3.0e38;
    for (int a = 0; a < 3; ++a) {
        if (abs(d[a]) < 1e-12) {
            if (o[a] < bmin[a] || o[a] > bmax[a]) return false;
            continue;
        }
        float inv = 1.0 / d[a];
        float ta = (bmin[a] - o[a]) * inv, tb = (bmax[a] - o[a]) * inv;
        if (ta > tb) { float s = ta; ta = tb; tb = s; }
        t0 = max(t0, ta);
        t1 = min(t1, tb);
    }
    return t0 < t1;
}
)";

inline constexpr const char* kVolLibGLSL = R"(vec3 boxUV(vec3 p) { return (p - uBmin) / (uBmax - uBmin); }
float tempAt(vec3 p) {
    // An axis of zero extent samples its first voxel everywhere, like the CPU sampler (cell size 0 -> invCell 0).
    vec3 ext = uTempBmax - uTempBmin;
    bvec3 zeroExt = equal(ext, vec3(0.0));
    vec3 u = mix((p - uTempBmin) / mix(ext, vec3(1.0), zeroExt), 0.5 / vec3(textureSize(uTemp, 0)), zeroExt);
    if (u.x < 0.0 || u.y < 0.0 || u.z < 0.0 || u.x > 1.0 || u.y > 1.0 || u.z > 1.0) return 0.0;
    return texture(uTemp, u).r;
}
vec3 rampAt(float tv) {
    float u = clamp((tv - uRampMin) / uRampRange, 0.0, 1.0);
    return texture(uRamp, (u * (uRampN - 1.0) + 0.5) / uRampN).rgb;
}
vec3 blackbodyAt(float tv) {
    float k = clamp(tv * uBBK, 400.0, 40000.0);
    return texture(uBB, (log2(k) - uBBa) / (uBBb - uBBa)).rgb * (uBBI * tv * tv * tv * tv);
}
uint hash32(uint x) {
    x ^= x >> 16; x *= 0x7feb352du; x ^= x >> 15; x *= 0x846ca68bu; x ^= x >> 16;
    return x;
}
float lattice(int x, int y, int z) {
    uint h = hash32(uint(x) * 0x8da6b343u ^ uint(y) * 0xd8163841u ^ uint(z) * 0xcb1ab31fu);
    return float(h >> 8u) * (1.0 / 16777216.0);
}
float valueNoise(vec3 p) {
    vec3 f = floor(p);
    int ix = int(f.x), iy = int(f.y), iz = int(f.z);
    vec3 t = p - f;
    vec3 u = t * t * t * (t * (t * 6.0 - 15.0) + 10.0);
    float c000 = lattice(ix, iy, iz), c100 = lattice(ix + 1, iy, iz);
    float c010 = lattice(ix, iy + 1, iz), c110 = lattice(ix + 1, iy + 1, iz);
    float c001 = lattice(ix, iy, iz + 1), c101 = lattice(ix + 1, iy, iz + 1);
    float c011 = lattice(ix, iy + 1, iz + 1), c111 = lattice(ix + 1, iy + 1, iz + 1);
    float x00 = c000 + (c100 - c000) * u.x, x10 = c010 + (c110 - c010) * u.x;
    float x01 = c001 + (c101 - c001) * u.x, x11 = c011 + (c111 - c011) * u.x;
    float y0 = x00 + (x10 - x00) * u.y, y1 = x01 + (x11 - x01) * u.y;
    return y0 + (y1 - y0) * u.z;
}
float detailNoise(vec3 p) {
    float sum = 0.0, norm = 0.0, amp = 0.5;
    vec3 q = p;
    for (int o = 0; o < uOct; ++o) {
        sum += amp * valueNoise(q);
        norm += amp;
        q = q * 2.03 + vec3(17.1, 31.7, 47.3);
        amp *= 0.5;
    }
    return sum / norm;
}
float phaseHG(float g, float c) {
    if (g == 0.0) return 1.0;
    float d = 1.0 + g * g - 2.0 * g * c;
    return (1.0 - g * g) / (d * sqrt(d));
}
vec3 lightEval(float Ts, float cosT, bool usePhase) {
    int oct = uMS > 0.0 ? 4 : 1;
    vec3 sum = vec3(0.0);
    float w = 1.0, e = 1.0, gi = usePhase ? uG : 0.0;
    for (int i = 0; i < oct; ++i) {
        float p = phaseHG(gi, cosT);
        if (uTinted != 0) sum += pow(vec3(Ts), e * uInvTint) * (w * p);
        else sum += vec3(i == 0 ? Ts : pow(Ts, e)) * (w * p);
        w = (i == 0 ? uMS : w) * 0.5;
        e *= 0.5;
        gi *= 0.5;
    }
    return sum;
}
)";

} // namespace vfx::gpu

// Flipbook quality options shared by img.flipbook (src/nodes/imgfx) and out.flipbook (src/export): supersampled
// cells, fit-to-content cropping with one rectangle for all frames, edge padding (colour bleeding into transparent
// texels), premultiplied alpha and adaptive (non-uniform) frame timing. Header only; depends on the core alone.
// Spec: docs/spec/07-nodes-image.md REQ-IMG-075, docs/spec/10-export-ue5.md REQ-EXPORT-030..035;
// design: docs/spec/21-quality.md §7.
#pragma once
#include "core/node.h"
#include "core/parallel.h"
#include "nodes/base/flipbook_cells.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <map>
#include <vector>

namespace vfx::flipbook {

// ---- parameters (identical on both nodes)
inline void appendPostParams(std::vector<ParamDef>& ps) {
    ps.push_back(P::Int("supersample", 1).hardRange(1, 8).tip("Cells are made from an input N times larger than the cell (area filtered): render at N x the cell size for clean, alias-free edges. Ignored when cell_width / cell_height are set."));
    ps.push_back(P::Bool("fit_to_content", false).tip("Crop every frame with one rectangle around the visible pixels of all frames (alpha > fit_threshold) so the effect fills the cells; the crop is recorded as content_offset / content_scale."));
    ps.push_back(P::Float("fit_margin", 0.04).hardRange(0, 1).tip("Margin around the content as a fraction of its size."));
    ps.push_back(P::Float("fit_threshold", 0.01).hardRange(0, 1).tip("Alpha above which a pixel counts as content."));
    ps.push_back(P::Bool("edge_padding", false).tip("Fill the colour of transparent texels (alpha <= 1/255) from the nearest visible colour (pull-push) so bilinear filtering and mipmaps show no dark fringes; alpha is unchanged."));
    ps.push_back(P::Bool("premultiply", false).tip("Write premultiplied colour (RGB x A) for premultiplied-alpha / additive materials."));
    ps.push_back(P::Menu("timing", {"uniform", "adaptive"}, 0).tip("uniform: cell i = start + i x step; adaptive: more cells where the image changes fast (explosion starts), fewer where it is slow; the frame of every cell is recorded."));
    ps.push_back(P::Float("timing_strength", 1).hardRange(0, 1).tip("adaptive timing: 0 = uniform, 1 = cells spaced by equal amounts of change."));
}

struct Post {
    int supersample = 1;
    bool fit = false;
    float fitMargin = 0.04f, fitThreshold = 0.01f;
    bool pad = false;
    bool premultiply = false;
    bool adaptive = false;
    float timingStrength = 1;
};

inline Post readPost(const CookContext& ctx) {
    Post p;
    p.supersample = clampT(ctx.i("supersample"), 1, 8);
    p.fit = ctx.b("fit_to_content");
    p.fitMargin = clampT(ctx.f("fit_margin"), 0.0f, 1.0f);
    p.fitThreshold = clampT(ctx.f("fit_threshold"), 0.0f, 1.0f);
    p.pad = ctx.b("edge_padding");
    p.premultiply = ctx.b("premultiply");
    p.adaptive = ctx.menu("timing") == 1;
    p.timingStrength = clampT(ctx.f("timing_strength"), 0.0f, 1.0f);
    return p;
}

// Memoised frame fetch (each source frame is evaluated once per bake).
struct FrameCache {
    std::function<ImagePtr(double)> fetch;
    std::map<double, ImagePtr> frames;
    ImagePtr operator()(double f) {
        auto it = frames.find(f);
        if (it != frames.end()) return it->second;
        ImagePtr img = fetch(f);
        frames[f] = img;
        return img;
    }
};

// ---- fit to content
struct Crop {
    double x0 = 0, y0 = 0, x1 = 0, y1 = 0; // source pixel rectangle (may extend outside the image)
    bool active = false;
    int srcW = 0, srcH = 0;
};

// One crop rectangle (aspect = cw / ch) around the pixels with alpha > threshold in any of `images`.
inline Crop contentCrop(const std::vector<ImagePtr>& images, float threshold, float margin, int cw, int ch) {
    Crop c;
    int x0 = INT32_MAX, y0 = INT32_MAX, x1 = -1, y1 = -1;
    for (const ImagePtr& img : images) {
        if (!img) continue;
        c.srcW = img->width;
        c.srcH = img->height;
        for (int y = 0; y < img->height; ++y)
            for (int x = 0; x < img->width; ++x)
                if (img->px(x, y)[3] > threshold) {
                    x0 = std::min(x0, x); x1 = std::max(x1, x);
                    y0 = std::min(y0, y); y1 = std::max(y1, y);
                }
    }
    if (x1 < 0 || cw <= 0 || ch <= 0) return c; // nothing visible: no crop
    double bw = x1 + 1 - x0, bh = y1 + 1 - y0;
    const double cx = 0.5 * (x0 + x1 + 1), cy = 0.5 * (y0 + y1 + 1);
    const double m = margin * std::max(bw, bh);
    bw += 2 * m;
    bh += 2 * m;
    const double aspect = (double)cw / (double)ch;
    if (bw / bh > aspect) bh = bw / aspect;
    else bw = bh * aspect;
    c.x0 = cx - 0.5 * bw; c.x1 = cx + 0.5 * bw;
    c.y0 = cy - 0.5 * bh; c.y1 = cy + 0.5 * bh;
    c.active = true;
    return c;
}

// Bilinear sample at pixel coordinates (centres at integers); transparent black outside the image.
inline Vec4 sampleBlack(const Image& img, double fx, double fy) {
    const double x = std::floor(fx), y = std::floor(fy);
    const int ix = (int)clampT(x, -2.0, (double)img.width + 1), iy = (int)clampT(y, -2.0, (double)img.height + 1);
    const float tx = (float)(fx - x), ty = (float)(fy - y);
    auto at = [&](int px, int py) { return (px < 0 || py < 0 || px >= img.width || py >= img.height) ? Vec4(0) : img.at(px, py); };
    return lerp(lerp(at(ix, iy), at(ix + 1, iy), tx), lerp(at(ix, iy + 1), at(ix + 1, iy + 1), tx), ty);
}

// The crop rectangle of `src` resampled to cw x ch with an area filter (k x k bilinear samples per cell pixel).
// Filtering is done on premultiplied colour, so transparent (often black) texels do not darken the edges.
inline Image cropResample(const Image& src, const Crop& c, int cw, int ch) {
    Image out(cw, ch);
    const double sx = (c.x1 - c.x0) / cw, sy = (c.y1 - c.y0) / ch;
    const int k = clampT((int)std::ceil(std::max(sx, sy) - 1e-9), 1, 8);
    parallelFor(0, ch, 4, [&](int64_t y0, int64_t y1) {
        for (int y = (int)y0; y < (int)y1; ++y)
            for (int x = 0; x < cw; ++x) {
                Vec3 rgb(0);
                float a = 0;
                Vec3 plain(0);
                for (int j = 0; j < k; ++j)
                    for (int i = 0; i < k; ++i) {
                        const double px = c.x0 + (x + (i + 0.5) / k) * sx - 0.5, py = c.y0 + (y + (j + 0.5) / k) * sy - 0.5;
                        const Vec4 v = sampleBlack(src, px, py);
                        const float w = saturate(v.w);
                        rgb += v.xyz() * w;
                        plain += v.xyz();
                        a += w;
                    }
                const float inv = 1.0f / (float)(k * k);
                // Fully transparent: keep the plain average (alpha 0 images such as pure emission keep their colour).
                const Vec3 col = a > 1e-6f ? rgb / a : plain * inv;
                out.set(x, y, Vec4(col, a * inv));
            }
    });
    return out;
}

// ---- edge padding (pull-push): transparent texels take the alpha-weighted average colour of their
// neighbourhood at the finest pyramid level that has any visible texel.
inline void edgePad(Image& img, float threshold = 1.0f / 255.0f) {
    const int W = img.width, H = img.height;
    if (W <= 0 || H <= 0) return;
    struct Lvl { int w, h; std::vector<Vec4> s; }; // rgb sum and weight in w
    std::vector<Lvl> lv;
    lv.push_back({W, H, std::vector<Vec4>((size_t)W * H)});
    bool any = false;
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) {
            const float* p = img.px(x, y);
            const bool ok = p[3] > threshold && std::isfinite(p[0]) && std::isfinite(p[1]) && std::isfinite(p[2]);
            lv[0].s[(size_t)y * W + x] = ok ? Vec4(p[0], p[1], p[2], 1.0f) : Vec4(0);
            any = any || ok;
        }
    if (!any) return;
    while (lv.back().w > 1 || lv.back().h > 1) {
        const Lvl& f = lv.back();
        Lvl c{(f.w + 1) / 2, (f.h + 1) / 2, {}};
        c.s.assign((size_t)c.w * c.h, Vec4(0));
        for (int y = 0; y < f.h; ++y)
            for (int x = 0; x < f.w; ++x) c.s[(size_t)(y / 2) * c.w + x / 2] += f.s[(size_t)y * f.w + x];
        lv.push_back(std::move(c));
    }
    // Colour per level: own average where it has weight, otherwise the bilinear colour of the parent level.
    std::vector<std::vector<Vec3>> col(lv.size());
    for (int l = (int)lv.size() - 1; l >= 0; --l) {
        const Lvl& L = lv[(size_t)l];
        col[(size_t)l].resize((size_t)L.w * L.h);
        for (int y = 0; y < L.h; ++y)
            for (int x = 0; x < L.w; ++x) {
                const Vec4 s = L.s[(size_t)y * L.w + x];
                Vec3 v;
                if (s.w > 0) v = s.xyz() / s.w;
                else if (l + 1 < (int)lv.size()) {
                    const Lvl& P = lv[(size_t)l + 1];
                    const float px = clampT((x + 0.5f) * 0.5f - 0.5f, 0.0f, (float)(P.w - 1)), py = clampT((y + 0.5f) * 0.5f - 0.5f, 0.0f, (float)(P.h - 1));
                    const int x0 = (int)px, y0 = (int)py, x1 = std::min(x0 + 1, P.w - 1), y1 = std::min(y0 + 1, P.h - 1);
                    const float tx = px - x0, ty = py - y0;
                    const std::vector<Vec3>& pc = col[(size_t)l + 1];
                    v = lerp(lerp(pc[(size_t)y0 * P.w + x0], pc[(size_t)y0 * P.w + x1], tx), lerp(pc[(size_t)y1 * P.w + x0], pc[(size_t)y1 * P.w + x1], tx), ty);
                }
                col[(size_t)l][(size_t)y * L.w + x] = v;
            }
    }
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x)
            if (lv[0].s[(size_t)y * W + x].w == 0) {
                float* p = img.px(x, y);
                const Vec3 v = col[0][(size_t)y * W + x];
                p[0] = v.x; p[1] = v.y; p[2] = v.z;
            }
}

inline void premultiplyAlpha(Image& img) {
    for (size_t i = 0; i < img.pixelCount(); ++i) {
        float* p = &img.data[i * 4];
        const float a = saturate(p[3]);
        p[0] *= a; p[1] *= a; p[2] *= a;
    }
}

// ---- adaptive timing
// Frames of `cells` cells over [start, start + (cells - 1) * step]: spaced so each cell covers an equal amount of
// image change (mean absolute RGBA difference between consecutive source frames), blended with the uniform spacing by
// `strength`. With step >= 1 the frames are whole source frames, strictly increasing; the first and last frames are
// the uniform ones.
template <class Fetch, class Cancel>
std::vector<double> adaptiveFrames(int cells, double start, double step, float strength, Fetch&& fetch, Cancel&& cancelled) {
    std::vector<double> out((size_t)std::max(cells, 0));
    for (int i = 0; i < cells; ++i) out[(size_t)i] = start + i * step;
    if (cells < 3 || strength <= 0) return out;
    const double span = (cells - 1) * step;
    const int K = (int)std::ceil(span - 1e-9);
    if (K < 2) return out;
    // Small greyscale+alpha thumbnails of every whole frame.
    auto thumb = [&](double f) {
        ImagePtr img = fetch(f);
        std::vector<float> t;
        if (!img || img->empty()) return t;
        const int tw = std::min(64, img->width), th = std::min(64, img->height);
        const Image s = (img->width == tw && img->height == th) ? *img : img->resized(tw, th);
        t.resize(s.data.size());
        for (size_t i = 0; i < t.size(); ++i) t[i] = std::isfinite(s.data[i]) ? s.data[i] : 0.0f;
        return t;
    };
    std::vector<double> m((size_t)K, 0.0);
    std::vector<float> prev = thumb(start);
    for (int k = 0; k < K; ++k) {
        if (cancelled()) return out;
        std::vector<float> cur = thumb(start + std::min((double)(k + 1), span));
        double d = 0;
        if (cur.size() == prev.size() && !cur.empty()) {
            for (size_t i = 0; i < cur.size(); ++i) d += std::abs(cur[i] - prev[i]);
            d /= (double)cur.size();
        }
        m[(size_t)k] = d;
        prev.swap(cur);
    }
    double total = 0;
    for (double v : m) total += v;
    if (!(total > 0)) return out;
    const double eps = 0.02 * total / K; // every frame counts a little, so still stretches still get cells
    std::vector<double> cum((size_t)K + 1, 0.0);
    for (int k = 0; k < K; ++k) cum[(size_t)k + 1] = cum[(size_t)k] + m[(size_t)k] + eps;
    const double C = cum[(size_t)K];
    std::vector<double> x((size_t)cells);
    for (int i = 0; i < cells; ++i) {
        const double q = (double)i / (cells - 1) * C;
        int k = 0;
        while (k < K - 1 && cum[(size_t)k + 1] < q) ++k;
        const double seg = cum[(size_t)k + 1] - cum[(size_t)k];
        const double xa = std::min((double)k + (seg > 0 ? (q - cum[(size_t)k]) / seg : 0.0), span);
        x[(size_t)i] = lerp((float)((double)i * step), (float)xa, strength);
    }
    x[0] = 0;
    x[(size_t)cells - 1] = span;
    if (step >= 1.0 && K >= cells - 1) { // whole frames, strictly increasing, inside [0, span]
        for (int i = 0; i < cells; ++i) x[(size_t)i] = std::round(x[(size_t)i]);
        x[(size_t)cells - 1] = std::floor(span + 1e-9);
        for (int i = 1; i < cells; ++i) x[(size_t)i] = std::max(x[(size_t)i], x[(size_t)i - 1] + 1);
        for (int i = cells - 2; i >= 0; --i) x[(size_t)i] = std::min(x[(size_t)i], x[(size_t)i + 1] - 1);
    }
    for (int i = 0; i < cells; ++i) out[(size_t)i] = start + x[(size_t)i];
    return out;
}

// ---- the cells of a flipbook with the quality options
struct Bake {
    std::vector<Image> cells;
    std::vector<double> frames; // source frame of every cell
    Crop crop;                  // crop.active: content_offset / content_scale apply
    int cw = 0, ch = 0;
    int srcW = 0, srcH = 0;
};

// fetch(frame) returns a non-empty image (or fails); cancelled() is polled; fail(msg) must not return.
template <class Fetch, class Cancel, class Fail>
Bake bakeCells(const Post& p, int n, double start, double step, int loopBlend, int cellW, int cellH, Fetch&& fetchRaw,
               Cancel&& cancelled, Fail&& fail) {
    Bake b;
    FrameCache fetch{[&](double f) { return fetchRaw(f); }, {}};
    ImagePtr first = fetch(start);
    b.srcW = first->width;
    b.srcH = first->height;
    const int ss = (cellW > 0 || cellH > 0) ? 1 : p.supersample;
    b.cw = cellW > 0 ? cellW : std::max(1, b.srcW / ss);
    b.ch = cellH > 0 ? cellH : std::max(1, b.srcH / ss);
    b.frames.resize((size_t)n);
    for (int i = 0; i < n; ++i) b.frames[(size_t)i] = start + i * step;
    if (p.adaptive) b.frames = adaptiveFrames(n, start, step, p.timingStrength, fetch, cancelled);
    if (cancelled()) fail("cancelled");
    const int blend = loopBlendCells(loopBlend, n);
    auto preFrame = [&](int i) { return b.frames[(size_t)i] - (double)n * step; };
    if (p.fit) {
        std::vector<ImagePtr> all;
        for (int i = 0; i < n; ++i) {
            if (cancelled()) fail("cancelled");
            all.push_back(fetch(b.frames[(size_t)i]));
            if (i - (n - blend) >= 0) all.push_back(fetch(preFrame(i)));
        }
        b.crop = contentCrop(all, p.fitThreshold, p.fitMargin, b.cw, b.ch);
    }
    const bool resample = b.crop.active || ss > 1;
    Crop full;
    full.x1 = b.srcW;
    full.y1 = b.srcH;
    const Crop& cr = b.crop.active ? b.crop : full;
    auto sized = [&](double f) -> Image {
        ImagePtr img = fetch(f);
        if (img->width != b.srcW || img->height != b.srcH) fail("the input image changes size between frames (" + std::to_string(b.srcW) + "x" + std::to_string(b.srcH) + " at the start, " + std::to_string(img->width) + "x" + std::to_string(img->height) + " at frame " + std::to_string(f) + ")");
        return cropResample(*img, cr, b.cw, b.ch);
    };
    b.cells.reserve((size_t)n);
    for (int i = 0; i < n; ++i) {
        if (cancelled()) fail("cancelled");
        if (!resample) {
            // Same cell as before the quality options (bit-identical for old projects).
            if (!p.adaptive) b.cells.push_back(cell(i, n, start, step, loopBlend, b.cw, b.ch, fetch));
            else {
                const double f = b.frames[(size_t)i];
                Image c = cell(0, 1, f, step, 0, b.cw, b.ch, fetch);
                const int j = i - (n - blend);
                if (j >= 0) {
                    const Image pre = cell(0, 1, preFrame(i), step, 0, b.cw, b.ch, fetch);
                    const float w = loopBlendWeight(j, blend);
                    for (size_t q = 0; q < c.data.size(); ++q) c.data[q] = lerp(c.data[q], pre.data[q], w);
                }
                b.cells.push_back(std::move(c));
            }
        } else {
            Image c = sized(b.frames[(size_t)i]);
            const int j = i - (n - blend);
            if (j >= 0) {
                const Image pre = sized(preFrame(i));
                const float w = loopBlendWeight(j, blend);
                for (size_t q = 0; q < c.data.size(); ++q) c.data[q] = lerp(c.data[q], pre.data[q], w);
            }
            b.cells.push_back(std::move(c));
        }
        // Old frames are not needed again unless fit / adaptive revisit them (bounded memory).
        if (!p.fit && !p.adaptive) fetch.frames.clear();
    }
    return b;
}

// Edge padding / premultiply applied to finished cells (each cell on its own: nothing bleeds between cells).
inline void finishCells(const Post& p, std::vector<Image>& cells) {
    for (Image& c : cells) {
        if (p.pad && !p.premultiply) edgePad(c);
        if (p.premultiply) premultiplyAlpha(c);
    }
}

// Manifest fields describing the options (only the active ones, so old manifests are unchanged).
template <class Json>
void describe(const Post& p, const Bake& b, Json& subUv) {
    if (p.adaptive) {
        subUv["timing"] = "adaptive";
        Json t = Json::array();
        for (double f : b.frames) t.push_back(f);
        subUv["frame_times"] = t;
    }
    if (b.crop.active && b.srcW > 0 && b.srcH > 0) {
        subUv["content_offset"] = Json::array({b.crop.x0 / b.srcW, b.crop.y0 / b.srcH});
        subUv["content_scale"] = Json::array({(b.crop.x1 - b.crop.x0) / b.srcW, (b.crop.y1 - b.crop.y0) / b.srcH});
    }
    if (p.premultiply) subUv["premultiplied"] = true;
    if (p.pad && !p.premultiply) subUv["edge_padding"] = true;
    if (p.supersample > 1 && (b.srcW != b.cw || b.srcH != b.ch)) subUv["supersample"] = p.supersample;
}

} // namespace vfx::flipbook

// img.scatter — random stamp scattering. Spec: docs/spec/07-nodes-image.md (REQ-IMG-034)
#include "core/hash.h"
#include "nodes/img/img_util.h"

namespace vfx {
namespace {

struct Instance {
    float cx, cy;   // centre in pixels
    float size;     // stamp width in pixels
    float c, s;     // cos / sin of the rotation
    float strength; // intensity
    int x0, x1, y0, y1; // pixel bounds (unwrapped, inclusive)
};

void cookScatter(CookContext& ctx) {
    ImagePtr stamp = ctx.image(0);
    auto img = newImage(ctx);
    const int w = img->width, h = img->height;
    const int count = std::clamp(ctx.i("count"), 0, 100000);
    const Vec2 scale = ctx.v2("scale"), rot = ctx.v2("rotation"), inten = ctx.v2("intensity");
    const uint32_t seed = (uint32_t)ctx.i("seed");
    const bool tile = ctx.b("tileable");
    const int blend = ctx.menu("blend"); // add, max, alpha

    std::vector<Instance> inst((size_t)count);
    for (int i = 0; i < count; ++i) {
        Instance& k = inst[(size_t)i];
        const uint32_t id = (uint32_t)i;
        k.cx = rand01(id, seed, 0) * (float)w;
        k.cy = rand01(id, seed, 1) * (float)h;
        k.size = std::clamp(lerp(scale.x, scale.y, rand01(id, seed, 2)), 0.0f, 1.0f) * (float)w;
        const float a = lerp(rot.x, rot.y, rand01(id, seed, 3)) * kDegToRad;
        k.c = std::cos(a);
        k.s = std::sin(a);
        k.strength = lerp(inten.x, inten.y, rand01(id, seed, 4));
        const float r = k.size * 0.7072f + 1.0f; // half diagonal of the stamp square
        k.x0 = (int)std::floor(k.cx - r); k.x1 = (int)std::ceil(k.cx + r);
        k.y0 = (int)std::floor(k.cy - r); k.y1 = (int)std::ceil(k.cy + r);
    }

    // Draws instance k into the rows [b0, b1).
    auto draw = [&](const Instance& k, int64_t b0, int64_t b1) {
        if (k.size <= 0.0f || k.strength == 0.0f) return;
        for (int yy = k.y0; yy <= k.y1; ++yy) {
            const int y = tile ? wrapi(yy, h) : yy;
            if (y < b0 || y >= b1) continue;
            for (int xx = k.x0; xx <= k.x1; ++xx) {
                const int x = tile ? wrapi(xx, w) : xx;
                if (x < 0 || x >= w) continue;
                // Stamp-local UV (0-1) of this pixel centre.
                const float dx = (float)xx + 0.5f - k.cx, dy = (float)yy + 0.5f - k.cy;
                const float su = (k.c * dx + k.s * dy) / k.size + 0.5f, sv = (-k.s * dx + k.c * dy) / k.size + 0.5f;
                if (su < 0 || su > 1 || sv < 0 || sv > 1) continue;
                Vec4 col;
                if (stamp) {
                    const Vec4 t = stamp->sample(su, sv, WrapMode::Clamp, FilterMode::Bilinear);
                    col = Vec4(t.x * t.w, t.y * t.w, t.z * t.w, t.w); // premultiplied
                } else {
                    const float r = length(Vec2(su - 0.5f, sv - 0.5f));
                    const float m = 1.0f - smoothstep(0.0f, 0.5f, r); // soft round dot
                    col = Vec4(m);
                }
                if (col.w <= 0.0f && col.x <= 0.0f && col.y <= 0.0f && col.z <= 0.0f) continue;
                col = col * k.strength;
                float* d = img->px(x, y);
                for (int c = 0; c < 4; ++c) {
                    if (blend == 0) d[c] += col[c];
                    else if (blend == 1) d[c] = std::max(d[c], col[c]);
                    else d[c] = col[c] + d[c] * (1.0f - saturate(col.w));
                }
            }
        }
    };
    // Instances are drawn in batches (so a long cook can be cancelled); within a batch each band of rows visits
    // the instances in index order, so the result is independent of threading.
    constexpr size_t kBatch = 256;
    for (size_t first = 0; first < inst.size(); first += kBatch) {
        if (ctx.cancelled()) ctx.fail("cancelled");
        const size_t last = std::min(inst.size(), first + kBatch);
        parallelFor(0, h, 8, [&](int64_t b0, int64_t b1) {
            for (size_t ki = first; ki < last; ++ki) draw(inst[ki], b0, b1);
        });
    }
    for (size_t i = 3; i < img->data.size(); i += 4) img->data[i] = saturate(img->data[i]);
    ctx.setOutput(img);
}

NodeTypeDef makeScatter() {
    NodeTypeDef d;
    d.name = "img.scatter";
    d.label = "Scatter";
    d.category = "Image/Generate";
    d.description =
        "Scatters copies of a stamp image (a soft dot when nothing is connected) at random positions, sizes, rotations "
        "and intensities. Use it for spark, dust, star-field and bokeh textures; tileable by default.";
    d.inputs = {imageIn("stamp", true)};
    d.outputs = {imageOut()};
    d.params = resolutionParams();
    for (ParamDef p : {
             P::Int("count", 50).hardRange(0, 100000).tip("Number of stamps (0 = black image, at most 100000)."),
             P::Vec2("scale", 0.05, 0.15).range(0, 1).tip("Minimum / maximum stamp width as a fraction of the image width."),
             P::Vec2("rotation", 0, 360).range(-360, 360).tip("Minimum / maximum rotation in degrees."),
             P::Vec2("intensity", 0.5, 1).range(0, 2).tip("Minimum / maximum brightness multiplier of each stamp."),
             P::Menu("blend", {"add", "max", "alpha"}, 1).tip("How overlapping stamps combine: add (accumulate), max (brightest wins), alpha (over)."),
             P::Int("seed", 0).range(0, 1000).tip("Random seed; change it for a different layout."),
             P::Bool("tileable", true).tip("Stamps crossing an edge wrap to the opposite side (seamless)."),
         })
        d.params.push_back(std::move(p));
    d.cook = cookScatter;
    return d;
}
VFX_REGISTER_NODE(makeScatter);

} // namespace
} // namespace vfx

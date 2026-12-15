// img.channelpack / img.shuffle — channel packing and swizzling. Spec: docs/spec/07-nodes-image.md (REQ-IMG-024, 025)
#include "nodes/img/img_util.h"

namespace vfx {
namespace {

constexpr const char* kCh[4] = {"r", "g", "b", "a"};

void cookChannelPack(CookContext& ctx) {
    ImagePtr in[4];
    int w = ctx.i("width"), h = ctx.i("height");
    bool sized = false;
    for (int k = 0; k < 4; ++k) {
        in[k] = ctx.image(k);
        if (in[k] && !sized) { w = in[k]->width; h = in[k]->height; sized = true; } // first connected input
    }
    w = std::clamp(w, 1, imgutil::kMaxImageSize);
    h = std::clamp(h, 1, imgutil::kMaxImageSize);
    int source[4];
    float def[4];
    for (int k = 0; k < 4; ++k) {
        in[k] = matchSize(in[k], w, h);
        source[k] = ctx.menu(std::string(kCh[k]) + "_source");
        def[k] = ctx.f(std::string(kCh[k]) + "_default");
    }
    auto img = std::make_shared<Image>(w, h);
    fillPixels(*img, [&](int x, int y, float, float) {
        Vec4 c;
        for (int k = 0; k < 4; ++k) c[k] = in[k] ? imgutil::sourceValue(in[k]->at(x, y), source[k]) : def[k];
        return c;
    });
    ctx.setOutput(img);
}

NodeTypeDef makeChannelPack() {
    NodeTypeDef d;
    d.name = "img.channelpack";
    d.label = "Channel Pack";
    d.category = "Image/Channel";
    d.description =
        "Packs up to four greyscale images into the R, G, B and A channels of one texture (unconnected channels use a "
        "default value). The standard way to save texture samples in UE VFX materials (e.g. mask / noise / erosion map).";
    d.inputs = {imageIn("r", true), imageIn("g", true), imageIn("b", true), imageIn("a", true)};
    d.outputs = {imageOut()};
    for (int k = 0; k < 4; ++k)
        d.params.push_back(P::Menu(std::string(kCh[k]) + "_source", imgutil::sourceItems(), 0)
                               .tip(std::string("Which value of input ") + kCh[k] + " is written to the " + kCh[k] + " channel."));
    for (int k = 0; k < 4; ++k)
        d.params.push_back(P::Float(std::string(kCh[k]) + "_default", k == 3 ? 1.0 : 0.0)
                               .range(0, 1)
                               .tip(std::string("Value of the ") + kCh[k] + " channel when its input is not connected."));
    for (ParamDef p : resolutionParams()) d.params.push_back(p.tip(p.help + " Used only when no input is connected."));
    d.cook = cookChannelPack;
    return d;
}
VFX_REGISTER_NODE(makeChannelPack);

void cookShuffle(CookContext& ctx) {
    int from[4];
    for (int k = 0; k < 4; ++k) from[k] = ctx.menu(std::string(kCh[k]) + "_from");
    ctx.setOutput(imgutil::mapPixels(*ctx.image(0), [&](Vec4 c, int, int) {
        Vec4 r;
        for (int k = 0; k < 4; ++k) {
            const int f = from[k];
            r[k] = f < 4 ? c[f] : f == 4 ? luminance(c) : f == 5 ? 0.0f : 1.0f;
        }
        return r;
    }));
}

NodeTypeDef makeShuffle() {
    NodeTypeDef d;
    d.name = "img.shuffle";
    d.label = "Channel Shuffle";
    d.category = "Image/Channel";
    d.description =
        "Rearranges channels: each output channel takes r, g, b, a, luminance, zero or one of the input. Use it to "
        "extract a single channel, swap R and B, or force alpha to 1.";
    d.inputs = {imageIn()};
    d.outputs = {imageOut()};
    for (int k = 0; k < 4; ++k)
        d.params.push_back(P::Menu(std::string(kCh[k]) + "_from", {"r", "g", "b", "a", "luminance", "zero", "one"}, k)
                               .tip(std::string("Source of the output ") + kCh[k] + " channel."));
    d.cook = cookShuffle;
    return d;
}
VFX_REGISTER_NODE(makeShuffle);

} // namespace
} // namespace vfx

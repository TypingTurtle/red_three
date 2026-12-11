// The toast and the cutscene skip indicator in the headset (vr/toast_image.h, vr/skipbar_image.h),
// headless: draws them as the render thread does and writes them as the compositor would show them -
// the swapchain's bytes (sRGB, premultiplied in linear light) blended over a background - as PPM
// pictures, one row per case:
//   a capture's toast; the same half faded; a short one; a long one (drawn smaller to fit);
//   no font (the gold bar);
//   the skip indicator: HOLD B TO SKIP at 1/32, 16/32 and full; SKIPPING dim with its slider at the
//   left, bright at 20/32; HOLD without a font (the bars alone)
// over a dark and a light background side by side. Also checks the bytes: no premultiplied color
// above its alpha, nothing drawn outside the part the quad shows; and for the skip indicator: its
// steps (stateOf: at most 32 pictures a hold, about 26 a second while skipping), its fill's length,
// the same bytes when a state is drawn again after another one.
//
// Build (from the repository; imstb_truetype.h is Dear ImGui's, IMGUI: its directory):
//   clang++ -std=c++20 -O2 -I $IMGUI tests/vr_toast_image_test.cpp -o /tmp/vr_toast_image_test
//   /tmp/vr_toast_image_test <font.ttf> <out.ppm>
#define STBTT_STATIC
#define STB_TRUETYPE_IMPLEMENTATION
#include <imstb_truetype.h>

#include "../src/runtime/vr/toast_image.h"
#include "../src/runtime/vr/skipbar_image.h"

#include <chrono>

#include <cstdio>
#include <string>
#include <vector>

using namespace rt::vr;

static float toLinear(float c) { return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f); }
static float toSrgb(float l) { return l <= 0.0031308f ? l * 12.92f : 1.055f * std::pow(l, 1.f / 2.4f) - 0.055f; }

int main(int argc, char** argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: %s <font.ttf> <out.ppm>\n", argv[0]);
        return 2;
    }
    toast::Font font;
    if (!toast::loadFont(font, argv[1])) {
        fprintf(stderr, "could not read %s\n", argv[1]);
        return 2;
    }
    struct Case {
        std::string text;
        float fade;
        bool font;
    };
    const Case cases[] = {{"Frame captured: gx_frame_1234.txt", 1.f, true},
                          {"Frame captured: gx_frame_1234.txt", 0.5f, true},
                          {"STATE 3 SAVED", 1.f, true},
                          {"Frame captured: gx_frame_123456789.txt - and a much longer message than usual", 1.f, true},
                          {"Frame captured: gx_frame_1234.txt", 1.f, false}};
    const uint32_t W = toast::kImageW, H = toast::kImageH, outW = 2 * W;
    std::vector<uint8_t> out;
    int problems = 0;
    // one row of the picture: the image's bytes for the swapchain, checked, over the two backgrounds
    const auto row = [&](const toast::Image& enc) {
        for (uint32_t y = 0; y < H; ++y)
            for (uint32_t x = 0; x < W; ++x) {
                const uint8_t* p = &enc.rgba[(size_t(y) * W + x) * 4];
                if (p[0] > p[3] + 1 && toLinear(p[0] / 255.f) > p[3] / 255.f + 0.01f) problems++;  // (linear color above alpha)
                if ((x >= enc.rectW || y >= enc.rectH) && (p[0] | p[1] | p[2] | p[3])) problems++;
            }
        for (uint32_t y = 0; y < H; ++y)
            for (uint32_t x = 0; x < outW; ++x) {
                const uint32_t ix = x % W;
                const bool light = x >= W;
                // background: a dark cockpit blue or a light sky, with a faint diagonal pattern
                const float k = ((x / 16 + y / 16) % 2) ? 1.f : 0.9f;
                const float bg[3] = {light ? 0.75f * k : 0.03f * k, light ? 0.8f * k : 0.05f * k, light ? 0.85f * k : 0.09f * k};
                const uint8_t* p = &enc.rgba[(size_t(y) * W + ix) * 4];
                const float a = p[3] / 255.f;
                for (int ch = 0; ch < 3; ++ch) {
                    const float l = toLinear(p[ch] / 255.f) + bg[ch] * (1.f - a);  // premultiplied "over", linear
                    out.push_back(uint8_t(std::clamp(toSrgb(l) * 255.f + 0.5f, 0.f, 255.f)));
                }
            }
    };
    for (const Case& c : cases) {
        toast::Image full, enc;
        full.w = W, full.h = H;
        toast::draw(c.font ? &font : nullptr, c.text, full, false);
        toast::encode(full, enc, c.fade, true);
        printf("\"%s\" fade %.1f%s: drawn %ux%u -> quad %.3f x %.3f m\n", c.text.c_str(), c.fade, c.font ? "" : " (no font)",
               enc.rectW, enc.rectH, toast::kQuadHeight * float(enc.rectW) / float(enc.rectH), toast::kQuadHeight);
        row(enc);
    }

    // --- the skip indicator ----------------------------------------------------------------------
    using skipbar::Kind;
    using skipbar::State;
    // its steps: B held for 1 s (the game's hold), then skipping for 2 s, at the headset's 90 Hz
    {
        State last;
        int holdPictures = 0, skipPictures = 0, maxStep = 0;
        for (int i = 0; i <= 270; ++i) {
            const double t = i / 90.0;
            const State s = t <= 1.0 ? skipbar::stateOf(float(t), false, t) : skipbar::stateOf(0.f, true, t);
            if (s.kind == Kind::Hold) maxStep = std::max(maxStep, s.step);
            if (!(s == last)) (s.kind == Kind::Hold ? holdPictures : skipPictures)++;
            last = s;
        }
        printf("skip indicator: %d pictures for a 1 s hold (full at step %d), %d in 2 s of SKIPPING (90 Hz: 270 frames)\n",
               holdPictures, maxStep, skipPictures);
        if (holdPictures > skipbar::kSteps || maxStep != skipbar::kSteps) problems++, printf("  BAD: the hold's steps\n");
        if (skipPictures > 2 * 26 || skipPictures < 2 * 20) problems++, printf("  BAD: SKIPPING's steps\n");
        if (skipbar::stateOf(0.f, false, 1.0).kind != Kind::None || skipbar::stateOf(0.001f, false, 1.0).step != 1 ||
            skipbar::stateOf(0.5f, true, 1.0).kind != Kind::Skipping)
            problems++, printf("  BAD: stateOf's edges\n");
    }
    struct SkipCase {
        State st;
        bool font;
    };
    const SkipCase skips[] = {{{Kind::Hold, 1, 0}, true},     {{Kind::Hold, 16, 0}, true},
                              {{Kind::Hold, 32, 0}, true},    {{Kind::Skipping, 0, 0}, true},
                              {{Kind::Skipping, 20, 8}, true}, {{Kind::Hold, 16, 0}, false}};
    skipbar::Painter painter, noFont;
    int fill[33] = {};  // the fill's length on the track's middle row (amber pixels), by step
    for (const SkipCase& c : skips) {
        toast::Image full, enc;
        full.w = W, full.h = H;
        const auto t0 = std::chrono::steady_clock::now();
        (c.font ? painter : noFont).draw(c.font ? &font : nullptr, c.st, full, false);
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        toast::encode(full, enc, 1.f, true);
        printf("skip indicator %s step %d pulse %d%s: drawn %ux%u in %.2f ms -> quad %.3f x %.3f m\n",
               c.st.kind == Kind::Hold ? "HOLD" : "SKIPPING", c.st.step, c.st.pulse, c.font ? "" : " (no font)", enc.rectW,
               enc.rectH, ms, skipbar::kQuadHeight * float(enc.rectW) / float(enc.rectH), skipbar::kQuadHeight);
        if (!enc.rectW || enc.rectH != H) problems++, printf("  BAD: nothing drawn\n");
        if (c.st.kind == Kind::Hold && c.font) {
            // the row with the most amber: the track's
            int best = 0;
            for (uint32_t y = 0; y < H; ++y) {
                int n = 0;
                for (uint32_t x = 0; x < full.rectW; ++x) {
                    const uint8_t* p = &full.rgba[(size_t(y) * W + x) * 4];
                    n += p[3] > 250 && p[1] < 170;  // (opaque amber: 255, 150, 40)
                }
                best = std::max(best, n);
            }
            fill[c.st.step] = best;
        }
        row(enc);
    }
    printf("skip indicator: the fill %d, %d, %d pixels at steps 1, 16, 32\n", fill[1], fill[16], fill[32]);
    if (fill[32] < 200 || std::abs(fill[16] * 2 - fill[32]) > 4 || fill[1] < 1 || fill[1] > fill[32] / 32 + 2)
        problems++, printf("  BAD: the fill's length\n");
    // drawn again after another state (the text kept): the same bytes as drawn afresh
    {
        toast::Image a, b;
        a.w = b.w = W, a.h = b.h = H;
        painter.draw(&font, {Kind::Hold, 16, 0}, a, false);
        skipbar::Painter fresh;
        fresh.draw(&font, {Kind::Hold, 16, 0}, b, false);
        if (a.rgba != b.rgba || a.rectW != b.rectW) problems++, printf("  BAD: drawn again, different bytes\n");
        painter.draw(&font, {}, a, false);
        bool empty = a.rectW == 0;
        for (uint8_t v : a.rgba) empty = empty && !v;
        if (!empty) problems++, printf("  BAD: Kind::None drew something\n");
    }
    FILE* f = fopen(argv[2], "wb");
    if (!f) return 2;
    fprintf(f, "P6\n%u %u\n255\n", outW, uint32_t(out.size() / 3 / outW));
    fwrite(out.data(), 1, out.size(), f);
    fclose(f);
    printf("%s: %d bad pixels; picture %s\n", problems ? "FAIL" : "PASS", problems, argv[2]);
    return problems ? 1 : 0;
}

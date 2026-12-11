// The toast ("Frame captured: ...", save states, hotkeys: gfx::toast, menu.cpp) as a picture for the
// headset: drawn on the CPU into an RGBA8 image (premultiplied alpha, gamma-encoded bytes like the
// game's picture) that vr/openxr.cpp puts on a head-locked quad layer. The look follows the window's
// toast: a dark blue panel with two cut corners, a gold glowing edge, gold text.
//
// Needs stb_truetype's declarations first (Dear ImGui's copy, imstb_truetype.h; vr/openxr.cpp has
// its implementation, as static functions). No ImGui call: this runs on the render thread.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace rt::vr::toast {

struct Font {
    std::vector<unsigned char> data;
    stbtt_fontinfo info{};
    bool ok = false;
};

inline bool loadFont(Font& f, const std::string& path) {
    f = Font{};
    FILE* file = fopen(path.c_str(), "rb");
    if (!file) return false;
    fseek(file, 0, SEEK_END);
    const long n = ftell(file);
    fseek(file, 0, SEEK_SET);
    if (n > 0 && n < (64l << 20)) {
        f.data.resize(size_t(n));
        if (fread(f.data.data(), 1, size_t(n), file) != size_t(n)) f.data.clear();
    }
    fclose(file);
    if (f.data.empty()) return false;
    const int offset = stbtt_GetFontOffsetForIndex(f.data.data(), 0);
    f.ok = offset >= 0 && stbtt_InitFont(&f.info, f.data.data(), offset);
    return f.ok;
}

struct Image {
    uint32_t w = 0, h = 0;          // the whole image (the swapchain's size)
    uint32_t rectW = 0, rectH = 0;  // the part drawn (from the top left): the quad shows only this
    std::vector<uint8_t> rgba;      // w x h, RGBA, premultiplied
};

// UTF-8 -> code points (bad bytes become '?')
inline std::vector<int> codepoints(const std::string& s) {
    std::vector<int> out;
    for (size_t i = 0; i < s.size();) {
        const unsigned char c = (unsigned char)s[i];
        int cp = '?', len = 1;
        if (c < 0x80) cp = c;
        else if ((c & 0xE0) == 0xC0) cp = c & 0x1F, len = 2;
        else if ((c & 0xF0) == 0xE0) cp = c & 0x0F, len = 3;
        else if ((c & 0xF8) == 0xF0) cp = c & 0x07, len = 4;
        if (len > 1) {
            if (i + len > s.size()) len = int(s.size() - i), cp = '?';
            for (int k = 1; k < len; ++k) {
                const unsigned char d = (unsigned char)s[i + k];
                if ((d & 0xC0) != 0x80) {
                    cp = '?', len = k;
                    break;
                }
                cp = (cp << 6) | (d & 0x3F);
            }
        }
        out.push_back(cp);
        i += size_t(len);
    }
    return out;
}

// a pixel being drawn: premultiplied "over", colors as 0..255 floats
struct Px {
    float r = 0, g = 0, b = 0, a = 0;
    void over(float cr, float cg, float cb, float ca) {  // ca: 0..1 (straight color)
        r = cr * ca + r * (1.f - ca), g = cg * ca + g * (1.f - ca), b = cb * ca + b * (1.f - ca);
        a = 255.f * ca + a * (1.f - ca);
    }
};

// Draws the toast with `text` into img (w x h set by the caller; the rest of the image is cleared).
// Bytes: gamma-encoded, premultiplied in that encoding (encode() makes the swapchain's bytes).
// The window's toast at a UI scale s: text 24s px, the panel 24s px taller than the text, its cut
// corners 10s, its edge 1.5s thick (with two wider, fainter glows). Here s comes from the image's
// height (the panel and its glow fill it); a long text is drawn smaller to fit the width. Without a
// font (none found): the panel alone with a gold bar across it - still a visible confirmation.
// bgra: the bytes in B, G, R, A order (the swapchain's format).
inline void draw(const Font* font, const std::string& text, Image& img, bool bgra) {
    img.rgba.assign(size_t(img.w) * img.h * 4, 0);
    if (img.w < 64 || img.h < 16) return;
    const float H = float(img.h);
    const float s = H / 56.f;          // panel 48s high + 4s of glow above and below
    const float margin = 4.f * s;      // room for the glow
    float px = 24.f * s, tracking = 3.f * s;
    const float pad = 22.f * s, panelH = 48.f * s, cut = 10.f * s, thick = 1.5f * s;
    const bool haveFont = font && font->ok;
    const std::vector<int> cps = codepoints(text);
    // the text's width at px (advances, as the window's drawText: one glyph at a time, no kerning)
    const auto widthAt = [&](float size) {
        if (!haveFont || cps.empty()) return 0.f;
        const float scale = stbtt_ScaleForPixelHeight(&font->info, size);
        float w = 0.f;
        for (int cp : cps) {
            int adv = 0, lsb = 0;
            stbtt_GetCodepointHMetrics(&font->info, cp, &adv, &lsb);
            w += float(adv) * scale;
        }
        return w + tracking * float(cps.size() - 1) * (size / px);
    };
    const float maxText = float(img.w) - 2.f * (margin + pad);
    float textW = haveFont ? widthAt(px) : 8.f * px;
    if (textW > maxText && textW > 0.f) {
        const float k = maxText / textW;
        px *= k, tracking *= k, textW = maxText;
    }
    const float panelW = std::ceil(textW + 2.f * pad);
    img.rectW = std::min(img.w, uint32_t(std::ceil(panelW + 2.f * margin)));
    img.rectH = img.h;
    // the panel: a rectangle with its top-left and bottom-right corners cut; d = signed distance to
    // its edge (negative inside: the largest of the six half-planes')
    const float x0 = margin, y0 = (H - panelH) * 0.5f, x1 = x0 + panelW, y1 = y0 + panelH;
    const float r2 = 0.70710678f;
    const auto dist = [&](float x, float y) {
        float d = std::max(std::max(x0 - x, x - x1), std::max(y0 - y, y - y1));
        d = std::max(d, ((x0 + y0 + cut) - (x + y)) * r2);  // top left
        d = std::max(d, ((x + y) - (x1 + y1 - cut)) * r2);  // bottom right
        return d;
    };
    const auto clamp01 = [](float v) { return std::clamp(v, 0.f, 1.f); };
    const auto line = [&](float d, float width) { return clamp01(width * 0.5f + 0.5f - std::abs(d)); };
    std::vector<Px> buf(size_t(img.rectW) * img.rectH);
    const float gr = 255.f, gg = 214.f, gb = 70.f;  // the crawl's yellow (menu.cpp kGold)
    for (uint32_t y = 0; y < img.rectH; ++y) {
        const float t = clamp01((float(y) + 0.5f - y0) / panelH);
        // the window's gradient: (8, 18, 38) at 225 on top to (2, 6, 14) at 235 below
        const float fr = 8.f + (2.f - 8.f) * t, fg = 18.f + (6.f - 18.f) * t, fb = 38.f + (14.f - 38.f) * t;
        const float fa = (225.f + 10.f * t) / 255.f;
        for (uint32_t x = 0; x < img.rectW; ++x) {
            const float d = dist(float(x) + 0.5f, float(y) + 0.5f);
            Px& p = buf[size_t(y) * img.rectW + x];
            p.over(fr, fg, fb, fa * clamp01(0.5f - d));
            p.over(gr, gg, gb, 40.f / 255.f * line(d, thick * 5.f));
            p.over(gr, gg, gb, 70.f / 255.f * line(d, thick * 2.5f));
            p.over(gr, gg, gb, 200.f / 255.f * line(d, thick));
        }
    }
    // the text: gold, centered; each glyph's coverage at its subpixel position
    const float cy = H * 0.5f;
    if (haveFont && !cps.empty()) {
        const float scale = stbtt_ScaleForPixelHeight(&font->info, px);
        int ascent = 0, descent = 0, gap = 0;
        stbtt_GetFontVMetrics(&font->info, &ascent, &descent, &gap);
        const float baseline = std::round(cy - px * 0.55f + float(ascent) * scale);
        float pen = float(img.rectW) * 0.5f - textW * 0.5f;
        std::vector<unsigned char> glyph;
        for (int cp : cps) {
            int adv = 0, lsb = 0;
            stbtt_GetCodepointHMetrics(&font->info, cp, &adv, &lsb);
            const float fx = pen - std::floor(pen);
            int gx0 = 0, gy0 = 0, gx1 = 0, gy1 = 0;
            stbtt_GetCodepointBitmapBoxSubpixel(&font->info, cp, scale, scale, fx, 0.f, &gx0, &gy0, &gx1, &gy1);
            const int gw = gx1 - gx0, gh = gy1 - gy0;
            if (gw > 0 && gh > 0) {
                glyph.assign(size_t(gw) * gh, 0);
                stbtt_MakeCodepointBitmapSubpixel(&font->info, glyph.data(), gw, gh, gw, scale, scale, fx, 0.f, cp);
                const int ox = int(std::floor(pen)) + gx0, oy = int(baseline) + gy0;
                for (int j = 0; j < gh; ++j)
                    for (int i = 0; i < gw; ++i) {
                        const int X = ox + i, Y = oy + j;
                        if (X < 0 || Y < 0 || X >= int(img.rectW) || Y >= int(img.rectH)) continue;
                        const float c = float(glyph[size_t(j) * gw + i]) / 255.f;
                        if (c > 0.f) buf[size_t(Y) * img.rectW + X].over(gr, gg, gb, c);
                    }
            }
            pen += float(adv) * scale + tracking;
        }
    } else {
        // no font: a gold bar in the middle of the panel
        const float bh = px * 0.3f;
        for (uint32_t y = 0; y < img.rectH; ++y)
            for (uint32_t x = 0; x < img.rectW; ++x) {
                const float X = float(x) + 0.5f, Y = float(y) + 0.5f;
                const float c = clamp01(0.5f + bh * 0.5f - std::abs(Y - cy)) *
                                clamp01(0.5f + (x1 - x0 - 2.f * pad) * 0.5f - std::abs(X - (x0 + x1) * 0.5f));
                if (c > 0.f) buf[size_t(y) * img.rectW + x].over(gr, gg, gb, c);
            }
    }
    for (uint32_t y = 0; y < img.rectH; ++y)
        for (uint32_t x = 0; x < img.rectW; ++x) {
            const Px& p = buf[size_t(y) * img.rectW + x];
            uint8_t* o = &img.rgba[(size_t(y) * img.w + x) * 4];
            const auto b8 = [](float v) { return uint8_t(std::clamp(v + 0.5f, 0.f, 255.f)); };
            o[bgra ? 2 : 0] = b8(p.r), o[1] = b8(p.g), o[bgra ? 0 : 2] = b8(p.b), o[3] = b8(p.a);
        }
}

// The bytes for the swapchain at a fade level a (0..1). The compositor blends premultiplied colors
// (XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT); an sRGB swapchain decodes the bytes to
// linear first, so there the color is premultiplied in linear light (each pixel's own color
// decoded, times its alpha, encoded again): otherwise the glyphs' soft edges would come out darker.
// Without sRGB the bytes are used as they are: every byte times a.
inline void encode(const Image& full, Image& out, float a, bool srgb) {
    out.w = full.w, out.h = full.h, out.rectW = full.rectW, out.rectH = full.rectH;
    out.rgba.resize(full.rgba.size());
    a = std::clamp(a, 0.f, 1.f);
    if (!srgb) {
        const int k = int(a * 256.f + 0.5f);
        for (size_t i = 0; i < full.rgba.size(); ++i) out.rgba[i] = uint8_t((full.rgba[i] * k) >> 8);
        return;
    }
    struct Tables {
        float toLinear[256];
        uint8_t toSrgb[4096];
    };
    static const Tables tables = [] {
        Tables t;
        for (int i = 0; i < 256; ++i) {
            const float c = float(i) / 255.f;
            t.toLinear[i] = c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
        }
        for (int i = 0; i < 4096; ++i) {
            const float l = float(i) / 4095.f;
            const float c = l <= 0.0031308f ? l * 12.92f : 1.055f * std::pow(l, 1.f / 2.4f) - 0.055f;
            t.toSrgb[i] = uint8_t(std::clamp(c * 255.f + 0.5f, 0.f, 255.f));
        }
        return t;
    }();
    for (size_t i = 0; i + 3 < full.rgba.size(); i += 4) {
        const uint8_t A = full.rgba[i + 3];
        if (!A) {
            out.rgba[i] = out.rgba[i + 1] = out.rgba[i + 2] = out.rgba[i + 3] = 0;
            continue;
        }
        const float alpha = float(A) / 255.f;
        for (int c = 0; c < 3; ++c) {
            const int straight = std::min(255, int(float(full.rgba[i + c]) / alpha + 0.5f));  // the pixel's own color
            out.rgba[i + c] = tables.toSrgb[int(tables.toLinear[straight] * alpha * a * 4095.f + 0.5f)];
        }
        out.rgba[i + 3] = uint8_t(float(A) * a + 0.5f);
    }
}

// The image (the swapchain's size) and the quad: 1024 x 128 pixels, 0.075 m high (the text's line
// about 0.032 m: 1.2 degrees at 1.5 m, some 25-40 headset pixels); its width follows the text's, up
// to 0.6 m (23 degrees; a longer text is drawn smaller to fit)
constexpr uint32_t kImageW = 1024, kImageH = 128;
constexpr float kQuadHeight = 0.075f, kDistance = 1.5f, kDownDegrees = 17.5f;

// The toast's fade, as the window's: full for 2 s, then out over half a second (in `levels` steps,
// so the image is redrawn only that often). 0: gone.
constexpr double kShowSecs = 2.5, kFadeSecs = 0.5;
inline int fadeLevel(double age, int levels) {
    if (age < 0.0 || age >= kShowSecs) return 0;
    if (age < kShowSecs - kFadeSecs) return levels;
    return std::clamp(int(std::ceil((kShowSecs - age) / kFadeSecs * levels)), 1, levels);
}

// Where the toast's quad sits in the head's space (OpenXR VIEW: x right, y up, -z ahead): `dist` m
// from the eyes, `downDeg` below straight ahead, turned to face the eyes. Out: position, and the turn
// as a quaternion (x, y, z, w) about +x.
struct Placement {
    float px, py, pz;
    float qx, qy, qz, qw;
};
inline Placement place(float dist, float downDeg) {
    const float a = downDeg * 0.017453293f;
    // facing the eyes: the quad's +z (its front) turned by -a about +x points up and back at them
    return Placement{0.f, -dist * std::sin(a), -dist * std::cos(a), std::sin(-a * 0.5f), 0.f, 0.f, std::cos(-a * 0.5f)};
}

}  // namespace rt::vr::toast

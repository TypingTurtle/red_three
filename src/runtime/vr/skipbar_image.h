// The cutscene skip indicator (menu.cpp: "HOLD B TO SKIP" with its fill bar while B is held, the
// pulsing "SKIPPING" while a cutscene is skipped) as a picture for the headset, drawn on the CPU
// like the toast (toast_image.h: the same Image, font, bytes and encode()) for a head-locked quad
// layer just below the toast's. The look follows the window's: gold text with a faint amber glow
// (eight copies of the text around it), no panel; under the text a faint gold track and its amber
// fill (HOLD) or an amber slider running across it (SKIPPING).
//
// The picture changes only in steps (State): the fill in 1/32ths, the slider in 1/32ths of its run
// and the pulse in 8 levels, so it is drawn and copied only when it visibly changes (at most 32 times
// a hold, about 26 times a second while skipping). The text and its glow are drawn once per text
// (Painter keeps them); each step only blends them with the bars.
//
// Needs stb_truetype's declarations first, as toast_image.h. No ImGui call: this runs on the render
// thread.
#pragma once
#include "toast_image.h"

namespace rt::vr::skipbar {

constexpr int kSteps = 32;       // the fill and the slider, in 1/32 steps
constexpr int kPulseLevels = 8;  // SKIPPING's brightness (0.6 .. 1.0 of full, as the window's), in 8 steps

enum class Kind : uint8_t { None, Hold, Skipping };
struct State {
    Kind kind = Kind::None;
    int step = 0;   // Hold: the fill, 1..kSteps; Skipping: the slider's place, 0..kSteps-1
    int pulse = 0;  // Skipping: the text's brightness, 0..kPulseLevels (0.6 .. 1.0)
    bool operator==(const State&) const = default;
};

// The state shown for hold = cinematicHoldProgress() (0: B not held), skipping = cinematicSkip(), at
// `secs` seconds (any clock: the window's animation runs on SDL's). As the window: SKIPPING wins;
// its slider runs across in 1.25 s (t * 0.8), its brightness 0.6 + 0.4 sin(6 t). Both follow one
// tick (a slider step), so SKIPPING changes at most 25.6 times a second.
inline State stateOf(float hold, bool skipping, double secs) {
    if (skipping) {
        const double tick = std::floor(std::max(secs, 0.0) * 0.8 * kSteps);
        const double t = tick / (0.8 * kSteps);
        const double pulse = 0.5 + 0.5 * std::sin(t * 6.0);  // (0.6 + 0.4 sin: 0..1 of its range)
        return State{Kind::Skipping, int(std::fmod(tick, double(kSteps))),
                     std::clamp(int(std::lround(pulse * kPulseLevels)), 0, kPulseLevels)};
    }
    if (hold > 0.f) return State{Kind::Hold, std::clamp(int(std::ceil(hold * kSteps)), 1, kSteps), 0};
    return State{};
}

inline const char* text(Kind k) { return k == Kind::Skipping ? "SKIPPING" : "HOLD B TO SKIP"; }

// The image: toast::kImageW x kImageH (its swapchain is the toast's size), drawn in the window's units
// (menu.cpp at UI scale 1) times s = kImageH / kUnits: 58 units (the window's SKIPPING, 34 px text with
// its track and 4 of glow room above and below, was the tallest; the scale is kept so HOLD is as before). The quad: 0.075 m
// high like the toast's (the same pixels a meter), 1.5 m away, 21 degrees down: just below the toast
// (17.5 degrees, 2.9 degrees high) with half a degree between them.
constexpr float kUnits = 58.f;
constexpr float kQuadHeight = 0.075f, kDistance = 1.5f, kDownDegrees = 21.f;

class Painter {
public:
    // Draws state st into img (w x h set by the caller; the rest of the image cleared); nothing for
    // Kind::None. Without a font: the bars alone. bgra: the bytes in B, G, R, A order.
    void draw(const toast::Font* font, const State& st, toast::Image& img, bool bgra) {
        img.rgba.assign(size_t(img.w) * img.h * 4, 0);
        img.rectW = img.rectH = 0;
        if (st.kind == Kind::None || img.w < 64 || img.h < 16) return;
        const toast::Font* f = font && font->ok ? font : nullptr;
        if (st.kind != m_kind || f != m_font || img.w != m_w || img.h != m_h) layout(f, st.kind, img.w, img.h);
        img.rectW = m_rectW, img.rectH = m_rectH;
        const auto clamp01 = [](float v) { return std::clamp(v, 0.f, 1.f); };
        // a pixel's share of the rectangle [x0, x1) x [y0, y1)
        const auto box = [&](float x, float y, float x0, float x1, float y0, float y1) {
            return clamp01(std::min(x + 1.f, x1) - std::max(x, x0)) * clamp01(std::min(y + 1.f, y1) - std::max(y, y0));
        };
        const float gr = 255.f, gg = 214.f, gb = 70.f;  // kGold
        const float ar = 255.f, ag = 150.f, ab = 40.f;  // kAmber
        // the text's alpha: the hold's 230; SKIPPING's 255 x (0.6 + 0.4 sin)
        const float textA = st.kind == Kind::Hold ? 230.f / 255.f : 0.6f + 0.4f * float(st.pulse) / float(kPulseLevels);
        // the bars: the track (kGold at 60), then the fill (Hold: from the left, step / 32 of it) or
        // the slider (Skipping: a fifth of the track, at step / 32 of the other four fifths), kAmber
        const float trackW = m_barX1 - m_barX0;
        float fx0 = m_barX0, fx1 = m_barX0;
        if (st.kind == Kind::Hold) {
            fx1 = m_barX0 + trackW * float(st.step) / float(kSteps);
        } else {
            fx0 = m_barX0 + float(st.step) / float(kSteps) * trackW * 0.8f;
            fx1 = fx0 + trackW * 0.2f;
        }
        for (uint32_t y = 0; y < m_rectH; ++y)
            for (uint32_t x = 0; x < m_rectW; ++x) {
                const size_t i = size_t(y) * m_rectW + x;
                toast::Px p = m_glow[i];
                if (const float c = m_text[i]; c > 0.f) p.over(gr, gg, gb, textA * c);
                if (float(y) + 1.f > m_barY0 && float(y) < m_barY1) {
                    const float X = float(x), Y = float(y);
                    if (const float c = box(X, Y, m_barX0, m_barX1, m_barY0, m_barY1); c > 0.f) p.over(gr, gg, gb, 60.f / 255.f * c);
                    if (const float c = box(X, Y, fx0, fx1, m_barY0, m_barY1); c > 0.f) p.over(ar, ag, ab, c);
                }
                uint8_t* o = &img.rgba[(size_t(y) * img.w + x) * 4];
                const auto b8 = [](float v) { return uint8_t(std::clamp(v + 0.5f, 0.f, 255.f)); };
                o[bgra ? 2 : 0] = b8(p.r), o[1] = b8(p.g), o[bgra ? 0 : 2] = b8(p.b), o[3] = b8(p.a);
            }
    }

    // the font was loaded again (its object is the same): the text drawn again at the next draw
    void forget() { m_kind = Kind::None; }

private:
    // the text's coverage and the glow (premultiplied, amber) for one kind, and where the bars go
    void layout(const toast::Font* font, Kind kind, uint32_t W, uint32_t H) {
        m_kind = kind, m_font = font, m_w = W, m_h = H;
        const float s = float(H) / kUnits;
        const bool skip = kind == Kind::Skipping;
        // the window's: HOLD 22 px, tracking 6, its track 8 below the text and 3 high, as wide as the
        // text; SKIPPING (the window's: 34 px, tracking 8) here at HOLD's 22 px and tracking 6 (Dec 8:
        // drawn bigger than HOLD in the same quad, it read as a large flash in the headset), its track
        // 0.9 x px below the text's middle and 2 high, 1.2 x as wide as the text, centered
        float px = 22.f * s, tracking = 6.f * s;
        const std::vector<int> cps = toast::codepoints(text(kind));
        const auto widthAt = [&](float size, float track) {
            if (!font) return float(cps.size()) * size * 0.6f + track * float(cps.size() - 1);  // (no font: about)
            const float scale = stbtt_ScaleForPixelHeight(&font->info, size);
            float w = 0.f;
            for (int cp : cps) {
                int adv = 0, lsb = 0;
                stbtt_GetCodepointHMetrics(&font->info, cp, &adv, &lsb);
                w += float(adv) * scale;
            }
            return w + track * float(cps.size() - 1);
        };
        const float margin = 4.f * s;
        float textW = widthAt(px, tracking);
        const float widthK = skip ? 1.2f : 1.f;  // the track's width / the text's
        const float maxW = float(W) - 2.f * margin;
        float k = 1.f;  // (a font wider than the window's: all of it smaller, to fit)
        if (textW * widthK > maxW && textW > 0.f) k = maxW / (textW * widthK), px *= k, tracking *= k, textW *= k;
        const float contentW = textW * widthK;
        m_rectW = std::min(W, uint32_t(std::ceil(contentW + 2.f * margin)));
        m_rectH = H;
        const float cx = float(m_rectW) * 0.5f;
        // vertically: the text and its track centered in the image
        const float blockH = skip ? px * 1.4f + 2.f * s * k : px + (8.f + 3.f) * s * k;
        const float top = std::round((float(H) - blockH) * 0.5f);
        m_barX0 = cx - contentW * 0.5f, m_barX1 = cx + contentW * 0.5f;
        m_barY0 = skip ? top + px * 1.4f : top + px + 8.f * s * k;
        m_barY1 = m_barY0 + (skip ? 2.f : 3.f) * s * k;
        // the text's coverage (one glyph at a time, no kerning, as the window's drawText)
        const size_t n = size_t(m_rectW) * m_rectH;
        m_text.assign(n, 0.f);
        m_glow.assign(n, toast::Px{});
        if (!font) return;
        const float scale = stbtt_ScaleForPixelHeight(&font->info, px);
        int ascent = 0, descent = 0, gap = 0;
        stbtt_GetFontVMetrics(&font->info, &ascent, &descent, &gap);
        const float baseline = std::round(top + float(ascent) * scale);
        float pen = cx - textW * 0.5f;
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
                        if (X < 0 || Y < 0 || X >= int(m_rectW) || Y >= int(m_rectH)) continue;
                        float& t = m_text[size_t(Y) * m_rectW + X];
                        t = 1.f - (1.f - t) * (1.f - float(glyph[size_t(j) * gw + i]) / 255.f);  // ("over", one color)
                    }
            }
            pen += float(adv) * scale + tracking;
        }
        // the glow: the text eight times, max(1, 0.05 px) away in each direction, kAmber at 40
        const float r = std::max(1.f, px * 0.05f);
        const auto at = [&](float x, float y) {  // the text's coverage between pixels (bilinear)
            const float fx = x - 0.5f, fy = y - 0.5f;
            const int x0 = int(std::floor(fx)), y0 = int(std::floor(fy));
            const float ax = fx - float(x0), ay = fy - float(y0);
            const auto c = [&](int X, int Y) {
                return X < 0 || Y < 0 || X >= int(m_rectW) || Y >= int(m_rectH) ? 0.f : m_text[size_t(Y) * m_rectW + X];
            };
            return (c(x0, y0) * (1.f - ax) + c(x0 + 1, y0) * ax) * (1.f - ay) + (c(x0, y0 + 1) * (1.f - ax) + c(x0 + 1, y0 + 1) * ax) * ay;
        };
        float dx[8], dy[8];
        for (int d = 0; d < 8; ++d) dx[d] = std::cos(float(d) * 0.785398f) * r, dy[d] = std::sin(float(d) * 0.785398f) * r;
        for (uint32_t y = 0; y < m_rectH; ++y)
            for (uint32_t x = 0; x < m_rectW; ++x) {
                toast::Px& p = m_glow[size_t(y) * m_rectW + x];
                for (int d = 0; d < 8; ++d)
                    if (const float c = at(float(x) + 0.5f - dx[d], float(y) + 0.5f - dy[d]); c > 0.f)
                        p.over(255.f, 150.f, 40.f, 40.f / 255.f * c);
            }
    }

    Kind m_kind = Kind::None;
    const toast::Font* m_font = nullptr;
    uint32_t m_w = 0, m_h = 0, m_rectW = 0, m_rectH = 0;
    float m_barX0 = 0, m_barX1 = 0, m_barY0 = 0, m_barY1 = 0;
    std::vector<float> m_text;      // the text's coverage, m_rectW x m_rectH
    std::vector<toast::Px> m_glow;  // the glow, premultiplied
};

}  // namespace rt::vr::skipbar

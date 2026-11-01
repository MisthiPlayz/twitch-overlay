#include "render.hpp"

#include <algorithm>
#include <cstring>

namespace {

constexpr uint32_t kSystemRgb = 0xBF94FF;

inline uint32_t div255(uint32_t x)
{
    x += 128;
    return (x + (x >> 8)) >> 8;
}

inline uint32_t premulColor(uint32_t rgb, uint32_t a)
{
    uint32_t r = div255(((rgb >> 16) & 255) * a);
    uint32_t g = div255(((rgb >> 8) & 255) * a);
    uint32_t b = div255((rgb & 255) * a);
    return (a << 24) | (r << 16) | (g << 8) | b;
}

inline void over(uint32_t& d, uint32_t s)
{
    uint32_t sa = s >> 24;
    if (sa == 255) {
        d = s;
        return;
    }
    if (sa == 0)
        return;
    uint32_t ia = 255 - sa;
    uint32_t a = std::min(255u, sa + div255((d >> 24) * ia));
    uint32_t r = std::min(255u, ((s >> 16) & 255) + div255(((d >> 16) & 255) * ia));
    uint32_t g = std::min(255u, ((s >> 8) & 255) + div255(((d >> 8) & 255) * ia));
    uint32_t b = std::min(255u, (s & 255) + div255((d & 255) * ia));
    d = (a << 24) | (r << 16) | (g << 8) | b;
}

uint32_t fallbackColor(const std::u32string& name)
{
    static const uint32_t palette[] = {0xFF0000, 0x0000FF, 0x008000, 0xB22222, 0xFF7F50,
                                       0x9ACD32, 0xFF4500, 0x2E8B57, 0xDAA520, 0xD2691E,
                                       0x5F9EA0, 0x1E90FF, 0xFF69B4, 0x8A2BE2, 0x00FF7F};
    uint32_t h = 2166136261u;
    for (char32_t c : name)
        h = (h ^ static_cast<uint32_t>(c)) * 16777619u;
    return palette[h % (sizeof palette / sizeof palette[0])];
}

uint32_t readable(uint32_t rgb)
{
    int r = static_cast<int>((rgb >> 16) & 255);
    int g = static_cast<int>((rgb >> 8) & 255);
    int b = static_cast<int>(rgb & 255);
    int lum = (r * 299 + g * 587 + b * 114) / 1000;
    if (lum >= 100)
        return rgb;
    int k = 100 - lum;
    r += (255 - r) * k / 100;
    g += (255 - g) * k / 100;
    b += (255 - b) * k / 100;
    return (static_cast<uint32_t>(r) << 16) | (static_cast<uint32_t>(g) << 8) | static_cast<uint32_t>(b);
}

void drawGlyph(Bitmap& bm, const Glyph& g, int ox, int oy, uint32_t rgb, uint32_t scale)
{
    int gx = ox + g.left;
    int gy = oy - g.top;
    for (int row = 0; row < g.h; ++row) {
        int y = gy + row;
        if (y < 0 || y >= bm.h)
            continue;
        const uint8_t* src = g.a.data() + static_cast<size_t>(row) * static_cast<size_t>(g.w);
        uint32_t* dst = bm.px.data() + static_cast<size_t>(y) * static_cast<size_t>(bm.w);
        for (int col = 0; col < g.w; ++col) {
            int x = gx + col;
            if (x < 0 || x >= bm.w)
                continue;
            uint32_t c = src[col];
            if (!c)
                continue;
            if (scale != 255)
                c = div255(c * scale);
            over(dst[x], premulColor(rgb, c));
        }
    }
}

void drawEmote(Bitmap& bm, const EmoteImg& e, int x, int y)
{
    for (int row = 0; row < e.h; ++row) {
        int yy = y + row;
        if (yy < 0 || yy >= bm.h)
            continue;
        for (int col = 0; col < e.w; ++col) {
            int xx = x + col;
            if (xx < 0 || xx >= bm.w)
                continue;
            over(bm.px[static_cast<size_t>(yy) * static_cast<size_t>(bm.w) + static_cast<size_t>(xx)],
                 e.px[static_cast<size_t>(row) * static_cast<size_t>(e.w) + static_cast<size_t>(col)]);
        }
    }
}

struct Item {
    enum Kind { Word, Emote, Space } kind = Word;
    std::u32string text;
    const EmoteImg* img = nullptr;
    int w = 0;
    uint32_t color = 0;
};

struct Placed {
    Item it;
    int x;
    int line;
};

Item makeWord(Font& font, std::u32string s, uint32_t color)
{
    Item it;
    it.kind = Item::Word;
    it.color = color;
    for (char32_t c : s)
        it.w += font.glyph(c).adv;
    it.text = std::move(s);
    return it;
}

}

Bitmap rasterize(const ChatMsg& m, const Style& st, Font& font, EmoteStore& emotes)
{
    Bitmap out;
    const int lh = lineHeightOf(font);
    const int maxW = std::max(lh, st.width - 2 * st.pad);
    const int spaceW = std::max(1, font.glyph(U' ').adv);

    uint32_t userRgb = st.textColor;
    if (!m.system && st.twitchColors)
        userRgb = readable(m.color ? m.color : fallbackColor(m.user));
    uint32_t bodyRgb = st.textColor;
    if (m.system)
        bodyRgb = kSystemRgb;
    else if (m.action)
        bodyRgb = userRgb;

    std::vector<Item> items;
    items.reserve(m.text.size() / 4 + 4);

    if (!m.system) {
        std::u32string head = m.user;
        if (!m.action)
            head += U':';
        items.push_back(makeWord(font, std::move(head), userRgb));
        Item sp;
        sp.kind = Item::Space;
        sp.w = spaceW;
        items.push_back(sp);
    }

    const std::u32string& text = m.text;
    const size_t n = text.size();
    std::u32string word;
    auto flush = [&]() {
        if (!word.empty()) {
            items.push_back(makeWord(font, std::move(word), bodyRgb));
            word.clear();
        }
    };
    size_t ei = 0;
    size_t i = 0;
    while (i < n) {
        while (ei < m.emotes.size() && m.emotes[ei].start < i)
            ++ei;
        if (ei < m.emotes.size() && m.emotes[ei].start == i) {
            flush();
            const EmoteSpan& sp = m.emotes[ei];
            const EmoteImg* img = emotes.get(sp.id);
            if (img) {
                Item e;
                e.kind = Item::Emote;
                e.img = img;
                e.w = img->w;
                items.push_back(std::move(e));
            } else {
                items.push_back(makeWord(font, text.substr(sp.start, sp.end - sp.start + 1), bodyRgb));
            }
            i = static_cast<size_t>(sp.end) + 1;
            ++ei;
            continue;
        }
        char32_t c = text[i];
        if (c == U' ' || c == U'\t' || c == U'\n' || c == U'\r' || c == 0xA0) {
            flush();
            Item sp;
            sp.kind = Item::Space;
            sp.w = spaceW;
            items.push_back(sp);
        } else if (c >= 0x20) {
            word.push_back(c);
        }
        ++i;
    }
    flush();

    std::vector<Placed> placed;
    placed.reserve(items.size() + 4);
    int x = 0;
    int line = 0;
    int right = 0;
    for (Item& it : items) {
        if (it.kind == Item::Space) {
            if (x == 0)
                continue;
            if (x + it.w > maxW) {
                ++line;
                x = 0;
                continue;
            }
            x += it.w;
            continue;
        }
        if (it.kind == Item::Word && it.w > maxW) {
            if (x > 0) {
                ++line;
                x = 0;
            }
            size_t start = 0;
            while (start < it.text.size()) {
                int w = 0;
                size_t k = start;
                while (k < it.text.size()) {
                    int a = font.glyph(it.text[k]).adv;
                    if (w + a > maxW && k > start)
                        break;
                    w += a;
                    ++k;
                }
                Item part;
                part.kind = Item::Word;
                part.text = it.text.substr(start, k - start);
                part.w = w;
                part.color = it.color;
                placed.push_back({std::move(part), 0, line});
                right = std::max(right, w);
                x = w;
                start = k;
                if (start < it.text.size()) {
                    ++line;
                    x = 0;
                }
            }
            continue;
        }
        if (x > 0 && x + it.w > maxW) {
            ++line;
            x = 0;
        }
        int w = it.w;
        placed.push_back({std::move(it), x, line});
        x += w;
        right = std::max(right, x);
    }
    if (placed.empty())
        return out;

    const int vpad = 2;
    out.w = std::min(st.width, right + 2 * st.pad);
    out.h = (line + 1) * lh + 2 * vpad;
    uint32_t bg = premulColor(st.bg & 0xFFFFFF, st.bg >> 24);
    out.px.assign(static_cast<size_t>(out.w) * static_cast<size_t>(out.h), bg);

    if (st.shadow) {
        for (const Placed& p : placed) {
            if (p.it.kind != Item::Word)
                continue;
            int px = st.pad + p.x;
            int base = vpad + p.line * lh + font.ascent() + 1;
            for (char32_t c : p.it.text) {
                const Glyph& g = font.glyph(c);
                drawGlyph(out, g, px + 1, base + 1, 0, 153);
                px += g.adv;
            }
        }
    }
    for (const Placed& p : placed) {
        int px = st.pad + p.x;
        int top = vpad + p.line * lh;
        if (p.it.kind == Item::Emote) {
            drawEmote(out, *p.it.img, px, top);
            continue;
        }
        int base = top + font.ascent() + 1;
        for (char32_t c : p.it.text) {
            const Glyph& g = font.glyph(c);
            drawGlyph(out, g, px, base, p.it.color, 255);
            px += g.adv;
        }
    }
    return out;
}

void blit(const Bitmap& b, std::vector<uint32_t>& canvas, int cw, int ch, int y)
{
    int w = std::min(b.w, cw);
    if (w <= 0)
        return;
    for (int r = 0; r < b.h; ++r) {
        int yy = y + r;
        if (yy < 0 || yy >= ch)
            continue;
        std::memcpy(&canvas[static_cast<size_t>(yy) * static_cast<size_t>(cw)],
                    &b.px[static_cast<size_t>(r) * static_cast<size_t>(b.w)],
                    static_cast<size_t>(w) * sizeof(uint32_t));
    }
}

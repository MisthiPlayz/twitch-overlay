#include "render.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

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

inline uint32_t scalePx(uint32_t s, uint32_t a)
{
    uint32_t sa = div255((s >> 24) * a);
    uint32_t r = div255(((s >> 16) & 255) * a);
    uint32_t g = div255(((s >> 8) & 255) * a);
    uint32_t b = div255((s & 255) * a);
    return (sa << 24) | (r << 16) | (g << 8) | b;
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

const uint8_t* textLut(uint32_t rgb, int weight)
{
    constexpr int kBuckets = 32;
    static std::vector<std::array<uint8_t, 256>> tabs(static_cast<size_t>(101 * kBuckets));
    static std::vector<bool> ready(static_cast<size_t>(101 * kBuckets), false);
    weight = std::clamp(weight, -50, 50);
    const int r = static_cast<int>((rgb >> 16) & 255);
    const int g = static_cast<int>((rgb >> 8) & 255);
    const int b = static_cast<int>(rgb & 255);
    const int bucket = std::clamp(((r * 299 + g * 587 + b * 114) / 1000) * kBuckets / 256, 0, kBuckets - 1);
    const size_t idx = static_cast<size_t>((weight + 50) * kBuckets + bucket);
    if (!ready[idx]) {
        const double lum = (static_cast<double>(bucket) + 0.5) / static_cast<double>(kBuckets);
        const double contrast = 0.5 * (1.0 - lum);
        const double e = std::pow(1.6, -static_cast<double>(weight) / 50.0);
        for (int i = 0; i < 256; ++i) {
            const double a = i / 255.0;
            const double boosted = std::min(1.0, a + (1.0 - a) * a * contrast);
            tabs[idx][static_cast<size_t>(i)] = static_cast<uint8_t>(std::lround(255.0 * std::pow(boosted, e)));
        }
        ready[idx] = true;
    }
    return tabs[idx].data();
}

void drawMask(Bitmap& bm, const Mask& m, int ox, int oy, uint32_t rgb, uint32_t scale)
{
    int gx = ox + m.left;
    int gy = oy - m.top;
    for (int row = 0; row < m.h; ++row) {
        int y = gy + row;
        if (y < 0 || y >= bm.h)
            continue;
        uint32_t* dst = bm.px.data() + static_cast<size_t>(y) * static_cast<size_t>(bm.w);
        const uint8_t* src = m.a.data() + static_cast<size_t>(row) * static_cast<size_t>(m.w);
        for (int col = 0; col < m.w; ++col) {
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

void drawBorder(Bitmap& bm, int size, uint32_t rgb, uint32_t alpha)
{
    const uint32_t c = premulColor(rgb, alpha);
    const int t = std::min(size, std::min(bm.w, bm.h) / 2);
    for (int y = 0; y < bm.h; ++y) {
        uint32_t* row = bm.px.data() + static_cast<size_t>(y) * static_cast<size_t>(bm.w);
        const bool edge = y < t || y >= bm.h - t;
        for (int x = 0; x < bm.w; ++x)
            if (edge || x < t || x >= bm.w - t)
                over(row[x], c);
    }
}

void drawGlyph(Bitmap& bm, const Glyph& g, int ox, int oy, uint32_t rgb, uint32_t scale, const uint8_t* lut)
{
    int gx = ox + g.left;
    int gy = oy - g.top;
    for (int row = 0; row < g.h; ++row) {
        int y = gy + row;
        if (y < 0 || y >= bm.h)
            continue;
        uint32_t* dst = bm.px.data() + static_cast<size_t>(y) * static_cast<size_t>(bm.w);
        if (g.color) {
            const uint32_t* src = g.px.data() + static_cast<size_t>(row) * static_cast<size_t>(g.w);
            for (int col = 0; col < g.w; ++col) {
                int x = gx + col;
                if (x < 0 || x >= bm.w)
                    continue;
                uint32_t s = src[col];
                if (!(s >> 24))
                    continue;
                if (scale != 255)
                    s = scalePx(s, scale);
                over(dst[x], s);
            }
            continue;
        }
        const uint8_t* src = g.a.data() + static_cast<size_t>(row) * static_cast<size_t>(g.w);
        for (int col = 0; col < g.w; ++col) {
            int x = gx + col;
            if (x < 0 || x >= bm.w)
                continue;
            uint32_t c = src[col];
            if (lut)
                c = lut[c];
            if (!c)
                continue;
            if (scale != 255)
                c = div255(c * scale);
            over(dst[x], premulColor(rgb, c));
        }
    }
}

void drawFrame(Bitmap& bm, const std::vector<uint32_t>& px, int w, int h, int x, int y, uint32_t alpha)
{
    const int c0 = std::max(0, -x);
    const int c1 = std::min(w, bm.w - x);
    if (c1 <= c0)
        return;
    for (int row = 0; row < h; ++row) {
        int yy = y + row;
        if (yy < 0 || yy >= bm.h)
            continue;
        const uint32_t* src = px.data() + static_cast<size_t>(row) * static_cast<size_t>(w);
        uint32_t* dst = bm.px.data() + static_cast<size_t>(yy) * static_cast<size_t>(bm.w) + static_cast<size_t>(x);
        for (int c = c0; c < c1; ++c) {
            uint32_t s = src[c];
            if (!(s >> 24))
                continue;
            if (alpha != 255)
                s = scalePx(s, alpha);
            over(dst[c], s);
        }
    }
}

struct GlyphRef {
    const Glyph* g = nullptr;
    const Mask* ol = nullptr;
    int x = 0;
};

struct Pen {
    float x = 0.0f;
    const Glyph* prev = nullptr;
};

struct Item {
    enum Kind { Word, Emote, Space } kind = Word;
    std::vector<GlyphRef> glyphs;
    EmoteStore::Image img;
    int w = 0;
    int dy = 0;
    uint32_t color = 0;
    uint32_t alpha = 255;
};

constexpr int kBadgeGap = 3;

uint32_t badgeBit(const std::string& badge)
{
    const std::string set = badge.substr(0, badge.find('/'));
    if (set == "broadcaster")
        return BadgeBroadcaster;
    if (set == "moderator" || set == "lead_moderator")
        return BadgeModerator;
    if (set == "vip")
        return BadgeVip;
    if (set == "subscriber" || set == "founder")
        return BadgeSubscriber;
    return BadgeOther;
}

struct Placed {
    Item it;
    int x;
    int line;
};

void pushText(Font& font, char32_t c, Pen& pen, std::vector<GlyphRef>& out)
{
    const Glyph& base = font.glyph(c, 0);
    if (pen.prev)
        pen.x += font.kern(*pen.prev, base);
    int ix = static_cast<int>(std::floor(pen.x));
    int sub = static_cast<int>(std::floor((pen.x - static_cast<float>(ix)) * 4.0f + 0.5f));
    if (sub >= 4) {
        sub = 0;
        ++ix;
    }
    const Glyph& g = sub ? font.glyph(c, sub) : base;
    out.push_back({&g, font.outline(c, sub), ix});
    pen.x += base.advf;
    pen.prev = &base;
}

void pushColor(const Glyph* g, Pen& pen, std::vector<GlyphRef>& out)
{
    const int ix = static_cast<int>(std::lround(pen.x));
    out.push_back({g, nullptr, ix});
    pen.x = static_cast<float>(ix + g->adv);
    pen.prev = nullptr;
}

void appendCluster(Font& font, const std::u32string& seq, Pen& pen, std::vector<GlyphRef>& out)
{
    if (const Glyph* g = font.emoji(seq)) {
        pushColor(g, pen, out);
        return;
    }
    if (seq.find(char32_t(0x200D)) != std::u32string::npos) {
        size_t start = 0;
        for (;;) {
            size_t z = seq.find(char32_t(0x200D), start);
            size_t end = z == std::u32string::npos ? seq.size() : z;
            if (end > start)
                appendCluster(font, seq.substr(start, end - start), pen, out);
            if (z == std::u32string::npos)
                break;
            start = z + 1;
        }
        return;
    }
    for (char32_t c : seq) {
        if (c == 0xFE0F || c == 0xFE0E || (c >= 0xE0020 && c <= 0xE007F))
            continue;
        if (c > 0x7F) {
            if (const Glyph* g = font.emoji(std::u32string(1, c))) {
                pushColor(g, pen, out);
                continue;
            }
        }
        pushText(font, c, pen, out);
    }
}

Item makeWord(Font& font, const std::u32string& s, uint32_t color, uint32_t alpha)
{
    Item it;
    it.kind = Item::Word;
    it.color = color;
    it.alpha = alpha;
    it.glyphs.reserve(s.size());
    Pen pen;
    size_t i = 0;
    while (i < s.size()) {
        size_t len = emojiLength(s, i);
        if (len > 0) {
            appendCluster(font, s.substr(i, len), pen, it.glyphs);
            i += len;
            continue;
        }
        pushText(font, s[i], pen, it.glyphs);
        ++i;
    }
    it.w = static_cast<int>(std::ceil(pen.x));
    return it;
}

}

Bitmap rasterize(const ChatMsg& m, const Style& st, Font& font, EmoteStore& emotes)
{
    Bitmap out;
    const int lh = lineHeightOf(font);
    const int ext = font.outlineExtent();
    const int bw = st.border ? std::clamp(st.borderSize, 1, 32) : 0;
    const int hp = std::max(st.pad, ext) + bw;
    const int maxW = std::max(lh, st.width - 2 * hp - (font.height() + 5) / 6);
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
    items.reserve(m.text.size() / 4 + 8);

    const uint32_t userA = static_cast<uint32_t>(std::clamp(st.userAlpha, 0, 255));
    const uint32_t textA = static_cast<uint32_t>(std::clamp(st.textAlpha, 0, 255));
    const uint32_t emoteA = static_cast<uint32_t>(std::clamp(st.emoteAlpha, 0, 255));

    auto addImage = [&](Fetch f, const EmoteStore::Image& img, int pendingW, uint32_t alpha, int gap, bool center) {
        if (f == Fetch::Failed)
            return false;
        Item e;
        e.kind = Item::Emote;
        e.alpha = alpha;
        if (f == Fetch::Ready) {
            e.img = img;
            e.w = img->w + gap;
            if (center)
                e.dy = std::max(0, (lh - img->h) / 2);
        } else {
            e.w = pendingW + gap;
            out.pending = true;
        }
        items.push_back(std::move(e));
        return true;
    };

    if (!m.system) {
        if (st.badges) {
            int shown = 0;
            for (const std::string& badge : m.badges) {
                if (shown >= 6)
                    break;
                if (!(st.badges & badgeBit(badge)))
                    continue;
                std::string id;
                if (!emotes.lookupBadge(badge, id))
                    continue;
                EmoteStore::Image img;
                Fetch f = emotes.get(id, img);
                if (addImage(f, img, emotes.badgeHeight(), userA, kBadgeGap, true))
                    ++shown;
            }
        }
        std::u32string head = m.user;
        if (!m.action)
            head += U':';
        items.push_back(makeWord(font, head, userRgb, userA));
        Item sp;
        sp.kind = Item::Space;
        sp.w = spaceW;
        items.push_back(sp);
    }

    const std::u32string& text = m.text;
    const size_t n = text.size();
    std::u32string word;
    auto flush = [&]() {
        if (word.empty())
            return;
        std::string key;
        if (!m.system && emotes.lookup(word, key)) {
            EmoteStore::Image img;
            Fetch f = emotes.get(key, img);
            if (addImage(f, img, lh, emoteA, 0, false)) {
                word.clear();
                return;
            }
        }
        items.push_back(makeWord(font, word, bodyRgb, textA));
        word.clear();
    };
    size_t ei = 0;
    size_t i = 0;
    while (i < n) {
        while (ei < m.emotes.size() && m.emotes[ei].start < i)
            ++ei;
        if (ei < m.emotes.size() && m.emotes[ei].start == i) {
            flush();
            const EmoteSpan& sp = m.emotes[ei];
            EmoteStore::Image img;
            Fetch f = emotes.get(sp.id, img);
            if (!addImage(f, img, lh, emoteA, 0, false))
                items.push_back(makeWord(font, text.substr(sp.start, sp.end - sp.start + 1), bodyRgb, textA));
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
            const size_t count = it.glyphs.size();
            auto beginOf = [&](size_t k) { return k < count ? it.glyphs[k].x : it.w; };
            size_t start = 0;
            while (start < count) {
                const int x0 = it.glyphs[start].x;
                size_t k = start + 1;
                while (k < count && beginOf(k + 1) - x0 <= maxW)
                    ++k;
                Item part;
                part.kind = Item::Word;
                part.glyphs.reserve(k - start);
                for (size_t gi = start; gi < k; ++gi) {
                    GlyphRef r = it.glyphs[gi];
                    r.x -= x0;
                    part.glyphs.push_back(r);
                }
                part.w = beginOf(k) - x0;
                part.color = it.color;
                part.alpha = it.alpha;
                const int w = part.w;
                placed.push_back({std::move(part), 0, line});
                right = std::max(right, w);
                x = w;
                start = k;
                if (start < count) {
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

    const int vpad = 2 + ext + bw;
    const int asc = font.ascent();
    int inkL = 0;
    int inkR = 0;
    int overTop = 0;
    int overBot = 0;
    auto account = [&](int x, int w, int gtop, int gh) {
        if (w <= 0 || gh <= 0)
            return;
        inkL = std::min(inkL, x);
        inkR = std::max(inkR, x + w);
        overTop = std::max(overTop, gtop - (asc + 1));
        overBot = std::max(overBot, gh - gtop - (lh - asc - 1));
    };
    for (const Placed& p : placed) {
        if (p.it.kind != Item::Word)
            continue;
        for (const GlyphRef& r : p.it.glyphs) {
            account(p.x + r.x + r.g->left, r.g->w, r.g->top, r.g->h);
            if (r.ol)
                account(p.x + r.x + r.ol->left, r.ol->w, r.ol->top, r.ol->h);
        }
    }
    const int originX = std::max(hp, 1 - inkL);
    const int vpadT = std::max(vpad, overTop + 1);
    const int vpadB = std::max(vpad, overBot + 1);
    out.w = std::min(st.width + (originX - hp), std::max(originX + right + hp, originX + inkR + 1));
    out.h = (line + 1) * lh + vpadT + vpadB;
    uint32_t bg = premulColor(st.bg & 0xFFFFFF, st.bg >> 24);
    out.px.assign(static_cast<size_t>(out.w) * static_cast<size_t>(out.h), bg);

    if (bw > 0)
        drawBorder(out, bw, st.borderColor & 0xFFFFFF, static_cast<uint32_t>(std::clamp(st.borderAlpha, 0, 255)));

    const uint32_t outlineA = static_cast<uint32_t>(std::clamp(st.outlineAlpha, 0, 255));
    if (ext > 0) {
        for (const Placed& p : placed) {
            if (p.it.kind != Item::Word)
                continue;
            const int px = originX + p.x;
            const int base = vpadT + p.line * lh + font.ascent() + 1;
            const uint32_t a = div255(outlineA * p.it.alpha);
            for (const GlyphRef& r : p.it.glyphs)
                if (r.ol)
                    drawMask(out, *r.ol, px + r.x, base, st.outlineColor & 0xFFFFFF, a);
        }
    }

    bool hasAnim = false;
    for (const Placed& p : placed) {
        const int px = originX + p.x;
        const int top = vpadT + p.line * lh;
        if (p.it.kind == Item::Emote) {
            if (!p.it.img)
                continue;
            if (p.it.img->animated()) {
                hasAnim = true;
                continue;
            }
            drawFrame(out, p.it.img->px, p.it.img->w, p.it.img->h, px, top + p.it.dy, p.it.alpha);
            continue;
        }
        if (p.it.kind != Item::Word)
            continue;
        const int base = top + font.ascent() + 1;
        for (const GlyphRef& r : p.it.glyphs)
            drawGlyph(out, *r.g, px + r.x, base, p.it.color, p.it.alpha, r.g->color ? nullptr : textLut(p.it.color, st.weight));
    }
    if (hasAnim) {
        out.base = out.px;
        for (const Placed& p : placed) {
            if (p.it.kind != Item::Emote || !p.it.img || !p.it.img->animated())
                continue;
            Anim a;
            a.x = originX + p.x;
            a.y = vpadT + p.line * lh + p.it.dy;
            a.img = p.it.img;
            a.alpha = p.it.alpha;
            drawFrame(out, a.img->px, a.img->w, a.img->h, a.x, a.y, a.alpha);
            out.anims.push_back(std::move(a));
        }
    }
    return out;
}

bool advanceAnims(Bitmap& b, long long ms, long long& remain)
{
    bool changed = false;
    for (Anim& a : b.anims) {
        long long rem = 0;
        const size_t idx = a.img->frameAt(ms, &rem);
        if (rem < remain)
            remain = rem;
        if (idx == a.cur)
            continue;
        a.cur = idx;
        const int c0 = std::max(0, -a.x);
        const int c1 = std::min(a.img->w, b.w - a.x);
        if (c1 > c0) {
            for (int r = 0; r < a.img->h; ++r) {
                const int yy = a.y + r;
                if (yy < 0 || yy >= b.h)
                    continue;
                const size_t off = static_cast<size_t>(yy) * static_cast<size_t>(b.w) + static_cast<size_t>(a.x + c0);
                std::memcpy(&b.px[off], &b.base[off], static_cast<size_t>(c1 - c0) * sizeof(uint32_t));
            }
        }
        drawFrame(b, a.img->frame(idx), a.img->w, a.img->h, a.x, a.y, a.alpha);
        changed = true;
    }
    return changed;
}

namespace {

uint32_t sampleBilinear(const Bitmap& b, float u, float v, int minRow)
{
    float fu = std::clamp(u, 0.0f, static_cast<float>(b.w - 1));
    float fv = std::clamp(v, static_cast<float>(minRow), static_cast<float>(b.h - 1));
    int x0 = static_cast<int>(fu);
    int y0 = static_cast<int>(fv);
    int x1 = std::min(x0 + 1, b.w - 1);
    int y1 = std::min(y0 + 1, b.h - 1);
    uint32_t wx = static_cast<uint32_t>((fu - static_cast<float>(x0)) * 256.0f);
    uint32_t wy = static_cast<uint32_t>((fv - static_cast<float>(y0)) * 256.0f);
    const uint32_t* p00 = &b.px[static_cast<size_t>(y0) * static_cast<size_t>(b.w)];
    const uint32_t* p10 = &b.px[static_cast<size_t>(y1) * static_cast<size_t>(b.w)];
    uint32_t out = 0;
    for (int shift = 0; shift < 32; shift += 8) {
        uint32_t c00 = (p00[x0] >> shift) & 255;
        uint32_t c01 = (p00[x1] >> shift) & 255;
        uint32_t c10 = (p10[x0] >> shift) & 255;
        uint32_t c11 = (p10[x1] >> shift) & 255;
        uint32_t top = c00 * (256 - wx) + c01 * wx;
        uint32_t bot = c10 * (256 - wx) + c11 * wx;
        uint32_t c = (top * (256 - wy) + bot * wy + 32768) >> 16;
        out |= std::min(255u, c) << shift;
    }
    return out;
}

}

uint32_t premultiplied(uint32_t argb)
{
    return premulColor(argb & 0xFFFFFF, argb >> 24);
}

void unpremultiply(std::vector<uint32_t>& px)
{
    uint32_t prevIn = 0;
    uint32_t prevOut = 0;
    for (uint32_t& p : px) {
        const uint32_t a = p >> 24;
        if (a == 255)
            continue;
        if (a == 0) {
            p = 0;
            continue;
        }
        if (p == prevIn) {
            p = prevOut;
            continue;
        }
        prevIn = p;
        uint32_t r = std::min(255u, (((p >> 16) & 255) * 255 + a / 2) / a);
        uint32_t g = std::min(255u, (((p >> 8) & 255) * 255 + a / 2) / a);
        uint32_t b = std::min(255u, ((p & 255) * 255 + a / 2) / a);
        p = (a << 24) | (r << 16) | (g << 8) | b;
        prevOut = p;
    }
}

void blit(const Bitmap& b, std::vector<uint32_t>& canvas, int cw, int ch, int y, const BlitFx& fx)
{
    if (b.w <= 0 || b.h <= 0 || fx.alpha <= 0)
        return;
    const int vis = fx.visH < 0 ? b.h : std::min(fx.visH, b.h);
    if (vis <= 0)
        return;
    const int srcTop = b.h - vis;
    const uint32_t a = static_cast<uint32_t>(std::min(fx.alpha, 255));

    if (std::fabs(fx.scale - 1.0f) <= 0.002f) {
        const int x0 = fx.dx;
        const int c0 = std::max(0, -x0);
        const int c1 = std::min(b.w, cw - x0);
        if (c1 <= c0)
            return;
        for (int r = 0; r < vis; ++r) {
            int yy = y + fx.dy + r;
            if (yy < 0 || yy >= ch)
                continue;
            const uint32_t* src = &b.px[static_cast<size_t>(srcTop + r) * static_cast<size_t>(b.w)];
            uint32_t* dst = &canvas[static_cast<size_t>(yy) * static_cast<size_t>(cw)];
            if (a == 255) {
                for (int c = c0; c < c1; ++c)
                    over(dst[x0 + c], src[c]);
            } else {
                for (int c = c0; c < c1; ++c)
                    over(dst[x0 + c], scalePx(src[c], a));
            }
        }
        return;
    }

    const float sc = std::max(fx.scale, 0.01f);
    const float cx = static_cast<float>(fx.dx) + static_cast<float>(b.w) * 0.5f;
    const float cy = static_cast<float>(y + fx.dy) + static_cast<float>(vis) * 0.5f;
    const float left = cx - static_cast<float>(b.w) * sc * 0.5f;
    const float top = cy - static_cast<float>(vis) * sc * 0.5f;
    const int xa = std::max(0, static_cast<int>(std::floor(left)));
    const int xb = std::min(cw, static_cast<int>(std::ceil(left + static_cast<float>(b.w) * sc)));
    const int ya = std::max(0, static_cast<int>(std::floor(top)));
    const int yb = std::min(ch, static_cast<int>(std::ceil(top + static_cast<float>(vis) * sc)));
    for (int yy = ya; yy < yb; ++yy) {
        float v = (static_cast<float>(yy) + 0.5f - top) / sc - 0.5f;
        if (v < -0.5f || v > static_cast<float>(vis) - 0.5f)
            continue;
        uint32_t* dst = &canvas[static_cast<size_t>(yy) * static_cast<size_t>(cw)];
        for (int xx = xa; xx < xb; ++xx) {
            float u = (static_cast<float>(xx) + 0.5f - left) / sc - 0.5f;
            if (u < -0.5f || u > static_cast<float>(b.w) - 0.5f)
                continue;
            uint32_t s = sampleBilinear(b, u, v + static_cast<float>(srcTop), srcTop);
            over(dst[xx], a == 255 ? s : scalePx(s, a));
        }
    }
}

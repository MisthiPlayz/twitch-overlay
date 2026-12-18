#include "font.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fontconfig/fontconfig.h>
#include <hb.h>

namespace {

struct Tap {
    int i;
    float w;
};

void makeTaps(int s, int d, std::vector<std::vector<Tap>>& taps)
{
    taps.assign(static_cast<size_t>(d), std::vector<Tap>());
    const float r = static_cast<float>(s) / static_cast<float>(d);
    for (int o = 0; o < d; ++o) {
        std::vector<Tap>& t = taps[static_cast<size_t>(o)];
        if (r <= 1.0f) {
            float f = (static_cast<float>(o) + 0.5f) * r - 0.5f;
            if (f < 0.0f)
                f = 0.0f;
            const int i0 = std::min(static_cast<int>(f), s - 1);
            const int i1 = std::min(i0 + 1, s - 1);
            const float k = f - static_cast<float>(i0);
            if (i1 == i0 || k <= 0.0f) {
                t.push_back({i0, 1.0f});
            } else {
                t.push_back({i0, 1.0f - k});
                t.push_back({i1, k});
            }
        } else {
            const float a = static_cast<float>(o) * r;
            const float b = static_cast<float>(o + 1) * r;
            const int i0 = static_cast<int>(std::floor(a));
            const int i1 = std::min(s, static_cast<int>(std::ceil(b)));
            float total = 0.0f;
            for (int i = i0; i < i1; ++i) {
                const float w = std::min(b, static_cast<float>(i + 1)) - std::max(a, static_cast<float>(i));
                if (w > 0.0f) {
                    t.push_back({i, w});
                    total += w;
                }
            }
            if (t.empty()) {
                t.push_back({std::min(i0, s - 1), 1.0f});
            } else {
                for (Tap& k : t)
                    k.w /= total;
            }
        }
    }
}

inline bool inRange(char32_t c, char32_t lo, char32_t hi)
{
    return c >= lo && c <= hi;
}

inline bool isRegional(char32_t c)
{
    return inRange(c, 0x1F1E6, 0x1F1FF);
}

inline bool isSkinTone(char32_t c)
{
    return inRange(c, 0x1F3FB, 0x1F3FF);
}

inline bool isTag(char32_t c)
{
    return inRange(c, 0xE0020, 0xE007F);
}

bool isEmojiPresentation(char32_t c)
{
    if (inRange(c, 0x1F300, 0x1FAFF))
        return true;
    static const char32_t ranges[][2] = {
        {0x231A, 0x231B}, {0x23E9, 0x23EC}, {0x23F0, 0x23F0}, {0x23F3, 0x23F3}, {0x25FD, 0x25FE},
        {0x2614, 0x2615}, {0x2648, 0x2653}, {0x267F, 0x267F}, {0x2693, 0x2693}, {0x26A1, 0x26A1},
        {0x26AA, 0x26AB}, {0x26BD, 0x26BE}, {0x26C4, 0x26C5}, {0x26CE, 0x26CE}, {0x26D4, 0x26D4},
        {0x26EA, 0x26EA}, {0x26F2, 0x26F3}, {0x26F5, 0x26F5}, {0x26FA, 0x26FA}, {0x26FD, 0x26FD},
        {0x2705, 0x2705}, {0x270A, 0x270B}, {0x2728, 0x2728}, {0x274C, 0x274C}, {0x274E, 0x274E},
        {0x2753, 0x2755}, {0x2757, 0x2757}, {0x2795, 0x2797}, {0x27B0, 0x27B0}, {0x27BF, 0x27BF},
        {0x2B1B, 0x2B1C}, {0x2B50, 0x2B50}, {0x2B55, 0x2B55}, {0x1F004, 0x1F004}, {0x1F0CF, 0x1F0CF},
        {0x1F18E, 0x1F18E}, {0x1F191, 0x1F19A}, {0x1F201, 0x1F201}, {0x1F21A, 0x1F21A},
        {0x1F22F, 0x1F22F}, {0x1F232, 0x1F23A}, {0x1F250, 0x1F251},
    };
    for (const auto& r : ranges)
        if (c >= r[0] && c <= r[1])
            return true;
    return false;
}

bool isTextEmoji(char32_t c)
{
    return c == 0xA9 || c == 0xAE || c == 0x203C || c == 0x2049 || c == 0x2122 || c == 0x2139
        || inRange(c, 0x2194, 0x21AA) || inRange(c, 0x231A, 0x23FF) || c == 0x24C2 || inRange(c, 0x25AA, 0x25FE)
        || inRange(c, 0x2600, 0x27BF) || inRange(c, 0x2934, 0x2935) || inRange(c, 0x2B05, 0x2B55) || c == 0x3030
        || c == 0x303D || c == 0x3297 || c == 0x3299 || inRange(c, 0x1F000, 0x1FAFF);
}

bool isInvisible(char32_t c)
{
    return c < 0x20 || inRange(c, 0x200B, 0x200F) || inRange(c, 0xFE00, 0xFE0F) || c == 0x2060 || c == 0xFEFF
        || c == 0x20E3 || inRange(c, 0xE0000, 0xE007F);
}

std::string lowered(const FcChar8* s)
{
    std::string o(reinterpret_cast<const char*>(s));
    for (char& c : o)
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c + 32);
    return o;
}

}

void resizePremultiplied(const uint32_t* src, int sw, int sh, int dw, int dh, std::vector<uint32_t>& dst)
{
    dst.assign(static_cast<size_t>(dw) * static_cast<size_t>(dh), 0);
    if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0)
        return;
    std::vector<std::vector<Tap>> tx;
    std::vector<std::vector<Tap>> ty;
    makeTaps(sw, dw, tx);
    makeTaps(sh, dh, ty);
    for (int y = 0; y < dh; ++y) {
        const std::vector<Tap>& rows = ty[static_cast<size_t>(y)];
        for (int x = 0; x < dw; ++x) {
            const std::vector<Tap>& cols = tx[static_cast<size_t>(x)];
            float acc[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            for (const Tap& r : rows) {
                const uint32_t* line = src + static_cast<size_t>(r.i) * static_cast<size_t>(sw);
                for (const Tap& c : cols) {
                    const float w = r.w * c.w;
                    const uint32_t p = line[c.i];
                    acc[0] += w * static_cast<float>(p & 255);
                    acc[1] += w * static_cast<float>((p >> 8) & 255);
                    acc[2] += w * static_cast<float>((p >> 16) & 255);
                    acc[3] += w * static_cast<float>(p >> 24);
                }
            }
            uint32_t out = 0;
            for (int k = 0; k < 4; ++k) {
                int v = static_cast<int>(acc[k] + 0.5f);
                v = std::clamp(v, 0, 255);
                out |= static_cast<uint32_t>(v) << (8 * k);
            }
            dst[static_cast<size_t>(y) * static_cast<size_t>(dw) + static_cast<size_t>(x)] = out;
        }
    }
}

size_t emojiLength(const std::u32string& s, size_t i)
{
    const size_t n = s.size();
    const char32_t c = s[i];
    if ((c >= U'0' && c <= U'9') || c == U'#' || c == U'*') {
        size_t k = i + 1;
        if (k < n && s[k] == 0xFE0F)
            ++k;
        if (k < n && s[k] == 0x20E3)
            return k + 1 - i;
        return 0;
    }
    if (isRegional(c))
        return (i + 1 < n && isRegional(s[i + 1])) ? 2 : 1;
    const bool vs16 = i + 1 < n && s[i + 1] == 0xFE0F;
    const bool vs15 = i + 1 < n && s[i + 1] == 0xFE0E;
    if (vs15 || !(isEmojiPresentation(c) || (vs16 && isTextEmoji(c))))
        return 0;
    size_t k = i + 1;
    for (;;) {
        if (k < n && s[k] == 0xFE0F)
            ++k;
        if (k < n && isSkinTone(s[k]))
            ++k;
        if (k < n && s[k] == 0xFE0F)
            ++k;
        while (k < n && isTag(s[k]))
            ++k;
        if (k + 1 < n && s[k] == 0x200D && (isEmojiPresentation(s[k + 1]) || isTextEmoji(s[k + 1]))) {
            k += 2;
            continue;
        }
        break;
    }
    return k - i;
}

Font::~Font()
{
    release();
    if (stroker_)
        FT_Stroker_Done(stroker_);
    if (lib_)
        FT_Done_FreeType(lib_);
}

void Font::release()
{
    for (Face& f : faces_) {
        if (f.hb)
            hb_font_destroy(f.hb);
        if (f.face)
            FT_Done_Face(f.face);
    }
    faces_.clear();
    for (ColorFace& f : color_) {
        if (f.hb)
            hb_font_destroy(f.hb);
        if (f.face)
            FT_Done_Face(f.face);
    }
    color_.clear();
    cache_.clear();
    ocache_.clear();
    ecache_.clear();
    kcache_.clear();
    ascent_ = 0;
    height_ = 0;
}

FT_Face Font::open(Face& f)
{
    if (f.face)
        return f.face;
    if (f.tried)
        return nullptr;
    f.tried = true;
    FT_Face face = nullptr;
    if (FT_New_Face(lib_, f.path.c_str(), f.index, &face))
        return nullptr;
    if (!FT_IS_SCALABLE(face) || FT_HAS_COLOR(face) || FT_Set_Pixel_Sizes(face, 0, static_cast<FT_UInt>(px_))) {
        FT_Done_Face(face);
        return nullptr;
    }
    hb_blob_t* blob = hb_blob_create_from_file(f.path.c_str());
    if (hb_blob_get_length(blob) > 0) {
        hb_face_t* hf = hb_face_create(blob, static_cast<unsigned int>(f.index) & 0xFFFFu);
        f.hb = hb_font_create(hf);
        hb_face_destroy(hf);
        if (f.hb) {
            hb_font_set_scale(f.hb, px_ * 64, px_ * 64);
            hb_font_set_ppem(f.hb, static_cast<unsigned int>(px_), static_cast<unsigned int>(px_));
        }
    }
    hb_blob_destroy(blob);
    f.face = face;
    return face;
}

FT_Face Font::openColor(ColorFace& f)
{
    if (f.face)
        return f.face;
    if (f.tried)
        return nullptr;
    f.tried = true;
    FT_Face face = nullptr;
    if (FT_New_Face(lib_, f.path.c_str(), f.index, &face))
        return nullptr;

    bool ok = FT_HAS_COLOR(face) != 0;
    float scale = 1.0f;
    if (ok) {
        if (FT_HAS_FIXED_SIZES(face) && face->num_fixed_sizes > 0) {
            int best = -1;
            float bestPpem = 0.0f;
            for (int i = 0; i < face->num_fixed_sizes; ++i) {
                float ppem = static_cast<float>(face->available_sizes[i].y_ppem) / 64.0f;
                if (ppem <= 0.0f)
                    ppem = static_cast<float>(face->available_sizes[i].height);
                if (ppem <= 0.0f)
                    continue;
                if (best < 0) {
                    best = i;
                    bestPpem = ppem;
                    continue;
                }
                const bool bestBig = bestPpem >= static_cast<float>(px_);
                const bool big = ppem >= static_cast<float>(px_);
                if ((big && (!bestBig || ppem < bestPpem)) || (!big && !bestBig && ppem > bestPpem)) {
                    best = i;
                    bestPpem = ppem;
                }
            }
            ok = best >= 0 && FT_Select_Size(face, best) == 0;
            if (ok)
                scale = static_cast<float>(px_) / bestPpem;
        } else {
            ok = FT_IS_SCALABLE(face) && FT_Set_Pixel_Sizes(face, 0, static_cast<FT_UInt>(px_)) == 0;
        }
    }

    hb_font_t* hb = nullptr;
    if (ok) {
        hb_blob_t* blob = hb_blob_create_from_file(f.path.c_str());
        if (hb_blob_get_length(blob) > 0) {
            hb_face_t* hf = hb_face_create(blob, static_cast<unsigned int>(f.index) & 0xFFFFu);
            hb = hb_font_create(hf);
            hb_face_destroy(hf);
        }
        hb_blob_destroy(blob);
        ok = hb != nullptr;
    }
    if (!ok) {
        FT_Done_Face(face);
        return nullptr;
    }
    f.face = face;
    f.hb = hb;
    f.scale = scale;
    return face;
}

void Font::findColorFaces()
{
    struct Cand {
        std::string path;
        int index;
        int rank;
    };
    std::vector<Cand> found;

    auto add = [&](FcFontSet* set) {
        if (!set)
            return;
        for (int i = 0; i < set->nfont; ++i) {
            FcChar8* file = nullptr;
            if (FcPatternGetString(set->fonts[i], FC_FILE, 0, &file) != FcResultMatch)
                continue;
            int idx = 0;
            FcPatternGetInteger(set->fonts[i], FC_INDEX, 0, &idx);
            std::string path(reinterpret_cast<const char*>(file));
            bool dup = false;
            for (const Cand& c : found)
                if (c.path == path && c.index == idx)
                    dup = true;
            if (dup)
                continue;
            int rank = 2;
            FcChar8* fam = nullptr;
            if (FcPatternGetString(set->fonts[i], FC_FAMILY, 0, &fam) == FcResultMatch) {
                std::string name = lowered(fam);
                if (name == "noto color emoji")
                    rank = 0;
                else if (name.find("emoji") != std::string::npos)
                    rank = 1;
            }
            found.push_back({path, idx, rank});
        }
        FcFontSetDestroy(set);
    };

    FcObjectSet* os = FcObjectSetBuild(FC_FILE, FC_INDEX, FC_FAMILY, nullptr);
    if (!os)
        return;
#ifdef FC_COLOR
    {
        FcPattern* pat = FcPatternCreate();
        FcPatternAddBool(pat, FC_COLOR, FcTrue);
        add(FcFontList(nullptr, pat, os));
        FcPatternDestroy(pat);
    }
#endif
    static const char* const names[] = {"Noto Color Emoji", "Twemoji Mozilla", "Twitter Color Emoji",
                                        "Apple Color Emoji", "Segoe UI Emoji",  "JoyPixels",
                                        "EmojiOne Color",    "Blobmoji"};
    for (const char* name : names) {
        FcPattern* pat = FcPatternCreate();
        FcPatternAddString(pat, FC_FAMILY, reinterpret_cast<const FcChar8*>(name));
        add(FcFontList(nullptr, pat, os));
        FcPatternDestroy(pat);
    }
    FcObjectSetDestroy(os);

    std::stable_sort(found.begin(), found.end(), [](const Cand& a, const Cand& b) { return a.rank < b.rank; });
    for (size_t i = 0; i < found.size() && color_.size() < 6; ++i)
        color_.push_back({found[i].path, found[i].index, nullptr, nullptr, 1.0f, false});
}

bool Font::load(const std::string& family, bool bold, bool italic, int px)
{
    release();
    if (!lib_ && FT_Init_FreeType(&lib_))
        return false;
    px_ = px;

    FcPattern* pat = FcPatternCreate();
    FcPatternAddString(pat, FC_FAMILY, reinterpret_cast<const FcChar8*>(family.c_str()));
    FcPatternAddInteger(pat, FC_WEIGHT, bold ? FC_WEIGHT_BOLD : FC_WEIGHT_REGULAR);
    FcPatternAddInteger(pat, FC_SLANT, italic ? FC_SLANT_ITALIC : FC_SLANT_ROMAN);
    FcPatternAddBool(pat, FC_SCALABLE, FcTrue);
    FcConfigSubstitute(nullptr, pat, FcMatchPattern);
    FcDefaultSubstitute(pat);
    FcResult res;
    FcFontSet* set = FcFontSort(nullptr, pat, FcTrue, nullptr, &res);
    if (set) {
        for (int i = 0; i < set->nfont && faces_.size() < 16; ++i) {
            FcChar8* file = nullptr;
            int idx = 0;
            if (FcPatternGetString(set->fonts[i], FC_FILE, 0, &file) != FcResultMatch)
                continue;
#ifdef FC_COLOR
            FcBool color = FcFalse;
            if (FcPatternGetBool(set->fonts[i], FC_COLOR, 0, &color) == FcResultMatch && color)
                continue;
#endif
            FcPatternGetInteger(set->fonts[i], FC_INDEX, 0, &idx);
            faces_.push_back({reinterpret_cast<const char*>(file), idx, nullptr, nullptr, false});
        }
        FcFontSetDestroy(set);
    }
    FcPatternDestroy(pat);

    FT_Face primary = nullptr;
    for (size_t i = 0; i < faces_.size() && !primary; ++i) {
        primary = open(faces_[i]);
        if (primary && i > 0)
            std::swap(faces_[0], faces_[i]);
    }
    if (!primary)
        return false;

    const FT_Size_Metrics& m = primary->size->metrics;
    ascent_ = static_cast<int>((m.ascender + 63) >> 6);
    int descent = static_cast<int>((-m.descender + 63) >> 6);
    height_ = ascent_ + descent;

    findColorFaces();
    return height_ > 0;
}

const Glyph& Font::glyph(char32_t c, int sub)
{
    sub = std::clamp(sub, 0, 3);
    const uint32_t key = (static_cast<uint32_t>(c) << 2) | static_cast<uint32_t>(sub);
    auto it = cache_.find(key);
    if (it != cache_.end())
        return it->second;

    Glyph g;
    g.cp = c;
    if (isInvisible(c))
        return cache_.emplace(key, std::move(g)).first->second;

    bool found = false;
    for (size_t fi = 0; fi < faces_.size() && !found; ++fi) {
        FT_Face face = open(faces_[fi]);
        if (!face)
            continue;
        FT_UInt gi = FT_Get_Char_Index(face, c);
        if (!gi)
            continue;
        if (FT_Load_Glyph(face, gi, FT_LOAD_NO_BITMAP | FT_LOAD_TARGET_LIGHT)) {
            if (FT_Load_Glyph(face, gi, FT_LOAD_RENDER | FT_LOAD_TARGET_LIGHT))
                continue;
        } else if (face->glyph->format == FT_GLYPH_FORMAT_OUTLINE) {
            FT_Outline_Translate(&face->glyph->outline, sub * 16, 0);
            if (FT_Render_Glyph(face->glyph, FT_RENDER_MODE_NORMAL))
                continue;
        }
        FT_GlyphSlot slot = face->glyph;
        const FT_Bitmap& bmp = slot->bitmap;
        if (bmp.pixel_mode != FT_PIXEL_MODE_GRAY && bmp.width > 0)
            continue;
        g.w = static_cast<int>(bmp.width);
        g.h = static_cast<int>(bmp.rows);
        g.a.resize(static_cast<size_t>(g.w) * static_cast<size_t>(g.h));
        for (int r = 0; r < g.h; ++r) {
            const unsigned char* row = bmp.pitch >= 0 ? bmp.buffer + static_cast<long>(r) * bmp.pitch
                                                       : bmp.buffer + static_cast<long>(g.h - 1 - r) * (-bmp.pitch);
            std::memcpy(&g.a[static_cast<size_t>(r) * static_cast<size_t>(g.w)], row, static_cast<size_t>(g.w));
        }
        g.left = slot->bitmap_left;
        g.top = slot->bitmap_top;
        g.advf = static_cast<float>(slot->linearHoriAdvance) / 65536.0f;
        if (g.advf <= 0.0f)
            g.advf = static_cast<float>(slot->advance.x) / 64.0f;
        g.adv = static_cast<int>(std::lround(g.advf));
        g.face = static_cast<int>(fi);
        found = true;
    }
    if (!found) {
        g.advf = static_cast<float>(px_) / 2.0f;
        g.adv = px_ / 2;
    }
    return cache_.emplace(key, std::move(g)).first->second;
}

float Font::pairAdvance(Face& f, char32_t a, char32_t b)
{
    if (!f.hb)
        return 0.0f;
    hb_buffer_t* buf = hb_buffer_create();
    const uint32_t text[2] = {static_cast<uint32_t>(a), static_cast<uint32_t>(b)};
    hb_buffer_add_utf32(buf, text, 2, 0, 2);
    hb_buffer_set_direction(buf, HB_DIRECTION_LTR);
    hb_buffer_set_script(buf, HB_SCRIPT_COMMON);
    hb_buffer_set_flags(buf, HB_BUFFER_FLAG_REMOVE_DEFAULT_IGNORABLES);
    hb_shape(f.hb, buf, nullptr, 0);
    unsigned int n = 0;
    hb_glyph_info_t* info = hb_buffer_get_glyph_infos(buf, &n);
    hb_glyph_position_t* pos = hb_buffer_get_glyph_positions(buf, &n);
    float adv = 0.0f;
    if (n == 2 && info && pos)
        adv = static_cast<float>(pos[0].x_advance) / 64.0f;
    hb_buffer_destroy(buf);
    return adv;
}

float Font::kern(const Glyph& a, const Glyph& b)
{
    if (a.face < 0 || a.face != b.face || a.color || b.color || a.cp == 0 || b.cp == 0)
        return 0.0f;
    const uint64_t key = (static_cast<uint64_t>(a.cp) << 42) ^ (static_cast<uint64_t>(b.cp) << 21)
        ^ static_cast<uint64_t>(a.face);
    auto it = kcache_.find(key);
    if (it != kcache_.end())
        return it->second;
    float k = 0.0f;
    Face& f = faces_[static_cast<size_t>(a.face)];
    const float paired = pairAdvance(f, a.cp, b.cp);
    if (paired > 0.0f) {
        k = paired - a.advf;
        if (std::fabs(k) > static_cast<float>(px_) * 0.5f)
            k = 0.0f;
    }
    kcache_.emplace(key, k);
    return k;
}

void Font::setOutline(float radius, float soft)
{
    radius = std::clamp(radius, 0.0f, 24.0f);
    soft = std::clamp(soft, 0.0f, 12.0f);
    if (radius == oradius_ && soft == osoft_ && (radius <= 0.0f || stroker_))
        return;
    oradius_ = radius;
    osoft_ = soft;
    ocache_.clear();
    if (radius > 0.0f && lib_) {
        if (!stroker_ && FT_Stroker_New(lib_, &stroker_))
            stroker_ = nullptr;
        if (stroker_)
            FT_Stroker_Set(stroker_, static_cast<FT_Fixed>(radius * 64.0f), FT_STROKER_LINECAP_ROUND,
                           FT_STROKER_LINEJOIN_ROUND, 0);
    }
}

int Font::outlineExtent() const
{
    if (oradius_ <= 0.0f || !stroker_)
        return 0;
    const int blur = osoft_ > 0.0f ? static_cast<int>(std::ceil(osoft_ * 2.5f)) : 0;
    return static_cast<int>(std::ceil(oradius_)) + blur + 1;
}

const Mask* Font::outline(char32_t c, int sub)
{
    if (oradius_ <= 0.0f || !stroker_)
        return nullptr;
    sub = std::clamp(sub, 0, 3);
    const uint32_t key = (static_cast<uint32_t>(c) << 2) | static_cast<uint32_t>(sub);
    auto it = ocache_.find(key);
    if (it != ocache_.end())
        return it->second.w > 0 ? &it->second : nullptr;

    Mask m;
    const Glyph& g = glyph(c, 0);
    if (g.face >= 0 && g.w > 0) {
        FT_Face face = faces_[static_cast<size_t>(g.face)].face;
        const FT_UInt gi = FT_Get_Char_Index(face, c);
        if (gi && !FT_Load_Glyph(face, gi, FT_LOAD_NO_BITMAP | FT_LOAD_TARGET_LIGHT)
            && face->glyph->format == FT_GLYPH_FORMAT_OUTLINE) {
            FT_Outline_Translate(&face->glyph->outline, sub * 16, 0);
            FT_Glyph fg = nullptr;
            if (!FT_Get_Glyph(face->glyph, &fg)) {
                if (!FT_Glyph_StrokeBorder(&fg, stroker_, 0, 1) && fg) {
                    if (!FT_Glyph_To_Bitmap(&fg, FT_RENDER_MODE_NORMAL, nullptr, 1) && fg) {
                        FT_BitmapGlyph bg = reinterpret_cast<FT_BitmapGlyph>(fg);
                        const FT_Bitmap& bmp = bg->bitmap;
                        if (bmp.pixel_mode == FT_PIXEL_MODE_GRAY && bmp.width > 0 && bmp.rows > 0) {
                            m.w = static_cast<int>(bmp.width);
                            m.h = static_cast<int>(bmp.rows);
                            m.left = bg->left;
                            m.top = bg->top;
                            m.a.resize(static_cast<size_t>(m.w) * static_cast<size_t>(m.h));
                            for (int r = 0; r < m.h; ++r) {
                                const unsigned char* row = bmp.pitch >= 0
                                    ? bmp.buffer + static_cast<long>(r) * bmp.pitch
                                    : bmp.buffer + static_cast<long>(m.h - 1 - r) * (-bmp.pitch);
                                std::memcpy(&m.a[static_cast<size_t>(r) * static_cast<size_t>(m.w)], row,
                                            static_cast<size_t>(m.w));
                            }
                        }
                        FT_Done_Glyph(fg);
                    }
                }
            }
        }
    }

    if (m.w > 0 && osoft_ > 0.0f) {
        const int r = static_cast<int>(std::ceil(osoft_ * 2.5f));
        std::vector<float> kernel(static_cast<size_t>(2 * r + 1));
        float total = 0.0f;
        for (int i = -r; i <= r; ++i) {
            const float v = std::exp(-static_cast<float>(i * i) / (2.0f * osoft_ * osoft_));
            kernel[static_cast<size_t>(i + r)] = v;
            total += v;
        }
        for (float& v : kernel)
            v /= total;
        const int nw = m.w + 2 * r;
        const int nh = m.h + 2 * r;
        std::vector<float> tmp(static_cast<size_t>(nw) * static_cast<size_t>(nh), 0.0f);
        for (int y = 0; y < m.h; ++y)
            for (int x = 0; x < nw; ++x) {
                float acc = 0.0f;
                for (int i = -r; i <= r; ++i) {
                    const int sx = x - r + i;
                    if (sx >= 0 && sx < m.w)
                        acc += kernel[static_cast<size_t>(i + r)]
                            * static_cast<float>(m.a[static_cast<size_t>(y) * static_cast<size_t>(m.w) + static_cast<size_t>(sx)]);
                }
                tmp[static_cast<size_t>(y + r) * static_cast<size_t>(nw) + static_cast<size_t>(x)] = acc;
            }
        std::vector<uint8_t> out(static_cast<size_t>(nw) * static_cast<size_t>(nh), 0);
        for (int y = 0; y < nh; ++y)
            for (int x = 0; x < nw; ++x) {
                float acc = 0.0f;
                for (int i = -r; i <= r; ++i) {
                    const int sy = y + i;
                    if (sy >= 0 && sy < nh)
                        acc += kernel[static_cast<size_t>(i + r)]
                            * tmp[static_cast<size_t>(sy) * static_cast<size_t>(nw) + static_cast<size_t>(x)];
                }
                out[static_cast<size_t>(y) * static_cast<size_t>(nw) + static_cast<size_t>(x)]
                    = static_cast<uint8_t>(std::clamp(static_cast<int>(acc + 0.5f), 0, 255));
            }
        m.a = std::move(out);
        m.w = nw;
        m.h = nh;
        m.left -= r;
        m.top += r;
    }
    auto ins = ocache_.emplace(key, std::move(m)).first;
    return ins->second.w > 0 ? &ins->second : nullptr;
}

bool Font::shape(ColorFace& f, const std::u32string& seq, FT_UInt& gid) const
{
    if (!f.hb || seq.empty())
        return false;
    hb_buffer_t* buf = hb_buffer_create();
    hb_buffer_add_utf32(buf, reinterpret_cast<const uint32_t*>(seq.data()), static_cast<int>(seq.size()), 0,
                        static_cast<int>(seq.size()));
    hb_buffer_set_flags(buf, HB_BUFFER_FLAG_REMOVE_DEFAULT_IGNORABLES);
    hb_buffer_guess_segment_properties(buf);
    hb_shape(f.hb, buf, nullptr, 0);
    unsigned int n = 0;
    hb_glyph_info_t* info = hb_buffer_get_glyph_infos(buf, &n);
    const bool ok = n == 1 && info && info[0].codepoint != 0;
    if (ok)
        gid = static_cast<FT_UInt>(info[0].codepoint);
    hb_buffer_destroy(buf);
    return ok;
}

bool Font::renderColor(ColorFace& f, FT_UInt gid, Glyph& out) const
{
    if (FT_Load_Glyph(f.face, gid, FT_LOAD_COLOR | FT_LOAD_RENDER))
        return false;
    FT_GlyphSlot slot = f.face->glyph;
    const FT_Bitmap& bmp = slot->bitmap;
    if (bmp.pixel_mode != FT_PIXEL_MODE_BGRA || bmp.width == 0 || bmp.rows == 0)
        return false;
    const int sw = static_cast<int>(bmp.width);
    const int sh = static_cast<int>(bmp.rows);
    if (sw > 4096 || sh > 4096)
        return false;

    std::vector<uint32_t> src(static_cast<size_t>(sw) * static_cast<size_t>(sh));
    for (int r = 0; r < sh; ++r) {
        const unsigned char* row = bmp.pitch >= 0 ? bmp.buffer + static_cast<long>(r) * bmp.pitch
                                                   : bmp.buffer + static_cast<long>(sh - 1 - r) * (-bmp.pitch);
        std::memcpy(&src[static_cast<size_t>(r) * static_cast<size_t>(sw)], row, static_cast<size_t>(sw) * 4);
    }

    float sc = f.scale;
    if (height_ > 0 && static_cast<float>(sh) * sc > static_cast<float>(height_))
        sc = static_cast<float>(height_) / static_cast<float>(sh);

    int dw = std::max(1, static_cast<int>(std::lround(static_cast<float>(sw) * sc)));
    int dh = std::max(1, static_cast<int>(std::lround(static_cast<float>(sh) * sc)));
    if (dw == sw && dh == sh)
        out.px = std::move(src);
    else
        resizePremultiplied(src.data(), sw, sh, dw, dh, out.px);

    int adv = static_cast<int>((slot->advance.x + 32) >> 6);
    if (adv <= 0)
        adv = sw;
    out.w = dw;
    out.h = dh;
    out.left = static_cast<int>(std::lround(static_cast<float>(slot->bitmap_left) * sc));
    out.top = static_cast<int>(std::lround(static_cast<float>(slot->bitmap_top) * sc));
    out.adv = std::max(dw, static_cast<int>(std::lround(static_cast<float>(adv) * sc)));
    if (height_ > 0) {
        const int descent = height_ - ascent_;
        out.top = std::clamp(out.top, dh - descent, ascent_);
    }
    out.color = true;
    out.a.clear();
    return true;
}

const Glyph* Font::emoji(const std::u32string& seq)
{
    auto it = ecache_.find(seq);
    if (it != ecache_.end())
        return it->second.ok ? &it->second.g : nullptr;

    EmojiEntry e;
    for (ColorFace& f : color_) {
        if (!openColor(f))
            continue;
        FT_UInt gid = 0;
        if (!shape(f, seq, gid))
            continue;
        Glyph g;
        if (renderColor(f, gid, g)) {
            e.g = std::move(g);
            e.ok = true;
            break;
        }
    }
    EmojiEntry& slot = ecache_.emplace(seq, std::move(e)).first->second;
    return slot.ok ? &slot.g : nullptr;
}

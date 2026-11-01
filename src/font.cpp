#include "font.hpp"

#include <cstring>
#include <fontconfig/fontconfig.h>

Font::~Font()
{
    release();
    if (lib_)
        FT_Done_FreeType(lib_);
}

void Font::release()
{
    for (Face& f : faces_)
        if (f.face)
            FT_Done_Face(f.face);
    faces_.clear();
    cache_.clear();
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
    if (!FT_IS_SCALABLE(face) || FT_Set_Pixel_Sizes(face, 0, static_cast<FT_UInt>(px_))) {
        FT_Done_Face(face);
        return nullptr;
    }
    f.face = face;
    return face;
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
        for (int i = 0; i < set->nfont && faces_.size() < 8; ++i) {
            FcChar8* file = nullptr;
            int idx = 0;
            if (FcPatternGetString(set->fonts[i], FC_FILE, 0, &file) != FcResultMatch)
                continue;
            FcPatternGetInteger(set->fonts[i], FC_INDEX, 0, &idx);
            faces_.push_back({reinterpret_cast<const char*>(file), idx, nullptr, false});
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
    return height_ > 0;
}

const Glyph& Font::glyph(char32_t c)
{
    auto it = cache_.find(c);
    if (it != cache_.end())
        return it->second;

    Glyph g;
    bool found = false;
    for (Face& f : faces_) {
        FT_Face face = open(f);
        if (!face)
            continue;
        FT_UInt gi = FT_Get_Char_Index(face, c);
        if (!gi)
            continue;
        if (FT_Load_Glyph(face, gi, FT_LOAD_RENDER | FT_LOAD_TARGET_LIGHT))
            continue;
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
        g.adv = static_cast<int>((slot->advance.x + 32) >> 6);
        found = true;
        break;
    }
    if (!found) {
        bool zero = c < 0x20 || (c >= 0x200B && c <= 0x200F) || (c >= 0xFE00 && c <= 0xFE0F) || c == 0x2060;
        g.adv = zero ? 0 : px_ / 2;
    }
    return cache_.emplace(c, std::move(g)).first->second;
}

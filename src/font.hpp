#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include <ft2build.h>
#include FT_FREETYPE_H

struct hb_font_t;

struct Glyph {
    int w = 0;
    int h = 0;
    int left = 0;
    int top = 0;
    int adv = 0;
    bool color = false;
    std::vector<uint8_t> a;
    std::vector<uint32_t> px;
};

void resizePremultiplied(const uint32_t* src, int sw, int sh, int dw, int dh, std::vector<uint32_t>& dst);
size_t emojiLength(const std::u32string& s, size_t i);

class Font {
public:
    Font() = default;
    ~Font();
    Font(const Font&) = delete;
    Font& operator=(const Font&) = delete;

    bool load(const std::string& family, bool bold, bool italic, int px);
    const Glyph& glyph(char32_t c);
    const Glyph* emoji(const std::u32string& seq);
    int ascent() const { return ascent_; }
    int height() const { return height_; }

private:
    struct Face {
        std::string path;
        int index;
        FT_Face face;
        bool tried;
    };

    struct ColorFace {
        std::string path;
        int index;
        FT_Face face;
        hb_font_t* hb;
        float scale;
        bool tried;
    };

    struct EmojiEntry {
        bool ok = false;
        Glyph g;
    };

    void release();
    FT_Face open(Face& f);
    FT_Face openColor(ColorFace& f);
    void findColorFaces();
    bool shape(ColorFace& f, const std::u32string& seq, FT_UInt& gid) const;
    bool renderColor(ColorFace& f, FT_UInt gid, Glyph& out) const;

    FT_Library lib_ = nullptr;
    std::vector<Face> faces_;
    std::vector<ColorFace> color_;
    std::unordered_map<char32_t, Glyph> cache_;
    std::unordered_map<std::u32string, EmojiEntry> ecache_;
    int px_ = 0;
    int ascent_ = 0;
    int height_ = 0;
};

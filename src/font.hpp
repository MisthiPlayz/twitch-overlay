#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_STROKER_H

struct hb_font_t;

struct Mask {
    int w = 0;
    int h = 0;
    int left = 0;
    int top = 0;
    std::vector<uint8_t> a;
};

struct Glyph {
    int w = 0;
    int h = 0;
    int left = 0;
    int top = 0;
    int adv = 0;
    float advf = 0.0f;
    int face = -1;
    char32_t cp = 0;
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
    const Glyph& glyph(char32_t c, int sub = 0);
    const Glyph* emoji(const std::u32string& seq);
    const Mask* outline(char32_t c, int sub);
    void setOutline(float radius, float soft);
    int outlineExtent() const;
    float kern(const Glyph& a, const Glyph& b);
    int ascent() const { return ascent_; }
    int height() const { return height_; }

private:
    struct Face {
        std::string path;
        int index;
        FT_Face face;
        hb_font_t* hb;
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
    float pairAdvance(Face& f, char32_t a, char32_t b);

    FT_Library lib_ = nullptr;
    FT_Stroker stroker_ = nullptr;
    std::vector<Face> faces_;
    std::vector<ColorFace> color_;
    std::unordered_map<uint32_t, Glyph> cache_;
    std::unordered_map<uint32_t, Mask> ocache_;
    std::unordered_map<std::u32string, EmojiEntry> ecache_;
    std::unordered_map<uint64_t, float> kcache_;
    float oradius_ = 0.0f;
    float osoft_ = 0.0f;
    int px_ = 0;
    int ascent_ = 0;
    int height_ = 0;
};

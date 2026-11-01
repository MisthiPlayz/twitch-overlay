#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include <ft2build.h>
#include FT_FREETYPE_H

struct Glyph {
    int w = 0;
    int h = 0;
    int left = 0;
    int top = 0;
    int adv = 0;
    std::vector<uint8_t> a;
};

class Font {
public:
    Font() = default;
    ~Font();
    Font(const Font&) = delete;
    Font& operator=(const Font&) = delete;

    bool load(const std::string& family, bool bold, bool italic, int px);
    const Glyph& glyph(char32_t c);
    int ascent() const { return ascent_; }
    int height() const { return height_; }

private:
    struct Face {
        std::string path;
        int index;
        FT_Face face;
        bool tried;
    };

    void release();
    FT_Face open(Face& f);

    FT_Library lib_ = nullptr;
    std::vector<Face> faces_;
    std::unordered_map<char32_t, Glyph> cache_;
    int px_ = 0;
    int ascent_ = 0;
    int height_ = 0;
};

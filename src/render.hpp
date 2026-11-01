#pragma once

#include "emotes.hpp"
#include "font.hpp"
#include "types.hpp"

#include <cstdint>
#include <vector>

struct Style {
    int width = 480;
    int height = 720;
    int pad = 6;
    int gap = 4;
    int ttl = 0;
    bool twitchColors = true;
    bool shadow = true;
    uint32_t textColor = 0xFFFFFF;
    uint32_t bg = 0x66000000;
};

struct Bitmap {
    int w = 0;
    int h = 0;
    std::vector<uint32_t> px;
};

inline int lineHeightOf(const Font& f)
{
    return f.height() + 2;
}

Bitmap rasterize(const ChatMsg& m, const Style& st, Font& font, EmoteStore& emotes);
void blit(const Bitmap& b, std::vector<uint32_t>& canvas, int cw, int ch, int y);

#pragma once

#include "emotes.hpp"
#include "font.hpp"
#include "types.hpp"

#include <cstdint>
#include <vector>

enum BadgeBit : uint32_t {
    BadgeBroadcaster = 1,
    BadgeModerator = 2,
    BadgeVip = 4,
    BadgeSubscriber = 8,
    BadgeOther = 16,
};

struct Style {
    int width = 480;
    int height = 720;
    int pad = 6;
    int gap = 4;
    int ttl = 0;
    bool twitchColors = true;
    uint32_t textColor = 0xFFFFFF;
    uint32_t bg = 0x66000000;
    uint32_t window = 0;
    uint32_t badges = 0;
    int weight = 0;
    bool outline = false;
    uint32_t outlineColor = 0x000000;
    int outlineAlpha = 255;
    float outlineSize = 2.0f;
    float outlineSoft = 0.0f;
    bool border = false;
    uint32_t borderColor = 0xFFFFFF;
    int borderAlpha = 255;
    int borderSize = 2;
    int textAlpha = 255;
    int userAlpha = 255;
    int emoteAlpha = 255;
};

struct Anim {
    int x = 0;
    int y = 0;
    EmoteStore::Image img;
    uint32_t alpha = 255;
    size_t cur = 0;
};

struct Bitmap {
    int w = 0;
    int h = 0;
    std::vector<uint32_t> px;
    std::vector<uint32_t> base;
    std::vector<Anim> anims;
    bool pending = false;
};

struct BlitFx {
    int alpha = 255;
    int dx = 0;
    int dy = 0;
    float scale = 1.0f;
    int visH = -1;
};

inline int lineHeightOf(const Font& f)
{
    return f.height() + 2;
}

uint32_t premultiplied(uint32_t argb);
void unpremultiply(std::vector<uint32_t>& px);
Bitmap rasterize(const ChatMsg& m, const Style& st, Font& font, EmoteStore& emotes);
bool advanceAnims(Bitmap& b, long long ms, long long& remain);
void blit(const Bitmap& b, std::vector<uint32_t>& canvas, int cw, int ch, int y, const BlitFx& fx);

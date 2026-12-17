#pragma once

#include <cstdint>
#include <string>
#include <vector>

struct EmoteSpan {
    std::string id;
    uint32_t start;
    uint32_t end;
};

struct ChatMsg {
    std::u32string user;
    uint32_t color = 0;
    std::u32string text;
    std::string roomId;
    std::vector<std::string> badges;
    std::vector<EmoteSpan> emotes;
    bool action = false;
    bool system = false;
};

#pragma once

#include "tls.hpp"

#include <chrono>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

struct EmoteImg {
    int w = 0;
    int h = 0;
    std::vector<uint32_t> px;
};

class EmoteStore {
public:
    void configure(int height, const std::string& dir);
    void trim();
    const EmoteImg* get(const std::string& id);

private:
    using Clock = std::chrono::steady_clock;

    int fetch(const std::string& id, std::vector<uint8_t>& body);
    int readResponse(std::vector<uint8_t>& body, bool& keep);
    bool build(const std::vector<uint8_t>& png, EmoteImg& out) const;

    std::unordered_map<std::string, EmoteImg> cache_;
    std::unordered_map<std::string, Clock::time_point> failed_;
    TlsSocket conn_;
    Clock::time_point blocked_{};
    int height_ = 0;
    const char* scale_ = "1.0";
    std::string dir_;
};

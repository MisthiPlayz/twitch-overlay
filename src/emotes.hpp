#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

struct EmoteImg {
    int w = 0;
    int h = 0;
    std::vector<uint32_t> px;
};

class HttpPool;

class EmoteStore {
public:
    EmoteStore();
    ~EmoteStore();
    EmoteStore(const EmoteStore&) = delete;
    EmoteStore& operator=(const EmoteStore&) = delete;

    void configure(int height, const std::string& dir);
    void setProviders(bool seventv, bool bttv, bool ffz);
    void setRoom(const std::string& room);
    void setOnChange(std::function<void()> cb);
    void stop();
    void trim();
    bool lookup(const std::u32string& name, std::string& id);
    const EmoteImg* get(const std::string& id);

private:
    using Clock = std::chrono::steady_clock;
    using Table = std::unordered_map<std::string, std::string>;

    enum { kSeventv = 0, kBttv = 1, kFfz = 2, kProviders = 3 };

    struct Job {
        int provider = 0;
        bool channel = false;
        std::string room;
    };

    struct Target {
        std::string file;
        std::vector<std::pair<std::string, std::string>> urls;
    };

    bool pickJob(Job& job, Clock::time_point& wake) const;
    void loader();
    bool loadTable(HttpPool& http, const Job& job, Table& out);
    bool target(const std::string& id, Target& t) const;
    bool build(const std::vector<uint8_t>& data, EmoteImg& out) const;

    std::unordered_map<std::string, EmoteImg> cache_;
    std::unordered_map<std::string, Clock::time_point> failed_;
    std::atomic<bool> quit_{false};
    std::unique_ptr<HttpPool> http_;
    int height_ = 0;
    const char* scale_ = "1.0";
    std::string dir_;

    std::mutex mx_;
    std::condition_variable cv_;
    bool stop_ = false;
    bool on_[kProviders] = {false, false, false};
    std::string room_;
    Table tabs_[kProviders][2];
    std::string loaded_[kProviders][2];
    Clock::time_point retry_[kProviders][2];
    std::function<void()> onChange_;
    std::thread th_;
};

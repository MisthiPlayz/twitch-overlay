#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

struct EmoteImg {
    int w = 0;
    int h = 0;
    std::vector<uint32_t> px;
    std::vector<std::vector<uint32_t>> frames;
    std::vector<long long> ends;

    bool animated() const { return !frames.empty() && ends.size() == frames.size() + 1 && ends.back() > 0; }

    const std::vector<uint32_t>& frame(size_t i) const { return i == 0 ? px : frames[i - 1]; }

    size_t frameAt(long long ms, long long* remain) const
    {
        const long long total = ends.back();
        long long t = ms % total;
        if (t < 0)
            t += total;
        size_t i = static_cast<size_t>(std::upper_bound(ends.begin(), ends.end(), t) - ends.begin());
        if (i >= ends.size())
            i = ends.size() - 1;
        if (remain)
            *remain = ends[i] - t;
        return i;
    }
};

enum class Fetch { Ready, Pending, Failed };

class HttpPool;

class EmoteStore {
public:
    using Image = std::shared_ptr<const EmoteImg>;

    EmoteStore();
    ~EmoteStore();
    EmoteStore(const EmoteStore&) = delete;
    EmoteStore& operator=(const EmoteStore&) = delete;

    void configure(int height, const std::string& dir);
    void setProviders(bool seventv, bool bttv, bool ffz, bool badges);
    void setRoom(const std::string& room);
    void setOnChange(std::function<void(bool)> cb);
    void stop();
    void trim();
    bool lookup(const std::u32string& name, std::string& id);
    bool lookupBadge(const std::string& badge, std::string& id);
    Fetch get(const std::string& id, Image& out);
    int badgeHeight() const { return badgeH_.load(); }

private:
    using Clock = std::chrono::steady_clock;
    using Table = std::unordered_map<std::string, std::string>;

    enum { kSeventv = 0, kBttv = 1, kFfz = 2, kBadges = 3, kProviders = 4 };

    struct Job {
        int provider = 0;
        bool channel = false;
        std::string room;
    };

    struct Cfg {
        int height = 0;
        int badge = 0;
        const char* scale = "1.0";
        std::string dir;
        unsigned gen = 0;
    };

    bool pickJob(Job& job, Clock::time_point& wake) const;
    void loader();
    void fetcher();
    bool loadTable(HttpPool& http, const Job& job, Table& out);
    void updateFlags();
    void notify(bool tables);

    std::atomic<bool> quit_{false};
    std::atomic<int> badgeH_{0};

    std::mutex cmx_;
    std::condition_variable fcv_;
    Cfg cfg_;
    std::unordered_map<std::string, Image> cache_;
    std::unordered_map<std::string, Clock::time_point> failed_;
    std::unordered_set<std::string> pending_;
    std::deque<std::string> queue_;

    std::mutex mx_;
    std::condition_variable cv_;
    bool stop_ = false;
    bool on_[kProviders] = {false, false, false, false};
    std::atomic<bool> any_{false};
    std::atomic<bool> anyBadge_{false};
    std::string room_;
    Table tabs_[kProviders][2];
    std::string loaded_[kProviders][2];
    Clock::time_point retry_[kProviders][2];
    std::function<void(bool)> onChange_;

    std::thread th_;
    std::thread fth_;
};

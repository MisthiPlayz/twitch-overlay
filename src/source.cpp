#include <obs-module.h>
#include <util/platform.h>

#include "irc.hpp"
#include "render.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

OBS_DECLARE_MODULE()

namespace {

using Clock = std::chrono::steady_clock;

struct Settings {
    std::string channel;
    std::string face = "Sans Serif";
    bool bold = false;
    bool italic = false;
    int fontPx = 24;
    Style style;
};

struct Entry {
    ChatMsg msg;
    Bitmap bm;
    Clock::time_point at;
};

int clampInt(long long v, int lo, int hi)
{
    return static_cast<int>(v < lo ? lo : (v > hi ? hi : v));
}

Settings readSettings(obs_data_t* d)
{
    Settings s;
    std::string raw = obs_data_get_string(d, "channel");
    size_t slash = raw.find_last_of('/');
    if (slash != std::string::npos)
        raw = raw.substr(slash + 1);
    for (char c : raw) {
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c + 32);
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')
            s.channel += c;
    }

    obs_data_t* f = obs_data_get_obj(d, "font");
    if (f) {
        std::string face = obs_data_get_string(f, "face");
        if (!face.empty())
            s.face = face;
        int px = static_cast<int>(obs_data_get_int(f, "size"));
        if (px >= 6)
            s.fontPx = px;
        int flags = static_cast<int>(obs_data_get_int(f, "flags"));
        s.bold = (flags & 1) != 0;
        s.italic = (flags & 2) != 0;
        obs_data_release(f);
    }

    Style& st = s.style;
    st.width = clampInt(obs_data_get_int(d, "width"), 100, 4096);
    st.height = clampInt(obs_data_get_int(d, "height"), 100, 4096);
    st.pad = clampInt(obs_data_get_int(d, "pad"), 0, 32);
    st.gap = clampInt(obs_data_get_int(d, "gap"), 0, 64);
    st.ttl = clampInt(obs_data_get_int(d, "ttl"), 0, 3600);
    st.twitchColors = obs_data_get_bool(d, "twitch_colors");
    st.shadow = obs_data_get_bool(d, "shadow");

    uint32_t tc = static_cast<uint32_t>(obs_data_get_int(d, "text_color"));
    st.textColor = ((tc & 255) << 16) | (((tc >> 8) & 255) << 8) | ((tc >> 16) & 255);
    uint32_t bc = static_cast<uint32_t>(obs_data_get_int(d, "bg_color"));
    st.bg = (((bc >> 24) & 255) << 24) | ((bc & 255) << 16) | (((bc >> 8) & 255) << 8) | ((bc >> 16) & 255);
    return s;
}

class Overlay {
public:
    Overlay();
    ~Overlay();
    Overlay(const Overlay&) = delete;
    Overlay& operator=(const Overlay&) = delete;

    void update(obs_data_t* d);
    void render();
    uint32_t width() const { return w_; }
    uint32_t height() const { return h_; }

private:
    void push(ChatMsg&& m);
    void loop();
    bool applyConfig(const Settings& s);
    void addMessage(ChatMsg&& m);
    bool expire();
    void compose();
    Clock::time_point wakeAt() const;

    std::string cacheDir_;
    std::mutex mx_;
    std::condition_variable cv_;
    std::deque<ChatMsg> inbox_;
    Settings pending_;
    bool cfgDirty_ = false;
    bool quit_ = false;
    std::atomic<bool> quitFlag_{false};
    std::vector<uint32_t> canvas_;
    int cw_ = 0;
    int ch_ = 0;
    bool canvasDirty_ = false;
    std::atomic<uint32_t> w_{480};
    std::atomic<uint32_t> h_{720};

    Settings cur_;
    Font font_;
    bool fontReady_ = false;
    EmoteStore emotes_;
    std::deque<Entry> hist_;
    std::string wantChannel_;
    Clock::time_point joinAt_ = Clock::time_point::max();
    IrcClient irc_;

    gs_texture_t* tex_ = nullptr;
    int texW_ = 0;
    int texH_ = 0;

    std::thread worker_;
};

Overlay::Overlay() : irc_([this](ChatMsg&& m) { push(std::move(m)); })
{
    char dir[512];
    if (os_get_config_path(dir, sizeof dir, "obs-studio/plugin_config/twitch-chat-overlay/emotes") > 0)
        cacheDir_ = dir;
    else
        cacheDir_ = "/tmp/twitch-chat-overlay";
    os_mkdirs(cacheDir_.c_str());
    worker_ = std::thread([this] { loop(); });
}

Overlay::~Overlay()
{
    quitFlag_ = true;
    {
        std::lock_guard<std::mutex> lk(mx_);
        quit_ = true;
    }
    cv_.notify_all();
    worker_.join();
    irc_.stop();
    if (tex_) {
        obs_enter_graphics();
        gs_texture_destroy(tex_);
        obs_leave_graphics();
    }
}

void Overlay::update(obs_data_t* d)
{
    Settings s = readSettings(d);
    w_ = static_cast<uint32_t>(s.style.width);
    h_ = static_cast<uint32_t>(s.style.height);
    {
        std::lock_guard<std::mutex> lk(mx_);
        pending_ = std::move(s);
        cfgDirty_ = true;
    }
    cv_.notify_one();
}

void Overlay::push(ChatMsg&& m)
{
    {
        std::lock_guard<std::mutex> lk(mx_);
        if (inbox_.size() >= 256)
            inbox_.pop_front();
        inbox_.push_back(std::move(m));
    }
    cv_.notify_one();
}

Clock::time_point Overlay::wakeAt() const
{
    Clock::time_point t = joinAt_;
    if (cur_.style.ttl > 0 && !hist_.empty())
        t = std::min(t, hist_.front().at + std::chrono::seconds(cur_.style.ttl));
    return t;
}

bool Overlay::expire()
{
    if (cur_.style.ttl <= 0)
        return false;
    Clock::time_point limit = Clock::now() - std::chrono::seconds(cur_.style.ttl);
    bool any = false;
    while (!hist_.empty() && hist_.front().at <= limit) {
        hist_.pop_front();
        any = true;
    }
    return any;
}

bool Overlay::applyConfig(const Settings& s)
{
    bool fontChanged = !fontReady_ || s.face != cur_.face || s.bold != cur_.bold || s.italic != cur_.italic
        || s.fontPx != cur_.fontPx;
    bool channelChanged = s.channel != cur_.channel;
    cur_ = s;
    if (fontChanged) {
        fontReady_ = font_.load(s.face, s.bold, s.italic, s.fontPx);
        if (fontReady_)
            emotes_.configure(lineHeightOf(font_), cacheDir_);
    }
    if (channelChanged) {
        hist_.clear();
        wantChannel_ = s.channel;
        joinAt_ = s.channel.empty() ? Clock::now() : Clock::now() + std::chrono::milliseconds(700);
    }
    if (fontReady_)
        for (Entry& e : hist_)
            e.bm = rasterize(e.msg, cur_.style, font_, emotes_);
    return channelChanged;
}

void Overlay::addMessage(ChatMsg&& m)
{
    if (!fontReady_)
        return;
    emotes_.trim();
    Entry e;
    e.bm = rasterize(m, cur_.style, font_, emotes_);
    if (e.bm.h <= 0)
        return;
    e.msg = std::move(m);
    e.at = Clock::now();
    hist_.push_back(std::move(e));
    if (hist_.size() > 128)
        hist_.pop_front();
}

void Overlay::compose()
{
    const int W = cur_.style.width;
    const int H = cur_.style.height;
    canvas_.assign(static_cast<size_t>(W) * static_cast<size_t>(H), 0);
    cw_ = W;
    ch_ = H;
    int y = H - cur_.style.pad;
    size_t cut = 0;
    for (size_t i = hist_.size(); i-- > 0;) {
        const Bitmap& b = hist_[i].bm;
        y -= b.h;
        blit(b, canvas_, W, H, y);
        if (y <= 0) {
            cut = i;
            break;
        }
        y -= cur_.style.gap;
    }
    if (cut > 0)
        hist_.erase(hist_.begin(), hist_.begin() + static_cast<long>(cut));
    canvasDirty_ = true;
}

void Overlay::loop()
{
    std::unique_lock<std::mutex> lk(mx_);
    for (;;) {
        auto ready = [this] { return quit_ || cfgDirty_ || !inbox_.empty(); };
        Clock::time_point t = wakeAt();
        if (t == Clock::time_point::max())
            cv_.wait(lk, ready);
        else
            cv_.wait_until(lk, t, ready);
        if (quit_)
            return;

        bool changed = false;
        if (cfgDirty_) {
            Settings s = pending_;
            cfgDirty_ = false;
            lk.unlock();
            bool chg = applyConfig(s);
            lk.lock();
            if (chg)
                inbox_.clear();
            changed = true;
        }
        if (joinAt_ <= Clock::now()) {
            std::string ch = wantChannel_;
            joinAt_ = Clock::time_point::max();
            lk.unlock();
            irc_.join(ch);
            lk.lock();
        }
        if (!inbox_.empty()) {
            std::deque<ChatMsg> batch;
            batch.swap(inbox_);
            lk.unlock();
            for (ChatMsg& m : batch) {
                if (quitFlag_)
                    break;
                addMessage(std::move(m));
            }
            lk.lock();
            changed = true;
        }
        if (expire())
            changed = true;
        if (changed)
            compose();
    }
}

void Overlay::render()
{
    {
        std::unique_lock<std::mutex> lk(mx_, std::try_to_lock);
        if (lk.owns_lock() && canvasDirty_ && cw_ > 0 && ch_ > 0) {
            const uint8_t* data = reinterpret_cast<const uint8_t*>(canvas_.data());
            if (!tex_ || texW_ != cw_ || texH_ != ch_) {
                if (tex_)
                    gs_texture_destroy(tex_);
                tex_ = gs_texture_create(static_cast<uint32_t>(cw_), static_cast<uint32_t>(ch_), GS_BGRA, 1, &data,
                                         GS_DYNAMIC);
                texW_ = cw_;
                texH_ = ch_;
            } else {
                gs_texture_set_image(tex_, data, static_cast<uint32_t>(cw_) * 4, false);
            }
            canvasDirty_ = false;
        }
    }
    if (!tex_)
        return;

    gs_effect_t* effect = obs_get_base_effect(OBS_EFFECT_DEFAULT);
    const bool previous = gs_framebuffer_srgb_enabled();
    gs_enable_framebuffer_srgb(true);
    gs_blend_state_push();
    gs_blend_function(GS_BLEND_ONE, GS_BLEND_INVSRCALPHA);
    gs_eparam_t* param = gs_effect_get_param_by_name(effect, "image");
    gs_effect_set_texture_srgb(param, tex_);
    while (gs_effect_loop(effect, "Draw"))
        gs_draw_sprite(tex_, 0, static_cast<uint32_t>(texW_), static_cast<uint32_t>(texH_));
    gs_blend_state_pop();
    gs_enable_framebuffer_srgb(previous);
}

void defaults(obs_data_t* d)
{
    obs_data_set_default_string(d, "channel", "");
    obs_data_set_default_int(d, "width", 480);
    obs_data_set_default_int(d, "height", 720);
    obs_data_set_default_int(d, "pad", 6);
    obs_data_set_default_int(d, "gap", 4);
    obs_data_set_default_int(d, "ttl", 0);
    obs_data_set_default_bool(d, "twitch_colors", true);
    obs_data_set_default_bool(d, "shadow", true);
    obs_data_set_default_int(d, "text_color", 0xFFFFFFFF);
    obs_data_set_default_int(d, "bg_color", 0x66000000);
    obs_data_t* f = obs_data_create();
    obs_data_set_default_string(f, "face", "Sans Serif");
    obs_data_set_default_string(f, "style", "");
    obs_data_set_default_int(f, "size", 24);
    obs_data_set_default_int(f, "flags", 0);
    obs_data_set_default_obj(d, "font", f);
    obs_data_release(f);
}

obs_properties_t* properties(void*)
{
    obs_properties_t* p = obs_properties_create();
    obs_properties_add_text(p, "channel", "Channel name", OBS_TEXT_DEFAULT);
    obs_properties_add_int(p, "width", "Width", 100, 4096, 1);
    obs_properties_add_int(p, "height", "Height", 100, 4096, 1);
    obs_properties_add_font(p, "font", "Font");
    obs_properties_add_color(p, "text_color", "Text color");
    obs_properties_add_color_alpha(p, "bg_color", "Message background");
    obs_properties_add_bool(p, "twitch_colors", "Use Twitch username colors");
    obs_properties_add_bool(p, "shadow", "Text shadow");
    obs_properties_add_int(p, "pad", "Padding", 0, 32, 1);
    obs_properties_add_int(p, "gap", "Gap between messages", 0, 64, 1);
    obs_properties_add_int(p, "ttl", "Hide messages after seconds (0 = never)", 0, 3600, 1);
    return p;
}

}

bool obs_module_load(void)
{
    std::signal(SIGPIPE, SIG_IGN);
    static obs_source_info info = [] {
        obs_source_info i{};
        i.id = "twitch_chat_overlay";
        i.type = OBS_SOURCE_TYPE_INPUT;
        i.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_CUSTOM_DRAW | OBS_SOURCE_SRGB;
        i.get_name = [](void*) -> const char* { return "Twitch Chat Overlay"; };
        i.create = [](obs_data_t* settings, obs_source_t*) -> void* {
            Overlay* o = new Overlay();
            o->update(settings);
            return o;
        };
        i.destroy = [](void* data) { delete static_cast<Overlay*>(data); };
        i.update = [](void* data, obs_data_t* settings) { static_cast<Overlay*>(data)->update(settings); };
        i.get_width = [](void* data) -> uint32_t { return static_cast<Overlay*>(data)->width(); };
        i.get_height = [](void* data) -> uint32_t { return static_cast<Overlay*>(data)->height(); };
        i.video_render = [](void* data, gs_effect_t*) { static_cast<Overlay*>(data)->render(); };
        i.get_defaults = defaults;
        i.get_properties = properties;
        return i;
    }();
    obs_register_source(&info);
    return true;
}

const char* obs_module_description(void)
{
    return "Native Twitch chat overlay without a browser source";
}

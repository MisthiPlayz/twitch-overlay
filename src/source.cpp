#include <obs-module.h>
#include <util/platform.h>

#include "backdrop.hpp"
#include "irc.hpp"
#include "render.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <cmath>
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

enum Fx { FxFade = 0, FxLeft = 1, FxRight = 2, FxUp = 3, FxDown = 4, FxZoom = 5, FxPop = 6, FxHeight = 7 };

struct AnimCfg {
    bool on = false;
    int type = FxFade;
    int ms = 300;
};

struct Settings {
    std::string channel;
    std::string face = "Sans Serif";
    bool bold = false;
    bool italic = false;
    int fontPx = 24;
    AnimCfg animIn;
    AnimCfg animOut;
    bool smooth = true;
    int blur = 0;
    int opacity = 100;
    bool seventv = true;
    bool bttv = true;
    bool ffz = true;
    bool hideBots = false;
    bool hideCmds = false;
    std::string cmdPrefix = "!";
    std::vector<std::string> bots;
    Style style;
};

struct Entry {
    ChatMsg msg;
    Bitmap bm;
    Clock::time_point at;
    Clock::time_point leaveAt;
    bool leaving = false;
    bool fresh = true;
    float y = 0.0f;
};

struct Pose {
    float alpha = 1.0f;
    float dx = 0.0f;
    float dy = 0.0f;
    float scale = 1.0f;
    float hv = 1.0f;
};

struct Slot {
    Pose pose;
    int vis = 0;
    float target = 0.0f;
};

int clampInt(long long v, int lo, int hi)
{
    return static_cast<int>(v < lo ? lo : (v > hi ? hi : v));
}

uint32_t rgbOf(obs_data_t* d, const char* key)
{
    uint32_t c = static_cast<uint32_t>(obs_data_get_int(d, key));
    return ((c & 255) << 16) | (((c >> 8) & 255) << 8) | ((c >> 16) & 255);
}

int alphaOf(obs_data_t* d, const char* key)
{
    return (clampInt(obs_data_get_int(d, key), 0, 100) * 255 + 50) / 100;
}

float progressOf(Clock::time_point start, Clock::time_point now, int ms)
{
    if (ms <= 0)
        return 1.0f;
    float p = std::chrono::duration<float, std::milli>(now - start).count() / static_cast<float>(ms);
    return std::clamp(p, 0.0f, 1.0f);
}

float easeBack(float p)
{
    const float c1 = 1.70158f;
    const float c3 = c1 + 1.0f;
    float q = p - 1.0f;
    return 1.0f + c3 * q * q * q + c1 * q * q;
}

Pose poseFor(int type, bool entering, float p, int w, int h, int canvasW)
{
    Pose ps;
    const float q = 1.0f - p;
    const float v = entering ? 1.0f - q * q * q : 1.0f - p * p;
    const float away = 1.0f - v;
    const float dir = entering ? 1.0f : -1.0f;
    switch (type) {
    case FxLeft:
        ps.dx = -away * static_cast<float>(w);
        ps.alpha = v;
        break;
    case FxRight:
        ps.dx = away * static_cast<float>(canvasW);
        ps.alpha = v;
        break;
    case FxUp:
        ps.dy = dir * away * static_cast<float>(h);
        ps.alpha = v;
        break;
    case FxDown:
        ps.dy = -dir * away * static_cast<float>(h);
        ps.alpha = v;
        break;
    case FxZoom:
        ps.scale = 0.6f + 0.4f * v;
        ps.alpha = v;
        break;
    case FxPop:
        if (entering) {
            ps.scale = 0.4f + 0.6f * easeBack(p);
            ps.alpha = std::min(1.0f, p * 3.0f);
        } else {
            ps.alpha = v;
        }
        break;
    case FxHeight:
        ps.hv = v;
        ps.alpha = v;
        break;
    default:
        ps.alpha = v;
        break;
    }
    return ps;
}

const char* const kDefaultBots[] = {
    "nightbot",       "streamelements",  "streamlabs",   "moobot",      "fossabot",       "wizebot",
    "coebot",         "deepbot",         "phantombot",   "ankhbot",     "vivbot",         "supibot",
    "sery_bot",       "soundalerts",     "streamlootsbot", "botrix",    "commanderroot",  "lurxx",
    "stay_hydrated_bot", "tangerinebot", "pokemoncommunitygame", "kofistreambot", "creatisbot",
    "streamlabsbot",  "restreambot",     "anotherttvviewer", "frostytoolsdotcom", "drinkwaterbot",
};

std::vector<std::string> splitNames(const std::string& raw)
{
    std::vector<std::string> out;
    std::string cur;
    for (char c : raw) {
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c + 32);
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_') {
            cur += c;
        } else if (!cur.empty()) {
            out.push_back(cur);
            cur.clear();
        }
    }
    if (!cur.empty())
        out.push_back(cur);
    return out;
}

bool filtered(const Settings& s, const ChatMsg& m)
{
    if (m.system)
        return false;
    if (s.hideCmds && m.text.size() > 1) {
        const char32_t c = m.text[0];
        const char32_t n = m.text[1];
        if (c < 128 && s.cmdPrefix.find(static_cast<char>(c)) != std::string::npos && n != U' ' && n != c)
            return true;
    }
    if (s.hideBots) {
        std::string name;
        for (char32_t c : m.user) {
            if (c >= 128)
                return false;
            name += static_cast<char>(c >= U'A' && c <= U'Z' ? c + 32 : c);
        }
        if (std::find(s.bots.begin(), s.bots.end(), name) != s.bots.end())
            return true;
    }
    return false;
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

    st.textColor = rgbOf(d, "text_color");
    st.textAlpha = alphaOf(d, "text_opacity");
    st.userAlpha = alphaOf(d, "user_opacity");
    st.emoteAlpha = alphaOf(d, "emote_opacity");
    st.bg = (static_cast<uint32_t>(alphaOf(d, "bg_opacity")) << 24) | rgbOf(d, "bg_color");
    st.window = (static_cast<uint32_t>(alphaOf(d, "win_opacity")) << 24) | rgbOf(d, "win_color");

    s.blur = clampInt(obs_data_get_int(d, "win_blur"), 0, 100);
    s.opacity = clampInt(obs_data_get_int(d, "opacity"), 0, 100);

    s.animIn.on = obs_data_get_bool(d, "anim_in");
    s.animIn.type = clampInt(obs_data_get_int(d, "anim_in_type"), 0, 7);
    s.animIn.ms = clampInt(obs_data_get_int(d, "anim_in_ms"), 50, 3000);
    s.animOut.on = obs_data_get_bool(d, "anim_out");
    s.animOut.type = clampInt(obs_data_get_int(d, "anim_out_type"), 0, 7);
    s.animOut.ms = clampInt(obs_data_get_int(d, "anim_out_ms"), 50, 3000);
    s.smooth = obs_data_get_bool(d, "anim_smooth");
    st.weight = clampInt(obs_data_get_int(d, "text_weight"), -50, 50);
    if (obs_data_get_bool(d, "outline")) {
        st.outline = true;
        st.outlineColor = rgbOf(d, "outline_color");
        st.outlineAlpha = alphaOf(d, "outline_opacity");
        st.outlineSize = static_cast<float>(std::clamp(obs_data_get_double(d, "outline_size"), 0.5, 12.0));
        st.outlineSoft = static_cast<float>(std::clamp(obs_data_get_double(d, "outline_soft"), 0.0, 6.0));
    }
    if (obs_data_get_bool(d, "border")) {
        st.border = true;
        st.borderColor = rgbOf(d, "border_color");
        st.borderAlpha = alphaOf(d, "border_opacity");
        st.borderSize = clampInt(obs_data_get_int(d, "border_size"), 1, 16);
    }
    s.hideCmds = obs_data_get_bool(d, "hide_cmds");
    s.hideBots = obs_data_get_bool(d, "hide_bots");
    s.cmdPrefix.clear();
    for (const char* q = obs_data_get_string(d, "cmd_prefix"); q && *q; ++q)
        if (*q > 0x20 && *q < 0x7F && s.cmdPrefix.find(*q) == std::string::npos)
            s.cmdPrefix += *q;
    if (s.cmdPrefix.empty())
        s.cmdPrefix = "!";
    for (const char* name : kDefaultBots)
        s.bots.push_back(name);
    for (std::string& name : splitNames(obs_data_get_string(d, "bot_names")))
        s.bots.push_back(std::move(name));
    if (obs_data_get_bool(d, "badges")) {
        if (obs_data_get_bool(d, "badge_broadcaster"))
            st.badges |= BadgeBroadcaster;
        if (obs_data_get_bool(d, "badge_moderator"))
            st.badges |= BadgeModerator;
        if (obs_data_get_bool(d, "badge_vip"))
            st.badges |= BadgeVip;
        if (obs_data_get_bool(d, "badge_subscriber"))
            st.badges |= BadgeSubscriber;
        if (obs_data_get_bool(d, "badge_other"))
            st.badges |= BadgeOther;
    }
    s.seventv = obs_data_get_bool(d, "emotes_7tv");
    s.bttv = obs_data_get_bool(d, "emotes_bttv");
    s.ffz = obs_data_get_bool(d, "emotes_ffz");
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
    bool expire(Clock::time_point now);
    void compose(Clock::time_point now);
    bool stepAnims(Clock::time_point now);
    Pose poseOf(const Entry& e, Clock::time_point now, bool& busy) const;
    Clock::time_point wakeAt() const;

    std::string cacheDir_;
    std::mutex mx_;
    std::condition_variable cv_;
    std::deque<ChatMsg> inbox_;
    Settings pending_;
    bool cfgDirty_ = false;
    bool refreshAll_ = false;
    bool refreshPend_ = false;
    bool quit_ = false;
    std::atomic<bool> quitFlag_{false};
    std::vector<uint32_t> canvas_;
    int cw_ = 0;
    int ch_ = 0;
    bool canvasDirty_ = false;
    std::atomic<uint32_t> w_{480};
    std::atomic<uint32_t> h_{720};
    std::atomic<int> blur_{0};
    std::atomic<int> opacity_{100};

    Settings cur_;
    Font font_;
    bool fontReady_ = false;
    EmoteStore emotes_;
    std::deque<Entry> hist_;
    std::vector<Slot> layout_;
    bool animating_ = false;
    Clock::time_point lastCompose_{};
    Clock::time_point animT0_ = Clock::now();
    Clock::time_point animWake_ = Clock::time_point::max();
    std::string wantChannel_;
    Clock::time_point joinAt_ = Clock::time_point::max();
    IrcClient irc_;

    gs_texture_t* tex_ = nullptr;
    int texW_ = 0;
    int texH_ = 0;
    Backdrop backdrop_;

    std::thread worker_;
};

Overlay::Overlay()
    : irc_([this](ChatMsg&& m) { push(std::move(m)); }, [this](const std::string& room) { emotes_.setRoom(room); })
{
    emotes_.setOnChange([this](bool tables) {
        {
            std::lock_guard<std::mutex> lk(mx_);
            if (tables)
                refreshAll_ = true;
            else
                refreshPend_ = true;
        }
        cv_.notify_one();
    });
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
    emotes_.stop();
    obs_enter_graphics();
    if (tex_)
        gs_texture_destroy(tex_);
    backdrop_.release();
    obs_leave_graphics();
}

void Overlay::update(obs_data_t* d)
{
    Settings s = readSettings(d);
    w_ = static_cast<uint32_t>(s.style.width);
    h_ = static_cast<uint32_t>(s.style.height);
    blur_ = s.blur;
    opacity_ = s.opacity;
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
    Clock::time_point t = std::min(joinAt_, animWake_);
    if (animating_)
        t = std::min(t, lastCompose_ + std::chrono::milliseconds(16));
    if (cur_.style.ttl > 0) {
        const auto life = std::chrono::seconds(cur_.style.ttl);
        const auto outDur = std::chrono::milliseconds(cur_.animOut.ms);
        for (const Entry& e : hist_) {
            if (!e.leaving)
                t = std::min(t, e.at + life);
            else if (cur_.animOut.on)
                t = std::min(t, e.leaveAt + outDur);
        }
    }
    return t;
}

bool Overlay::expire(Clock::time_point now)
{
    bool any = false;
    if (cur_.style.ttl <= 0) {
        for (Entry& e : hist_) {
            if (e.leaving) {
                e.leaving = false;
                any = true;
            }
        }
        return any;
    }
    const auto life = std::chrono::seconds(cur_.style.ttl);
    const auto outDur = std::chrono::milliseconds(cur_.animOut.ms);
    for (Entry& e : hist_) {
        if (!e.leaving && now >= e.at + life) {
            e.leaving = true;
            e.leaveAt = now;
            any = true;
        }
    }
    const bool animOut = cur_.animOut.on;
    auto gone = [&](const Entry& e) { return e.leaving && (!animOut || now >= e.leaveAt + outDur); };
    auto end = std::remove_if(hist_.begin(), hist_.end(), gone);
    if (end != hist_.end()) {
        hist_.erase(end, hist_.end());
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
    emotes_.setProviders(s.seventv, s.bttv, s.ffz, s.style.badges != 0);
    if (fontReady_)
        font_.setOutline(s.style.outline ? s.style.outlineSize : 0.0f, s.style.outlineSoft);
    if (channelChanged) {
        emotes_.setRoom(std::string());
        hist_.clear();
        wantChannel_ = s.channel;
        joinAt_ = s.channel.empty() ? Clock::now() : Clock::now() + std::chrono::milliseconds(700);
    }
    hist_.erase(std::remove_if(hist_.begin(), hist_.end(), [&](const Entry& e) { return filtered(cur_, e.msg); }),
                hist_.end());
    if (fontReady_)
        for (Entry& e : hist_)
            e.bm = rasterize(e.msg, cur_.style, font_, emotes_);
    return channelChanged;
}

void Overlay::addMessage(ChatMsg&& m)
{
    if (!fontReady_ || filtered(cur_, m))
        return;
    emotes_.trim();
    if (!m.roomId.empty())
        emotes_.setRoom(m.roomId);
    Entry e;
    e.bm = rasterize(m, cur_.style, font_, emotes_);
    if (e.bm.h <= 0)
        return;
    e.msg = std::move(m);
    e.at = Clock::now();
    e.fresh = true;
    hist_.push_back(std::move(e));
    if (hist_.size() > 128)
        hist_.pop_front();
}

Pose Overlay::poseOf(const Entry& e, Clock::time_point now, bool& busy) const
{
    if (e.leaving) {
        if (!cur_.animOut.on)
            return Pose();
        float p = progressOf(e.leaveAt, now, cur_.animOut.ms);
        if (p < 1.0f)
            busy = true;
        return poseFor(cur_.animOut.type, false, p, e.bm.w, e.bm.h, cur_.style.width);
    }
    if (cur_.animIn.on) {
        float p = progressOf(e.at, now, cur_.animIn.ms);
        if (p < 1.0f) {
            busy = true;
            return poseFor(cur_.animIn.type, true, p, e.bm.w, e.bm.h, cur_.style.width);
        }
    }
    return Pose();
}

void Overlay::compose(Clock::time_point now)
{
    const Style& st = cur_.style;
    const int W = st.width;
    const int H = st.height;
    canvas_.assign(static_cast<size_t>(W) * static_cast<size_t>(H), premultiplied(st.window));
    cw_ = W;
    ch_ = H;

    float dt = 0.0f;
    if (animating_)
        dt = std::clamp(std::chrono::duration<float>(now - lastCompose_).count(), 0.0f, 0.1f);
    lastCompose_ = now;
    const float k = 1.0f - std::exp(-dt / 0.08f);

    const size_t n = hist_.size();
    layout_.resize(n);
    bool busy = false;
    float shift = 0.0f;
    int y = H - st.pad;
    for (size_t i = n; i-- > 0;) {
        Entry& e = hist_[i];
        Slot& s = layout_[i];
        s.pose = poseOf(e, now, busy);
        s.vis = std::clamp(static_cast<int>(std::lround(static_cast<float>(e.bm.h) * s.pose.hv)), 0, e.bm.h);
        const int gap = static_cast<int>(std::lround(static_cast<float>(st.gap) * s.pose.hv));
        y -= s.vis;
        s.target = static_cast<float>(y);
        if (e.fresh)
            shift += static_cast<float>(s.vis + gap);
        y -= gap;
    }

    for (size_t i = 0; i < n; ++i) {
        Entry& e = hist_[i];
        const Slot& s = layout_[i];
        if (cur_.smooth) {
            if (e.fresh)
                e.y = s.target + shift;
            else
                e.y += (s.target - e.y) * k;
            if (std::fabs(s.target - e.y) < 0.5f)
                e.y = s.target;
            else
                busy = true;
        } else {
            e.y = s.target;
        }
        e.fresh = false;
    }

    for (size_t i = 0; i < n; ++i) {
        const Entry& e = hist_[i];
        const Slot& s = layout_[i];
        if (s.vis <= 0)
            continue;
        BlitFx fx;
        fx.alpha = static_cast<int>(std::lround(std::clamp(s.pose.alpha, 0.0f, 1.0f) * 255.0f));
        fx.dx = static_cast<int>(std::lround(s.pose.dx));
        fx.dy = static_cast<int>(std::lround(s.pose.dy));
        fx.scale = s.pose.scale;
        fx.visH = s.vis < e.bm.h ? s.vis : -1;
        blit(e.bm, canvas_, W, H, static_cast<int>(std::lround(e.y)), fx);
    }

    size_t cut = 0;
    while (cut < n) {
        const Slot& s = layout_[cut];
        if (static_cast<int>(std::lround(hist_[cut].y)) + s.vis <= 0 && static_cast<int>(s.target) + s.vis <= 0)
            ++cut;
        else
            break;
    }
    if (cut > 0)
        hist_.erase(hist_.begin(), hist_.begin() + static_cast<long>(cut));
    unpremultiply(canvas_);
    animating_ = busy;
    canvasDirty_ = true;
}

bool Overlay::stepAnims(Clock::time_point now)
{
    animWake_ = Clock::time_point::max();
    const long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - animT0_).count();
    long long remain = LLONG_MAX;
    bool changed = false;
    for (Entry& e : hist_)
        if (!e.bm.anims.empty() && advanceAnims(e.bm, ms, remain))
            changed = true;
    if (remain != LLONG_MAX)
        animWake_ = now + std::chrono::milliseconds(remain);
    return changed;
}

void Overlay::loop()
{
    std::unique_lock<std::mutex> lk(mx_);
    for (;;) {
        auto ready = [this] { return quit_ || cfgDirty_ || refreshAll_ || refreshPend_ || !inbox_.empty(); };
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
        if (refreshAll_ || refreshPend_) {
            const bool all = refreshAll_;
            refreshAll_ = false;
            refreshPend_ = false;
            lk.unlock();
            if (fontReady_)
                for (Entry& e : hist_)
                    if (all || e.bm.pending)
                        e.bm = rasterize(e.msg, cur_.style, font_, emotes_);
            lk.lock();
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
        Clock::time_point now = Clock::now();
        if (expire(now))
            changed = true;
        if (animating_)
            changed = true;
        if (stepAnims(now))
            changed = true;
        if (changed)
            compose(now);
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

    const int pct = opacity_.load();
    if (pct <= 0)
        return;
    const float opacity = static_cast<float>(pct) / 100.0f;
    const int blur = blur_.load();
    bool glass = false;
    if (blur > 0)
        glass = backdrop_.blur(static_cast<float>(blur) * 0.6f);
    else
        backdrop_.idle();

    gs_effect_t* effect = obs_get_base_effect(OBS_EFFECT_DEFAULT);
    const bool previous = gs_framebuffer_srgb_enabled();
    gs_enable_framebuffer_srgb(true);
    gs_blend_state_push();
    if (glass) {
        gs_blend_function(GS_BLEND_ONE, GS_BLEND_INVSRCALPHA);
        backdrop_.drawBlurred(static_cast<uint32_t>(texW_), static_cast<uint32_t>(texH_), opacity);
    }
    gs_blend_function_separate(GS_BLEND_SRCALPHA, GS_BLEND_INVSRCALPHA, GS_BLEND_ONE, GS_BLEND_INVSRCALPHA);
    if (opacity >= 1.0f || !backdrop_.drawImage(tex_, static_cast<uint32_t>(texW_), static_cast<uint32_t>(texH_), opacity)) {
        gs_eparam_t* param = gs_effect_get_param_by_name(effect, "image");
        gs_effect_set_texture_srgb(param, tex_);
        while (gs_effect_loop(effect, "Draw"))
            gs_draw_sprite(tex_, 0, static_cast<uint32_t>(texW_), static_cast<uint32_t>(texH_));
    }
    gs_blend_state_pop();
    gs_enable_framebuffer_srgb(previous);
}

void defaults(obs_data_t* d)
{
    obs_data_set_default_string(d, "channel", "");
    obs_data_set_default_int(d, "width", 480);
    obs_data_set_default_int(d, "height", 720);
    obs_data_set_default_int(d, "opacity", 100);
    obs_data_set_default_int(d, "pad", 6);
    obs_data_set_default_int(d, "gap", 4);
    obs_data_set_default_int(d, "ttl", 0);
    obs_data_set_default_int(d, "win_color", 0xFF000000);
    obs_data_set_default_int(d, "win_opacity", 0);
    obs_data_set_default_int(d, "win_blur", 0);
    obs_data_set_default_int(d, "bg_color", 0xFF000000);
    obs_data_set_default_int(d, "bg_opacity", 40);
    obs_data_set_default_int(d, "text_color", 0xFFFFFFFF);
    obs_data_set_default_int(d, "text_opacity", 100);
    obs_data_set_default_int(d, "user_opacity", 100);
    obs_data_set_default_int(d, "emote_opacity", 100);
    obs_data_set_default_bool(d, "twitch_colors", true);
    obs_data_set_default_bool(d, "anim_in", true);
    obs_data_set_default_int(d, "anim_in_type", FxUp);
    obs_data_set_default_int(d, "anim_in_ms", 300);
    obs_data_set_default_bool(d, "anim_out", true);
    obs_data_set_default_int(d, "anim_out_type", FxFade);
    obs_data_set_default_int(d, "anim_out_ms", 300);
    obs_data_set_default_bool(d, "anim_smooth", true);
    obs_data_set_default_bool(d, "badges", true);
    obs_data_set_default_bool(d, "badge_broadcaster", true);
    obs_data_set_default_bool(d, "badge_moderator", true);
    obs_data_set_default_bool(d, "badge_vip", true);
    obs_data_set_default_bool(d, "badge_subscriber", true);
    obs_data_set_default_bool(d, "badge_other", true);
    obs_data_set_default_int(d, "text_weight", 0);
    obs_data_set_default_bool(d, "outline", false);
    obs_data_set_default_int(d, "outline_color", 0xFF000000);
    obs_data_set_default_int(d, "outline_opacity", 100);
    obs_data_set_default_double(d, "outline_size", 2.0);
    obs_data_set_default_double(d, "outline_soft", 0.0);
    obs_data_set_default_bool(d, "border", false);
    obs_data_set_default_int(d, "border_color", 0xFFFF4691);
    obs_data_set_default_int(d, "border_opacity", 100);
    obs_data_set_default_int(d, "border_size", 2);
    obs_data_set_default_bool(d, "hide_cmds", false);
    obs_data_set_default_string(d, "cmd_prefix", "!");
    obs_data_set_default_bool(d, "hide_bots", false);
    obs_data_set_default_string(d, "bot_names", "");
    obs_data_set_default_bool(d, "emotes_7tv", true);
    obs_data_set_default_bool(d, "emotes_bttv", true);
    obs_data_set_default_bool(d, "emotes_ffz", true);
    obs_data_t* f = obs_data_create();
    obs_data_set_default_string(f, "face", "Sans Serif");
    obs_data_set_default_string(f, "style", "");
    obs_data_set_default_int(f, "size", 24);
    obs_data_set_default_int(f, "flags", 0);
    obs_data_set_default_obj(d, "font", f);
    obs_data_release(f);
}

void addPercent(obs_properties_t* p, const char* key, const char* label)
{
    obs_property_t* pr = obs_properties_add_int_slider(p, key, label, 0, 100, 1);
    obs_property_int_set_suffix(pr, "%");
}

void addAnimation(obs_properties_t* p, const char* key, const char* label, bool entering)
{
    std::string typeKey = std::string(key) + "_type";
    std::string msKey = std::string(key) + "_ms";
    obs_properties_t* g = obs_properties_create();
    obs_property_t* list = obs_properties_add_list(g, typeKey.c_str(), "Style", OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
    obs_property_list_add_int(list, "Fade", FxFade);
    if (entering) {
        obs_property_list_add_int(list, "Slide in from left", FxLeft);
        obs_property_list_add_int(list, "Slide in from right", FxRight);
        obs_property_list_add_int(list, "Slide in from below", FxUp);
        obs_property_list_add_int(list, "Slide in from above", FxDown);
        obs_property_list_add_int(list, "Zoom in", FxZoom);
        obs_property_list_add_int(list, "Pop", FxPop);
        obs_property_list_add_int(list, "Grow", FxHeight);
    } else {
        obs_property_list_add_int(list, "Slide out to left", FxLeft);
        obs_property_list_add_int(list, "Slide out to right", FxRight);
        obs_property_list_add_int(list, "Slide out upward", FxUp);
        obs_property_list_add_int(list, "Slide out downward", FxDown);
        obs_property_list_add_int(list, "Zoom out", FxZoom);
        obs_property_list_add_int(list, "Shrink", FxHeight);
    }
    obs_property_t* ms = obs_properties_add_int_slider(g, msKey.c_str(), "Duration", 50, 3000, 10);
    obs_property_int_set_suffix(ms, " ms");
    obs_properties_add_group(p, key, label, OBS_GROUP_CHECKABLE, g);
}

obs_properties_t* properties(void*)
{
    obs_properties_t* p = obs_properties_create();
    obs_properties_add_text(p, "channel", "Channel name", OBS_TEXT_DEFAULT);
    obs_properties_add_int(p, "width", "Width", 100, 4096, 1);
    obs_properties_add_int(p, "height", "Height", 100, 4096, 1);
    addPercent(p, "opacity", "Overall opacity");
    obs_properties_add_font(p, "font", "Font");
    obs_properties_add_int(p, "pad", "Padding", 0, 32, 1);
    obs_properties_add_int(p, "gap", "Gap between messages", 0, 64, 1);
    obs_properties_add_int(p, "ttl", "Hide messages after seconds (0 = never)", 0, 3600, 1);

    obs_properties_t* win = obs_properties_create();
    obs_properties_add_color(win, "win_color", "Color");
    addPercent(win, "win_opacity", "Opacity");
    addPercent(win, "win_blur", "Blur behind window");
    obs_properties_add_group(p, "grp_window", "Window background", OBS_GROUP_NORMAL, win);

    obs_properties_t* msg = obs_properties_create();
    obs_properties_add_color(msg, "bg_color", "Color");
    addPercent(msg, "bg_opacity", "Opacity");
    obs_properties_add_group(p, "grp_message", "Message background", OBS_GROUP_NORMAL, msg);

    obs_properties_t* text = obs_properties_create();
    obs_properties_add_color(text, "text_color", "Text color");
    addPercent(text, "text_opacity", "Text opacity");
    obs_properties_add_bool(text, "twitch_colors", "Use Twitch username colors");
    addPercent(text, "user_opacity", "Username opacity");
    addPercent(text, "emote_opacity", "Emote opacity");
    obs_properties_add_int_slider(text, "text_weight", "Text weight (negative = thinner, positive = bolder)", -50, 50, 1);
    obs_properties_add_group(p, "grp_text", "Text", OBS_GROUP_NORMAL, text);

    obs_properties_t* outline = obs_properties_create();
    obs_properties_add_color(outline, "outline_color", "Color");
    addPercent(outline, "outline_opacity", "Opacity");
    obs_property_t* osize = obs_properties_add_float_slider(outline, "outline_size", "Thickness", 0.5, 12.0, 0.5);
    obs_property_float_set_suffix(osize, " px");
    obs_property_t* osoft = obs_properties_add_float_slider(outline, "outline_soft", "Softness", 0.0, 6.0, 0.5);
    obs_property_float_set_suffix(osoft, " px");
    obs_properties_add_group(p, "outline", "Text border", OBS_GROUP_CHECKABLE, outline);

    obs_properties_t* border = obs_properties_create();
    obs_properties_add_color(border, "border_color", "Color");
    addPercent(border, "border_opacity", "Opacity");
    obs_property_t* bsize = obs_properties_add_int_slider(border, "border_size", "Thickness", 1, 16, 1);
    obs_property_int_set_suffix(bsize, " px");
    obs_properties_add_group(p, "border", "Message border", OBS_GROUP_CHECKABLE, border);

    obs_properties_t* filters = obs_properties_create();
    obs_properties_add_bool(filters, "hide_cmds", "Hide commands");
    obs_properties_add_text(filters, "cmd_prefix", "Command prefix characters", OBS_TEXT_DEFAULT);
    obs_properties_add_bool(filters, "hide_bots", "Hide bot messages");
    obs_properties_add_text(filters, "bot_names", "Extra bot names (separated by commas or spaces)", OBS_TEXT_MULTILINE);
    obs_properties_add_group(p, "grp_filters", "Chat filters", OBS_GROUP_NORMAL, filters);

    obs_properties_t* emotes = obs_properties_create();
    obs_properties_add_bool(emotes, "emotes_7tv", "7TV emotes");
    obs_properties_add_bool(emotes, "emotes_bttv", "BTTV emotes");
    obs_properties_add_bool(emotes, "emotes_ffz", "FFZ emotes");
    obs_properties_add_group(p, "grp_emotes", "Third-party emotes", OBS_GROUP_NORMAL, emotes);

    obs_properties_t* badges = obs_properties_create();
    obs_properties_add_bool(badges, "badge_broadcaster", "Broadcaster");
    obs_properties_add_bool(badges, "badge_moderator", "Moderator");
    obs_properties_add_bool(badges, "badge_vip", "VIP");
    obs_properties_add_bool(badges, "badge_subscriber", "Subscriber");
    obs_properties_add_bool(badges, "badge_other", "Other (Prime, Turbo, Bits, Staff, ...)");
    obs_properties_add_group(p, "badges", "Show Twitch badges", OBS_GROUP_CHECKABLE, badges);

    addAnimation(p, "anim_in", "Animate new messages", true);
    addAnimation(p, "anim_out", "Animate messages leaving", false);
    obs_properties_add_bool(p, "anim_smooth", "Smoothly move other messages");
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

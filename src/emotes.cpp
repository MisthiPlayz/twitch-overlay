#include "emotes.hpp"

#include "font.hpp"
#include "tls.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <png.h>
#include <webp/demux.h>

class HttpPool {
public:
    explicit HttpPool(const std::atomic<bool>* cancel) : cancel_(cancel) {}
    int get(const std::string& host, const std::string& path, const char* accept, size_t limit,
            std::vector<uint8_t>& body);

private:
    using Clock = std::chrono::steady_clock;

    struct Conn {
        TlsSocket sock;
        Clock::time_point blocked{};
    };

    bool cancelled() const { return cancel_ && cancel_->load(); }
    int readResponse(TlsSocket& sock, size_t limit, std::vector<uint8_t>& body, bool& keep);

    const std::atomic<bool>* cancel_;
    std::unordered_map<std::string, std::unique_ptr<Conn>> conns_;
};

namespace {

inline uint32_t div255(uint32_t x)
{
    x += 128;
    return (x + (x >> 8)) >> 8;
}

bool readFile(const std::string& path, std::vector<uint8_t>& out)
{
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f)
        return false;
    uint8_t chunk[8192];
    size_t n;
    out.clear();
    while ((n = std::fread(chunk, 1, sizeof chunk, f)) > 0) {
        out.insert(out.end(), chunk, chunk + n);
        if (out.size() > (4u << 20))
            break;
    }
    std::fclose(f);
    return !out.empty();
}

void writeFile(const std::string& path, const std::vector<uint8_t>& data)
{
    std::string tmp = path + ".tmp";
    FILE* f = std::fopen(tmp.c_str(), "wb");
    if (!f)
        return;
    size_t n = std::fwrite(data.data(), 1, data.size(), f);
    std::fclose(f);
    if (n == data.size())
        std::rename(tmp.c_str(), path.c_str());
    else
        std::remove(tmp.c_str());
}

std::string lower(const std::string& s)
{
    std::string o = s;
    for (char& c : o)
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c + 32);
    return o;
}

bool safeId(const std::string& s)
{
    if (s.empty() || s.size() > 96)
        return false;
    for (char c : s)
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'))
            return false;
    return true;
}

bool validName(const std::string& s)
{
    if (s.empty() || s.size() > 64)
        return false;
    for (char c : s)
        if (c < 0x21 || c > 0x7E)
            return false;
    return true;
}

bool digitsOnly(const std::string& s)
{
    if (s.empty() || s.size() > 20)
        return false;
    for (char c : s)
        if (c < '0' || c > '9')
            return false;
    return true;
}

struct Json {
    enum Type { Null, Bool, Num, Str, Arr, Obj };
    Type t = Null;
    bool b = false;
    double n = 0.0;
    std::string s;
    std::vector<Json> a;
    std::vector<std::string> keys;
    std::vector<Json> vals;

    const Json* get(const char* key) const
    {
        if (t != Obj)
            return nullptr;
        for (size_t i = 0; i < keys.size(); ++i)
            if (keys[i] == key)
                return &vals[i];
        return nullptr;
    }

    std::string str() const
    {
        if (t == Str)
            return s;
        if (t == Num) {
            char buf[40];
            std::snprintf(buf, sizeof buf, "%.0f", n);
            return buf;
        }
        return std::string();
    }
};

class JsonParser {
public:
    JsonParser(const char* p, const char* e) : p_(p), e_(e) {}

    bool parse(Json& out)
    {
        ws();
        return value(out, 0);
    }

private:
    void ws()
    {
        while (p_ < e_ && (*p_ == ' ' || *p_ == '\t' || *p_ == '\n' || *p_ == '\r'))
            ++p_;
    }

    bool lit(const char* word)
    {
        size_t n = std::strlen(word);
        if (static_cast<size_t>(e_ - p_) < n || std::strncmp(p_, word, n) != 0)
            return false;
        p_ += n;
        return true;
    }

    static void utf8(std::string& o, uint32_t cp)
    {
        if (cp < 0x80) {
            o += static_cast<char>(cp);
        } else if (cp < 0x800) {
            o += static_cast<char>(0xC0 | (cp >> 6));
            o += static_cast<char>(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            o += static_cast<char>(0xE0 | (cp >> 12));
            o += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            o += static_cast<char>(0x80 | (cp & 0x3F));
        } else {
            o += static_cast<char>(0xF0 | (cp >> 18));
            o += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            o += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            o += static_cast<char>(0x80 | (cp & 0x3F));
        }
    }

    bool hex4(uint32_t& v)
    {
        if (e_ - p_ < 4)
            return false;
        v = 0;
        for (int i = 0; i < 4; ++i) {
            char c = *p_++;
            v <<= 4;
            if (c >= '0' && c <= '9')
                v |= static_cast<uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f')
                v |= static_cast<uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F')
                v |= static_cast<uint32_t>(c - 'A' + 10);
            else
                return false;
        }
        return true;
    }

    bool string(std::string& out)
    {
        if (p_ >= e_ || *p_ != '"')
            return false;
        ++p_;
        out.clear();
        while (p_ < e_) {
            char c = *p_++;
            if (c == '"')
                return true;
            if (c != '\\') {
                out += c;
                continue;
            }
            if (p_ >= e_)
                return false;
            char esc = *p_++;
            switch (esc) {
            case 'n':
                out += '\n';
                break;
            case 't':
                out += '\t';
                break;
            case 'r':
                out += '\r';
                break;
            case 'b':
                out += '\b';
                break;
            case 'f':
                out += '\f';
                break;
            case 'u': {
                uint32_t cp;
                if (!hex4(cp))
                    return false;
                if (cp >= 0xD800 && cp <= 0xDBFF && e_ - p_ >= 6 && p_[0] == '\\' && p_[1] == 'u') {
                    const char* save = p_;
                    p_ += 2;
                    uint32_t lo;
                    if (hex4(lo) && lo >= 0xDC00 && lo <= 0xDFFF)
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    else
                        p_ = save;
                }
                utf8(out, cp);
                break;
            }
            default:
                out += esc;
            }
        }
        return false;
    }

    bool value(Json& out, int depth)
    {
        if (depth > 64 || p_ >= e_)
            return false;
        char c = *p_;
        if (c == '{') {
            ++p_;
            out.t = Json::Obj;
            ws();
            if (p_ < e_ && *p_ == '}') {
                ++p_;
                return true;
            }
            for (;;) {
                ws();
                std::string key;
                if (!string(key))
                    return false;
                ws();
                if (p_ >= e_ || *p_ != ':')
                    return false;
                ++p_;
                ws();
                Json v;
                if (!value(v, depth + 1))
                    return false;
                out.keys.push_back(std::move(key));
                out.vals.push_back(std::move(v));
                ws();
                if (p_ >= e_)
                    return false;
                if (*p_ == ',') {
                    ++p_;
                    continue;
                }
                if (*p_ == '}') {
                    ++p_;
                    return true;
                }
                return false;
            }
        }
        if (c == '[') {
            ++p_;
            out.t = Json::Arr;
            ws();
            if (p_ < e_ && *p_ == ']') {
                ++p_;
                return true;
            }
            for (;;) {
                ws();
                Json v;
                if (!value(v, depth + 1))
                    return false;
                out.a.push_back(std::move(v));
                ws();
                if (p_ >= e_)
                    return false;
                if (*p_ == ',') {
                    ++p_;
                    continue;
                }
                if (*p_ == ']') {
                    ++p_;
                    return true;
                }
                return false;
            }
        }
        if (c == '"') {
            out.t = Json::Str;
            return string(out.s);
        }
        if (c == 't') {
            out.t = Json::Bool;
            out.b = true;
            return lit("true");
        }
        if (c == 'f') {
            out.t = Json::Bool;
            out.b = false;
            return lit("false");
        }
        if (c == 'n') {
            out.t = Json::Null;
            return lit("null");
        }
        char* end = nullptr;
        double d = std::strtod(p_, &end);
        if (end == p_ || end > e_)
            return false;
        p_ = end;
        out.t = Json::Num;
        out.n = d;
        return true;
    }

    const char* p_;
    const char* e_;
};

void collect(const Json* list, const char* nameKey, const char* prefix, bool skipModifiers,
             std::unordered_map<std::string, std::string>& out)
{
    if (!list || list->t != Json::Arr)
        return;
    for (const Json& e : list->a) {
        const Json* idv = e.get("id");
        const Json* nv = e.get(nameKey);
        if (!idv || !nv)
            continue;
        if (skipModifiers) {
            const Json* mod = e.get("modifier");
            if (mod && mod->t == Json::Bool && mod->b)
                continue;
        }
        std::string id = idv->str();
        std::string name = nv->str();
        if (!safeId(id) || !validName(name))
            continue;
        out.emplace(name, std::string(prefix) + ":" + id);
    }
}

bool decodePng(const std::vector<uint8_t>& data, int& w, int& h, std::vector<uint32_t>& px)
{
    png_image im;
    std::memset(&im, 0, sizeof im);
    im.version = PNG_IMAGE_VERSION;
    if (!png_image_begin_read_from_memory(&im, data.data(), data.size()))
        return false;
    if (im.width == 0 || im.height == 0 || im.width > 1024 || im.height > 1024) {
        png_image_free(&im);
        return false;
    }
    im.format = PNG_FORMAT_BGRA;
    w = static_cast<int>(im.width);
    h = static_cast<int>(im.height);
    px.assign(static_cast<size_t>(w) * static_cast<size_t>(h), 0);
    if (!png_image_finish_read(&im, nullptr, px.data(), 0, nullptr)) {
        png_image_free(&im);
        return false;
    }
    png_image_free(&im);
    for (uint32_t& p : px) {
        uint32_t a = p >> 24;
        uint32_t r = div255(((p >> 16) & 255) * a);
        uint32_t g = div255(((p >> 8) & 255) * a);
        uint32_t b = div255((p & 255) * a);
        p = (a << 24) | (r << 16) | (g << 8) | b;
    }
    return true;
}

bool decodeWebp(const std::vector<uint8_t>& data, int& w, int& h, std::vector<uint32_t>& px)
{
    WebPData wd;
    wd.bytes = data.data();
    wd.size = data.size();
    WebPAnimDecoderOptions opt;
    if (!WebPAnimDecoderOptionsInit(&opt))
        return false;
    opt.color_mode = MODE_bgrA;
    opt.use_threads = 0;
    WebPAnimDecoder* dec = WebPAnimDecoderNew(&wd, &opt);
    if (!dec)
        return false;
    bool ok = false;
    WebPAnimInfo info;
    if (WebPAnimDecoderGetInfo(dec, &info) && info.canvas_width > 0 && info.canvas_height > 0
        && info.canvas_width <= 1024 && info.canvas_height <= 1024) {
        uint8_t* buf = nullptr;
        int ts = 0;
        if (WebPAnimDecoderGetNext(dec, &buf, &ts) && buf) {
            w = static_cast<int>(info.canvas_width);
            h = static_cast<int>(info.canvas_height);
            px.resize(static_cast<size_t>(w) * static_cast<size_t>(h));
            std::memcpy(px.data(), buf, px.size() * sizeof(uint32_t));
            ok = true;
        }
    }
    WebPAnimDecoderDelete(dec);
    return ok;
}

}

int HttpPool::get(const std::string& host, const std::string& path, const char* accept, size_t limit,
                  std::vector<uint8_t>& body)
{
    std::unique_ptr<Conn>& slot = conns_[host];
    if (!slot)
        slot = std::make_unique<Conn>();
    Conn& c = *slot;
    std::string req = "GET " + path + " HTTP/1.1\r\nHost: " + host
        + "\r\nUser-Agent: obs-twitch-chat-overlay\r\nAccept: " + accept
        + "\r\nAccept-Encoding: identity\r\nConnection: keep-alive\r\n\r\n";
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (cancelled())
            return -1;
        if (!c.sock.open()) {
            if (Clock::now() < c.blocked)
                return -1;
            if (!c.sock.connect(host.c_str(), "443", 5, -1)) {
                c.blocked = Clock::now() + std::chrono::seconds(20);
                return -1;
            }
        }
        bool keep = true;
        int status = -1;
        if (c.sock.writeAll(req.data(), req.size()))
            status = readResponse(c.sock, limit, body, keep);
        if (status < 0 || !keep)
            c.sock.close();
        if (status >= 0)
            return status;
    }
    return -1;
}

int HttpPool::readResponse(TlsSocket& sock, size_t limit, std::vector<uint8_t>& body, bool& keep)
{
    char chunk[8192];
    std::string buf;
    size_t hdrEnd;
    while ((hdrEnd = buf.find("\r\n\r\n")) == std::string::npos) {
        if (cancelled())
            return -1;
        int n = sock.read(chunk, sizeof chunk);
        if (n <= 0)
            return -1;
        buf.append(chunk, static_cast<size_t>(n));
        if (buf.size() > 65536)
            return -1;
    }
    std::string head = lower(buf.substr(0, hdrEnd));
    std::string rest = buf.substr(hdrEnd + 4);
    int status = head.size() > 12 ? std::atoi(head.c_str() + 9) : -1;
    if (status <= 0)
        return -1;

    bool chunked = head.find("transfer-encoding: chunked") != std::string::npos;
    bool closeHdr = head.find("connection: close") != std::string::npos;
    size_t lenPos = head.find("content-length:");
    long long length = -1;
    if (lenPos != std::string::npos)
        length = std::atoll(head.c_str() + lenPos + 15);
    keep = !closeHdr;
    body.clear();

    auto fill = [&]() {
        if (cancelled())
            return false;
        int n = sock.read(chunk, sizeof chunk);
        if (n <= 0)
            return false;
        rest.append(chunk, static_cast<size_t>(n));
        return true;
    };

    if (chunked) {
        size_t pos = 0;
        for (;;) {
            size_t eol;
            while ((eol = rest.find("\r\n", pos)) == std::string::npos)
                if (!fill())
                    return -1;
            size_t sz = std::strtoul(rest.c_str() + pos, nullptr, 16);
            pos = eol + 2;
            if (sz == 0) {
                while (rest.size() < pos + 2)
                    if (!fill())
                        return -1;
                break;
            }
            if (body.size() + sz > limit)
                return -1;
            while (rest.size() < pos + sz + 2)
                if (!fill())
                    return -1;
            body.insert(body.end(), rest.begin() + static_cast<long>(pos), rest.begin() + static_cast<long>(pos + sz));
            pos += sz + 2;
            if (pos > (1u << 20)) {
                rest.erase(0, pos);
                pos = 0;
            }
        }
    } else if (length >= 0) {
        if (static_cast<unsigned long long>(length) > limit)
            return -1;
        while (rest.size() < static_cast<size_t>(length))
            if (!fill())
                return -1;
        body.assign(rest.begin(), rest.begin() + length);
    } else {
        keep = false;
        for (;;) {
            if (cancelled())
                return -1;
            int n = sock.read(chunk, sizeof chunk);
            if (n < 0)
                break;
            if (n == 0)
                return -1;
            rest.append(chunk, static_cast<size_t>(n));
            if (rest.size() > limit)
                return -1;
        }
        body.assign(rest.begin(), rest.end());
    }
    return status;
}

EmoteStore::EmoteStore() : http_(std::make_unique<HttpPool>(&quit_))
{
    th_ = std::thread([this] { loader(); });
}

EmoteStore::~EmoteStore()
{
    stop();
}

void EmoteStore::stop()
{
    quit_ = true;
    {
        std::lock_guard<std::mutex> lk(mx_);
        stop_ = true;
    }
    cv_.notify_all();
    if (th_.joinable())
        th_.join();
}

void EmoteStore::configure(int height, const std::string& dir)
{
    height_ = std::max(1, height);
    scale_ = height_ <= 28 ? "1.0" : (height_ <= 56 ? "2.0" : "3.0");
    dir_ = dir;
    cache_.clear();
    failed_.clear();
}

void EmoteStore::setProviders(bool seventv, bool bttv, bool ffz)
{
    {
        std::lock_guard<std::mutex> lk(mx_);
        on_[kSeventv] = seventv;
        on_[kBttv] = bttv;
        on_[kFfz] = ffz;
    }
    cv_.notify_all();
}

void EmoteStore::setRoom(const std::string& room)
{
    std::string r = digitsOnly(room) ? room : std::string();
    {
        std::lock_guard<std::mutex> lk(mx_);
        if (r == room_)
            return;
        room_ = r;
        for (int p = 0; p < kProviders; ++p) {
            tabs_[p][1].clear();
            loaded_[p][1].clear();
            retry_[p][1] = Clock::time_point();
        }
    }
    cv_.notify_all();
}

void EmoteStore::setOnChange(std::function<void()> cb)
{
    std::lock_guard<std::mutex> lk(mx_);
    onChange_ = std::move(cb);
}

void EmoteStore::trim()
{
    if (cache_.size() > 512)
        cache_.clear();
}

bool EmoteStore::lookup(const std::u32string& name, std::string& id)
{
    if (name.empty() || name.size() > 64)
        return false;
    std::string key;
    key.reserve(name.size());
    for (char32_t c : name) {
        if (c < 0x21 || c > 0x7E)
            return false;
        key.push_back(static_cast<char>(c));
    }
    std::lock_guard<std::mutex> lk(mx_);
    for (int scope = 1; scope >= 0; --scope) {
        for (int p = 0; p < kProviders; ++p) {
            if (!on_[p])
                continue;
            const Table& t = tabs_[p][scope];
            auto it = t.find(key);
            if (it != t.end()) {
                id = it->second;
                return true;
            }
        }
    }
    return false;
}

bool EmoteStore::pickJob(Job& job, Clock::time_point& wake) const
{
    const auto now = Clock::now();
    for (int scope = 1; scope >= 0; --scope) {
        for (int p = 0; p < kProviders; ++p) {
            if (!on_[p])
                continue;
            if (scope == 1 && room_.empty())
                continue;
            const std::string tag = scope == 1 ? room_ : std::string("g");
            if (loaded_[p][scope] == tag)
                continue;
            if (now < retry_[p][scope]) {
                wake = std::min(wake, retry_[p][scope]);
                continue;
            }
            job.provider = p;
            job.channel = scope == 1;
            job.room = room_;
            return true;
        }
    }
    return false;
}

void EmoteStore::loader()
{
    HttpPool http(&quit_);
    std::unique_lock<std::mutex> lk(mx_);
    while (!stop_) {
        Job job;
        Clock::time_point wake = Clock::time_point::max();
        if (!pickJob(job, wake)) {
            if (wake == Clock::time_point::max())
                cv_.wait(lk);
            else
                cv_.wait_until(lk, wake);
            continue;
        }
        lk.unlock();
        Table table;
        const bool ok = loadTable(http, job, table);
        lk.lock();
        if (stop_)
            break;
        const int scope = job.channel ? 1 : 0;
        if (job.channel && room_ != job.room)
            continue;
        if (!ok) {
            retry_[job.provider][scope] = Clock::now() + std::chrono::seconds(30);
            continue;
        }
        const bool any = !table.empty();
        tabs_[job.provider][scope] = std::move(table);
        loaded_[job.provider][scope] = job.channel ? job.room : std::string("g");
        std::function<void()> cb = onChange_;
        lk.unlock();
        if (any && cb)
            cb();
        lk.lock();
    }
}

bool EmoteStore::loadTable(HttpPool& http, const Job& job, Table& out)
{
    std::string host;
    std::string path;
    if (job.provider == kSeventv) {
        host = "7tv.io";
        path = job.channel ? "/v3/users/twitch/" + job.room : std::string("/v3/emote-sets/global");
    } else if (job.provider == kBttv) {
        host = "api.betterttv.net";
        path = job.channel ? "/3/cached/users/twitch/" + job.room : std::string("/3/cached/emotes/global");
    } else {
        host = "api.frankerfacez.com";
        path = job.channel ? "/v1/room/id/" + job.room : std::string("/v1/set/global");
    }

    std::vector<uint8_t> body;
    const int status = http.get(host, path, "application/json", 48u << 20, body);
    if (status == 404)
        return true;
    if (status != 200)
        return false;
    body.push_back(0);
    Json root;
    JsonParser parser(reinterpret_cast<const char*>(body.data()), reinterpret_cast<const char*>(body.data()) + body.size() - 1);
    if (!parser.parse(root))
        return false;

    if (job.provider == kSeventv) {
        const Json* list = nullptr;
        if (job.channel) {
            const Json* set = root.get("emote_set");
            if (set)
                list = set->get("emotes");
        } else {
            list = root.get("emotes");
        }
        collect(list, "name", "7tv", false, out);
    } else if (job.provider == kBttv) {
        if (job.channel) {
            collect(root.get("channelEmotes"), "code", "bttv", false, out);
            collect(root.get("sharedEmotes"), "code", "bttv", false, out);
        } else {
            collect(&root, "code", "bttv", false, out);
        }
    } else {
        const Json* sets = root.get("sets");
        if (sets && sets->t == Json::Obj) {
            std::vector<std::string> allowed;
            bool filter = false;
            if (!job.channel) {
                filter = true;
                const Json* def = root.get("default_sets");
                if (def && def->t == Json::Arr)
                    for (const Json& d : def->a)
                        allowed.push_back(d.str());
            }
            for (size_t i = 0; i < sets->keys.size(); ++i) {
                if (filter && std::find(allowed.begin(), allowed.end(), sets->keys[i]) == allowed.end())
                    continue;
                collect(sets->vals[i].get("emoticons"), "name", "ffz", true, out);
            }
        }
    }
    return true;
}

bool EmoteStore::target(const std::string& id, Target& t) const
{
    const size_t colon = id.find(':');
    if (colon == std::string::npos) {
        if (!safeId(id))
            return false;
        t.file = dir_ + "/" + id + "_" + scale_ + ".png";
        t.urls.push_back({"static-cdn.jtvnw.net", "/emoticons/v2/" + id + "/static/dark/" + scale_});
        return true;
    }
    const std::string prov = id.substr(0, colon);
    const std::string key = id.substr(colon + 1);
    if (!safeId(key))
        return false;
    if (prov == "7tv") {
        const int n = height_ <= 28 ? 1 : (height_ <= 56 ? 2 : (height_ <= 96 ? 3 : 4));
        t.file = dir_ + "/7tv_" + key + "_" + std::to_string(n) + "x.img";
        for (int k = n; k >= 1; --k)
            t.urls.push_back({"cdn.7tv.app", "/emote/" + key + "/" + std::to_string(k) + "x.webp"});
        return true;
    }
    if (prov == "bttv") {
        const int n = height_ <= 28 ? 1 : (height_ <= 56 ? 2 : 3);
        t.file = dir_ + "/bttv_" + key + "_" + std::to_string(n) + "x.img";
        for (int k = n; k >= 1; --k)
            t.urls.push_back({"cdn.betterttv.net", "/emote/" + key + "/" + std::to_string(k) + "x.webp"});
        return true;
    }
    if (prov == "ffz") {
        const int n = height_ <= 28 ? 1 : (height_ <= 56 ? 2 : 4);
        t.file = dir_ + "/ffz_" + key + "_" + std::to_string(n) + ".img";
        for (int k : {4, 2, 1})
            if (k <= n)
                t.urls.push_back({"cdn.frankerfacez.com", "/emote/" + key + "/" + std::to_string(k)});
        return true;
    }
    return false;
}

const EmoteImg* EmoteStore::get(const std::string& id)
{
    auto it = cache_.find(id);
    if (it != cache_.end())
        return &it->second;
    auto now = Clock::now();
    auto f = failed_.find(id);
    if (f != failed_.end() && now < f->second)
        return nullptr;

    Target t;
    std::vector<uint8_t> data;
    EmoteImg img;
    bool ok = false;
    if (target(id, t)) {
        ok = readFile(t.file, data) && build(data, img);
        if (!ok) {
            for (const auto& u : t.urls) {
                data.clear();
                if (http_->get(u.first, u.second, "image/*", 4u << 20, data) == 200 && build(data, img)) {
                    writeFile(t.file, data);
                    ok = true;
                    break;
                }
            }
        }
    }
    if (!ok) {
        failed_[id] = now + std::chrono::seconds(30);
        return nullptr;
    }
    return &cache_.emplace(id, std::move(img)).first->second;
}

bool EmoteStore::build(const std::vector<uint8_t>& data, EmoteImg& out) const
{
    int sw = 0;
    int sh = 0;
    std::vector<uint32_t> src;
    bool ok = false;
    if (data.size() >= 12 && std::memcmp(data.data(), "RIFF", 4) == 0 && std::memcmp(data.data() + 8, "WEBP", 4) == 0)
        ok = decodeWebp(data, sw, sh, src);
    else if (data.size() >= 8 && std::memcmp(data.data(), "\x89PNG", 4) == 0)
        ok = decodePng(data, sw, sh, src);
    if (!ok || sw <= 0 || sh <= 0)
        return false;

    const int dh = height_;
    const int dw = std::max(1, std::min(dh * 4, (sw * dh + sh / 2) / sh));
    out.w = dw;
    out.h = dh;
    if (dw == sw && dh == sh)
        out.px = std::move(src);
    else
        resizePremultiplied(src.data(), sw, sh, dw, dh, out.px);
    return true;
}

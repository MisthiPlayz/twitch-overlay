#include "emotes.hpp"

#include "font.hpp"
#include "tls.hpp"

#include <algorithm>
#include <climits>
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
    int post(const std::string& host, const std::string& path, const std::string& headers, const std::string& payload,
             size_t limit, std::vector<uint8_t>& body);

private:
    int exchange(const std::string& host, const std::string& req, size_t limit, std::vector<uint8_t>& body);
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

using Table = std::unordered_map<std::string, std::string>;

void collect(const Json* list, const char* nameKey, const char* prefix, bool ffz, Table& out)
{
    if (!list || list->t != Json::Arr)
        return;
    for (const Json& e : list->a) {
        const Json* idv = e.get("id");
        const Json* nv = e.get(nameKey);
        if (!idv || !nv)
            continue;
        std::string pre = prefix;
        if (ffz) {
            const Json* mod = e.get("modifier");
            if (mod && mod->t == Json::Bool && mod->b)
                continue;
            const Json* an = e.get("animated");
            if (an && an->t == Json::Obj)
                pre = "ffza";
        }
        std::string id = idv->str();
        std::string name = nv->str();
        if (!safeId(id) || !validName(name))
            continue;
        out.emplace(name, pre + ":" + id);
    }
}

bool safeBadgeId(const std::string& s)
{
    if (s.empty() || s.size() > 64)
        return false;
    for (char c : s)
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '-'))
            return false;
    return true;
}

bool validBadgeName(const std::string& s)
{
    if (s.empty() || s.size() > 96 || s.find('/') == std::string::npos)
        return false;
    for (char c : s)
        if (c < 0x21 || c > 0x7E)
            return false;
    return true;
}

std::string badgeUuid(const std::string& url)
{
    static const std::string marker = "/badges/v1/";
    size_t p = url.find(marker);
    if (p == std::string::npos)
        return std::string();
    p += marker.size();
    size_t e = url.find('/', p);
    if (e == std::string::npos)
        return std::string();
    std::string id = url.substr(p, e - p);
    return safeBadgeId(id) ? id : std::string();
}

void collectBadges(const Json* list, Table& out)
{
    if (!list || list->t != Json::Arr)
        return;
    for (const Json& e : list->a) {
        const Json* setId = e.get("setID");
        const Json* version = e.get("version");
        const Json* url = e.get("imageURL");
        if (!setId || !version || !url || url->t != Json::Str)
            continue;
        std::string uuid = badgeUuid(url->s);
        std::string name = setId->str() + "/" + version->str();
        if (uuid.empty() || !validBadgeName(name))
            continue;
        out.emplace(name, "tb:" + uuid);
    }
}

constexpr size_t kMaxFrames = 300;
constexpr size_t kFrameBudget = 96u << 20;

struct Frames {
    int w = 0;
    int h = 0;
    std::vector<std::vector<uint32_t>> px;
    std::vector<int> delay;
};

size_t frameCap(int w, int h)
{
    size_t bytes = static_cast<size_t>(w) * static_cast<size_t>(h) * 4;
    return std::clamp<size_t>(kFrameBudget / std::max<size_t>(bytes, 1), 1, kMaxFrames);
}

bool decodePng(const std::vector<uint8_t>& data, Frames& out)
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
    out.w = static_cast<int>(im.width);
    out.h = static_cast<int>(im.height);
    std::vector<uint32_t> px(static_cast<size_t>(out.w) * static_cast<size_t>(out.h), 0);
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
    out.px.push_back(std::move(px));
    out.delay.push_back(100);
    return true;
}

bool decodeWebp(const std::vector<uint8_t>& data, Frames& out)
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
    WebPAnimInfo info;
    if (!WebPAnimDecoderGetInfo(dec, &info) || info.canvas_width == 0 || info.canvas_height == 0
        || info.canvas_width > 1024 || info.canvas_height > 1024) {
        WebPAnimDecoderDelete(dec);
        return false;
    }
    out.w = static_cast<int>(info.canvas_width);
    out.h = static_cast<int>(info.canvas_height);
    const size_t cap = frameCap(out.w, out.h);
    const size_t count = static_cast<size_t>(out.w) * static_cast<size_t>(out.h);
    int prev = 0;
    while (out.px.size() < cap && WebPAnimDecoderHasMoreFrames(dec)) {
        uint8_t* buf = nullptr;
        int ts = 0;
        if (!WebPAnimDecoderGetNext(dec, &buf, &ts) || !buf)
            break;
        std::vector<uint32_t> f(count);
        std::memcpy(f.data(), buf, count * sizeof(uint32_t));
        out.px.push_back(std::move(f));
        out.delay.push_back(std::max(ts - prev, 10));
        prev = ts;
    }
    WebPAnimDecoderDelete(dec);
    return !out.px.empty();
}

bool lzwDecode(const std::vector<uint8_t>& in, int minCode, size_t need, std::vector<uint8_t>& out)
{
    if (minCode < 2 || minCode > 11)
        return false;
    const int clear = 1 << minCode;
    const int eoi = clear + 1;
    std::vector<uint16_t> prefix(4096, 0);
    std::vector<uint8_t> suffix(4096, 0);
    std::vector<uint8_t> stack(4097);
    int codeSize = minCode + 1;
    int next = eoi + 1;
    int prev = -1;
    uint8_t first = 0;
    uint32_t acc = 0;
    int bits = 0;
    size_t ip = 0;
    out.clear();
    out.reserve(need);
    while (out.size() < need) {
        while (bits < codeSize && ip < in.size()) {
            acc |= static_cast<uint32_t>(in[ip++]) << bits;
            bits += 8;
        }
        if (bits < codeSize)
            break;
        const int code = static_cast<int>(acc & ((1u << codeSize) - 1));
        acc >>= codeSize;
        bits -= codeSize;
        if (code == clear) {
            codeSize = minCode + 1;
            next = eoi + 1;
            prev = -1;
            continue;
        }
        if (code == eoi)
            break;
        if (prev < 0) {
            if (code >= clear)
                return false;
            out.push_back(static_cast<uint8_t>(code));
            first = static_cast<uint8_t>(code);
            prev = code;
            continue;
        }
        int cur = code;
        int sp = 0;
        if (code >= next) {
            if (code > next)
                return false;
            stack[static_cast<size_t>(sp++)] = first;
            cur = prev;
        }
        while (cur >= clear) {
            if (cur >= next || sp >= 4096)
                return false;
            stack[static_cast<size_t>(sp++)] = suffix[static_cast<size_t>(cur)];
            cur = prefix[static_cast<size_t>(cur)];
        }
        first = static_cast<uint8_t>(cur);
        out.push_back(first);
        while (sp > 0 && out.size() < need)
            out.push_back(stack[static_cast<size_t>(--sp)]);
        if (next < 4096) {
            prefix[static_cast<size_t>(next)] = static_cast<uint16_t>(prev);
            suffix[static_cast<size_t>(next)] = first;
            ++next;
            if (next == (1 << codeSize) && codeSize < 12)
                ++codeSize;
        }
        prev = code;
    }
    out.resize(need, 0);
    return true;
}

bool decodeGif(const std::vector<uint8_t>& d, Frames& out)
{
    const size_t n = d.size();
    if (n < 13 || (std::memcmp(d.data(), "GIF87a", 6) != 0 && std::memcmp(d.data(), "GIF89a", 6) != 0))
        return false;
    const int W = d[6] | (d[7] << 8);
    const int H = d[8] | (d[9] << 8);
    if (W <= 0 || H <= 0 || W > 1024 || H > 1024)
        return false;
    const size_t cap = frameCap(W, H);
    const uint8_t gflags = d[10];
    size_t pos = 13;
    auto readPalette = [&](size_t count, std::vector<uint32_t>& pal) {
        if (pos + count * 3 > n)
            return false;
        pal.resize(count);
        for (size_t i = 0; i < count; ++i) {
            pal[i] = 0xFF000000u | (static_cast<uint32_t>(d[pos]) << 16) | (static_cast<uint32_t>(d[pos + 1]) << 8)
                | d[pos + 2];
            pos += 3;
        }
        return true;
    };
    std::vector<uint32_t> gct;
    if ((gflags & 0x80) && !readPalette(static_cast<size_t>(2) << (gflags & 7), gct))
        return false;

    out.w = W;
    out.h = H;
    std::vector<uint32_t> canvas(static_cast<size_t>(W) * static_cast<size_t>(H), 0);
    std::vector<uint32_t> saved;
    int disposal = 0;
    int transparent = -1;
    int delay = 10;
    int prevDisposal = 0;
    int px0 = 0;
    int py0 = 0;
    int pw = 0;
    int ph = 0;

    while (pos < n && out.px.size() < cap) {
        const uint8_t b = d[pos++];
        if (b == 0x3B)
            break;
        if (b == 0x21) {
            if (pos >= n)
                break;
            const uint8_t label = d[pos++];
            if (label == 0xF9 && pos + 5 < n && d[pos] == 4) {
                const uint8_t packed = d[pos + 1];
                delay = d[pos + 2] | (d[pos + 3] << 8);
                disposal = (packed >> 2) & 7;
                transparent = (packed & 1) ? d[pos + 4] : -1;
            }
            while (pos < n) {
                const uint8_t sz = d[pos++];
                if (!sz)
                    break;
                pos += sz;
            }
            continue;
        }
        if (b != 0x2C)
            break;
        if (pos + 9 > n)
            break;
        const int l = d[pos] | (d[pos + 1] << 8);
        const int t = d[pos + 2] | (d[pos + 3] << 8);
        const int w = d[pos + 4] | (d[pos + 5] << 8);
        const int h = d[pos + 6] | (d[pos + 7] << 8);
        const uint8_t packed = d[pos + 8];
        pos += 9;
        std::vector<uint32_t> lct;
        if ((packed & 0x80) && !readPalette(static_cast<size_t>(2) << (packed & 7), lct))
            break;
        const std::vector<uint32_t>& pal = (packed & 0x80) ? lct : gct;
        if (pos >= n)
            break;
        const int minCode = d[pos++];
        std::vector<uint8_t> lz;
        while (pos < n) {
            const uint8_t sz = d[pos++];
            if (!sz)
                break;
            if (pos + sz > n)
                break;
            lz.insert(lz.end(), d.begin() + static_cast<long>(pos), d.begin() + static_cast<long>(pos + sz));
            pos += sz;
        }
        if (w <= 0 || h <= 0 || w > 4096 || h > 4096 || pal.empty())
            break;
        std::vector<uint8_t> idx;
        if (!lzwDecode(lz, minCode, static_cast<size_t>(w) * static_cast<size_t>(h), idx))
            break;

        if (prevDisposal == 2) {
            for (int y = py0; y < std::min(H, py0 + ph); ++y)
                for (int x = px0; x < std::min(W, px0 + pw); ++x)
                    canvas[static_cast<size_t>(y) * static_cast<size_t>(W) + static_cast<size_t>(x)] = 0;
        } else if (prevDisposal == 3 && !saved.empty()) {
            canvas = saved;
        }
        if (disposal == 3)
            saved = canvas;

        const bool interlaced = (packed & 0x40) != 0;
        int row = 0;
        int pass = 0;
        for (int r = 0; r < h; ++r) {
            int y;
            if (!interlaced) {
                y = r;
            } else {
                static const int start[4] = {0, 4, 2, 1};
                static const int step[4] = {8, 8, 4, 2};
                while (pass < 4 && start[pass] + row * step[pass] >= h) {
                    ++pass;
                    row = 0;
                }
                if (pass >= 4)
                    break;
                y = start[pass] + row * step[pass];
                ++row;
            }
            const int cy = t + y;
            if (cy < 0 || cy >= H)
                continue;
            for (int x = 0; x < w; ++x) {
                const int cx = l + x;
                if (cx < 0 || cx >= W)
                    continue;
                const uint8_t ci = idx[static_cast<size_t>(r) * static_cast<size_t>(w) + static_cast<size_t>(x)];
                if (ci == transparent || ci >= pal.size())
                    continue;
                canvas[static_cast<size_t>(cy) * static_cast<size_t>(W) + static_cast<size_t>(cx)] = pal[ci];
            }
        }
        out.px.push_back(canvas);
        out.delay.push_back(delay <= 1 ? 100 : delay * 10);
        prevDisposal = disposal;
        px0 = l;
        py0 = t;
        pw = w;
        ph = h;
        disposal = 0;
        transparent = -1;
        delay = 10;
    }
    return !out.px.empty();
}

bool buildImage(const std::vector<uint8_t>& data, int dh, EmoteImg& out)
{
    Frames fr;
    bool ok = false;
    if (data.size() >= 12 && std::memcmp(data.data(), "RIFF", 4) == 0 && std::memcmp(data.data() + 8, "WEBP", 4) == 0)
        ok = decodeWebp(data, fr);
    else if (data.size() >= 6 && std::memcmp(data.data(), "GIF8", 4) == 0)
        ok = decodeGif(data, fr);
    else if (data.size() >= 8 && std::memcmp(data.data(), "\x89PNG", 4) == 0)
        ok = decodePng(data, fr);
    if (!ok || fr.w <= 0 || fr.h <= 0 || fr.px.empty() || dh <= 0)
        return false;

    const int sw = fr.w;
    const int sh = fr.h;
    const int dw = std::max(1, std::min(dh * 4, (sw * dh + sh / 2) / sh));
    out.w = dw;
    out.h = dh;
    out.frames.clear();
    out.ends.clear();
    for (size_t i = 0; i < fr.px.size(); ++i) {
        std::vector<uint32_t> px;
        if (dw == sw && dh == sh)
            px = std::move(fr.px[i]);
        else
            resizePremultiplied(fr.px[i].data(), sw, sh, dw, dh, px);
        if (i == 0)
            out.px = std::move(px);
        else
            out.frames.push_back(std::move(px));
    }
    if (fr.px.size() > 1) {
        long long total = 0;
        for (int dl : fr.delay) {
            total += std::max(dl, 10);
            out.ends.push_back(total);
        }
    }
    return true;
}

struct Target {
    std::string file;
    std::vector<std::pair<std::string, std::string>> urls;
};

bool makeTarget(const std::string& id, int height, int badge, const char* scale, const std::string& dir, Target& t)
{
    const size_t colon = id.find(':');
    if (colon == std::string::npos) {
        if (!safeId(id))
            return false;
        t.file = dir + "/tw_" + id + "_" + scale + ".img";
        t.urls.push_back({"static-cdn.jtvnw.net", "/emoticons/v2/" + id + "/animated/dark/" + scale});
        t.urls.push_back({"static-cdn.jtvnw.net", "/emoticons/v2/" + id + "/static/dark/" + scale});
        return true;
    }
    const std::string prov = id.substr(0, colon);
    const std::string key = id.substr(colon + 1);
    if (prov == "tb") {
        if (!safeBadgeId(key))
            return false;
        const int n = badge <= 18 ? 1 : (badge <= 36 ? 2 : 3);
        t.file = dir + "/tb_" + key + "_" + std::to_string(n) + ".img";
        for (int k = n; k >= 1; --k)
            t.urls.push_back({"static-cdn.jtvnw.net", "/badges/v1/" + key + "/" + std::to_string(k)});
        return true;
    }
    if (!safeId(key))
        return false;
    if (prov == "7tv") {
        const int n = height <= 28 ? 1 : (height <= 56 ? 2 : (height <= 96 ? 3 : 4));
        t.file = dir + "/7tv_" + key + "_" + std::to_string(n) + "x.img";
        for (int k = n; k >= 1; --k)
            t.urls.push_back({"cdn.7tv.app", "/emote/" + key + "/" + std::to_string(k) + "x.webp"});
        return true;
    }
    if (prov == "bttv") {
        const int n = height <= 28 ? 1 : (height <= 56 ? 2 : 3);
        t.file = dir + "/bttv_" + key + "_" + std::to_string(n) + "x.img";
        for (int k = n; k >= 1; --k)
            t.urls.push_back({"cdn.betterttv.net", "/emote/" + key + "/" + std::to_string(k) + "x.webp"});
        return true;
    }
    if (prov == "ffz" || prov == "ffza") {
        const int n = height <= 28 ? 1 : (height <= 56 ? 2 : 4);
        t.file = dir + "/" + prov + "_" + key + "_" + std::to_string(n) + ".img";
        if (prov == "ffza")
            for (int k : {4, 2, 1})
                if (k <= n)
                    t.urls.push_back({"cdn.frankerfacez.com", "/emote/" + key + "/animated/" + std::to_string(k) + ".webp"});
        for (int k : {4, 2, 1})
            if (k <= n)
                t.urls.push_back({"cdn.frankerfacez.com", "/emote/" + key + "/" + std::to_string(k)});
        return true;
    }
    return false;
}

}

int HttpPool::get(const std::string& host, const std::string& path, const char* accept, size_t limit,
                  std::vector<uint8_t>& body)
{
    std::string req = "GET " + path + " HTTP/1.1\r\nHost: " + host
        + "\r\nUser-Agent: obs-twitch-chat-overlay\r\nAccept: " + accept
        + "\r\nAccept-Encoding: identity\r\nConnection: keep-alive\r\n\r\n";
    return exchange(host, req, limit, body);
}

int HttpPool::post(const std::string& host, const std::string& path, const std::string& headers,
                   const std::string& payload, size_t limit, std::vector<uint8_t>& body)
{
    std::string req = "POST " + path + " HTTP/1.1\r\nHost: " + host
        + "\r\nUser-Agent: Mozilla/5.0 (X11; Linux x86_64; rv:128.0) Gecko/20100101 Firefox/128.0"
          "\r\nAccept: application/json\r\nAccept-Encoding: identity\r\nContent-Type: application/json"
          "\r\nContent-Length: " + std::to_string(payload.size()) + "\r\n" + headers
        + "Connection: keep-alive\r\n\r\n" + payload;
    return exchange(host, req, limit, body);
}

int HttpPool::exchange(const std::string& host, const std::string& req, size_t limit, std::vector<uint8_t>& body)
{
    std::unique_ptr<Conn>& slot = conns_[host];
    if (!slot)
        slot = std::make_unique<Conn>();
    Conn& c = *slot;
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

EmoteStore::EmoteStore()
{
    th_ = std::thread([this] { loader(); });
    fth_ = std::thread([this] { fetcher(); });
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
    {
        std::lock_guard<std::mutex> lk(cmx_);
    }
    cv_.notify_all();
    fcv_.notify_all();
    if (th_.joinable())
        th_.join();
    if (fth_.joinable())
        fth_.join();
}

void EmoteStore::configure(int height, const std::string& dir)
{
    std::lock_guard<std::mutex> lk(cmx_);
    cfg_.height = std::max(1, height);
    cfg_.badge = std::max(8, (cfg_.height * 4 + 3) / 5);
    badgeH_ = cfg_.badge;
    cfg_.scale = cfg_.height <= 28 ? "1.0" : (cfg_.height <= 56 ? "2.0" : "3.0");
    cfg_.dir = dir;
    ++cfg_.gen;
    cache_.clear();
    failed_.clear();
    pending_.clear();
    queue_.clear();
}

void EmoteStore::updateFlags()
{
    bool a = false;
    for (int p = 0; p < kBadges; ++p)
        if (on_[p] && (!tabs_[p][0].empty() || !tabs_[p][1].empty()))
            a = true;
    any_ = a;
    anyBadge_ = on_[kBadges] && (!tabs_[kBadges][0].empty() || !tabs_[kBadges][1].empty());
}

void EmoteStore::notify(bool tables)
{
    std::function<void(bool)> cb;
    {
        std::lock_guard<std::mutex> lk(mx_);
        cb = onChange_;
    }
    if (cb)
        cb(tables);
}

void EmoteStore::setProviders(bool seventv, bool bttv, bool ffz, bool badges)
{
    {
        std::lock_guard<std::mutex> lk(mx_);
        on_[kSeventv] = seventv;
        on_[kBttv] = bttv;
        on_[kFfz] = ffz;
        on_[kBadges] = badges;
        updateFlags();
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
        updateFlags();
    }
    cv_.notify_all();
}

void EmoteStore::setOnChange(std::function<void(bool)> cb)
{
    std::lock_guard<std::mutex> lk(mx_);
    onChange_ = std::move(cb);
}

void EmoteStore::trim()
{
    std::lock_guard<std::mutex> lk(cmx_);
    if (cache_.size() > 512)
        cache_.clear();
}

bool EmoteStore::lookup(const std::u32string& name, std::string& id)
{
    if (!any_.load(std::memory_order_relaxed) || name.empty() || name.size() > 64)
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
        for (int p = 0; p < kBadges; ++p) {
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

bool EmoteStore::lookupBadge(const std::string& badge, std::string& id)
{
    if (!anyBadge_.load(std::memory_order_relaxed))
        return false;
    std::lock_guard<std::mutex> lk(mx_);
    if (!on_[kBadges])
        return false;
    for (int scope = 1; scope >= 0; --scope) {
        const Table& t = tabs_[kBadges][scope];
        auto it = t.find(badge);
        if (it != t.end()) {
            id = it->second;
            return true;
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
        updateFlags();
        if (any) {
            lk.unlock();
            notify(true);
            lk.lock();
        }
    }
}

bool EmoteStore::loadTable(HttpPool& http, const Job& job, Table& out)
{
    if (job.provider == kBadges) {
        const std::string query = job.channel
            ? "{\"query\":\"query{user(id:\\\"" + job.room
                + "\\\"){broadcastBadges{imageURL(size:DOUBLE),setID,version}}}\",\"variables\":{}}"
            : std::string("{\"query\":\"query{badges{imageURL(size:DOUBLE),setID,version}}\",\"variables\":{}}");
        std::vector<uint8_t> body;
        const int status = http.post("gql.twitch.tv", "/gql", "Client-ID: kimne78kx3ncx6brgo4mv6wki5h1ko\r\n", query,
                                     8u << 20, body);
        if (status != 200)
            return false;
        body.push_back(0);
        Json root;
        JsonParser parser(reinterpret_cast<const char*>(body.data()),
                          reinterpret_cast<const char*>(body.data()) + body.size() - 1);
        if (!parser.parse(root))
            return false;
        const Json* data = root.get("data");
        if (!data || data->t != Json::Obj)
            return false;
        if (job.channel) {
            const Json* user = data->get("user");
            if (user && user->t == Json::Obj)
                collectBadges(user->get("broadcastBadges"), out);
        } else {
            collectBadges(data->get("badges"), out);
            if (out.empty())
                return false;
        }
        return true;
    }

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

Fetch EmoteStore::get(const std::string& id, Image& out)
{
    std::lock_guard<std::mutex> lk(cmx_);
    auto it = cache_.find(id);
    if (it != cache_.end()) {
        out = it->second;
        return Fetch::Ready;
    }
    auto f = failed_.find(id);
    if (f != failed_.end()) {
        if (Clock::now() < f->second)
            return Fetch::Failed;
        failed_.erase(f);
    }
    if (pending_.count(id))
        return Fetch::Pending;
    if (cfg_.height <= 0 || queue_.size() >= 512)
        return Fetch::Failed;
    pending_.insert(id);
    queue_.push_back(id);
    fcv_.notify_one();
    return Fetch::Pending;
}

void EmoteStore::fetcher()
{
    HttpPool http(&quit_);
    std::unique_lock<std::mutex> lk(cmx_);
    for (;;) {
        fcv_.wait(lk, [this] { return quit_.load() || !queue_.empty(); });
        if (quit_)
            return;
        std::string id = std::move(queue_.front());
        queue_.pop_front();
        const Cfg cfg = cfg_;
        lk.unlock();

        Image result;
        Target t;
        if (makeTarget(id, cfg.height, cfg.badge, cfg.scale, cfg.dir, t)) {
            const int dh = id.compare(0, 3, "tb:") == 0 ? cfg.badge : cfg.height;
            std::vector<uint8_t> data;
            EmoteImg img;
            bool ok = readFile(t.file, data) && buildImage(data, dh, img);
            if (!ok) {
                for (const auto& u : t.urls) {
                    if (quit_)
                        break;
                    data.clear();
                    if (http.get(u.first, u.second, "image/*", 4u << 20, data) == 200 && buildImage(data, dh, img)) {
                        writeFile(t.file, data);
                        ok = true;
                        break;
                    }
                }
            }
            if (ok)
                result = std::make_shared<const EmoteImg>(std::move(img));
        }

        lk.lock();
        if (quit_)
            return;
        if (cfg.gen != cfg_.gen)
            continue;
        pending_.erase(id);
        if (result)
            cache_[id] = std::move(result);
        else
            failed_[id] = Clock::now() + std::chrono::seconds(30);
        lk.unlock();
        notify(false);
        lk.lock();
    }
}

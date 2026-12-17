#include "irc.hpp"
#include "tls.hpp"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <fcntl.h>
#include <poll.h>
#include <random>
#include <unistd.h>

struct IrcClient::Session {
    std::thread th;
    std::atomic<bool> stop{false};
    int wake[2]{-1, -1};

    ~Session()
    {
        for (int fd : wake)
            if (fd >= 0)
                ::close(fd);
    }
};

namespace {

constexpr size_t kNone = std::string_view::npos;

std::string_view tagValue(std::string_view tags, std::string_view key)
{
    size_t pos = 0;
    while (pos < tags.size()) {
        size_t end = tags.find(';', pos);
        if (end == kNone)
            end = tags.size();
        std::string_view kv = tags.substr(pos, end - pos);
        size_t eq = kv.find('=');
        if (eq != kNone && kv.substr(0, eq) == key)
            return kv.substr(eq + 1);
        pos = end + 1;
    }
    return {};
}

std::string unescape(std::string_view v)
{
    std::string o;
    o.reserve(v.size());
    for (size_t i = 0; i < v.size(); ++i) {
        if (v[i] == '\\' && i + 1 < v.size()) {
            ++i;
            switch (v[i]) {
            case 's':
                o += ' ';
                break;
            case ':':
                o += ';';
                break;
            case 'r':
                o += ' ';
                break;
            case 'n':
                o += ' ';
                break;
            case '\\':
                o += '\\';
                break;
            default:
                o += v[i];
            }
        } else {
            o += v[i];
        }
    }
    return o;
}

std::u32string decode(std::string_view s)
{
    std::u32string o;
    o.reserve(s.size());
    size_t i = 0;
    while (i < s.size()) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        char32_t cp;
        size_t n;
        if (c < 0x80) {
            cp = c;
            n = 1;
        } else if ((c >> 5) == 6) {
            cp = c & 0x1f;
            n = 2;
        } else if ((c >> 4) == 14) {
            cp = c & 0x0f;
            n = 3;
        } else if ((c >> 3) == 30) {
            cp = c & 0x07;
            n = 4;
        } else {
            o.push_back(0xFFFD);
            ++i;
            continue;
        }
        if (i + n > s.size()) {
            o.push_back(0xFFFD);
            break;
        }
        bool ok = true;
        for (size_t k = 1; k < n; ++k) {
            unsigned char cc = static_cast<unsigned char>(s[i + k]);
            if ((cc & 0xC0) != 0x80) {
                ok = false;
                break;
            }
            cp = (cp << 6) | (cc & 0x3f);
        }
        if (!ok) {
            o.push_back(0xFFFD);
            ++i;
            continue;
        }
        o.push_back(cp);
        i += n;
    }
    return o;
}

uint32_t parseColor(std::string_view v)
{
    if (v.size() != 7 || v[0] != '#')
        return 0;
    uint32_t x = 0;
    auto r = std::from_chars(v.data() + 1, v.data() + 7, x, 16);
    if (r.ec != std::errc() || r.ptr != v.data() + 7)
        return 0;
    return x;
}

uint32_t toNum(std::string_view s)
{
    uint32_t x = 0;
    auto r = std::from_chars(s.data(), s.data() + s.size(), x);
    if (r.ec != std::errc() || r.ptr != s.data() + s.size())
        return UINT32_MAX;
    return x;
}

bool validId(std::string_view s)
{
    if (s.empty() || s.size() > 96)
        return false;
    for (char c : s)
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'))
            return false;
    return true;
}

bool validBadge(std::string_view s)
{
    if (s.size() < 3 || s.size() > 96 || s.find('/') == kNone)
        return false;
    for (char c : s)
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '-'
              || c == '/' || c == '.'))
            return false;
    return true;
}

void parseBadges(std::string_view v, std::vector<std::string>& out)
{
    size_t pos = 0;
    while (pos < v.size() && out.size() < 12) {
        size_t comma = v.find(',', pos);
        if (comma == kNone)
            comma = v.size();
        std::string_view b = v.substr(pos, comma - pos);
        if (validBadge(b))
            out.emplace_back(b);
        pos = comma + 1;
    }
}

void parseEmotes(std::string_view v, size_t len, std::vector<EmoteSpan>& out)
{
    size_t pos = 0;
    while (pos < v.size()) {
        size_t slash = v.find('/', pos);
        if (slash == kNone)
            slash = v.size();
        std::string_view group = v.substr(pos, slash - pos);
        size_t colon = group.find(':');
        if (colon != kNone && validId(group.substr(0, colon))) {
            std::string id(group.substr(0, colon));
            std::string_view ranges = group.substr(colon + 1);
            size_t rp = 0;
            while (rp < ranges.size()) {
                size_t comma = ranges.find(',', rp);
                if (comma == kNone)
                    comma = ranges.size();
                std::string_view r = ranges.substr(rp, comma - rp);
                size_t dash = r.find('-');
                if (dash != kNone) {
                    uint32_t a = toNum(r.substr(0, dash));
                    uint32_t b = toNum(r.substr(dash + 1));
                    if (a <= b && b < len)
                        out.push_back({id, a, b});
                }
                rp = comma + 1;
            }
        }
        pos = slash + 1;
    }
    std::sort(out.begin(), out.end(), [](const EmoteSpan& x, const EmoteSpan& y) { return x.start < y.start; });
    size_t w = 0;
    for (size_t i = 0; i < out.size(); ++i) {
        if (w > 0 && out[i].start <= out[w - 1].end)
            continue;
        if (w != i)
            out[w] = std::move(out[i]);
        ++w;
    }
    out.resize(w);
}

std::string_view trailing(std::string_view rest)
{
    size_t p = rest.find(" :");
    if (p == kNone)
        return {};
    return rest.substr(p + 2);
}

ChatMsg userMsg(std::string_view tags, std::string_view prefix, std::string_view text)
{
    ChatMsg m;
    std::string name = unescape(tagValue(tags, "display-name"));
    if (name.empty()) {
        size_t bang = prefix.find('!');
        name = std::string(prefix.substr(0, bang));
    }
    m.user = decode(name);
    m.color = parseColor(tagValue(tags, "color"));
    constexpr std::string_view act("\x01" "ACTION ");
    if (text.size() >= act.size() && text.substr(0, act.size()) == act) {
        text.remove_prefix(act.size());
        if (!text.empty() && text.back() == '\x01')
            text.remove_suffix(1);
        m.action = true;
    }
    m.text = decode(text);
    std::string_view room = tagValue(tags, "room-id");
    if (validId(room))
        m.roomId = std::string(room);
    parseBadges(tagValue(tags, "badges"), m.badges);
    parseEmotes(tagValue(tags, "emotes"), m.text.size(), m.emotes);
    return m;
}

}

IrcClient::IrcClient(Sink sink, RoomSink room) : sink_(std::move(sink)), room_(std::move(room)) {}

IrcClient::~IrcClient()
{
    stop();
}

void IrcClient::join(const std::string& channel)
{
    stop();
    std::string ch;
    for (char c : channel)
        if (c != '#' && c != ' ')
            ch += static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
    if (ch.empty())
        return;
    auto s = std::make_unique<Session>();
    if (pipe2(s->wake, O_CLOEXEC | O_NONBLOCK) != 0)
        return;
    Session* raw = s.get();
    s->th = std::thread([this, raw, ch] { run(raw, ch); });
    session_ = std::move(s);
}

void IrcClient::stop()
{
    if (!session_)
        return;
    session_->stop = true;
    char b = 1;
    ssize_t r = write(session_->wake[1], &b, 1);
    (void)r;
    if (session_->th.joinable())
        session_->th.join();
    session_.reset();
}

void IrcClient::run(Session* s, const std::string& channel)
{
    int backoff = 1;
    while (!s->stop) {
        TlsSocket sock;
        bool got = false;
        if (sock.connect("irc.chat.twitch.tv", "6697", 8, s->wake[0]))
            serve(sock, s, channel, got);
        sock.close();
        if (s->stop)
            break;
        if (got)
            backoff = 1;
        pollfd p{s->wake[0], POLLIN, 0};
        poll(&p, 1, backoff * 1000);
        backoff = std::min(backoff * 2, 30);
    }
}

void IrcClient::serve(TlsSocket& sock, Session* s, const std::string& channel, bool& got)
{
    std::random_device rd;
    char nick[32];
    std::snprintf(nick, sizeof nick, "justinfan%u", 10000u + rd() % 80000u);
    std::string hello = "CAP REQ :twitch.tv/tags twitch.tv/commands\r\nPASS SCHMOOPIIE\r\nNICK ";
    hello += nick;
    hello += "\r\nJOIN #";
    hello += channel;
    hello += "\r\n";
    if (!sock.writeAll(hello.data(), hello.size()))
        return;

    std::string buf;
    buf.reserve(16384);
    char tmp[16384];
    for (;;) {
        pollfd p[2] = {{sock.fd(), POLLIN, 0}, {s->wake[0], POLLIN, 0}};
        int n = poll(p, 2, 6 * 60 * 1000);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return;
        if (p[1].revents & POLLIN)
            return;
        do {
            int r = sock.read(tmp, sizeof tmp);
            if (r < 0)
                return;
            if (r == 0)
                break;
            got = true;
            buf.append(tmp, static_cast<size_t>(r));
        } while (sock.pending() > 0);

        size_t pos = 0;
        size_t nl;
        while ((nl = buf.find('\n', pos)) != std::string::npos) {
            size_t end = nl;
            if (end > pos && buf[end - 1] == '\r')
                --end;
            if (!handle(sock, std::string_view(buf).substr(pos, end - pos)))
                return;
            pos = nl + 1;
        }
        buf.erase(0, pos);
        if (buf.size() > (1u << 20))
            return;
    }
}

bool IrcClient::handle(TlsSocket& sock, std::string_view line)
{
    std::string_view tags;
    std::string_view prefix;
    if (!line.empty() && line[0] == '@') {
        size_t sp = line.find(' ');
        if (sp == kNone)
            return true;
        tags = line.substr(1, sp - 1);
        line.remove_prefix(sp + 1);
    }
    if (!line.empty() && line[0] == ':') {
        size_t sp = line.find(' ');
        if (sp == kNone)
            return true;
        prefix = line.substr(1, sp - 1);
        line.remove_prefix(sp + 1);
    }
    size_t sp = line.find(' ');
    std::string_view cmd = line.substr(0, sp);
    std::string_view rest = sp == kNone ? std::string_view() : line.substr(sp + 1);
    if (cmd == "PING") {
        std::string pong = "PONG ";
        pong.append(rest);
        pong += "\r\n";
        return sock.writeAll(pong.data(), pong.size());
    }
    if (cmd == "RECONNECT")
        return false;
    if (cmd == "PRIVMSG")
        onChat(tags, prefix, rest, false);
    else if (cmd == "USERNOTICE")
        onChat(tags, prefix, rest, true);
    else if (cmd == "ROOMSTATE") {
        std::string_view room = tagValue(tags, "room-id");
        if (room_ && validId(room))
            room_(std::string(room));
    }
    return true;
}

void IrcClient::onChat(std::string_view tags, std::string_view prefix, std::string_view rest, bool notice)
{
    std::string_view t = trailing(rest);
    if (notice) {
        std::string sys = unescape(tagValue(tags, "system-msg"));
        if (!sys.empty()) {
            ChatMsg s;
            s.system = true;
            s.text = decode(sys);
            sink_(std::move(s));
        }
        if (t.empty())
            return;
    }
    sink_(userMsg(tags, prefix, t));
}

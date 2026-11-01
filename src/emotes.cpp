#include "emotes.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <png.h>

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

}

void EmoteStore::configure(int height, const std::string& dir)
{
    height_ = std::max(1, height);
    scale_ = height_ <= 28 ? "1.0" : (height_ <= 56 ? "2.0" : "3.0");
    dir_ = dir;
    cache_.clear();
    failed_.clear();
}

void EmoteStore::trim()
{
    if (cache_.size() > 512)
        cache_.clear();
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

    std::string file = dir_ + "/" + id + "_" + scale_ + ".png";
    std::vector<uint8_t> png;
    EmoteImg img;
    bool ok = readFile(file, png) && build(png, img);
    if (!ok) {
        png.clear();
        ok = fetch(id, png) == 200 && build(png, img);
        if (ok)
            writeFile(file, png);
    }
    if (!ok) {
        failed_[id] = now + std::chrono::seconds(30);
        return nullptr;
    }
    return &cache_.emplace(id, std::move(img)).first->second;
}

int EmoteStore::fetch(const std::string& id, std::vector<uint8_t>& body)
{
    std::string req = "GET /emoticons/v2/" + id + "/static/dark/" + scale_
        + " HTTP/1.1\r\nHost: static-cdn.jtvnw.net\r\nUser-Agent: obs-twitch-chat-overlay\r\n"
          "Accept: image/png\r\nConnection: keep-alive\r\n\r\n";
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (!conn_.open()) {
            if (Clock::now() < blocked_)
                return -1;
            if (!conn_.connect("static-cdn.jtvnw.net", "443", 5, -1)) {
                blocked_ = Clock::now() + std::chrono::seconds(20);
                return -1;
            }
        }
        bool keep = true;
        int status = -1;
        if (conn_.writeAll(req.data(), req.size()))
            status = readResponse(body, keep);
        if (status < 0 || !keep)
            conn_.close();
        if (status >= 0)
            return status;
    }
    return -1;
}

int EmoteStore::readResponse(std::vector<uint8_t>& body, bool& keep)
{
    char chunk[8192];
    std::string buf;
    size_t hdrEnd;
    while ((hdrEnd = buf.find("\r\n\r\n")) == std::string::npos) {
        int n = conn_.read(chunk, sizeof chunk);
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
        int n = conn_.read(chunk, sizeof chunk);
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
            if (body.size() + sz > (4u << 20))
                return -1;
            while (rest.size() < pos + sz + 2)
                if (!fill())
                    return -1;
            body.insert(body.end(), rest.begin() + static_cast<long>(pos), rest.begin() + static_cast<long>(pos + sz));
            pos += sz + 2;
        }
    } else if (length >= 0) {
        if (length > (4 << 20))
            return -1;
        while (rest.size() < static_cast<size_t>(length))
            if (!fill())
                return -1;
        body.assign(rest.begin(), rest.begin() + length);
    } else {
        keep = false;
        for (;;) {
            int n = conn_.read(chunk, sizeof chunk);
            if (n < 0)
                break;
            if (n == 0)
                return -1;
            rest.append(chunk, static_cast<size_t>(n));
            if (rest.size() > (4u << 20))
                return -1;
        }
        body.assign(rest.begin(), rest.end());
    }
    return status;
}

bool EmoteStore::build(const std::vector<uint8_t>& png, EmoteImg& out) const
{
    png_image im;
    std::memset(&im, 0, sizeof im);
    im.version = PNG_IMAGE_VERSION;
    if (!png_image_begin_read_from_memory(&im, png.data(), png.size()))
        return false;
    if (im.width == 0 || im.height == 0 || im.width > 1024 || im.height > 1024) {
        png_image_free(&im);
        return false;
    }
    im.format = PNG_FORMAT_BGRA;
    const int sw = static_cast<int>(im.width);
    const int sh = static_cast<int>(im.height);
    std::vector<uint32_t> src(static_cast<size_t>(sw) * static_cast<size_t>(sh));
    if (!png_image_finish_read(&im, nullptr, src.data(), 0, nullptr)) {
        png_image_free(&im);
        return false;
    }
    png_image_free(&im);

    for (uint32_t& p : src) {
        uint32_t a = p >> 24;
        uint32_t r = div255(((p >> 16) & 255) * a);
        uint32_t g = div255(((p >> 8) & 255) * a);
        uint32_t b = div255((p & 255) * a);
        p = (a << 24) | (r << 16) | (g << 8) | b;
    }

    const int dh = height_;
    const int dw = std::max(1, std::min(dh * 4, (sw * dh + sh / 2) / sh));
    out.w = dw;
    out.h = dh;
    out.px.assign(static_cast<size_t>(dw) * static_cast<size_t>(dh), 0);
    for (int y = 0; y < dh; ++y) {
        float fy = (static_cast<float>(y) + 0.5f) * static_cast<float>(sh) / static_cast<float>(dh) - 0.5f;
        if (fy < 0)
            fy = 0;
        int y0 = std::min(static_cast<int>(fy), sh - 1);
        int y1 = std::min(y0 + 1, sh - 1);
        int wy = std::min(255, static_cast<int>((fy - static_cast<float>(y0)) * 256.f));
        for (int x = 0; x < dw; ++x) {
            float fx = (static_cast<float>(x) + 0.5f) * static_cast<float>(sw) / static_cast<float>(dw) - 0.5f;
            if (fx < 0)
                fx = 0;
            int x0 = std::min(static_cast<int>(fx), sw - 1);
            int x1 = std::min(x0 + 1, sw - 1);
            int wx = std::min(255, static_cast<int>((fx - static_cast<float>(x0)) * 256.f));
            uint32_t p00 = src[static_cast<size_t>(y0) * sw + x0];
            uint32_t p01 = src[static_cast<size_t>(y0) * sw + x1];
            uint32_t p10 = src[static_cast<size_t>(y1) * sw + x0];
            uint32_t p11 = src[static_cast<size_t>(y1) * sw + x1];
            uint32_t res = 0;
            for (int s = 0; s < 32; s += 8) {
                int a = static_cast<int>((p00 >> s) & 255);
                int b = static_cast<int>((p01 >> s) & 255);
                int c = static_cast<int>((p10 >> s) & 255);
                int d = static_cast<int>((p11 >> s) & 255);
                int top = a * (256 - wx) + b * wx;
                int bot = c * (256 - wx) + d * wx;
                int v = (top * (256 - wy) + bot * wy) >> 16;
                res |= static_cast<uint32_t>(std::min(v, 255)) << s;
            }
            out.px[static_cast<size_t>(y) * dw + x] = res;
        }
    }
    return true;
}

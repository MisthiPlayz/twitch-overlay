#pragma once

#include "types.hpp"

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <thread>

class TlsSocket;

class IrcClient {
public:
    using Sink = std::function<void(ChatMsg&&)>;
    using RoomSink = std::function<void(const std::string&)>;

    IrcClient(Sink sink, RoomSink room);
    ~IrcClient();
    IrcClient(const IrcClient&) = delete;
    IrcClient& operator=(const IrcClient&) = delete;

    void join(const std::string& channel);
    void stop();

private:
    struct Session;
    void run(Session* s, const std::string& channel);
    void serve(TlsSocket& sock, Session* s, const std::string& channel, bool& got);
    bool handle(TlsSocket& sock, std::string_view line);
    void onChat(std::string_view tags, std::string_view prefix, std::string_view rest, bool notice);

    Sink sink_;
    RoomSink room_;
    std::unique_ptr<Session> session_;
};

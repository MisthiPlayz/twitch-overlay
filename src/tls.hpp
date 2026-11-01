#pragma once

#include <cstddef>
#include <openssl/ssl.h>

class TlsSocket {
public:
    TlsSocket() = default;
    ~TlsSocket();
    TlsSocket(const TlsSocket&) = delete;
    TlsSocket& operator=(const TlsSocket&) = delete;

    bool connect(const char* host, const char* port, int timeoutSec, int wakeFd);
    int read(void* buf, int len);
    bool writeAll(const char* data, size_t len);
    int pending();
    int fd() const { return fd_; }
    bool open() const { return ssl_ != nullptr; }
    void close();

private:
    SSL* ssl_ = nullptr;
    int fd_ = -1;
};

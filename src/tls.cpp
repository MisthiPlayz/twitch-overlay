#include "tls.hpp"

#include <cerrno>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

namespace {

SSL_CTX* context()
{
    static SSL_CTX* ctx = [] {
        SSL_CTX* c = SSL_CTX_new(TLS_client_method());
        if (c) {
            SSL_CTX_set_min_proto_version(c, TLS1_2_VERSION);
            SSL_CTX_set_default_verify_paths(c);
            SSL_CTX_set_verify(c, SSL_VERIFY_PEER, nullptr);
        }
        return c;
    }();
    return ctx;
}

int tcpConnect(const char* host, const char* port, int timeoutSec, int wakeFd)
{
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = nullptr;
    if (getaddrinfo(host, port, &hints, &res) != 0)
        return -1;
    int out = -1;
    for (addrinfo* ai = res; ai && out < 0; ai = ai->ai_next) {
        int s = socket(ai->ai_family, ai->ai_socktype | SOCK_CLOEXEC | SOCK_NONBLOCK, ai->ai_protocol);
        if (s < 0)
            continue;
        int r = ::connect(s, ai->ai_addr, ai->ai_addrlen);
        if (r < 0 && errno == EINPROGRESS) {
            pollfd p[2] = {{s, POLLOUT, 0}, {wakeFd, POLLIN, 0}};
            int n = poll(p, 2, timeoutSec * 1000);
            r = -1;
            if (n > 0 && (p[1].revents & POLLIN)) {
                ::close(s);
                break;
            }
            if (n > 0 && (p[0].revents & (POLLOUT | POLLERR | POLLHUP))) {
                int err = 0;
                socklen_t len = sizeof err;
                if (getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &len) == 0 && err == 0)
                    r = 0;
            }
        }
        if (r == 0)
            out = s;
        else
            ::close(s);
    }
    freeaddrinfo(res);
    return out;
}

}

TlsSocket::~TlsSocket()
{
    close();
}

bool TlsSocket::connect(const char* host, const char* port, int timeoutSec, int wakeFd)
{
    close();
    SSL_CTX* ctx = context();
    if (!ctx)
        return false;
    int s = tcpConnect(host, port, timeoutSec, wakeFd);
    if (s < 0)
        return false;
    int flags = fcntl(s, F_GETFL, 0);
    fcntl(s, F_SETFL, flags & ~O_NONBLOCK);
    timeval tv{timeoutSec, 0};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    int one = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    SSL* ssl = SSL_new(ctx);
    if (!ssl) {
        ::close(s);
        return false;
    }
    SSL_set_fd(ssl, s);
    SSL_set_tlsext_host_name(ssl, host);
    SSL_set1_host(ssl, host);
    if (SSL_connect(ssl) != 1) {
        SSL_free(ssl);
        ::close(s);
        return false;
    }
    ssl_ = ssl;
    fd_ = s;
    return true;
}

int TlsSocket::read(void* buf, int len)
{
    int n = SSL_read(ssl_, buf, len);
    if (n > 0)
        return n;
    int e = SSL_get_error(ssl_, n);
    if (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE)
        return 0;
    return -1;
}

bool TlsSocket::writeAll(const char* data, size_t len)
{
    while (len > 0) {
        int n = SSL_write(ssl_, data, static_cast<int>(len));
        if (n <= 0)
            return false;
        data += n;
        len -= static_cast<size_t>(n);
    }
    return true;
}

int TlsSocket::pending()
{
    return ssl_ ? SSL_pending(ssl_) : 0;
}

void TlsSocket::close()
{
    if (ssl_) {
        SSL_free(ssl_);
        ssl_ = nullptr;
    }
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
}

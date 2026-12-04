#include "net/HTTPServer.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cctype>
#include <cstring>
#include <format>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
using socklen_t = int;
#define OTS_CLOSESOCKET closesocket
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#define OTS_CLOSESOCKET ::close
#endif

namespace ots::net {

namespace {

constexpr std::size_t kMaxConnections = 32;
constexpr double kTimeout = 5.0;

void nonBlocking(long long fd) {
#ifdef _WIN32
    u_long nb = 1;
    ioctlsocket(SOCKET(fd), FIONBIO, &nb);
#else
    fcntl(int(fd), F_SETFL, fcntl(int(fd), F_GETFL, 0) | O_NONBLOCK);
#endif
}

double seconds() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

const char* reason(int status) {
    switch (status) {
    case 200: return "OK";
    case 204: return "No Content";
    case 400: return "Bad Request";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 413: return "Payload Too Large";
    default: return "Error";
    }
}

std::string serialise(const HTTPServer::Response& r) {
    return std::format("HTTP/1.1 {} {}\r\nContent-Type: {}\r\nContent-Length: {}\r\nCache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\nConnection: close\r\n\r\n{}", r.status,
                       reason(r.status), r.type, r.body.size(), r.body);
}

} // namespace

std::string HTTPServer::Request::header(std::string_view name) const {
    const std::string key = std::format("\r\n{}:", name);
    const auto p = headers.find(key);
    if (p == std::string::npos) return {};
    std::size_t a = p + key.size();
    const std::size_t e = headers.find("\r\n", a);
    while (a < headers.size() && headers[a] == ' ') ++a;
    std::string v = headers.substr(a, e == std::string::npos ? std::string::npos : e - a);
    while (!v.empty() && (v.back() == ' ' || v.back() == '\t')) v.pop_back();
    return v;
}

Expected<std::unique_ptr<HTTPServer>> HTTPServer::start(const std::string& bindAddress, unsigned short port, Handler handler, std::size_t maxRequest) {
#ifdef _WIN32
    static const bool wsa = [] {
        WSADATA w;
        return WSAStartup(MAKEWORD(2, 2), &w) == 0;
    }();
    if (!wsa) return Unexpected(std::string("WSAStartup failed"));
#endif
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    if (inet_pton(AF_INET, bindAddress.empty() ? "127.0.0.1" : bindAddress.c_str(), &a.sin_addr) != 1)
        return Unexpected(std::format("HTTP: bad address '{}' (IPv4 expected)", bindAddress));
    const auto fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd == decltype(fd)(-1)) return Unexpected(std::string("HTTP: socket()"));
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&one), sizeof one);
    if (::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 || ::listen(fd, 16) != 0) {
        OTS_CLOSESOCKET(fd);
        return Unexpected(std::format("HTTP: cannot listen on {}:{}", bindAddress.empty() ? "127.0.0.1" : bindAddress, port));
    }
    nonBlocking(fd);
    socklen_t len = sizeof a;
    getsockname(fd, reinterpret_cast<sockaddr*>(&a), &len);
    auto s = std::unique_ptr<HTTPServer>(new HTTPServer());
    s->listen_ = (long long)fd;
    s->port_ = ntohs(a.sin_port);
    s->handler_ = std::move(handler);
    s->maxRequest_ = maxRequest;
    s->last_ = seconds();
    return s;
}

HTTPServer::~HTTPServer() {
    for (Connection& c : connections_) OTS_CLOSESOCKET(decltype(::socket(0, 0, 0))(c.fd));
    if (listen_ >= 0) OTS_CLOSESOCKET(decltype(::socket(0, 0, 0))(listen_));
}

void HTTPServer::handle(Connection& c) {
    // request line and headers
    const std::size_t end = c.in.find("\r\n\r\n");
    if (end == std::string::npos) {
        if (c.in.size() > maxRequest_) c.out = serialise({413, "text/plain", "too large"}), c.answered = true;
        return;
    }
    std::size_t length = 0;
    std::string lower;
    {
        lower = c.in.substr(0, end);
        std::ranges::transform(lower, lower.begin(), [](unsigned char ch) { return char(std::tolower(ch)); });
        if (const auto p = lower.find("\r\ncontent-length:"); p != std::string::npos) length = std::strtoull(lower.c_str() + p + 17, nullptr, 10);
    }
    if (length > maxRequest_) {
        c.out = serialise({413, "text/plain", "too large"}), c.answered = true;
        return;
    }
    if (c.in.size() < end + 4 + length) return; // the body still coming
    Request r;
    r.peer = c.peer;
    const std::size_t sp1 = c.in.find(' '), sp2 = sp1 == std::string::npos ? sp1 : c.in.find(' ', sp1 + 1);
    if (sp1 == std::string::npos || sp2 == std::string::npos || sp2 > end) {
        c.out = serialise({400, "text/plain", "bad request"}), c.answered = true;
        return;
    }
    r.method = c.in.substr(0, sp1);
    r.path = c.in.substr(sp1 + 1, sp2 - sp1 - 1);
    if (const auto q = r.path.find('?'); q != std::string::npos) r.query = r.path.substr(q + 1), r.path.resize(q);
    r.body = c.in.substr(end + 4, length);
    if (const auto nl = lower.find("\r\n"); nl != std::string::npos) r.headers = lower.substr(nl);
    c.out = serialise(handler_ ? handler_(r) : Response{404, "text/plain", "not found"});
    c.answered = true;
}

void HTTPServer::poll() {
    using Socket = decltype(::socket(0, 0, 0));
    const double now = seconds(), dt = now - last_;
    last_ = now;
    // new connections
    for (int i = 0; i < 8 && connections_.size() < kMaxConnections; ++i) {
        sockaddr_in peer{};
        socklen_t len = sizeof peer;
        const auto fd = ::accept(Socket(listen_), reinterpret_cast<sockaddr*>(&peer), &len);
        if (fd == Socket(-1)) break; // nothing waiting (INVALID_SOCKET on Windows)
        nonBlocking((long long)fd);
        char text[INET_ADDRSTRLEN] = {};
        inet_ntop(AF_INET, &peer.sin_addr, text, sizeof text);
        connections_.push_back({(long long)fd, {}, {}, text});
    }
    for (Connection& c : connections_) {
        c.age += dt;
        if (!c.answered) {
            char buf[4096];
            for (;;) {
                const auto n = ::recv(Socket(c.fd), buf, sizeof buf, 0);
                if (n <= 0) break;
                c.in.append(buf, std::size_t(n));
                if (c.in.size() > maxRequest_ + 8192) break;
            }
            handle(c);
        }
        if (c.answered)
            while (c.sent < c.out.size()) {
                const auto n = ::send(Socket(c.fd), c.out.data() + c.sent, int(std::min<std::size_t>(c.out.size() - c.sent, 1 << 16)), 0);
                if (n <= 0) break;
                c.sent += std::size_t(n);
            }
    }
    std::erase_if(connections_, [&](Connection& c) {
        const bool done = (c.answered && c.sent >= c.out.size()) || c.age > kTimeout;
        if (done) OTS_CLOSESOCKET(Socket(c.fd));
        return done;
    });
}

} // namespace ots::net

#include "net/HTTPServer.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <format>

#include "phx/host/Host.hpp"

namespace ots::net {

namespace {

constexpr std::size_t kMaxConnections = 32;
constexpr double kTimeout = 5.0;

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
    // dotted IPv4 only
    PhxSocketAddress a{{127, 0, 0, 1}, port, 0};
    if (!bindAddress.empty()) {
        unsigned b[4];
        char tail = 0;
        if (std::sscanf(bindAddress.c_str(), "%u.%u.%u.%u%c", &b[0], &b[1], &b[2], &b[3], &tail) != 4 || b[0] > 255 || b[1] > 255 || b[2] > 255 || b[3] > 255)
            return Unexpected(std::format("HTTP: bad address '{}' (IPv4 expected)", bindAddress));
        for (int k = 0; k < 4; ++k) a.ipv4[k] = uint8_t(b[k]);
    }
    const PhxOsalApi& os = phx::host::osal();
    PhxOsalSocket* s = nullptr;
    if (os.socketCreate(PHX_SOCKET_TCP, &s) != PHX_OK) return Unexpected(std::string("HTTP: socket()"));
    if (os.socketBind(s, &a) != PHX_OK || os.socketListen(s, 16) != PHX_OK) {
        os.socketClose(s);
        return Unexpected(std::format("HTTP: cannot listen on {}:{}", bindAddress.empty() ? "127.0.0.1" : bindAddress, port));
    }
    os.socketSetNonBlocking(s, 1);
    os.socketLocalAddress(s, &a);
    auto server = std::unique_ptr<HTTPServer>(new HTTPServer());
    server->listen_ = s;
    server->port_ = a.port;
    server->handler_ = std::move(handler);
    server->maxRequest_ = maxRequest;
    server->last_ = seconds();
    return server;
}

HTTPServer::~HTTPServer() {
    const PhxOsalApi& os = phx::host::osal();
    for (Connection& c : connections_) os.socketClose(c.socket);
    if (listen_) os.socketClose(listen_);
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
    const PhxOsalApi& os = phx::host::osal();
    const double now = seconds(), dt = now - last_;
    last_ = now;
    // new connections
    for (int i = 0; i < 8 && connections_.size() < kMaxConnections; ++i) {
        PhxSocketAddress peer{};
        PhxOsalSocket* fd = nullptr;
        if (os.socketAccept(listen_, &fd, &peer) != PHX_OK) break; // nothing waiting
        os.socketSetNonBlocking(fd, 1);
        connections_.push_back({fd, {}, {}, std::format("{}.{}.{}.{}", peer.ipv4[0], peer.ipv4[1], peer.ipv4[2], peer.ipv4[3])});
    }
    for (Connection& c : connections_) {
        c.age += dt;
        if (!c.answered) {
            char buf[4096];
            for (;;) {
                uint64_t n = 0;
                if (os.socketReceive(c.socket, buf, sizeof buf, &n) != PHX_OK || n == 0) break;
                c.in.append(buf, std::size_t(n));
                if (c.in.size() > maxRequest_ + 8192) break;
            }
            handle(c);
        }
        if (c.answered)
            while (c.sent < c.out.size()) {
                uint64_t n = 0;
                if (os.socketSend(c.socket, c.out.data() + c.sent, std::min<std::size_t>(c.out.size() - c.sent, 1 << 16), &n) != PHX_OK || n == 0) break;
                c.sent += std::size_t(n);
            }
    }
    std::erase_if(connections_, [&](Connection& c) {
        const bool done = (c.answered && c.sent >= c.out.size()) || c.age > kTimeout;
        if (done) os.socketClose(c.socket);
        return done;
    });
}

} // namespace ots::net

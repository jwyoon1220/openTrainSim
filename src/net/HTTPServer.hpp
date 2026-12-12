#pragma once
// A small HTTP/1.1 server for local pages (the web CTC, docs/ctc.md "웹 관제반"): non-blocking,
// polled from the game loop, one request per connection (Connection: close), requests up to
// 64 KiB. Bound to 127.0.0.1 unless told otherwise.
#include "util/Expected.hpp"

#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

struct PhxOsalSocket;

namespace ots::net {

class HTTPServer {
public:
    struct Request {
        std::string method, path, query, body;
        std::string peer;    // the client's address
        std::string headers; // the header lines, lower case
        // A header's value ("" when missing); `name` in lower case.
        [[nodiscard]] std::string header(std::string_view name) const;
    };
    struct Response {
        int status = 200;
        std::string type = "application/json; charset=utf-8";
        std::string body;
    };
    using Handler = std::function<Response(const Request&)>;

    // `maxRequest`: the largest request accepted (bytes; bigger ones get 413).
    static Expected<std::unique_ptr<HTTPServer>> start(const std::string& bindAddress, unsigned short port, Handler handler,
                                                       std::size_t maxRequest = 64 * 1024);
    ~HTTPServer();
    HTTPServer(const HTTPServer&) = delete;
    HTTPServer& operator=(const HTTPServer&) = delete;
    // Accepts, reads and answers what is ready; never blocks.
    void poll();
    [[nodiscard]] unsigned short port() const { return port_; }

private:
    HTTPServer() = default;
    struct Connection {
        PhxOsalSocket* socket = nullptr; // (OSAL socket: docs/engine-kernel.md 7)
        std::string in, out, peer;
        std::size_t sent = 0;
        double age = 0.0;
        bool answered = false;
    };
    void handle(Connection& c);
    PhxOsalSocket* listen_ = nullptr;
    unsigned short port_ = 0;
    Handler handler_;
    std::size_t maxRequest_ = 64 * 1024;
    std::vector<Connection> connections_;
    double last_ = 0.0;
};

} // namespace ots::net

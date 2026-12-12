#pragma once
// QUIC endpoint (ngtcp2 + BoringSSL, TLS 1.3 + ECH): one UDP socket, polled from the caller's
// thread. Per connection: one bidirectional stream carrying length-prefixed messages (reliable,
// ordered) and QUIC datagrams (unreliable: train state at 30 Hz, voice).
//
// Server hardening: address validation by Retry before any connection state is allocated,
// handshake timeout, connection cap, per-connection message rate and size limits.
#include "net/TLS.hpp"

#include <chrono>
#include <deque>
#include <functional>
#include <map>

struct ngtcp2_conn;

namespace ots::net {

// The largest datagram sendDatagram takes (it fits a QUIC packet with its headers, 1200-byte frames).
inline constexpr std::size_t kMaxDatagram = 1100;

struct NetEvent {
    enum class Kind : u8 { Connected, Message, Datagram, Closed } kind;
    u32 conn = 0;
    Bytes data;          // message / datagram
    std::string reason;  // Closed
};

struct EndpointLimits {
    std::size_t maxConnections = 64;
    std::size_t maxMessageBytes = 64 * 1024;
    double messagesPerSecond = 200.0;  // token bucket, burst 2 s
    double datagramBytesPerSecond = 64 * 1024; // voice + state
    double handshakeTimeout = 10.0;    // s
    double idleTimeout = 30.0;         // s
};

class Endpoint {
public:
    ~Endpoint();
    Endpoint(const Endpoint&) = delete;
    Endpoint& operator=(const Endpoint&) = delete;

    // Server on `port` (0: any; see port()). `bindAddress` empty: all IPv4/IPv6 interfaces.
    static Expected<std::unique_ptr<Endpoint>> listen(const ServerIdentity& id, u16 port, std::string bindAddress = {}, EndpointLimits limits = {});
    // Client: one connection to the pinned server (connection id 1).
    static Expected<std::unique_ptr<Endpoint>> connect(const ServerPin& pin, EndpointLimits limits = {});

    // Receives, runs timers, sends; waits up to `timeoutMs` for traffic. Appends events.
    void poll(int timeoutMs, std::vector<NetEvent>& out);
    bool send(u32 conn, std::span<const u8> message);
    bool sendDatagram(u32 conn, std::span<const u8> datagram);
    // Datagrams queued for `conn` (not yet taken by QUIC: its congestion window was full), and
    // dropping those whose first byte (their kind) `stale` says are superseded.
    [[nodiscard]] std::size_t queuedDatagrams(u32 conn) const;
    std::size_t dropQueuedDatagrams(u32 conn, bool (*stale)(u8 kind));
    u64 datagramsRefused = 0, datagramsDropped = 0; // (statistics) not queued (full / too large), dropped by QUIC
    void close(u32 conn, std::string_view reason = {});
    void closeAll();

    [[nodiscard]] u16 port() const { return port_; }
    [[nodiscard]] bool server() const { return server_; }
    [[nodiscard]] std::size_t connectionCount() const { return conns_.size(); }
    // client connection state
    [[nodiscard]] bool connected(u32 conn = 1) const;
    [[nodiscard]] bool echAccepted(u32 conn = 1) const;
    [[nodiscard]] Fingerprint peerFingerprint(u32 conn = 1) const; // client: the server's
    [[nodiscard]] Bytes echRetryConfigs(u32 conn = 1) const;       // client, after ECH was rejected
    [[nodiscard]] std::string closeReason(u32 conn = 1) const;
    // counters
    u64 retriesSent = 0, droppedPackets = 0, rateLimited = 0;

    struct Connection;

private:
    Endpoint() = default;
    void receive(std::vector<NetEvent>& out);
    void handleServerPacket(const u8* data, std::size_t len, const void* addr, u32 addrLen, std::vector<NetEvent>& out);
    void flush(Connection& c);
    void drop(Connection& c, std::string reason, std::vector<NetEvent>& out);
    void sendRaw(const void* addr, u32 addrLen, const u8* data, std::size_t len);
    Connection* find(u32 conn) const;

    int fd_ = -1;
    u16 port_ = 0;
    bool server_ = false;
    EndpointLimits limits_;
    std::shared_ptr<struct ssl_ctx_st> ctx_;
    std::array<u8, 32> retrySecret_{};
    u32 nextId_ = 1;
    std::map<u32, std::unique_ptr<Connection>> conns_;
    std::map<std::string, u32> byCid_; // connection id bytes → connection
    std::vector<u32> closing_;
    std::vector<NetEvent> pending_; // produced inside ngtcp2 callbacks
    friend struct ConnAccess;
};

} // namespace ots::net

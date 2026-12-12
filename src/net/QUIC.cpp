#include "net/QUIC.hpp"

#include "phx/core/Log.hpp"

#include <ngtcp2/ngtcp2.h>
#include <ngtcp2/ngtcp2_crypto.h>
#include <ngtcp2/ngtcp2_crypto_boringssl.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>

#include <algorithm>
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
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#define OTS_CLOSESOCKET ::close
#endif

namespace ots::net {

namespace {

ngtcp2_tstamp now() {
    return ngtcp2_tstamp(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

void randomBytes(u8* p, std::size_t n) { RAND_bytes(p, n); }
void randCb(u8* dest, std::size_t len, const ngtcp2_rand_ctx*) { randomBytes(dest, len); }

ngtcp2_cid randomCid() {
    ngtcp2_cid c;
    c.datalen = 16;
    randomBytes(c.data, c.datalen);
    return c;
}
std::string cidKey(const u8* p, std::size_t n) { return {reinterpret_cast<const char*>(p), n}; }

struct TokenBucket {
    double rate = 0, burst = 0, tokens = 0;
    std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
    void init(double r, double seconds) { rate = r, burst = r * seconds, tokens = burst; }
    bool take(double n) {
        const auto t = std::chrono::steady_clock::now();
        tokens = std::min(burst, tokens + rate * std::chrono::duration<double>(t - last).count());
        last = t;
        if (tokens < n) return false;
        tokens -= n;
        return true;
    }
};

} // namespace

struct Endpoint::Connection {
    Endpoint* ep = nullptr;
    u32 id = 0;
    ngtcp2_conn* conn = nullptr;
    std::shared_ptr<SSL> ssl;
    std::shared_ptr<SSL_CTX> ctx;
    std::shared_ptr<PeerCheck> check;
    ngtcp2_crypto_conn_ref ref{};
    sockaddr_storage local{}, remote{};
    socklen_t localLen = 0, remoteLen = 0;
    std::vector<std::string> cids;
    std::chrono::steady_clock::time_point created = std::chrono::steady_clock::now();
    bool handshakeDone = false, closed = false;
    std::string closeReason;
    // stream 0 (client-opened bidi): send chunks kept until acknowledged
    i64 stream = -1;
    struct Chunk {
        Bytes data;
        u64 offset; // absolute stream offset of data[0]
    };
    std::deque<Chunk> sendQueue;
    u64 sendOffset = 0;    // bytes handed to ngtcp2
    u64 queuedOffset = 0;  // bytes queued
    u64 acked = 0;
    Bytes recvBuf;
    std::deque<Bytes> datagrams; // outgoing
    std::deque<Bytes> inbox;     // received
    TokenBucket messages, datagramBytes;
    Bytes echRetry;
};

struct ConnAccess {
    static Endpoint::Connection& of(void* user) { return *static_cast<Endpoint::Connection*>(user); }
};

namespace {

ngtcp2_conn* getConn(ngtcp2_crypto_conn_ref* ref) { return static_cast<Endpoint::Connection*>(ref->user_data)->conn; }

int onHandshake(ngtcp2_conn*, void* user) {
    auto& c = ConnAccess::of(user);
    c.handshakeDone = true;
    return 0;
}

int onStreamData(ngtcp2_conn* conn, u32, i64 stream, u64, const u8* data, std::size_t len, void* user, void*) {
    auto& c = ConnAccess::of(user);
    if (c.stream < 0) c.stream = stream;
    if (stream != c.stream) return 0; // one stream only
    c.recvBuf.insert(c.recvBuf.end(), data, data + len);
    ngtcp2_conn_extend_max_stream_offset(conn, stream, len);
    ngtcp2_conn_extend_max_offset(conn, len);
    return 0;
}

int onAcked(ngtcp2_conn*, i64, u64 offset, u64 len, void* user, void*) {
    auto& c = ConnAccess::of(user);
    c.acked = std::max(c.acked, offset + len);
    while (!c.sendQueue.empty() && c.sendQueue.front().offset + c.sendQueue.front().data.size() <= c.acked) c.sendQueue.pop_front();
    return 0;
}

int onDatagram(ngtcp2_conn*, u32, const u8* data, std::size_t len, void* user) {
    auto& c = ConnAccess::of(user);
    if (c.inbox.size() < 256) c.inbox.emplace_back(data, data + len);
    return 0;
}

int onNewCid(ngtcp2_conn*, ngtcp2_cid* cid, ngtcp2_stateless_reset_token* token, std::size_t len, void* user) {
    auto& c = ConnAccess::of(user);
    cid->datalen = len;
    randomBytes(cid->data, len);
    randomBytes(token->data, sizeof token->data);
    return c.ep && c.ep->server() ? (c.cids.push_back(cidKey(cid->data, len)), 0) : 0;
}

int onStreamOpen(ngtcp2_conn*, i64 stream, void* user) {
    auto& c = ConnAccess::of(user);
    if (c.stream < 0) c.stream = stream;
    return 0;
}

ngtcp2_callbacks callbacks(bool server) {
    ngtcp2_callbacks cb{};
    if (server) cb.recv_client_initial = ngtcp2_crypto_recv_client_initial_cb;
    else cb.client_initial = ngtcp2_crypto_client_initial_cb, cb.recv_retry = ngtcp2_crypto_recv_retry_cb;
    cb.recv_crypto_data = ngtcp2_crypto_recv_crypto_data_cb;
    cb.encrypt = ngtcp2_crypto_encrypt_cb;
    cb.decrypt = ngtcp2_crypto_decrypt_cb;
    cb.hp_mask = ngtcp2_crypto_hp_mask_cb;
    cb.update_key = ngtcp2_crypto_update_key_cb;
    cb.delete_crypto_aead_ctx = ngtcp2_crypto_delete_crypto_aead_ctx_cb;
    cb.delete_crypto_cipher_ctx = ngtcp2_crypto_delete_crypto_cipher_ctx_cb;
    cb.get_path_challenge_data2 = ngtcp2_crypto_get_path_challenge_data2_cb;
    cb.version_negotiation = ngtcp2_crypto_version_negotiation_cb;
    cb.rand = randCb;
    cb.get_new_connection_id2 = onNewCid;
    cb.handshake_completed = onHandshake;
    cb.recv_stream_data = onStreamData;
    cb.acked_stream_data_offset = onAcked;
    cb.recv_datagram = onDatagram;
    cb.stream_open = onStreamOpen;
    return cb;
}

void transportParams(ngtcp2_transport_params& p, const EndpointLimits& l) {
    ngtcp2_transport_params_default(&p);
    p.initial_max_streams_bidi = 1;
    p.initial_max_streams_uni = 0;
    p.initial_max_stream_data_bidi_local = 1 << 20;
    p.initial_max_stream_data_bidi_remote = 1 << 20;
    p.initial_max_data = 4 << 20;
    p.max_datagram_frame_size = 1200;
    p.max_idle_timeout = ngtcp2_duration(l.idleTimeout * NGTCP2_SECONDS);
    p.active_connection_id_limit = 4;
}

int openSocket(int family, std::string_view addr, u16 port, u16& boundPort, std::string& err) {
    const int fd = int(::socket(family, SOCK_DGRAM, 0));
    if (fd < 0) return err = "socket()", -1;
#ifdef _WIN32
    u_long nb = 1;
    ioctlsocket(fd, FIONBIO, &nb);
#else
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
#endif
    // 4 MiB each way (the system caps it at net.core.rmem_max / wmem_max): the default ~200 KiB
    // overflowed under a hundred players' traffic and its ACKs, and the datagrams it dropped
    // included handshakes (players timing out while joining)
    for (const int opt : {SO_RCVBUF, SO_SNDBUF}) {
        int bytes = 4 << 20;
        setsockopt(fd, SOL_SOCKET, opt, reinterpret_cast<const char*>(&bytes), sizeof bytes);
    }
    sockaddr_storage ss{};
    socklen_t len = 0;
    if (family == AF_INET6) {
        int off = 0;
        setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&off), sizeof off); // dual stack
        auto* a = reinterpret_cast<sockaddr_in6*>(&ss);
        a->sin6_family = AF_INET6;
        a->sin6_port = htons(port);
        a->sin6_addr = in6addr_any;
        if (!addr.empty()) inet_pton(AF_INET6, std::string(addr).c_str(), &a->sin6_addr);
        len = sizeof *a;
    } else {
        auto* a = reinterpret_cast<sockaddr_in*>(&ss);
        a->sin_family = AF_INET;
        a->sin_port = htons(port);
        if (!addr.empty()) inet_pton(AF_INET, std::string(addr).c_str(), &a->sin_addr);
        len = sizeof *a;
    }
    if (::bind(fd, reinterpret_cast<sockaddr*>(&ss), len) != 0) {
        OTS_CLOSESOCKET(fd);
        return err = std::format("cannot bind UDP port {}", port), -1;
    }
    getsockname(fd, reinterpret_cast<sockaddr*>(&ss), &len);
    boundPort = ntohs(family == AF_INET6 ? reinterpret_cast<sockaddr_in6*>(&ss)->sin6_port : reinterpret_cast<sockaddr_in*>(&ss)->sin_port);
    return fd;
}

void netInit() {
#ifdef _WIN32
    static const bool ok = [] {
        WSADATA w;
        return WSAStartup(MAKEWORD(2, 2), &w) == 0;
    }();
    (void)ok;
#endif
}

} // namespace

Endpoint::~Endpoint() {
    closeAll();
    for (auto& [id, c] : conns_)
        if (c->conn) ngtcp2_conn_del(c->conn);
    if (fd_ >= 0) OTS_CLOSESOCKET(fd_);
}

Endpoint::Connection* Endpoint::find(u32 conn) const {
    const auto it = conns_.find(conn);
    return it == conns_.end() ? nullptr : it->second.get();
}

Expected<std::unique_ptr<Endpoint>> Endpoint::listen(const ServerIdentity& id, u16 port, std::string bindAddress, EndpointLimits limits) {
    netInit();
    std::unique_ptr<Endpoint> ep(new Endpoint());
    ep->server_ = true;
    ep->limits_ = limits;
    auto ctx = id.makeContext();
    if (!ctx) return Unexpected(ctx.error());
    ep->ctx_ = *ctx;
    randomBytes(ep->retrySecret_.data(), ep->retrySecret_.size());
    std::string err;
    const bool v4 = !bindAddress.empty() && bindAddress.find(':') == std::string::npos;
    ep->fd_ = openSocket(v4 ? AF_INET : AF_INET6, bindAddress, port, ep->port_, err);
    if (ep->fd_ < 0) return Unexpected(err);
    return ep;
}

Expected<std::unique_ptr<Endpoint>> Endpoint::connect(const ServerPin& pin, EndpointLimits limits) {
    netInit();
    std::unique_ptr<Endpoint> ep(new Endpoint());
    ep->limits_ = limits;
    addrinfo hints{}, *res = nullptr;
    hints.ai_socktype = SOCK_DGRAM;
    if (getaddrinfo(pin.host.c_str(), std::to_string(pin.port).c_str(), &hints, &res) != 0 || !res) return Unexpected(std::format("cannot resolve {}", pin.host));
    auto c = std::make_unique<Connection>();
    std::memcpy(&c->remote, res->ai_addr, res->ai_addrlen);
    c->remoteLen = socklen_t(res->ai_addrlen);
    const int family = res->ai_family;
    freeaddrinfo(res);
    std::string err;
    u16 local = 0;
    ep->fd_ = openSocket(family, {}, 0, local, err);
    if (ep->fd_ < 0) return Unexpected(err);
    ::connect(ep->fd_, reinterpret_cast<sockaddr*>(&c->remote), c->remoteLen);
    c->localLen = sizeof c->local;
    getsockname(ep->fd_, reinterpret_cast<sockaddr*>(&c->local), &c->localLen);
    ep->port_ = local;

    auto tls = makeClientTls(pin);
    if (!tls) return Unexpected(tls.error());
    c->ep = ep.get();
    c->id = 1;
    c->ctx = tls->ctx, c->ssl = tls->ssl, c->check = tls->check;
    c->messages.init(limits.messagesPerSecond, 2.0);
    c->datagramBytes.init(limits.datagramBytesPerSecond, 2.0);
    const ngtcp2_cid dcid = randomCid(), scid = randomCid();
    const ngtcp2_path path{{reinterpret_cast<ngtcp2_sockaddr*>(&c->local), ngtcp2_socklen(c->localLen)},
                           {reinterpret_cast<ngtcp2_sockaddr*>(&c->remote), ngtcp2_socklen(c->remoteLen)},
                           nullptr};
    ngtcp2_settings settings;
    ngtcp2_settings_default(&settings);
    settings.initial_ts = now();
    settings.handshake_timeout = ngtcp2_duration(limits.handshakeTimeout * NGTCP2_SECONDS);
    ngtcp2_transport_params params;
    transportParams(params, limits);
    const ngtcp2_callbacks cb = callbacks(false);
    if (ngtcp2_conn_client_new(&c->conn, &dcid, &scid, &path, NGTCP2_PROTO_VER_V1, &cb, &settings, &params, nullptr, c.get()) != 0)
        return Unexpected("QUIC connection");
    c->ref = {getConn, c.get()};
    SSL_set_app_data(c->ssl.get(), &c->ref);
    ngtcp2_conn_set_tls_native_handle(c->conn, c->ssl.get());
    if (ngtcp2_conn_open_bidi_stream(c->conn, &c->stream, nullptr) != 0) c->stream = -1; // opened once the handshake allows
    Connection& ref = *c;
    ep->conns_[1] = std::move(c);
    ep->flush(ref);
    return ep;
}

void Endpoint::sendRaw(const void* addr, u32 addrLen, const u8* data, std::size_t len) {
    if (server_) ::sendto(fd_, reinterpret_cast<const char*>(data), int(len), 0, static_cast<const sockaddr*>(addr), socklen_t(addrLen));
    else ::send(fd_, reinterpret_cast<const char*>(data), int(len), 0);
}

void Endpoint::flush(Connection& c) {
    if (!c.conn || c.closed) return;
    u8 buf[1452];
    ngtcp2_path_storage ps;
    ngtcp2_path_storage_zero(&ps);
    ngtcp2_pkt_info pi;
    const ngtcp2_tstamp ts = now();
    if (c.stream < 0 && !server_ && ngtcp2_conn_get_handshake_completed(c.conn)) ngtcp2_conn_open_bidi_stream(c.conn, &c.stream, nullptr);
    for (int guard = 0; guard < 256; ++guard) {
        // datagrams first (latency), then stream data, then control frames
        if (!c.datagrams.empty() && ngtcp2_conn_get_handshake_completed(c.conn)) {
            const Bytes& d = c.datagrams.front();
            ngtcp2_vec v{const_cast<u8*>(d.data()), d.size()};
            int accepted = 0;
            const ngtcp2_ssize n = ngtcp2_conn_writev_datagram(c.conn, &ps.path, &pi, buf, sizeof buf, &accepted, NGTCP2_WRITE_DATAGRAM_FLAG_NONE, 0, &v, 1, ts);
            if (n < 0 && n != NGTCP2_ERR_WRITE_MORE) {
                c.datagrams.pop_front(); // too large / not allowed: drop
                ++datagramsDropped;
                continue;
            }
            if (accepted) c.datagrams.pop_front();
            if (n > 0) {
                sendRaw(ps.path.remote.addr, ps.path.remote.addrlen, buf, std::size_t(n));
                continue;
            }
        }
        // the next unsent part of the stream
        const u8* data = nullptr;
        std::size_t dataLen = 0;
        for (const Connection::Chunk& ch : c.sendQueue)
            if (c.sendOffset >= ch.offset && c.sendOffset < ch.offset + ch.data.size()) {
                data = ch.data.data() + (c.sendOffset - ch.offset);
                dataLen = ch.data.size() - std::size_t(c.sendOffset - ch.offset);
                break;
            }
        ngtcp2_vec v{const_cast<u8*>(data), dataLen};
        ngtcp2_ssize written = -1;
        const ngtcp2_ssize n = ngtcp2_conn_writev_stream(c.conn, &ps.path, &pi, buf, sizeof buf, &written,
                                                        dataLen ? NGTCP2_WRITE_STREAM_FLAG_MORE : NGTCP2_WRITE_STREAM_FLAG_NONE,
                                                        dataLen ? c.stream : -1, &v, dataLen ? 1 : 0, ts);
        if (n == NGTCP2_ERR_WRITE_MORE) {
            if (written > 0) c.sendOffset += u64(written);
            continue;
        }
        if (n == NGTCP2_ERR_STREAM_DATA_BLOCKED || n == NGTCP2_ERR_STREAM_SHUT_WR) {
            // send other frames without stream data
            const ngtcp2_ssize m = ngtcp2_conn_writev_stream(c.conn, &ps.path, &pi, buf, sizeof buf, nullptr, NGTCP2_WRITE_STREAM_FLAG_NONE, -1, nullptr, 0, ts);
            if (m > 0) sendRaw(ps.path.remote.addr, ps.path.remote.addrlen, buf, std::size_t(m));
            break;
        }
        if (n < 0) {
            c.closed = true;
            c.closeReason = std::format("QUIC write: {}", ngtcp2_strerror(int(n)));
            break;
        }
        if (written > 0) c.sendOffset += u64(written);
        if (n == 0) break;
        sendRaw(ps.path.remote.addr, ps.path.remote.addrlen, buf, std::size_t(n));
    }
    ngtcp2_conn_update_pkt_tx_time(c.conn, ts);
}

bool Endpoint::send(u32 conn, std::span<const u8> message) {
    Connection* c = find(conn);
    if (!c || c->closed || message.size() > limits_.maxMessageBytes) return false;
    Bytes b(4 + message.size());
    const u32 n = u32(message.size());
    b[0] = u8(n), b[1] = u8(n >> 8), b[2] = u8(n >> 16), b[3] = u8(n >> 24);
    std::memcpy(b.data() + 4, message.data(), message.size());
    const u64 off = c->queuedOffset;
    c->queuedOffset += b.size();
    c->sendQueue.push_back({std::move(b), off});
    flush(*c);
    return true;
}

bool Endpoint::sendDatagram(u32 conn, std::span<const u8> d) {
    Connection* c = find(conn);
    if (!c || c->closed || d.size() > kMaxDatagram || c->datagrams.size() > 64) return ++datagramsRefused, false;
    c->datagrams.emplace_back(d.begin(), d.end());
    flush(*c);
    return true;
}

std::size_t Endpoint::queuedDatagrams(u32 conn) const {
    const auto it = conns_.find(conn);
    return it == conns_.end() ? 0 : it->second->datagrams.size();
}

std::size_t Endpoint::dropQueuedDatagrams(u32 conn, bool (*stale)(u8 kind)) {
    Connection* c = find(conn);
    if (!c) return 0;
    const std::size_t before = c->datagrams.size();
    std::erase_if(c->datagrams, [&](const Bytes& d) { return !d.empty() && stale(d[0]); });
    return before - c->datagrams.size();
}

void Endpoint::close(u32 conn, std::string_view reason) {
    Connection* c = find(conn);
    if (!c || c->closed || !c->conn) return;
    u8 buf[1452];
    ngtcp2_path_storage ps;
    ngtcp2_path_storage_zero(&ps);
    ngtcp2_pkt_info pi;
    ngtcp2_ccerr err;
    ngtcp2_ccerr_default(&err);
    ngtcp2_ccerr_set_application_error(&err, 0, reinterpret_cast<const u8*>(reason.data()), reason.size());
    const ngtcp2_ssize n = ngtcp2_conn_write_connection_close(c->conn, &ps.path, &pi, buf, sizeof buf, &err, now());
    if (n > 0) sendRaw(ps.path.remote.addr, ps.path.remote.addrlen, buf, std::size_t(n));
    c->closed = true;
    c->closeReason = reason.empty() ? "closed" : std::string(reason);
    closing_.push_back(conn);
}

void Endpoint::closeAll() {
    std::vector<u32> ids;
    for (auto& [id, c] : conns_) ids.push_back(id);
    for (u32 id : ids) close(id, "shutdown");
}

void Endpoint::drop(Connection& c, std::string reason, std::vector<NetEvent>& out) {
    out.push_back({NetEvent::Kind::Closed, c.id, {}, reason});
    if (!server_) {
        // keep the client connection object for closeReason()/echRetryConfigs()
        c.closed = true;
        if (c.closeReason.empty()) c.closeReason = std::move(reason);
        return;
    }
    for (const std::string& k : c.cids) byCid_.erase(k);
    ngtcp2_conn_del(c.conn);
    conns_.erase(c.id);
}

void Endpoint::handleServerPacket(const u8* data, std::size_t len, const void* addr, u32 addrLen, std::vector<NetEvent>& out) {
    ngtcp2_version_cid vc;
    if (ngtcp2_pkt_decode_version_cid(&vc, data, len, 16) != 0) return void(++droppedPackets);
    const auto it = byCid_.find(cidKey(vc.dcid, vc.dcidlen));
    Connection* c = it == byCid_.end() ? nullptr : find(it->second);
    if (!c) {
        ngtcp2_pkt_hd hd;
        if (ngtcp2_accept(&hd, data, len) != 0) return void(++droppedPackets);
        if (conns_.size() >= limits_.maxConnections) return void(++droppedPackets);
        const ngtcp2_tstamp ts = now();
        // address validation: no state before the client proves its address (Retry token)
        ngtcp2_cid odcid;
        const bool hasToken = hd.token && hd.tokenlen && hd.token[0] == NGTCP2_CRYPTO_TOKEN_MAGIC_RETRY2;
        if (!hasToken ||
            ngtcp2_crypto_verify_retry_token2(&odcid, hd.token, hd.tokenlen, retrySecret_.data(), retrySecret_.size(), hd.version,
                                              static_cast<const ngtcp2_sockaddr*>(addr), ngtcp2_socklen(addrLen), &hd.dcid, 10 * NGTCP2_SECONDS, ts) != 0) {
            if (hasToken) return void(++droppedPackets); // forged or expired
            const ngtcp2_cid retryScid = randomCid();
            u8 token[NGTCP2_CRYPTO_MAX_RETRY_TOKENLEN2];
            const ngtcp2_ssize tl = ngtcp2_crypto_generate_retry_token2(token, retrySecret_.data(), retrySecret_.size(), hd.version,
                                                                        static_cast<const ngtcp2_sockaddr*>(addr), ngtcp2_socklen(addrLen), &retryScid, &hd.dcid, ts);
            if (tl < 0) return;
            u8 buf[1452];
            const ngtcp2_ssize n = ngtcp2_crypto_write_retry(buf, sizeof buf, hd.version, &hd.scid, &retryScid, &hd.dcid, token, std::size_t(tl));
            if (n > 0) sendRaw(addr, addrLen, buf, std::size_t(n)), ++retriesSent;
            return;
        }
        auto nc = std::make_unique<Connection>();
        nc->ep = this;
        nc->id = nextId_++;
        std::memcpy(&nc->remote, addr, addrLen);
        nc->remoteLen = socklen_t(addrLen);
        nc->localLen = sizeof nc->local;
        getsockname(fd_, reinterpret_cast<sockaddr*>(&nc->local), &nc->localLen);
        nc->messages.init(limits_.messagesPerSecond, 2.0);
        nc->datagramBytes.init(limits_.datagramBytesPerSecond, 2.0);
        const ngtcp2_cid scid = randomCid();
        const ngtcp2_path path{{reinterpret_cast<ngtcp2_sockaddr*>(&nc->local), ngtcp2_socklen(nc->localLen)},
                               {reinterpret_cast<ngtcp2_sockaddr*>(&nc->remote), ngtcp2_socklen(nc->remoteLen)},
                               nullptr};
        ngtcp2_settings settings;
        ngtcp2_settings_default(&settings);
        settings.initial_ts = ts;
        settings.token = hd.token;
        settings.tokenlen = hd.tokenlen;
        settings.handshake_timeout = ngtcp2_duration(limits_.handshakeTimeout * NGTCP2_SECONDS);
        ngtcp2_transport_params params;
        transportParams(params, limits_);
        params.original_dcid = odcid;
        params.original_dcid_present = 1;
        params.retry_scid = hd.dcid;
        params.retry_scid_present = 1;
        randomBytes(params.stateless_reset_token, sizeof params.stateless_reset_token);
        params.stateless_reset_token_present = 1;
        const ngtcp2_callbacks cb = callbacks(true);
        if (ngtcp2_conn_server_new(&nc->conn, &hd.scid, &scid, &path, hd.version, &cb, &settings, &params, nullptr, nc.get()) != 0) return;
        nc->ssl.reset(SSL_new(ctx_.get()), SSL_free);
        nc->ref = {getConn, nc.get()};
        SSL_set_app_data(nc->ssl.get(), &nc->ref);
        SSL_set_accept_state(nc->ssl.get());
        ngtcp2_conn_set_tls_native_handle(nc->conn, nc->ssl.get());
        nc->cids = {cidKey(scid.data, scid.datalen), cidKey(hd.dcid.data, hd.dcid.datalen)};
        for (const std::string& k : nc->cids) byCid_[k] = nc->id;
        c = nc.get();
        conns_[nc->id] = std::move(nc);
    }
    const ngtcp2_path path{{reinterpret_cast<ngtcp2_sockaddr*>(&c->local), ngtcp2_socklen(c->localLen)},
                           {reinterpret_cast<ngtcp2_sockaddr*>(const_cast<void*>(addr)), ngtcp2_socklen(addrLen)},
                           nullptr};
    ngtcp2_pkt_info pi{};
    const bool wasDone = c->handshakeDone;
    const std::size_t knownCids = c->cids.size();
    const int rv = ngtcp2_conn_read_pkt(c->conn, &path, &pi, data, len, now());
    for (std::size_t i = knownCids; i < c->cids.size(); ++i) byCid_[c->cids[i]] = c->id;
    if (rv != 0) {
        if (rv != NGTCP2_ERR_DRAINING) close(c->id, std::format("protocol error: {}", ngtcp2_strerror(rv)));
        return drop(*c, std::format("closed: {}", ngtcp2_strerror(rv)), out);
    }
    if (!wasDone && c->handshakeDone) out.push_back({NetEvent::Kind::Connected, c->id});
}

void Endpoint::receive(std::vector<NetEvent>& out) {
    u8 buf[65536];
    for (int i = 0; i < 1024; ++i) {
        sockaddr_storage from{};
        socklen_t fromLen = sizeof from;
        const auto n = ::recvfrom(fd_, reinterpret_cast<char*>(buf), sizeof buf, 0, reinterpret_cast<sockaddr*>(&from), &fromLen);
        if (n <= 0) break;
        if (server_) {
            handleServerPacket(buf, std::size_t(n), &from, u32(fromLen), out);
            continue;
        }
        Connection* c = find(1);
        if (!c || c->closed) continue;
        const ngtcp2_path path{{reinterpret_cast<ngtcp2_sockaddr*>(&c->local), ngtcp2_socklen(c->localLen)},
                               {reinterpret_cast<ngtcp2_sockaddr*>(&c->remote), ngtcp2_socklen(c->remoteLen)},
                               nullptr};
        ngtcp2_pkt_info pi{};
        const bool wasDone = c->handshakeDone;
        const int rv = ngtcp2_conn_read_pkt(c->conn, &path, &pi, buf, std::size_t(n), now());
        if (rv != 0) {
            std::string why = ngtcp2_strerror(rv);
            if (const ngtcp2_ccerr* e = ngtcp2_conn_get_ccerr(c->conn); e && e->reasonlen) why = std::string(reinterpret_cast<const char*>(e->reason), e->reasonlen);
            if (rv != NGTCP2_ERR_DRAINING && rv != NGTCP2_ERR_CLOSING) { // tell the server (frees its state now)
                u8 out[1452];
                ngtcp2_path_storage ps;
                ngtcp2_path_storage_zero(&ps);
                ngtcp2_pkt_info opi;
                ngtcp2_ccerr err;
                ngtcp2_ccerr_set_liberr(&err, rv, nullptr, 0);
                const ngtcp2_ssize m = ngtcp2_conn_write_connection_close(c->conn, &ps.path, &opi, out, sizeof out, &err, now());
                if (m > 0) sendRaw(nullptr, 0, out, std::size_t(m));
            }
            c->echRetry = net::echRetryConfigs(c->ssl.get());
            if (c->check && c->check->presented && !c->check->matched) why = "server certificate does not match the pinned fingerprint";
            else if (!c->handshakeDone && !c->echRetry.empty()) why = "server rejected the ECH config (retry configs received)";
            if (c->handshakeDone) c->echRetry.clear();
            c->closeReason = why;
            drop(*c, why, out);
            continue;
        }
        if (!wasDone && c->handshakeDone) out.push_back({NetEvent::Kind::Connected, 1});
    }
}

void Endpoint::poll(int timeoutMs, std::vector<NetEvent>& out) {
    // wait for traffic or the earliest timer
    ngtcp2_tstamp expiry = UINT64_MAX;
    for (auto& [id, c] : conns_)
        if (c->conn && !c->closed) expiry = std::min(expiry, ngtcp2_conn_get_expiry(c->conn));
    const ngtcp2_tstamp t = now();
    if (expiry != UINT64_MAX) timeoutMs = int(std::min<u64>(u64(std::max(timeoutMs, 0)), expiry > t ? (expiry - t) / 1000000 : 0));
#ifdef _WIN32
    WSAPOLLFD p{SOCKET(fd_), POLLRDNORM, 0};
    WSAPoll(&p, 1, timeoutMs);
#else
    pollfd p{fd_, POLLIN, 0};
    ::poll(&p, 1, timeoutMs);
#endif
    receive(out);
    // timers, application data, limits
    std::vector<Connection*> live;
    for (auto& [id, c] : conns_)
        if (!c->closed) live.push_back(c.get());
    const ngtcp2_tstamp ts = now();
    for (Connection* c : live) {
        if (ngtcp2_conn_get_expiry(c->conn) <= ts) {
            if (const int rv = ngtcp2_conn_handle_expiry(c->conn, ts); rv != 0) {
                drop(*c, rv == NGTCP2_ERR_IDLE_CLOSE ? "timed out" : std::format("closed: {}", ngtcp2_strerror(rv)), out);
                continue;
            }
        }
        if (!c->handshakeDone && std::chrono::steady_clock::now() - c->created > std::chrono::duration<double>(limits_.handshakeTimeout)) {
            close(c->id, "handshake timeout");
            drop(*c, "handshake timeout", out);
            continue;
        }
        // messages: u32 little-endian length + payload
        bool abuse = false;
        std::size_t pos = 0;
        while (c->recvBuf.size() - pos >= 4) {
            const u8* h = c->recvBuf.data() + pos;
            const u32 n = u32(h[0]) | u32(h[1]) << 8 | u32(h[2]) << 16 | u32(h[3]) << 24;
            if (n > limits_.maxMessageBytes) {
                abuse = true;
                break;
            }
            if (c->recvBuf.size() - pos - 4 < n) break;
            if (!c->messages.take(1.0)) {
                ++rateLimited;
                abuse = true;
                break;
            }
            out.push_back({NetEvent::Kind::Message, c->id, Bytes(h + 4, h + 4 + n)});
            pos += 4 + n;
        }
        c->recvBuf.erase(c->recvBuf.begin(), c->recvBuf.begin() + std::ptrdiff_t(pos));
        for (Bytes& d : c->inbox) {
            if (c->datagramBytes.take(double(d.size()))) out.push_back({NetEvent::Kind::Datagram, c->id, std::move(d)});
            else ++rateLimited; // over the bandwidth cap: dropped (unreliable anyway)
        }
        c->inbox.clear();
        if (abuse) {
            close(c->id, "message size or rate limit");
            drop(*c, "message size or rate limit", out);
            continue;
        }
        flush(*c);
        if (c->closed && !c->closeReason.empty() && server_) drop(*c, c->closeReason, out);
    }
    for (u32 id : closing_)
        if (Connection* c = find(id); c && server_) {
            for (const std::string& k : c->cids) byCid_.erase(k);
            ngtcp2_conn_del(c->conn);
            conns_.erase(id);
        }
    closing_.clear();
}

bool Endpoint::connected(u32 conn) const {
    const Connection* c = find(conn);
    return c && c->handshakeDone && !c->closed;
}
bool Endpoint::echAccepted(u32 conn) const {
    const Connection* c = find(conn);
    return c && c->ssl && net::echAccepted(c->ssl.get());
}
Fingerprint Endpoint::peerFingerprint(u32 conn) const {
    const Connection* c = find(conn);
    return c && c->check ? c->check->seen : Fingerprint{};
}
Bytes Endpoint::echRetryConfigs(u32 conn) const {
    const Connection* c = find(conn);
    return c ? c->echRetry : Bytes{};
}
std::string Endpoint::closeReason(u32 conn) const {
    const Connection* c = find(conn);
    return c ? c->closeReason : "no connection";
}

} // namespace ots::net

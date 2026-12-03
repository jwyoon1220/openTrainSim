#pragma once
// TLS 1.3 for the multiplayer transport (BoringSSL): server identity, certificate pinning and
// Encrypted Client Hello. Nothing here implements cryptography; it only configures BoringSSL.
//
// Trust model: a server has a self-signed certificate whose SHA-256 fingerprint travels in the
// invite link (or is pinned on first use). ECH hides the server name and ALPN in the
// ClientHello; its ECHConfigList also travels in the invite link (or a DNS HTTPS record).
#include "phx/core/Types.hpp"
#include "util/Expected.hpp"

#include <array>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

struct ssl_ctx_st;
struct ssl_st;

namespace ots::net {
using namespace phx; // u8 / u16 / u32 ...

using Bytes = std::vector<u8>;
using Fingerprint = std::array<u8, 32>; // SHA-256 of the leaf certificate (DER)
inline constexpr const char* kAlpn = "ots/1";

std::string hex(std::span<const u8> b);
bool parseHex(std::string_view s, std::span<u8> out);
std::string base64url(std::span<const u8> b);
Expected<Bytes> parseBase64url(std::string_view s);

// Server key material: certificate + key, and ECH keys (current and previous config).
class ServerIdentity {
public:
    // Loads `dir`/{cert.pem,key.pem,ech-*.key}; creates what is missing. Rotates the ECH key when
    // the current one is older than `echRotateDays` (the previous key keeps being accepted).
    static Expected<ServerIdentity> loadOrCreate(const std::filesystem::path& dir, const std::string& publicName, double echRotateDays = 7.0);
    // In memory only (tests).
    static Expected<ServerIdentity> ephemeral(const std::string& publicName);
    // Adds a fresh ECH key, making it current; the old one stays as a non-retry key.
    Expected<void> rotateEch();

    [[nodiscard]] const Fingerprint& fingerprint() const { return fingerprint_; }
    [[nodiscard]] const Bytes& echConfigList() const { return echConfigList_; } // current config, for clients
    [[nodiscard]] const std::string& publicName() const { return publicName_; }
    // A new server SSL_CTX (TLS 1.3 only, ALPN ots/1, ECH keys, QUIC configured).
    [[nodiscard]] Expected<std::shared_ptr<ssl_ctx_st>> makeContext() const;

    struct ECHKey {
        Bytes privateKey; // X25519
        Bytes config;     // ECHConfig
        u8 id = 0;
    };

private:
    Expected<void> finish();
    std::string publicName_;
    std::string certPem_, keyPem_;
    std::vector<ECHKey> ech_; // current last
    Fingerprint fingerprint_{};
    Bytes echConfigList_;
};

// What a client knows about the server before connecting.
struct ServerPin {
    std::string host;   // address or name to connect to
    u16 port = 0;
    std::string name;   // inner SNI (hidden by ECH)
    std::optional<Fingerprint> fingerprint; // none: trust on first use (the caller stores it)
    Bytes echConfigList; // empty: no ECH (warned)
};
// ots://host:port/name?fp=<hex>&ech=<base64url>
std::string inviteLink(const ServerPin& pin);
Expected<ServerPin> parseInviteLink(std::string_view link);

// Client SSL for one connection. Verification: certificate fingerprint == pin (TOFU when unset;
// `seen` receives the presented one). ECH is required whenever a config is given: a server that
// does not accept it fails the handshake (no fallback to a plaintext ClientHello).
struct PeerCheck {
    std::optional<Fingerprint> pin;
    Fingerprint seen{};
    bool presented = false, matched = false;
};
struct ClientTLS {
    std::shared_ptr<ssl_ctx_st> ctx;
    std::shared_ptr<ssl_st> ssl;
    std::shared_ptr<PeerCheck> check; // filled during the handshake
};
Expected<ClientTLS> makeClientTls(const ServerPin& pin);
[[nodiscard]] bool echAccepted(ssl_st* ssl);
// After a failed handshake: the server's fresh ECHConfigList when it rejected an outdated one.
[[nodiscard]] Bytes echRetryConfigs(ssl_st* ssl);
[[nodiscard]] std::string tlsError();

} // namespace ots::net

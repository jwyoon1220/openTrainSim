#include "net/TLS.hpp"

#include "phx/core/Log.hpp"

#include <ngtcp2/ngtcp2_crypto_boringssl.h>
#include <openssl/bio.h>
#include <openssl/bytestring.h>
#include <openssl/digest.h>
#include <openssl/ec_key.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/hpke.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <format>
#include <fstream>

namespace ots::net {

namespace fs = std::filesystem;

std::string tlsError() {
    char buf[256];
    const u32 e = u32(ERR_get_error());
    if (!e) return "unknown TLS error";
    ERR_error_string_n(e, buf, sizeof buf);
    ERR_clear_error();
    return buf;
}

// ---- encodings ---------------------------------------------------------------------------

std::string hex(std::span<const u8> b) {
    static constexpr char d[] = "0123456789abcdef";
    std::string s;
    s.reserve(b.size() * 2);
    for (u8 c : b) s += d[c >> 4], s += d[c & 15];
    return s;
}

bool parseHex(std::string_view s, std::span<u8> out) {
    if (s.size() != out.size() * 2) return false;
    auto nib = [](char c) -> int { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; };
    for (std::size_t i = 0; i < out.size(); ++i) {
        const int hi = nib(s[2 * i]), lo = nib(s[2 * i + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = u8(hi << 4 | lo);
    }
    return true;
}

static constexpr char kB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

std::string base64url(std::span<const u8> b) {
    std::string s;
    u32 acc = 0;
    int bits = 0;
    for (u8 c : b) {
        acc = acc << 8 | c, bits += 8;
        while (bits >= 6) s += kB64[(acc >> (bits -= 6)) & 63];
    }
    if (bits) s += kB64[(acc << (6 - bits)) & 63];
    return s;
}

Expected<Bytes> parseBase64url(std::string_view s) {
    Bytes out;
    u32 acc = 0;
    int bits = 0;
    for (char c : s) {
        const char* p = std::strchr(kB64, c);
        if (!p || !c) return Unexpected(std::format("bad base64url character '{}'", c));
        acc = acc << 6 | u32(p - kB64), bits += 6;
        if (bits >= 8) out.push_back(u8(acc >> (bits -= 8)));
    }
    return out;
}

// ---- server identity ---------------------------------------------------------------------

namespace {

template <class T, void (*F)(T*)>
struct Deleter {
    void operator()(T* p) const { F(p); }
};
using PkeyPtr = std::unique_ptr<EVP_PKEY, Deleter<EVP_PKEY, EVP_PKEY_free>>;
using X509Ptr = std::unique_ptr<X509, Deleter<X509, X509_free>>;
using BioPtr = std::unique_ptr<BIO, Deleter<BIO, BIO_free_all>>;
using HpkePtr = std::unique_ptr<EVP_HPKE_KEY, Deleter<EVP_HPKE_KEY, EVP_HPKE_KEY_free>>;
using ECHKeysPtr = std::unique_ptr<SSL_ECH_KEYS, Deleter<SSL_ECH_KEYS, SSL_ECH_KEYS_free>>;

std::string bioString(BIO* b) {
    const u8* data = nullptr;
    std::size_t len = 0;
    BIO_mem_contents(b, &data, &len);
    return {reinterpret_cast<const char*>(data), len};
}

X509Ptr readCert(const std::string& pem) {
    BioPtr b(BIO_new_mem_buf(pem.data(), ossl_ssize_t(pem.size())));
    return X509Ptr(PEM_read_bio_X509(b.get(), nullptr, nullptr, nullptr));
}
PkeyPtr readKey(const std::string& pem) {
    BioPtr b(BIO_new_mem_buf(pem.data(), ossl_ssize_t(pem.size())));
    return PkeyPtr(PEM_read_bio_PrivateKey(b.get(), nullptr, nullptr, nullptr));
}

Fingerprint fingerprintOf(std::span<const u8> der) {
    Fingerprint f{};
    SHA256(der.data(), der.size(), f.data());
    return f;
}

// ECDSA P-256, self-signed, 20 years (identity is the pinned fingerprint, not the CA chain)
Expected<std::pair<std::string, std::string>> makeCertificate(const std::string& name) {
    PkeyPtr pkey(EVP_PKEY_new());
    EC_KEY* ec = EC_KEY_new_by_curve_name(NID_X9_62_prime256v1);
    if (!ec || !EC_KEY_generate_key(ec) || !EVP_PKEY_assign_EC_KEY(pkey.get(), ec)) return Unexpected("key generation: " + tlsError());
    X509Ptr x(X509_new());
    u8 serial[16];
    RAND_bytes(serial, sizeof serial);
    serial[0] &= 0x7f;
    ASN1_INTEGER* sn = ASN1_INTEGER_new();
    BIGNUM* bn = BN_bin2bn(serial, sizeof serial, nullptr);
    BN_to_ASN1_INTEGER(bn, sn);
    X509_set_serialNumber(x.get(), sn);
    ASN1_INTEGER_free(sn);
    BN_free(bn);
    X509_set_version(x.get(), X509_VERSION_3);
    X509_gmtime_adj(X509_getm_notBefore(x.get()), -3600);
    X509_gmtime_adj(X509_getm_notAfter(x.get()), 20L * 365 * 86400);
    X509_set_pubkey(x.get(), pkey.get());
    X509_NAME* n = X509_get_subject_name(x.get());
    X509_NAME_add_entry_by_txt(n, "CN", MBSTRING_UTF8, reinterpret_cast<const u8*>(name.c_str()), -1, -1, 0);
    X509_set_issuer_name(x.get(), n);
    if (!X509_sign(x.get(), pkey.get(), EVP_sha256())) return Unexpected("certificate signing: " + tlsError());
    BioPtr cb(BIO_new(BIO_s_mem())), kb(BIO_new(BIO_s_mem()));
    PEM_write_bio_X509(cb.get(), x.get());
    PEM_write_bio_PrivateKey(kb.get(), pkey.get(), nullptr, nullptr, 0, nullptr, nullptr);
    return std::pair{bioString(cb.get()), bioString(kb.get())};
}

Expected<ServerIdentity::ECHKey> makeEchKey(u8 id, std::span<const u8> privateKey, const std::string& publicName) {
    HpkePtr key(EVP_HPKE_KEY_new());
    const bool ok = privateKey.empty() ? EVP_HPKE_KEY_generate(key.get(), EVP_hpke_x25519_hkdf_sha256())
                                       : EVP_HPKE_KEY_init(key.get(), EVP_hpke_x25519_hkdf_sha256(), privateKey.data(), privateKey.size());
    if (!ok) return Unexpected("ECH key: " + tlsError());
    ServerIdentity::ECHKey k;
    k.id = id;
    k.privateKey.resize(EVP_HPKE_MAX_PRIVATE_KEY_LENGTH);
    std::size_t len = 0;
    EVP_HPKE_KEY_private_key(key.get(), k.privateKey.data(), &len, k.privateKey.size());
    k.privateKey.resize(len);
    u8* cfg = nullptr;
    std::size_t cfgLen = 0;
    if (!SSL_marshal_ech_config(&cfg, &cfgLen, id, key.get(), publicName.c_str(), 0)) return Unexpected("ECH config: " + tlsError());
    k.config.assign(cfg, cfg + cfgLen);
    OPENSSL_free(cfg);
    return k;
}

std::optional<std::string> readFile(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return std::nullopt;
    return std::string(std::istreambuf_iterator<char>(f), {});
}
bool writePrivate(const fs::path& p, std::string_view data) {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    if (!(f << data)) return false;
    f.close();
    std::error_code ec;
    fs::permissions(p, fs::perms::owner_read | fs::perms::owner_write, ec); // key files: owner only
    return true;
}

} // namespace

Expected<void> ServerIdentity::finish() {
    const X509Ptr x = readCert(certPem_);
    if (!x) return Unexpected("certificate: " + tlsError());
    u8* der = nullptr;
    const int n = i2d_X509(x.get(), &der);
    if (n <= 0) return Unexpected("certificate encoding: " + tlsError());
    fingerprint_ = fingerprintOf({der, std::size_t(n)});
    OPENSSL_free(der);
    // the list clients use: the current config only
    echConfigList_.clear();
    if (!ech_.empty()) {
        const Bytes& c = ech_.back().config;
        echConfigList_ = {u8(c.size() >> 8), u8(c.size())};
        echConfigList_.insert(echConfigList_.end(), c.begin(), c.end());
    }
    return {};
}

Expected<ServerIdentity> ServerIdentity::ephemeral(const std::string& publicName) {
    ServerIdentity s;
    s.publicName_ = publicName;
    auto cert = makeCertificate(publicName);
    if (!cert) return Unexpected(cert.error());
    std::tie(s.certPem_, s.keyPem_) = *cert;
    if (auto r = s.rotateEch(); !r) return Unexpected(r.error());
    return s;
}

Expected<void> ServerIdentity::rotateEch() {
    u8 id = 0;
    do RAND_bytes(&id, 1);
    while (std::ranges::any_of(ech_, [&](const ECHKey& k) { return k.id == id; }));
    auto k = makeEchKey(id, {}, publicName_);
    if (!k) return Unexpected(k.error());
    ech_.push_back(std::move(*k));
    while (ech_.size() > 2) ech_.erase(ech_.begin()); // current + previous
    return finish();
}

Expected<ServerIdentity> ServerIdentity::loadOrCreate(const fs::path& dir, const std::string& publicName, double echRotateDays) {
    std::error_code ec;
    fs::create_directories(dir, ec);
    ServerIdentity s;
    s.publicName_ = publicName;
    const auto cert = readFile(dir / "cert.pem"), key = readFile(dir / "key.pem");
    if (cert && key) {
        s.certPem_ = *cert, s.keyPem_ = *key;
    } else {
        auto made = makeCertificate(publicName);
        if (!made) return Unexpected(made.error());
        std::tie(s.certPem_, s.keyPem_) = *made;
        if (!writePrivate(dir / "cert.pem", s.certPem_) || !writePrivate(dir / "key.pem", s.keyPem_))
            return Unexpected(std::format("cannot write {}", dir.string()));
    }
    // ech-<id>.key: raw X25519 private key; the file time orders them
    std::vector<std::pair<fs::file_time_type, fs::path>> files;
    for (const auto& e : fs::directory_iterator(dir, ec))
        if (e.path().filename().string().starts_with("ech-") && e.path().extension() == ".key") files.emplace_back(e.last_write_time(ec), e.path());
    std::ranges::sort(files);
    while (files.size() > 2) fs::remove(files.front().second, ec), files.erase(files.begin());
    for (const auto& [t, p] : files) {
        const auto data = readFile(p);
        const u8 id = u8(std::strtoul(p.stem().string().substr(4).c_str(), nullptr, 10));
        if (!data) continue;
        auto k = makeEchKey(id, {reinterpret_cast<const u8*>(data->data()), data->size()}, publicName);
        if (k) s.ech_.push_back(std::move(*k));
        else phx::log::warn("{}: {}", p.string(), k.error());
    }
    const bool stale = files.empty() || fs::file_time_type::clock::now() - files.back().first > std::chrono::duration<double, std::ratio<86400>>(echRotateDays);
    if (s.ech_.empty() || stale) {
        if (auto r = s.rotateEch(); !r) return Unexpected(r.error());
        const ECHKey& k = s.ech_.back();
        writePrivate(dir / std::format("ech-{}.key", k.id), {reinterpret_cast<const char*>(k.privateKey.data()), k.privateKey.size()});
        if (!s.ech_.empty() && files.size() == 2) fs::remove(files.front().second, ec);
        phx::log::info("Server: new ECH key {} (rotation every {:g} days)", k.id, echRotateDays);
        return s;
    }
    if (auto r = s.finish(); !r) return Unexpected(r.error());
    return s;
}

static int selectAlpn(SSL*, const u8** out, u8* outLen, const u8* in, unsigned inLen, void*) {
    const std::size_t n = std::strlen(kAlpn);
    for (unsigned i = 0; i < inLen;) {
        const unsigned l = in[i];
        if (i + 1 + l <= inLen && l == n && std::memcmp(in + i + 1, kAlpn, n) == 0) {
            *out = in + i + 1, *outLen = u8(l);
            return SSL_TLSEXT_ERR_OK;
        }
        i += 1 + l;
    }
    return SSL_TLSEXT_ERR_ALERT_FATAL; // other application protocols are not spoken here
}

Expected<std::shared_ptr<SSL_CTX>> ServerIdentity::makeContext() const {
    std::shared_ptr<SSL_CTX> ctx(SSL_CTX_new(TLS_method()), SSL_CTX_free);
    if (!ctx) return Unexpected(tlsError());
    SSL_CTX_set_min_proto_version(ctx.get(), TLS1_3_VERSION);
    SSL_CTX_set_max_proto_version(ctx.get(), TLS1_3_VERSION);
    if (ngtcp2_crypto_boringssl_configure_server_context(ctx.get()) != 0) return Unexpected("QUIC TLS context");
    const X509Ptr x = readCert(certPem_);
    const PkeyPtr k = readKey(keyPem_);
    if (!x || !k || !SSL_CTX_use_certificate(ctx.get(), x.get()) || !SSL_CTX_use_PrivateKey(ctx.get(), k.get())) return Unexpected("server key: " + tlsError());
    SSL_CTX_set_alpn_select_cb(ctx.get(), selectAlpn, nullptr);
    SSL_CTX_set_early_data_enabled(ctx.get(), 0); // no 0-RTT: replayable
    ECHKeysPtr keys(SSL_ECH_KEYS_new());
    for (std::size_t i = 0; i < ech_.size(); ++i) {
        HpkePtr hk(EVP_HPKE_KEY_new());
        EVP_HPKE_KEY_init(hk.get(), EVP_hpke_x25519_hkdf_sha256(), ech_[i].privateKey.data(), ech_[i].privateKey.size());
        const bool current = i + 1 == ech_.size(); // retry_configs: only the current one
        if (!SSL_ECH_KEYS_add(keys.get(), current, ech_[i].config.data(), ech_[i].config.size(), hk.get())) return Unexpected("ECH keys: " + tlsError());
    }
    if (!ech_.empty() && !SSL_CTX_set1_ech_keys(ctx.get(), keys.get())) return Unexpected("ECH keys: " + tlsError());
    return ctx;
}

// ---- client ------------------------------------------------------------------------------

namespace {
int checkIndex() {
    static const int idx = SSL_get_ex_new_index(0, nullptr, nullptr, nullptr, nullptr);
    return idx;
}

enum ssl_verify_result_t verifyPeer(SSL* ssl, u8* alert) {
    auto* check = static_cast<PeerCheck*>(SSL_get_ex_data(ssl, checkIndex()));
    const STACK_OF(CRYPTO_BUFFER)* chain = SSL_get0_peer_certificates(ssl);
    if (!check || !chain || sk_CRYPTO_BUFFER_num(chain) == 0) return *alert = SSL_AD_CERTIFICATE_UNKNOWN, ssl_verify_invalid;
    const CRYPTO_BUFFER* leaf = sk_CRYPTO_BUFFER_value(chain, 0);
    check->seen = fingerprintOf({CRYPTO_BUFFER_data(leaf), CRYPTO_BUFFER_len(leaf)});
    check->presented = true;
    check->matched = !check->pin || *check->pin == check->seen; // no pin: trust on first use
    if (!check->matched) return *alert = SSL_AD_BAD_CERTIFICATE, ssl_verify_invalid;
    return ssl_verify_ok;
}
} // namespace

Expected<ClientTLS> makeClientTls(const ServerPin& pin) {
    ClientTLS t;
    t.ctx.reset(SSL_CTX_new(TLS_method()), SSL_CTX_free);
    if (!t.ctx) return Unexpected(tlsError());
    SSL_CTX_set_min_proto_version(t.ctx.get(), TLS1_3_VERSION);
    SSL_CTX_set_max_proto_version(t.ctx.get(), TLS1_3_VERSION);
    if (ngtcp2_crypto_boringssl_configure_client_context(t.ctx.get()) != 0) return Unexpected("QUIC TLS context");
    SSL_CTX_set_custom_verify(t.ctx.get(), SSL_VERIFY_PEER, verifyPeer);
    t.ssl.reset(SSL_new(t.ctx.get()), SSL_free);
    t.check = std::make_shared<PeerCheck>();
    t.check->pin = pin.fingerprint;
    SSL_set_ex_data(t.ssl.get(), checkIndex(), t.check.get());
    SSL_set_connect_state(t.ssl.get());
    const u8 alpn[] = {5, 'o', 't', 's', '/', '1'};
    SSL_set_alpn_protos(t.ssl.get(), alpn, sizeof alpn);
    SSL_set_tlsext_host_name(t.ssl.get(), pin.name.empty() ? pin.host.c_str() : pin.name.c_str());
    if (!pin.echConfigList.empty()) {
        // ECH required: BoringSSL fails the handshake (ECH_REJECTED) rather than continue
        // with the outer, unencrypted ClientHello
        if (!SSL_set1_ech_config_list(t.ssl.get(), pin.echConfigList.data(), pin.echConfigList.size())) return Unexpected("ECH config: " + tlsError());
    } else {
        SSL_set_enable_ech_grease(t.ssl.get(), 1); // looks like ECH on the wire either way
    }
    return t;
}

bool echAccepted(SSL* ssl) { return ssl && SSL_ech_accepted(ssl); }

Bytes echRetryConfigs(SSL* ssl) {
    // only valid after the handshake failed with SSL_R_ECH_REJECTED: otherwise BoringSSL hands
    // back a deliberately malformed placeholder (and asserts in debug builds)
    bool rejected = false;
    while (const uint32_t e = ERR_get_error())
        if (ERR_GET_LIB(e) == ERR_LIB_SSL && ERR_GET_REASON(e) == SSL_R_ECH_REJECTED) rejected = true;
    if (!ssl || !rejected) return {};
    const u8* p = nullptr;
    std::size_t n = 0;
    SSL_get0_ech_retry_configs(ssl, &p, &n);
    return Bytes(p, p + n);
}

// ---- invite links ------------------------------------------------------------------------

std::string inviteLink(const ServerPin& pin) {
    std::string s = std::format("ots://{}:{}/{}", pin.host, pin.port, pin.name);
    char sep = '?';
    if (pin.fingerprint) s += std::format("{}fp={}", sep, hex(*pin.fingerprint)), sep = '&';
    if (!pin.echConfigList.empty()) s += std::format("{}ech={}", sep, base64url(pin.echConfigList));
    return s;
}

Expected<ServerPin> parseInviteLink(std::string_view link) {
    constexpr std::string_view scheme = "ots://";
    if (!link.starts_with(scheme)) return Unexpected("not an ots:// link");
    link.remove_prefix(scheme.size());
    ServerPin pin;
    const std::size_t q = link.find('?');
    std::string_view hostPart = link.substr(0, q), query = q == std::string_view::npos ? "" : link.substr(q + 1);
    if (const std::size_t slash = hostPart.find('/'); slash != std::string_view::npos) pin.name = hostPart.substr(slash + 1), hostPart = hostPart.substr(0, slash);
    const std::size_t colon = hostPart.rfind(':');
    if (colon == std::string_view::npos) return Unexpected("missing port");
    pin.host = hostPart.substr(0, colon);
    if (pin.host.size() > 2 && pin.host.front() == '[') pin.host = pin.host.substr(1, pin.host.size() - 2);
    const unsigned long port = std::strtoul(std::string(hostPart.substr(colon + 1)).c_str(), nullptr, 10);
    if (port == 0 || port > 65535) return Unexpected("bad port");
    pin.port = u16(port);
    while (!query.empty()) {
        const std::size_t amp = query.find('&');
        const std::string_view kv = query.substr(0, amp);
        query = amp == std::string_view::npos ? "" : query.substr(amp + 1);
        if (kv.starts_with("fp=")) {
            Fingerprint f{};
            if (!parseHex(kv.substr(3), f)) return Unexpected("bad fingerprint");
            pin.fingerprint = f;
        } else if (kv.starts_with("ech=")) {
            auto e = parseBase64url(kv.substr(4));
            if (!e) return Unexpected(e.error());
            pin.echConfigList = std::move(*e);
        }
    }
    return pin;
}

} // namespace ots::net

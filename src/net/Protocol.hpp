#pragma once
// Multiplayer messages. Reliable messages go on the QUIC stream, train state and voice in
// datagrams. Every message is [u16 type] followed by fields [u8 tag][u16 length][bytes]: a
// reader skips tags it does not know, so newer peers can add fields without breaking older
// ones; the protocol version and capability bits in Hello decide what both sides use.
#include "net/TLS.hpp"
#include "sim/World.hpp"

#include <optional>
#include <functional>
#include <string>
#include <variant>

namespace ots::net {

inline constexpr u16 kProtocolVersion = 2; // 2: SwitchMessage
// capability bits (Hello / Welcome: the intersection is used)
enum Capability : u32 {
    kCapVoice = 1u << 0,      // Opus voice datagrams
    kCapRadioText = 1u << 1,  // recognised radio phrases as text
    kCapDispatcher = 1u << 2, // human dispatcher
    kCapStateBatch = 1u << 3, // train states relayed in batches (DatagramKind::TrainStates)
};
inline constexpr u32 kCapsAll = kCapVoice | kCapRadioText | kCapDispatcher | kCapStateBatch;

enum class Role : u8 { Driver, Dispatcher, Spectator };

struct Hello {
    u16 protocol = kProtocolVersion;
    u32 caps = kCapsAll;
    u64 routeHash = 0, trainHash = 0; // content must match the server's
    std::string name;
    Role role = Role::Driver;
    std::string trainFolder;
    std::string password; // empty: open server
};
struct Welcome {
    u32 playerId = 0;
    u64 tick = 0;
    u32 caps = 0;
    double time = 0.0; // server clock (s since midnight)
    u32 slot = 0;      // drivers already in: start that many train lengths behind the stop
};
struct Reject {
    std::string reason;
};
struct PlayerInfo {
    u32 id = 0;
    std::string name;
    Role role = Role::Driver;
    std::string trainFolder;
    bool left = false;
};
struct DispatchMessage {
    u32 section = 0;
    DispatchOrder order = DispatchOrder::None;
    std::optional<double> speedLimit;
    u64 tick = 0;
};
struct RadioText {
    u32 from = 0, to = 0; // 0: dispatcher / everyone
    u16 intent = 0;       // recognised intent id (radio procedures), 0: free text
    std::string text;
};
// A switch thrown (route.network.switches index); the server relays it and keeps the state
// for players joining later.
struct SwitchMessage {
    u32 index = 0;
    bool reverse = false;
};
// The dispatcher's order to one train (docs/ctc.md "열차 지시"): `train` is "p<player id>" (a
// driven train) or "ai:<name>" (an AI train, which every game runs). Only a dispatcher's are
// relayed; older peers skip the type.
struct TrainOrderMessage {
    std::string train;
    u8 kind = 0; // TrainOrder::Kind
    std::optional<double> speedLimit;
};
using Message = std::variant<Hello, Welcome, Reject, PlayerInfo, DispatchMessage, RadioText, SwitchMessage, TrainOrderMessage>;

Bytes encode(const Message& m);
std::optional<Message> decode(std::span<const u8> data);

// datagrams: [u8 kind] ...
enum class DatagramKind : u8 { TrainState = 1, Voice = 2, TrainStates = 3 };
Bytes encodeTrainState(u32 player, const RemoteTrainState& s);
bool decodeTrainState(std::span<const u8> d, u32& player, RemoteTrainState& s);
// Several encoded TrainState datagrams in one: [u8 TrainStates][u8 count]([u16 length][state])…
// (the server relays the latest state of every player in a few of these per tick, not one
// datagram per state and recipient). appendToBatch: false when `state` would not fit in `limit`.
bool appendToBatch(Bytes& batch, std::span<const u8> state, std::size_t limit);
// The states of a batch, in order (false: malformed — the rest is dropped).
bool forEachInBatch(std::span<const u8> d, const std::function<void(std::span<const u8>)>& f);

// Server-side plausibility check of a reported state against the previous one.
struct StateCheck {
    double maxSpeed = 140.0;        // m/s (≈ 500 km/h)
    double maxAcceleration = 6.0;   // m/s², emergency braking included
    double positionSlack = 5.0;     // m
};
[[nodiscard]] bool plausible(const RemoteTrainState& prev, const RemoteTrainState& next, const StateCheck& limits = {});

// FNV-1a of a file tree's content (route / train compatibility).
u64 contentHash(std::span<const u8> data, u64 seed = 1469598103934665603ull);
// contentHash of a file (0: unreadable). The route file identifies the route.
u64 fileHash(const std::filesystem::path& file);

} // namespace ots::net

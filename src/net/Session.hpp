#pragma once
// Multiplayer sessions on top of net::Endpoint.
//
// Server (`ots_server`): admits players whose protocol and route match, gives each an id,
// relays plausible train states (30 Hz datagrams) to everyone else, and is the authority for
// dispatcher orders: only a Dispatcher may issue them (or the server's automatic dispatcher),
// and every client applies them at the server's tick.
//
// Client (the game): sends its own train state, places the other players' trains from theirs,
// and applies dispatcher orders.
#include "net/Protocol.hpp"
#include "net/QUIC.hpp"

#include <atomic>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>
#include <map>
#include <unordered_map>

namespace ots::net {

struct ServerOptions {
    u16 port = 9300;
    std::string bindAddress;
    std::string password;         // empty: open
    u64 routeHash = 0;            // 0: any route
    std::size_t sectionCount = 0; // dispatcher orders are checked against it
    std::size_t maxPlayers = 32;
};

class SessionServer {
public:
    static Expected<std::unique_ptr<SessionServer>> start(const ServerIdentity& id, ServerOptions options);
    void poll(int timeoutMs); // network + 60 Hz tick; train states relayed at 30 Hz
    [[nodiscard]] u16 port() const { return ep_->port(); }
    [[nodiscard]] std::size_t playerCount() const { return players_.size(); }
    [[nodiscard]] u64 tick() const { return tick_; }
    // the server's own dispatcher (console / automatic)
    void dispatch(u32 section, DispatchOrder order, std::optional<double> speedLimit = std::nullopt);
    std::function<void(std::string_view)> onLog;
    u64 rejectedStates = 0;

private:
    u64 rejectedImplausible_ = 0, rejectedFuture_ = 0;

public:

private:
    struct Player {
        u32 conn = 0;
        PlayerInfo info;
        u32 caps = 0;
        std::optional<RemoteTrainState> last;
        Bytes relay;        // its latest state, encoded (sent at the next flush)
        bool fresh = false; // a state arrived since the last flush
    };
    void flushStates(); // the fresh states to everyone (batched where the peer can take batches)
    std::chrono::steady_clock::time_point lastFlush_{}, lastBacklogLog_{};
    void handle(const NetEvent& e);
    void message(u32 conn, const Message& m);
    void broadcast(const Bytes& b, u32 exceptConn = 0);
    void log(std::string_view s) const;
    std::unique_ptr<Endpoint> ep_;
    ServerOptions opt_;
    std::unordered_map<u32, Player> players_; // by connection
    std::vector<DispatchMessage> orders_;     // current order per section (sent to late joiners)
    std::map<u32, bool> switches_;            // thrown switches (sent to late joiners)
    u32 nextPlayer_ = 1;
    u64 tick_ = 0;
    std::chrono::steady_clock::time_point epoch_ = std::chrono::steady_clock::now();
    std::vector<NetEvent> events_;
};

// Game side. poll() once per frame; apply() hands received state to the simulation.
// The client side of a session. Its endpoint lives on a network thread of its own (receiving,
// QUIC timers, sending); the game thread only hands it messages and takes what arrived (poll).
class SessionClient {
public:
    static Expected<std::unique_ptr<SessionClient>> connect(const ServerPin& pin, Hello hello);
    ~SessionClient();
    // What arrived since the last poll, applied to `sim` (waits up to `timeoutMs` for something).
    void poll(Simulation& sim, int timeoutMs = 0);
    // Own train state (call every step; sent at 30 Hz).
    void sendState(const Simulation& sim);
    void sendDispatch(u32 section, DispatchOrder order, std::optional<double> speedLimit);
    void sendRadio(u32 to, u16 intent, std::string text);
    void sendSwitch(u32 index, bool reverse);
    // The dispatcher's order to one train ("p<id>" or "ai:<name>", Simulation::applyTrainOrder).
    void sendTrainOrder(const std::string& train, const TrainOrder& order);
    void sendVoice(std::span<const u8> datagram); // net::VoiceEncoder output
    std::function<void(std::span<const u8>)> onVoice;
    [[nodiscard]] bool joined() const { return playerId_ != 0; }
    [[nodiscard]] u32 playerId() const { return playerId_; }
    [[nodiscard]] bool closed() const { return closed_; }
    [[nodiscard]] const std::string& status() const { return status_; }
    [[nodiscard]] bool echAccepted() const { return ech_; }
    [[nodiscard]] Fingerprint serverFingerprint() const {
        std::lock_guard lock(netMutex_);
        return fingerprint_;
    }
    [[nodiscard]] Role role() const { return hello_.role; }
    // A joining player's train: the definition to build it from (the game loads its folder).
    std::function<const TrainDef*(const PlayerInfo&)> trainFor;
    std::function<void(const RadioText&)> onRadio;
    std::function<void(std::string_view)> onLog;
    std::vector<PlayerInfo> roster;

private:
    SessionClient() = default;
    void netLoop();                                // the network thread
    void post(bool datagram, std::span<const u8> bytes); // to send, from the game thread
    std::unique_ptr<Endpoint> ep_; // (the network thread's alone)
    mutable std::mutex netMutex_;
    std::condition_variable netArrived_;
    std::vector<NetEvent> inbox_; // received, for the next poll
    struct Outgoing {
        bool datagram;
        Bytes bytes;
    };
    std::vector<Outgoing> outbox_; // to send
    std::atomic<bool> quit_{false}, connected_{false}, ech_{false};
    Fingerprint fingerprint_{};
    std::thread net_;
    Hello hello_;
    u32 playerId_ = 0;
    u64 serverTickOffset_ = 0; // server tick − local tick at Welcome
    bool sentHello_ = false, closed_ = false;
    std::string status_ = "connecting";
    u64 lastSentTick_ = 0;
    std::vector<NetEvent> events_;
};

} // namespace ots::net

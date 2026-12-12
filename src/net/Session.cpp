#include "net/Session.hpp"

#include "phx/kernel/ThreadManager.hpp"

#include <chrono>

#include "net/Voice.hpp"

#include <openssl/mem.h>

#include <algorithm>
#include <format>

namespace ots::net {

// ---- server ------------------------------------------------------------------------------

Expected<std::unique_ptr<SessionServer>> SessionServer::start(const ServerIdentity& id, ServerOptions options) {
    auto ep = Endpoint::listen(id, options.port, options.bindAddress, {.maxConnections = options.maxPlayers + 8});
    if (!ep) return Unexpected(ep.error());
    std::unique_ptr<SessionServer> s(new SessionServer());
    s->ep_ = std::move(*ep);
    s->opt_ = std::move(options);
    return s;
}

void SessionServer::log(std::string_view s) const {
    if (onLog) onLog(s);
}

void SessionServer::broadcast(const Bytes& b, u32 except) {
    for (auto& [conn, p] : players_)
        if (conn != except) ep_->send(conn, b);
}

void SessionServer::dispatch(u32 section, DispatchOrder order, std::optional<double> limit) {
    if (opt_.sectionCount && section >= opt_.sectionCount) return;
    const DispatchMessage d{section, order, limit, tick_ + 2}; // effective a little ahead: same tick everywhere
    std::erase_if(orders_, [&](const DispatchMessage& o) { return o.section == section; });
    if (order != DispatchOrder::None || limit) orders_.push_back(d);
    broadcast(encode(d));
}

void SessionServer::poll(int timeoutMs) {
    tick_ = u64(std::chrono::duration<double>(std::chrono::steady_clock::now() - epoch_).count() / Simulation::kStep);
    events_.clear();
    ep_->poll(timeoutMs, events_);
    for (const NetEvent& e : events_) handle(e);
    const auto now = std::chrono::steady_clock::now();
    if (now - lastFlush_ >= std::chrono::microseconds(33333)) lastFlush_ = now, flushStates();
    if (now - lastBacklogLog_ >= std::chrono::seconds(30)) { // the relay's health, now and then
        lastBacklogLog_ = now;
        std::size_t mx = 0, sum = 0;
        for (auto& [conn, q] : players_) { const std::size_t b = ep_->queuedDatagrams(conn); mx = std::max(mx, b), sum += b; }
        if (!players_.empty()) log(std::format("relay: {} players, datagrams waiting max {} avg {:.1f}; states rejected (implausible {}, from the future {}); datagrams refused {}, dropped {}", players_.size(), mx, double(sum) / double(players_.size()), rejectedImplausible_, rejectedFuture_, ep_->datagramsRefused, ep_->datagramsDropped));
    }
}

// Every player's state that arrived since the last flush, to everyone else: a batch-capable peer
// gets them packed into a few datagrams (≤ kMaxDatagram bytes),
// the others one datagram per state. A player who sent several states since gets only the
// latest (the receivers interpolate between states anyway).
void SessionServer::flushStates() {
    std::vector<const Player*> fresh;
    for (auto& [conn, p] : players_)
        if (p.fresh) fresh.push_back(&p);
    if (fresh.empty()) return;
    constexpr std::size_t kLimit = kMaxDatagram; // (larger ones Endpoint::sendDatagram refuses)
    Bytes batch;
    for (auto& [conn, q] : players_) {
        batch.clear();
        for (const Player* p : fresh) {
            if (p->conn == conn) continue;
            if (!(q.caps & kCapStateBatch)) {
                ep_->sendDatagram(conn, p->relay);
                continue;
            }
            if (!appendToBatch(batch, p->relay, kLimit)) {
                ep_->sendDatagram(conn, batch);
                batch.clear();
                appendToBatch(batch, p->relay, kLimit);
            }
        }
        if (batch.size() > 2) ep_->sendDatagram(conn, batch);
    }
    for (auto& [conn, p] : players_) p.fresh = false;
}

void SessionServer::handle(const NetEvent& e) {
    switch (e.kind) {
    case NetEvent::Kind::Connected: break; // a player exists only after a valid Hello
    case NetEvent::Kind::Closed:
        if (const auto it = players_.find(e.conn); it != players_.end()) {
            PlayerInfo left = it->second.info;
            left.left = true;
            log(std::format("{} left ({})", left.name, e.reason));
            players_.erase(it);
            broadcast(encode(left));
        }
        break;
    case NetEvent::Kind::Message:
        if (const auto m = decode(e.data)) message(e.conn, *m);
        break;
    case NetEvent::Kind::Datagram: {
        const auto it = players_.find(e.conn);
        if (it == players_.end()) break;
        VoicePacket vp;
        if (parseVoice(e.data, vp)) { // radio channel: everyone else hears it (spectators listen only)
            if (it->second.info.role == Role::Spectator || !(it->second.caps & kCapVoice)) break;
            const std::vector<u8> out = withSender(e.data, it->second.info.id);
            for (auto& [conn, q] : players_)
                if (conn != e.conn && (q.caps & kCapVoice)) ep_->sendDatagram(conn, out);
            break;
        }
        u32 who = 0;
        RemoteTrainState s;
        if (it->second.info.role != Role::Driver || !decodeTrainState(e.data, who, s)) break;
        Player& p = it->second;
        // only one's own train, and only physically possible motion
        if (p.last && !plausible(*p.last, s)) {
            ++rejectedStates, ++rejectedImplausible_;
            break;
        }
        if (s.tick > tick_ + 120) { // from the future
            ++rejectedStates, ++rejectedFuture_;
            break;
        }
        p.last = s;
        p.relay = encodeTrainState(p.info.id, s), p.fresh = true; // (relayed at the next flush)
        break;
    }
    }
}

void SessionServer::message(u32 conn, const Message& m) {
    const auto it = players_.find(conn);
    if (const Hello* h = std::get_if<Hello>(&m)) {
        auto reject = [&](std::string why) {
            ep_->send(conn, encode(Reject{why}));
            log(std::format("rejected {}: {}", h->name, why));
            ep_->close(conn, why);
        };
        if (it != players_.end()) return;
        if (h->protocol != kProtocolVersion) return reject(std::format("protocol {} (server speaks {})", h->protocol, kProtocolVersion));
        if (opt_.routeHash && h->routeHash != opt_.routeHash) return reject("different route (content does not match the server)");
        if (!opt_.password.empty() &&
            (h->password.size() != opt_.password.size() || CRYPTO_memcmp(h->password.data(), opt_.password.data(), opt_.password.size()) != 0))
            return reject("wrong password");
        if (players_.size() >= opt_.maxPlayers) return reject("server full");
        if (h->role == Role::Dispatcher && std::ranges::any_of(players_, [](const auto& kv) { return kv.second.info.role == Role::Dispatcher; }))
            return reject("there is a dispatcher already");
        Player p;
        p.conn = conn;
        p.caps = h->caps & kCapsAll;
        p.info = {nextPlayer_++, h->name.substr(0, 32), h->role, h->trainFolder.substr(0, 256)};
        const u32 slot = u32(std::ranges::count_if(players_, [](const auto& kv) { return kv.second.info.role == Role::Driver; }));
        ep_->send(conn, encode(Welcome{p.info.id, tick_, p.caps, 0.0, h->role == Role::Driver ? slot : 0}));
        for (const auto& [c, q] : players_) ep_->send(conn, encode(q.info)); // roster
        for (const DispatchMessage& d : orders_) ep_->send(conn, encode(d));
        for (const auto& [i, rev] : switches_) ep_->send(conn, encode(SwitchMessage{i, rev}));
        broadcast(encode(p.info));
        log(std::format("{} joined as {} (player {})", p.info.name, p.info.role == Role::Dispatcher ? "dispatcher" : "driver", p.info.id));
        players_[conn] = std::move(p);
        return;
    }
    if (it == players_.end()) return; // nothing before Hello
    const Player& p = it->second;
    if (const DispatchMessage* d = std::get_if<DispatchMessage>(&m)) {
        if (p.info.role != Role::Dispatcher) return log(std::format("{}: dispatcher order refused (not the dispatcher)", p.info.name));
        dispatch(d->section, d->order, d->speedLimit);
    } else if (const SwitchMessage* sw = std::get_if<SwitchMessage>(&m)) {
        if (p.info.role == Role::Spectator) return;
        switches_[sw->index] = sw->reverse;
        broadcast(encode(*sw), conn);
    } else if (const TrainOrderMessage* o = std::get_if<TrainOrderMessage>(&m)) {
        if (p.info.role != Role::Dispatcher) return log(std::format("{}: train order refused (not the dispatcher)", p.info.name));
        broadcast(encode(*o), conn);
    } else if (const RadioText* r = std::get_if<RadioText>(&m)) {
        RadioText out = *r;
        out.from = p.info.id; // never trust the claimed sender
        out.text = out.text.substr(0, 512);
        const Bytes b = encode(out);
        for (auto& [c, q] : players_)
            if (c != conn && (out.to == 0 || q.info.id == out.to || q.info.role == Role::Dispatcher)) ep_->send(c, b);
    }
}

// ---- client ------------------------------------------------------------------------------

Expected<std::unique_ptr<SessionClient>> SessionClient::connect(const ServerPin& pin, Hello hello) {
    auto ep = Endpoint::connect(pin);
    if (!ep) return Unexpected(ep.error());
    std::unique_ptr<SessionClient> c(new SessionClient());
    c->ep_ = std::move(*ep);
    c->hello_ = std::move(hello);
    c->net_ = std::thread([p = c.get()] { p->netLoop(); });
    return c;
}

SessionClient::~SessionClient() {
    quit_ = true;
    if (net_.joinable()) net_.join();
}

void SessionClient::netLoop() {
    phx::kernel::ThreadManager::get().registerCurrent(phx::jobs::ThreadRole::Network, "session");
    std::vector<NetEvent> got;
    std::vector<Outgoing> send;
    while (!quit_) {
        {
            std::lock_guard lock(netMutex_);
            send.swap(outbox_);
        }
        for (const Outgoing& o : send) o.datagram ? void(ep_->sendDatagram(1, o.bytes)) : void(ep_->send(1, o.bytes));
        send.clear();
        ep_->poll(1, got); // (waits up to 1 ms for traffic: what the game hands over goes out within it)
        if (!connected_ && ep_->connected()) {
            std::lock_guard lock(netMutex_);
            fingerprint_ = ep_->peerFingerprint();
            ech_ = ep_->echAccepted();
            connected_ = true;
        }
        if (!got.empty()) {
            {
                std::lock_guard lock(netMutex_);
                inbox_.insert(inbox_.end(), std::make_move_iterator(got.begin()), std::make_move_iterator(got.end()));
            }
            netArrived_.notify_all();
            got.clear();
        }
    }
    phx::kernel::ThreadManager::get().unregisterCurrent();
}

void SessionClient::post(bool datagram, std::span<const u8> bytes) {
    std::lock_guard lock(netMutex_);
    outbox_.push_back({datagram, Bytes(bytes.begin(), bytes.end())});
}

void SessionClient::poll(Simulation& sim, int timeoutMs) {
    events_.clear();
    {
        std::unique_lock lock(netMutex_);
        if (timeoutMs > 0 && inbox_.empty()) netArrived_.wait_for(lock, std::chrono::milliseconds(timeoutMs), [&] { return !inbox_.empty(); });
        events_.swap(inbox_);
    }
    if (!sentHello_ && connected_) {
        sentHello_ = true;
        post(false, encode(hello_));
        status_ = ech_ ? "connected (TLS 1.3 + ECH)" : "connected (TLS 1.3, no ECH)";
    }
    for (const NetEvent& e : events_) {
        if (e.kind == NetEvent::Kind::Closed) {
            closed_ = true;
            if (!status_.starts_with("rejected")) status_ = "disconnected: " + e.reason;
            for (const PlayerInfo& p : roster) sim.removePlayer(p.id);
            roster.clear();
            if (onLog) onLog(status_);
        } else if (e.kind == NetEvent::Kind::Datagram) {
            if (!e.data.empty() && e.data[0] == u8(DatagramKind::Voice)) {
                if (onVoice) onVoice(e.data);
                continue;
            }
            auto apply = [&](std::span<const u8> d) {
                u32 who = 0;
                RemoteTrainState s;
                if (decodeTrainState(d, who, s) && who != playerId_ && s.tick >= serverTickOffset_) {
                    s.tick -= serverTickOffset_; // server timeline → ours
                    sim.pushRemoteState(who, s);
                }
            };
            if (e.data[0] == u8(DatagramKind::TrainStates)) forEachInBatch(e.data, apply);
            else apply(e.data);
        } else if (e.kind == NetEvent::Kind::Message) {
            const auto m = decode(e.data);
            if (!m) continue;
            if (const Welcome* w = std::get_if<Welcome>(&*m)) {
                playerId_ = w->playerId;
                serverTickOffset_ = w->tick > sim.tick ? w->tick - sim.tick : 0;
                if (w->slot > 0 && sim.tick < 600) { // just started: queue up behind the others
                    TrainSim& t = *sim.train;
                    t.placeAt(std::max(t.length() + 1.0, t.front - double(w->slot) * (t.length() + 150.0)));
                }
                if (onLog) onLog(std::format("joined as player {}", playerId_));
            } else if (const Reject* r = std::get_if<Reject>(&*m)) {
                status_ = "rejected: " + r->reason;
                if (onLog) onLog(status_);
            } else if (const PlayerInfo* p = std::get_if<PlayerInfo>(&*m)) {
                std::erase_if(roster, [&](const PlayerInfo& q) { return q.id == p->id; });
                if (p->left) {
                    sim.removePlayer(p->id);
                } else {
                    roster.push_back(*p);
                    if (p->role == Role::Driver && p->id != playerId_)
                        if (const TrainDef* def = trainFor ? trainFor(*p) : nullptr) sim.addPlayer(p->id, p->name, *def);
                }
            } else if (const DispatchMessage* d = std::get_if<DispatchMessage>(&*m)) {
                sim.dispatch(d->section, d->order, d->speedLimit, true);
            } else if (const SwitchMessage* sw = std::get_if<SwitchMessage>(&*m)) {
                sim.setSwitch(sw->index, sw->reverse, true);
            } else if (const TrainOrderMessage* o = std::get_if<TrainOrderMessage>(&*m)) {
                applyTrainOrder(sim, o->train, TrainOrder{TrainOrder::Kind(o->kind), o->speedLimit}, playerId_);
            } else if (const RadioText* r = std::get_if<RadioText>(&*m)) {
                if (onRadio) onRadio(*r);
            }
        }
    }
}

void SessionClient::sendState(const Simulation& sim) {
    if (!joined() || hello_.role != Role::Driver || sim.tick < lastSentTick_ + 2) return; // 30 Hz
    lastSentTick_ = sim.tick;
    RemoteTrainState s = sim.localState();
    s.tick += serverTickOffset_;
    post(true, encodeTrainState(playerId_, s));
}

void SessionClient::sendVoice(std::span<const u8> datagram) {
    if (joined()) post(true, datagram);
}

void SessionClient::sendDispatch(u32 section, DispatchOrder order, std::optional<double> limit) {
    if (joined()) post(false, encode(DispatchMessage{section, order, limit, 0}));
}

void SessionClient::sendTrainOrder(const std::string& train, const TrainOrder& order) {
    if (joined()) post(false, encode(TrainOrderMessage{train, u8(order.kind), order.speedLimit}));
}

void SessionClient::sendSwitch(u32 index, bool reverse) {
    if (joined()) post(false, encode(SwitchMessage{index, reverse}));
}

void SessionClient::sendRadio(u32 to, u16 intent, std::string text) {
    if (joined()) post(false, encode(RadioText{playerId_, to, intent, std::move(text)}));
}

} // namespace ots::net

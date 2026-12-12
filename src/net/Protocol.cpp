#include "net/Protocol.hpp"
#include "util/Text.hpp"

#include <bit>
#include <cmath>
#include <cstring>
#include <fstream>

namespace ots::net {

namespace {

enum class Type : u16 { Hello = 1, Welcome, Reject, PlayerInfo, Dispatch, RadioText, Switch, TrainOrder };

class Writer {
public:
    explicit Writer(Type t) { u16v(u16(t)); }
    void field(u8 tag, std::span<const u8> v) {
        out_.push_back(tag);
        u16v(u16(v.size()));
        out_.insert(out_.end(), v.begin(), v.end());
    }
    template <class T>
        requires std::is_arithmetic_v<T>
    void num(u8 tag, T v) {
        u8 b[sizeof(T)];
        std::memcpy(b, &v, sizeof v); // little-endian hosts only (x86-64 / arm64)
        field(tag, b);
    }
    void str(u8 tag, std::string_view s) { field(tag, {reinterpret_cast<const u8*>(s.data()), std::min<std::size_t>(s.size(), 4096)}); }
    Bytes take() { return std::move(out_); }

private:
    void u16v(u16 v) { out_.push_back(u8(v)), out_.push_back(u8(v >> 8)); }
    Bytes out_;
};

class Reader {
public:
    explicit Reader(std::span<const u8> d) : d_(d) {}
    // next field; false at the end or on a malformed record
    bool next(u8& tag, std::span<const u8>& v) {
        if (pos_ == d_.size()) return false;
        if (d_.size() - pos_ < 3) return bad_ = true, false;
        tag = d_[pos_];
        const std::size_t n = d_[pos_ + 1] | std::size_t(d_[pos_ + 2]) << 8;
        if (d_.size() - pos_ - 3 < n) return bad_ = true, false;
        v = d_.subspan(pos_ + 3, n);
        pos_ += 3 + n;
        return true;
    }
    bool bad() const { return bad_; }

private:
    std::span<const u8> d_;
    std::size_t pos_ = 0;
    bool bad_ = false;
};

template <class T>
bool get(std::span<const u8> v, T& out) {
    if (v.size() != sizeof(T)) return false;
    std::memcpy(&out, v.data(), sizeof out);
    return true;
}
std::string str(std::span<const u8> v) { return {reinterpret_cast<const char*>(v.data()), v.size()}; }

} // namespace

Bytes encode(const Message& m) {
    return std::visit(
        [](const auto& x) -> Bytes {
            using T = std::decay_t<decltype(x)>;
            if constexpr (std::is_same_v<T, Hello>) {
                Writer w(Type::Hello);
                w.num(1, x.protocol), w.num(2, x.caps), w.num(3, x.routeHash), w.num(4, x.trainHash);
                w.str(5, x.name), w.num(6, u8(x.role)), w.str(7, x.trainFolder), w.str(8, x.password);
                return w.take();
            } else if constexpr (std::is_same_v<T, Welcome>) {
                Writer w(Type::Welcome);
                w.num(1, x.playerId), w.num(2, x.tick), w.num(3, x.caps), w.num(4, x.time), w.num(5, x.slot);
                return w.take();
            } else if constexpr (std::is_same_v<T, Reject>) {
                Writer w(Type::Reject);
                w.str(1, x.reason);
                return w.take();
            } else if constexpr (std::is_same_v<T, PlayerInfo>) {
                Writer w(Type::PlayerInfo);
                w.num(1, x.id), w.str(2, x.name), w.num(3, u8(x.role)), w.str(4, x.trainFolder), w.num(5, u8(x.left));
                return w.take();
            } else if constexpr (std::is_same_v<T, DispatchMessage>) {
                Writer w(Type::Dispatch);
                w.num(1, x.section), w.num(2, u8(x.order)), w.num(4, x.tick);
                if (x.speedLimit) w.num(3, *x.speedLimit);
                return w.take();
            } else if constexpr (std::is_same_v<T, SwitchMessage>) {
                Writer w(Type::Switch);
                w.num(1, x.index), w.num(2, u8(x.reverse));
                return w.take();
            } else if constexpr (std::is_same_v<T, TrainOrderMessage>) {
                Writer w(Type::TrainOrder);
                w.str(1, x.train), w.num(2, x.kind);
                if (x.speedLimit) w.num(3, *x.speedLimit);
                return w.take();
            } else {
                Writer w(Type::RadioText);
                w.num(1, x.from), w.num(2, x.to), w.num(3, x.intent), w.str(4, x.text);
                return w.take();
            }
        },
        m);
}

std::optional<Message> decode(std::span<const u8> data) {
    if (data.size() < 2) return std::nullopt;
    const Type type = Type(data[0] | u16(data[1]) << 8);
    Reader r(data.subspan(2));
    u8 tag;
    std::span<const u8> v;
    u8 b = 0;
    switch (type) {
    case Type::Hello: {
        Hello h;
        while (r.next(tag, v)) {
            if (tag == 1) get(v, h.protocol);
            else if (tag == 2) get(v, h.caps);
            else if (tag == 3) get(v, h.routeHash);
            else if (tag == 4) get(v, h.trainHash);
            else if (tag == 5) h.name = str(v);
            else if (tag == 6 && get(v, b)) h.role = Role(std::min<u8>(b, u8(Role::Spectator)));
            else if (tag == 7) h.trainFolder = str(v);
            else if (tag == 8) h.password = str(v);
        }
        if (r.bad()) return std::nullopt;
        return h;
    }
    case Type::Welcome: {
        Welcome w;
        while (r.next(tag, v)) {
            if (tag == 1) get(v, w.playerId);
            else if (tag == 2) get(v, w.tick);
            else if (tag == 3) get(v, w.caps);
            else if (tag == 4) get(v, w.time);
            else if (tag == 5) get(v, w.slot);
        }
        if (r.bad()) return std::nullopt;
        return w;
    }
    case Type::Reject: {
        Reject j;
        while (r.next(tag, v))
            if (tag == 1) j.reason = str(v);
        if (r.bad()) return std::nullopt;
        return j;
    }
    case Type::PlayerInfo: {
        PlayerInfo p;
        while (r.next(tag, v)) {
            if (tag == 1) get(v, p.id);
            else if (tag == 2) p.name = str(v);
            else if (tag == 3 && get(v, b)) p.role = Role(std::min<u8>(b, u8(Role::Spectator)));
            else if (tag == 4) p.trainFolder = str(v);
            else if (tag == 5 && get(v, b)) p.left = b != 0;
        }
        if (r.bad()) return std::nullopt;
        return p;
    }
    case Type::Dispatch: {
        DispatchMessage d;
        double lim = 0;
        while (r.next(tag, v)) {
            if (tag == 1) get(v, d.section);
            else if (tag == 2 && get(v, b) && b <= u8(DispatchOrder::Stop)) d.order = DispatchOrder(b);
            else if (tag == 3 && get(v, lim) && std::isfinite(lim) && lim > 0) d.speedLimit = lim;
            else if (tag == 4) get(v, d.tick);
        }
        if (r.bad()) return std::nullopt;
        return d;
    }
    case Type::Switch: {
        SwitchMessage sw;
        while (r.next(tag, v)) {
            if (tag == 1) get(v, sw.index);
            else if (tag == 2 && get(v, b)) sw.reverse = b != 0;
        }
        if (r.bad()) return std::nullopt;
        return sw;
    }
    case Type::TrainOrder: {
        TrainOrderMessage o;
        double lim = 0;
        while (r.next(tag, v)) {
            if (tag == 1) o.train = str(v).substr(0, 128);
            else if (tag == 2 && get(v, b) && b <= 3) o.kind = b;
            else if (tag == 3 && get(v, lim) && std::isfinite(lim) && lim > 0) o.speedLimit = lim;
        }
        if (r.bad() || o.train.empty()) return std::nullopt;
        return o;
    }
    case Type::RadioText: {
        RadioText t;
        while (r.next(tag, v)) {
            if (tag == 1) get(v, t.from);
            else if (tag == 2) get(v, t.to);
            else if (tag == 3) get(v, t.intent);
            else if (tag == 4) t.text = str(v);
        }
        if (r.bad()) return std::nullopt;
        return t;
    }
    }
    return std::nullopt; // unknown type: ignored by the caller
}

namespace {
#pragma pack(push, 1)
struct WireState {
    u8 kind;
    u32 player;
    u64 tick;
    double front;
    f32 speed, acceleration;
    i8 reverser;
    u8 power, brake;
    u8 leftDoors, rightDoors; // 0..255
    u8 flags;                 // horns, headlights
};
#pragma pack(pop)
} // namespace

bool appendToBatch(Bytes& batch, std::span<const u8> state, std::size_t limit) {
    if (batch.empty()) batch = {u8(DatagramKind::TrainStates), 0};
    if (batch[1] == 255 || batch.size() + 2 + state.size() > limit || state.size() > 0xFFFF) return false;
    const u16 n = u16(state.size());
    batch.push_back(u8(n & 0xFF)), batch.push_back(u8(n >> 8));
    batch.insert(batch.end(), state.begin(), state.end());
    ++batch[1];
    return true;
}

bool forEachInBatch(std::span<const u8> d, const std::function<void(std::span<const u8>)>& f) {
    if (d.size() < 2 || d[0] != u8(DatagramKind::TrainStates)) return false;
    std::size_t at = 2;
    for (u8 i = 0; i < d[1]; ++i) {
        if (at + 2 > d.size()) return false;
        const std::size_t n = std::size_t(d[at]) | std::size_t(d[at + 1]) << 8;
        at += 2;
        if (at + n > d.size()) return false;
        f(d.subspan(at, n));
        at += n;
    }
    return true;
}

Bytes encodeTrainState(u32 player, const RemoteTrainState& s) {
    WireState w{u8(DatagramKind::TrainState), player, s.tick, s.front, f32(s.speed), f32(s.acceleration), i8(std::clamp(s.reverser, -1, 1)),
                u8(std::clamp(s.power, 0, 255)), u8(std::clamp(s.brake, 0, 255)), u8(std::lround(std::clamp(s.leftDoors, 0.0, 1.0) * 255)),
                u8(std::lround(std::clamp(s.rightDoors, 0.0, 1.0) * 255)), u8(s.hornPrimary | s.hornSecondary << 1 | s.headlights << 2)};
    Bytes b(sizeof w);
    std::memcpy(b.data(), &w, sizeof w);
    // extensions after the fixed part: [u8 tag][u8 length][bytes]; older peers stop at the fixed
    // part (they only check its size), newer ones skip tags they do not know
    if (s.track) { // tag 1: track graph position (u32 edge, i8 dir, f64 k, f64 x)
        u8 ext[2 + 4 + 1 + 8 + 8];
        ext[0] = 1, ext[1] = u8(sizeof ext - 2);
        const i8 dir = s.track->dir < 0 ? -1 : 1;
        std::memcpy(ext + 2, &s.track->edge, 4);
        std::memcpy(ext + 6, &dir, 1);
        std::memcpy(ext + 7, &s.track->k, 8);
        std::memcpy(ext + 15, &s.track->x, 8);
        b.insert(b.end(), ext, ext + sizeof ext);
    }
    if (s.world) { // tag 2: compiled world position (u32 edge, u8 backward, f64 offset, f64 x)
        u8 ext[2 + 4 + 1 + 8 + 8];
        ext[0] = 2, ext[1] = u8(sizeof ext - 2);
        const u8 back = s.world->backward ? 1 : 0;
        std::memcpy(ext + 2, &s.world->edge, 4);
        std::memcpy(ext + 6, &back, 1);
        std::memcpy(ext + 7, &s.world->offset, 8);
        std::memcpy(ext + 15, &s.world->x, 8);
        b.insert(b.end(), ext, ext + sizeof ext);
    }
    return b;
}

bool decodeTrainState(std::span<const u8> d, u32& player, RemoteTrainState& s) {
    WireState w;
    if (d.size() < sizeof w || d[0] != u8(DatagramKind::TrainState)) return false;
    std::memcpy(&w, d.data(), sizeof w);
    if (!std::isfinite(w.front) || !std::isfinite(w.speed) || !std::isfinite(w.acceleration)) return false;
    player = w.player;
    s = {w.tick, w.front, w.speed, w.acceleration, w.reverser, w.power, w.brake, w.leftDoors / 255.0, w.rightDoors / 255.0,
         (w.flags & 1) != 0, (w.flags & 2) != 0, (w.flags & 4) != 0, std::nullopt};
    for (std::size_t at = sizeof w; at + 2 <= d.size();) {
        const u8 tag = d[at], len = d[at + 1];
        if (at + 2 + len > d.size()) return false; // truncated
        const u8* v = d.data() + at + 2;
        if (tag == 1 && len >= 21) {
            RemoteTrainState::Track t;
            i8 dir = 1;
            std::memcpy(&t.edge, v, 4);
            std::memcpy(&dir, v + 4, 1);
            std::memcpy(&t.k, v + 5, 8);
            std::memcpy(&t.x, v + 13, 8);
            t.dir = dir < 0 ? -1 : 1;
            if (!std::isfinite(t.k) || !std::isfinite(t.x)) return false;
            s.track = t;
        } else if (tag == 2 && len >= 21) {
            RemoteTrainState::World w;
            u8 back = 0;
            std::memcpy(&w.edge, v, 4);
            std::memcpy(&back, v + 4, 1);
            std::memcpy(&w.offset, v + 5, 8);
            std::memcpy(&w.x, v + 13, 8);
            w.backward = back != 0;
            if (!std::isfinite(w.offset) || !std::isfinite(w.x) || w.offset < 0.0) return false;
            s.world = w;
        }
        at += 2 + std::size_t(len);
    }
    return true;
}

bool plausible(const RemoteTrainState& prev, const RemoteTrainState& next, const StateCheck& l) {
    if (std::abs(next.speed) > l.maxSpeed || std::abs(next.acceleration) > l.maxAcceleration) return false;
    if (next.tick <= prev.tick) return false;
    const double dt = double(next.tick - prev.tick) * Simulation::kStep;
    const double vmax = std::max(std::abs(prev.speed), std::abs(next.speed)) + l.maxAcceleration * dt;
    // distance travelled: in the sender's own (continuous) train coordinate when both carry it,
    // else in rail 0's track positions (which jump where a train comes back from another line)
    const double moved = prev.world && next.world ? next.world->x - prev.world->x : prev.track && next.track ? next.track->x - prev.track->x : next.front - prev.front;
    if (std::abs(moved) > vmax * dt + l.positionSlack) return false; // teleport
    if (std::abs(next.speed - prev.speed) > l.maxAcceleration * dt + 0.5) return false;
    return true;
}

u64 fileHash(const std::filesystem::path& file) {
    const auto read = readBinaryFile(file);
    if (!read) return 0;
    const std::string& b = *read;
    return contentHash({reinterpret_cast<const u8*>(b.data()), b.size()});
}

u64 contentHash(std::span<const u8> data, u64 h) {
    for (u8 c : data) h = (h ^ c) * 1099511628211ull;
    return h;
}

} // namespace ots::net

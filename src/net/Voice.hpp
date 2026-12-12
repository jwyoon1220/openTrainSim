#pragma once
// Radio voice between players (push-to-talk): 16 kHz mono, 20 ms Opus frames (16 kbit/s) in QUIC
// datagrams. The receiver keeps a small jitter buffer per speaker, conceals lost frames, and
// plays the result through a streaming radio filter (band 300–3400 Hz, saturation, key-up and
// squelch tail).
#include "phx/core/Types.hpp"

#include <cstdint>
#include <deque>
#include <atomic>
#include <map>
#include <mutex>
#include <memory>
#include <span>
#include <vector>

struct OpusEncoder;
struct OpusDecoder;

namespace ots::net {

using namespace phx;
inline constexpr int kVoiceRate = 16000, kVoiceFrame = 320; // 20 ms

class VoiceEncoder {
public:
    VoiceEncoder();
    ~VoiceEncoder();
    // Appends captured samples; returns the finished datagrams ([kind][player][seq][last][opus]).
    std::vector<std::vector<u8>> push(std::span<const float> samples, u32 player);
    // PTT released: the rest (padded) with the end-of-transmission flag.
    std::vector<std::vector<u8>> finish(u32 player);

private:
    OpusEncoder* enc_ = nullptr;
    std::vector<float> pending_;
    u16 seq_ = 0;
    std::vector<u8> packet(std::span<const float> frame, u32 player, bool last);
};

struct VoicePacket {
    u32 player = 0;
    u16 seq = 0;
    bool last = false;
    std::span<const u8> opus;
};
bool parseVoice(std::span<const u8> datagram, VoicePacket& out);
// The same datagram with the sender replaced (the server never relays a claimed identity).
std::vector<u8> withSender(std::span<const u8> datagram, u32 player);

// Receiver: decoded, filtered radio audio at kVoiceRate, mixed over all speakers. receive() comes
// from the game thread (the session), read() from the audio thread: they lock.
class VoiceMixer {
public:
    VoiceMixer();
    ~VoiceMixer();
    VoiceMixer(const VoiceMixer&) = delete;
    VoiceMixer& operator=(const VoiceMixer&) = delete;
    void receive(std::span<const u8> datagram);
    // Fills `out` (call from the audio stream). Silence when nobody talks.
    void read(std::span<std::int16_t> out);
    [[nodiscard]] bool talking() const;
    [[nodiscard]] u32 lastSpeaker() const { return lastSpeaker_; }

private:
    struct Speaker;
    mutable std::mutex mutex_;
    std::map<u32, std::unique_ptr<Speaker>> speakers_;
    std::atomic<u32> lastSpeaker_{0};
};

} // namespace ots::net

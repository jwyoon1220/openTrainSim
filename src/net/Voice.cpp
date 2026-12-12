#include "net/Voice.hpp"

#include <opus.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <optional>
#include <random>

namespace ots::net {

namespace {
constexpr u8 kVoiceKind = 2; // DatagramKind::Voice
constexpr std::size_t kHeader = 1 + 4 + 2 + 1;

struct Biquad {
    double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0, z1 = 0, z2 = 0;
    static Biquad make(bool hp, double f, double rate) {
        const double w = 2.0 * 3.14159265358979 * f / rate, c = std::cos(w), al = std::sin(w) / (2.0 * 0.7071), a0 = 1.0 + al;
        Biquad b;
        if (hp) b.b0 = (1 + c) / 2 / a0, b.b1 = -(1 + c) / a0, b.b2 = (1 + c) / 2 / a0;
        else b.b0 = (1 - c) / 2 / a0, b.b1 = (1 - c) / a0, b.b2 = (1 - c) / 2 / a0;
        b.a1 = -2 * c / a0, b.a2 = (1 - al) / a0;
        return b;
    }
    double operator()(double x) {
        const double y = b0 * x + z1;
        z1 = b1 * x - a1 * y + z2;
        z2 = b2 * x - a2 * y;
        return y;
    }
};
} // namespace

VoiceEncoder::VoiceEncoder() {
    int err = 0;
    enc_ = opus_encoder_create(kVoiceRate, 1, OPUS_APPLICATION_VOIP, &err);
    if (enc_) {
        opus_encoder_ctl(enc_, OPUS_SET_BITRATE(16000));
        opus_encoder_ctl(enc_, OPUS_SET_INBAND_FEC(1));
        opus_encoder_ctl(enc_, OPUS_SET_PACKET_LOSS_PERC(10));
    }
}
VoiceEncoder::~VoiceEncoder() {
    if (enc_) opus_encoder_destroy(enc_);
}

std::vector<u8> VoiceEncoder::packet(std::span<const float> frame, u32 player, bool last) {
    std::vector<u8> d(kHeader + 400);
    d[0] = kVoiceKind;
    std::memcpy(d.data() + 1, &player, 4);
    const u16 seq = seq_++;
    std::memcpy(d.data() + 5, &seq, 2);
    d[7] = last;
    const int n = enc_ ? opus_encode_float(enc_, frame.data(), kVoiceFrame, d.data() + kHeader, 400) : -1;
    d.resize(kHeader + std::size_t(std::max(n, 0)));
    return d;
}

std::vector<std::vector<u8>> VoiceEncoder::push(std::span<const float> s, u32 player) {
    pending_.insert(pending_.end(), s.begin(), s.end());
    std::vector<std::vector<u8>> out;
    std::size_t i = 0;
    for (; i + kVoiceFrame <= pending_.size(); i += kVoiceFrame) out.push_back(packet({pending_.data() + i, std::size_t(kVoiceFrame)}, player, false));
    pending_.erase(pending_.begin(), pending_.begin() + std::ptrdiff_t(i));
    return out;
}

std::vector<std::vector<u8>> VoiceEncoder::finish(u32 player) {
    pending_.resize(kVoiceFrame, 0.0f);
    std::vector<std::vector<u8>> out{packet(pending_, player, true)};
    pending_.clear();
    return out;
}

bool parseVoice(std::span<const u8> d, VoicePacket& out) {
    if (d.size() < kHeader || d[0] != kVoiceKind) return false;
    std::memcpy(&out.player, d.data() + 1, 4);
    std::memcpy(&out.seq, d.data() + 5, 2);
    out.last = d[7] != 0;
    out.opus = d.subspan(kHeader);
    return true;
}

std::vector<u8> withSender(std::span<const u8> d, u32 player) {
    std::vector<u8> out(d.begin(), d.end());
    if (out.size() >= kHeader) std::memcpy(out.data() + 1, &player, 4);
    return out;
}

// ---- receiver ----------------------------------------------------------------------------

struct VoiceMixer::Speaker {
    OpusDecoder* dec = nullptr;
    std::map<u16, std::vector<u8>> jitter; // by sequence (wraps: compared as offsets)
    std::optional<u16> next;
    std::deque<float> pcm;                 // decoded, filtered
    bool started = false, ending = false;
    int tail = 0;                          // squelch tail samples left
    Biquad h1 = Biquad::make(true, 300, kVoiceRate), h2 = Biquad::make(true, 300, kVoiceRate);
    Biquad l1 = Biquad::make(false, 3400, kVoiceRate), l2 = Biquad::make(false, 3400, kVoiceRate);
    std::mt19937 rng{7};
    ~Speaker() {
        if (dec) opus_decoder_destroy(dec);
    }
    float filter(double x) {
        const double y = l2(l1(h2(h1(x))));
        return float(std::tanh(y * 2.6) / std::tanh(2.6) * 0.8);
    }
    void noise(int n, double amp) {
        std::normal_distribution<double> g(0.0, 1.0);
        for (int i = 0; i < n; ++i) pcm.push_back(filter(g(rng) * amp * (1.0 - double(i) / n)));
    }
    void decode(const std::vector<u8>* data) {
        float out[kVoiceFrame * 3];
        const int n = opus_decode_float(dec, data ? data->data() : nullptr, data ? opus_int32(data->size()) : 0, out, kVoiceFrame, 0);
        std::normal_distribution<double> g(0.0, 1.0);
        for (int i = 0; i < n; ++i) pcm.push_back(filter(out[i] * 1.6 + g(rng) * 0.01));
    }
};

VoiceMixer::VoiceMixer() = default;
VoiceMixer::~VoiceMixer() = default;

void VoiceMixer::receive(std::span<const u8> d) {
    std::lock_guard lock(mutex_);
    VoicePacket p;
    if (!parseVoice(d, p)) return;
    auto& sp = speakers_[p.player];
    if (!sp) {
        sp = std::make_unique<Speaker>();
        int err = 0;
        sp->dec = opus_decoder_create(kVoiceRate, 1, &err);
    }
    if (!sp->dec) return;
    lastSpeaker_ = p.player;
    if (!sp->started) { // key-up: carrier noise
        sp->started = true, sp->ending = false, sp->next = p.seq;
        sp->noise(kVoiceRate * 8 / 100, 0.05);
    }
    if (std::int16_t(p.seq - *sp->next) < 0) return; // late
    sp->jitter[p.seq].assign(p.opus.begin(), p.opus.end());
    if (p.last) sp->ending = true;
    // decode in order once 2 frames (40 ms) are buffered; a hole is concealed
    while (!sp->jitter.empty() && (sp->jitter.size() >= 2 || sp->ending)) {
        const auto it = sp->jitter.find(*sp->next);
        if (it != sp->jitter.end()) sp->decode(&it->second), sp->jitter.erase(it);
        else sp->decode(nullptr);
        ++*sp->next;
        if (sp->jitter.size() > 25) sp->jitter.clear(); // half a second behind: drop
    }
    if (sp->ending && sp->jitter.empty()) {
        sp->noise(kVoiceRate * 22 / 100, 0.25); // squelch tail
        sp->started = false;
    }
}

void VoiceMixer::read(std::span<std::int16_t> out) {
    std::lock_guard lock(mutex_);
    for (std::int16_t& o : out) {
        float mix = 0;
        for (auto& [id, sp] : speakers_)
            if (!sp->pcm.empty()) mix += sp->pcm.front(), sp->pcm.pop_front();
        o = std::int16_t(std::clamp(mix, -1.0f, 1.0f) * 32767.0f);
    }
}

bool VoiceMixer::talking() const {
    std::lock_guard lock(mutex_);
    return std::ranges::any_of(speakers_, [](const auto& kv) { return kv.second->started || !kv.second->pcm.empty(); });
}

} // namespace ots::net

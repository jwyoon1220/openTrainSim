#include "audio/Mic.hpp"

#include <AL/al.h>
#include <AL/alc.h>

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace ots {

Mic::~Mic() {
    if (device_) {
        alcCaptureStop(static_cast<ALCdevice*>(device_));
        alcCaptureCloseDevice(static_cast<ALCdevice*>(device_));
    }
}

std::unique_ptr<Mic> Mic::open(int rate) {
    ALCdevice* d = alcCaptureOpenDevice(nullptr, ALCuint(rate), AL_FORMAT_MONO16, rate); // 1 s ring
    if (!d) return nullptr;
    std::unique_ptr<Mic> m(new Mic());
    m->device_ = d;
    m->rate_ = rate;
    if (const ALCchar* n = alcGetString(d, ALC_CAPTURE_DEVICE_SPECIFIER)) m->name_ = n;
    return m;
}

std::vector<float> Mic::takeNew() {
    std::vector<float> out(buffer_.begin() + std::ptrdiff_t(std::min(taken_, buffer_.size())), buffer_.end());
    taken_ = buffer_.size();
    return out;
}

void Mic::start() {
    if (recording_) return;
    buffer_.clear();
    taken_ = 0;
    alcCaptureStart(static_cast<ALCdevice*>(device_));
    recording_ = true;
}

void Mic::update() {
    if (!recording_) return;
    auto* d = static_cast<ALCdevice*>(device_);
    ALCint n = 0;
    alcGetIntegerv(d, ALC_CAPTURE_SAMPLES, 1, &n);
    if (n <= 0) return;
    capture_.resize(static_cast<std::size_t>(n));
    alcCaptureSamples(d, capture_.data(), n); // always drained, so the device's ring never overflows
    float peak = 0;
    const bool full = buffer_.size() >= std::size_t(rate_) * 30; // 30 s at most: the rest is dropped,
    for (std::int16_t v : capture_) {                             // but recording() stays true until PTT up
        const float x = v / 32768.0f;
        if (!full) buffer_.push_back(x);
        peak = std::max(peak, std::abs(x));
    }
    level_ = std::max(peak, level_ * 0.9f);
}

std::vector<float> Mic::stop() {
    update();
    alcCaptureStop(static_cast<ALCdevice*>(device_));
    recording_ = false;
    level_ = 0;
    return std::move(buffer_);
}

} // namespace ots

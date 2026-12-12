#include "phx/audio/AudioSystem.hpp"

#include "phx/core/Log.hpp"
#include "phx/core/WAV.hpp"

#include <AL/al.h>
#include <AL/alc.h>
#include <AL/efx.h>
#include <AL/efx-presets.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <format>

namespace phx {

namespace {
// openBVE distance model; `rel` gets the position in listener space (OpenAL: -z forward).
double anchoredGain(const SoundAnchor& at, double radius, double volume, const AudioListener& l, std::span<const AudioFrame> frames,
                    glm::vec3& rel) {
    glm::dvec3 p = at.offset;
    if (at.frame >= 0 && std::size_t(at.frame) < frames.size()) {
        const AudioFrame& c = frames[std::size_t(at.frame)];
        p = c.position + c.X * at.offset.x + c.Y * at.offset.y + c.Z * at.offset.z;
    }
    const glm::dvec3 d = p - l.position;
    const double dist = glm::length(d);
    double r = radius;
    if (l.insideFrame >= 0 && at.frame != l.insideFrame) r *= 0.5;
    const double g = dist < 2.0 * r ? 1.0 - dist * dist * (4.0 * r - dist) / (16.0 * r * r * r) : r / dist;
    rel = glm::vec3(float(glm::dot(d, l.right)), float(glm::dot(d, l.up)), float(-glm::dot(d, l.forward)));
    return std::max(0.0, g * volume);
}
} // namespace

// ---------------------------------------------------------------- acoustics (EFX)
struct AudioSystem::Efx {
    LPALGENEFFECTS genEffects = nullptr;
    LPALDELETEEFFECTS deleteEffects = nullptr;
    LPALEFFECTI effecti = nullptr;
    LPALEFFECTF effectf = nullptr;
    LPALEFFECTFV effectfv = nullptr;
    LPALGENAUXILIARYEFFECTSLOTS genSlots = nullptr;
    LPALDELETEAUXILIARYEFFECTSLOTS deleteSlots = nullptr;
    LPALAUXILIARYEFFECTSLOTI sloti = nullptr;
    LPALAUXILIARYEFFECTSLOTF slotf = nullptr;
    LPALGENFILTERS genFilters = nullptr;
    LPALDELETEFILTERS deleteFilters = nullptr;
    LPALFILTERI filteri = nullptr;
    LPALFILTERF filterf = nullptr;
    ALuint effect = 0, slot = 0;
    ALuint muffled = 0;   // direct path of outside sounds in a closed cab
    ALuint dimSend = 0;   // reverb send of the cab's own sounds
    bool eax = false;     // EAX reverb (else the standard one)
    EFXEAXREVERBPROPERTIES now{}, target{};
    bool dirty = true;
};

namespace {
// Each space's reverb (OpenAL Soft's EFX presets, a little tuned for railways).
EFXEAXREVERBPROPERTIES spacePreset(AcousticSpace s) {
    switch (s) {
    case AcousticSpace::Tunnel: { // a long concrete tube: dense, long, dark echoes
        EFXEAXREVERBPROPERTIES p = EFX_REVERB_PRESET_DRIVING_TUNNEL;
        p.flGain = 0.5f;
        return p;
    }
    case AcousticSpace::Station: {
        EFXEAXREVERBPROPERTIES p = EFX_REVERB_PRESET_CITY_SUBWAY;
        p.flGain = 0.32f;
        return p;
    }
    case AcousticSpace::Cutting: {
        EFXEAXREVERBPROPERTIES p = EFX_REVERB_PRESET_OUTDOORS_VALLEY;
        p.flGain = 0.25f;
        return p;
    }
    default: {
        EFXEAXREVERBPROPERTIES p = EFX_REVERB_PRESET_OUTDOORS_ROLLINGPLAINS;
        p.flGain = 0.06f;
        return p;
    }
    }
}
template <class F>
F proc(const char* name) { return reinterpret_cast<F>(alGetProcAddress(name)); }
} // namespace

void AudioSystem::initEffects() {
    auto* dev = static_cast<ALCdevice*>(device_);
    if (!alcIsExtensionPresent(dev, "ALC_EXT_EFX")) {
        log::info("audio: no EFX (reverb, cab filter off)");
        return;
    }
    auto e = std::make_unique<Efx>();
    e->genEffects = proc<LPALGENEFFECTS>("alGenEffects");
    e->deleteEffects = proc<LPALDELETEEFFECTS>("alDeleteEffects");
    e->effecti = proc<LPALEFFECTI>("alEffecti");
    e->effectf = proc<LPALEFFECTF>("alEffectf");
    e->effectfv = proc<LPALEFFECTFV>("alEffectfv");
    e->genSlots = proc<LPALGENAUXILIARYEFFECTSLOTS>("alGenAuxiliaryEffectSlots");
    e->deleteSlots = proc<LPALDELETEAUXILIARYEFFECTSLOTS>("alDeleteAuxiliaryEffectSlots");
    e->sloti = proc<LPALAUXILIARYEFFECTSLOTI>("alAuxiliaryEffectSloti");
    e->slotf = proc<LPALAUXILIARYEFFECTSLOTF>("alAuxiliaryEffectSlotf");
    e->genFilters = proc<LPALGENFILTERS>("alGenFilters");
    e->deleteFilters = proc<LPALDELETEFILTERS>("alDeleteFilters");
    e->filteri = proc<LPALFILTERI>("alFilteri");
    e->filterf = proc<LPALFILTERF>("alFilterf");
    if (!e->genEffects || !e->effecti || !e->genSlots || !e->sloti || !e->genFilters || !e->filteri || !e->filterf) return;
    alGetError();
    e->genEffects(1, &e->effect);
    e->genSlots(1, &e->slot);
    if (alGetError() != AL_NO_ERROR) return;
    e->effecti(e->effect, AL_EFFECT_TYPE, AL_EFFECT_EAXREVERB);
    e->eax = alGetError() == AL_NO_ERROR;
    if (!e->eax) e->effecti(e->effect, AL_EFFECT_TYPE, AL_EFFECT_REVERB);
    e->genFilters(1, &e->muffled);
    e->filteri(e->muffled, AL_FILTER_TYPE, AL_FILTER_LOWPASS);
    e->filterf(e->muffled, AL_LOWPASS_GAIN, 1.0f);
    e->filterf(e->muffled, AL_LOWPASS_GAINHF, cabMuffle.load());
    e->genFilters(1, &e->dimSend);
    e->filteri(e->dimSend, AL_FILTER_TYPE, AL_FILTER_LOWPASS);
    e->filterf(e->dimSend, AL_LOWPASS_GAIN, 0.25f);
    e->filterf(e->dimSend, AL_LOWPASS_GAINHF, 0.5f);
    e->now = e->target = spacePreset(AcousticSpace::Open);
    efx_ = std::move(e);
    updateEffects(0.0);
    log::info("audio: EFX {} reverb", efx_->eax ? "EAX" : "standard");
}

void AudioSystem::setEnvironment(AcousticSpace space) {
    std::lock_guard lock(mutex_);
    if (space == space_) return;
    space_ = space;
    if (efx_) efx_->target = spacePreset(space), efx_->dirty = true;
}

void AudioSystem::updateEffects(double dt) {
    Efx& e = *efx_;
    if (!e.dirty) return;
    // every field moves towards the target's (about a second; the walls of a portal close in
    // quickly at speed but the ear notices a jump)
    const float k = dt <= 0.0 ? 1.0f : float(std::min(1.0, dt * 2.5));
    auto* a = reinterpret_cast<float*>(&e.now);
    const auto* b = reinterpret_cast<const float*>(&e.target);
    constexpr std::size_t kFloats = sizeof(EFXEAXREVERBPROPERTIES) / sizeof(float);
    float change = 0.0f;
    for (std::size_t i = 0; i < kFloats; ++i) {
        const float d = b[i] - a[i];
        a[i] += k * d;
        change = std::max(change, std::abs(d));
    }
    e.now.iDecayHFLimit = e.target.iDecayHFLimit;
    if (change < 1e-4f) e.now = e.target, e.dirty = false;
    const EFXEAXREVERBPROPERTIES& p = e.now;
    if (e.eax) {
        e.effectf(e.effect, AL_EAXREVERB_DENSITY, p.flDensity);
        e.effectf(e.effect, AL_EAXREVERB_DIFFUSION, p.flDiffusion);
        e.effectf(e.effect, AL_EAXREVERB_GAIN, p.flGain);
        e.effectf(e.effect, AL_EAXREVERB_GAINHF, p.flGainHF);
        e.effectf(e.effect, AL_EAXREVERB_GAINLF, p.flGainLF);
        e.effectf(e.effect, AL_EAXREVERB_DECAY_TIME, p.flDecayTime);
        e.effectf(e.effect, AL_EAXREVERB_DECAY_HFRATIO, p.flDecayHFRatio);
        e.effectf(e.effect, AL_EAXREVERB_DECAY_LFRATIO, p.flDecayLFRatio);
        e.effectf(e.effect, AL_EAXREVERB_REFLECTIONS_GAIN, p.flReflectionsGain);
        e.effectf(e.effect, AL_EAXREVERB_REFLECTIONS_DELAY, p.flReflectionsDelay);
        e.effectfv(e.effect, AL_EAXREVERB_REFLECTIONS_PAN, p.flReflectionsPan);
        e.effectf(e.effect, AL_EAXREVERB_LATE_REVERB_GAIN, p.flLateReverbGain);
        e.effectf(e.effect, AL_EAXREVERB_LATE_REVERB_DELAY, p.flLateReverbDelay);
        e.effectfv(e.effect, AL_EAXREVERB_LATE_REVERB_PAN, p.flLateReverbPan);
        e.effectf(e.effect, AL_EAXREVERB_ECHO_TIME, p.flEchoTime);
        e.effectf(e.effect, AL_EAXREVERB_ECHO_DEPTH, p.flEchoDepth);
        e.effectf(e.effect, AL_EAXREVERB_MODULATION_TIME, p.flModulationTime);
        e.effectf(e.effect, AL_EAXREVERB_MODULATION_DEPTH, p.flModulationDepth);
        e.effectf(e.effect, AL_EAXREVERB_AIR_ABSORPTION_GAINHF, p.flAirAbsorptionGainHF);
        e.effectf(e.effect, AL_EAXREVERB_HFREFERENCE, p.flHFReference);
        e.effectf(e.effect, AL_EAXREVERB_LFREFERENCE, p.flLFReference);
        e.effectf(e.effect, AL_EAXREVERB_ROOM_ROLLOFF_FACTOR, p.flRoomRolloffFactor);
        e.effecti(e.effect, AL_EAXREVERB_DECAY_HFLIMIT, p.iDecayHFLimit);
    } else {
        e.effectf(e.effect, AL_REVERB_DENSITY, p.flDensity);
        e.effectf(e.effect, AL_REVERB_DIFFUSION, p.flDiffusion);
        e.effectf(e.effect, AL_REVERB_GAIN, p.flGain);
        e.effectf(e.effect, AL_REVERB_GAINHF, p.flGainHF);
        e.effectf(e.effect, AL_REVERB_DECAY_TIME, p.flDecayTime);
        e.effectf(e.effect, AL_REVERB_DECAY_HFRATIO, p.flDecayHFRatio);
        e.effectf(e.effect, AL_REVERB_REFLECTIONS_GAIN, p.flReflectionsGain);
        e.effectf(e.effect, AL_REVERB_REFLECTIONS_DELAY, p.flReflectionsDelay);
        e.effectf(e.effect, AL_REVERB_LATE_REVERB_GAIN, p.flLateReverbGain);
        e.effectf(e.effect, AL_REVERB_LATE_REVERB_DELAY, p.flLateReverbDelay);
        e.effectf(e.effect, AL_REVERB_AIR_ABSORPTION_GAINHF, p.flAirAbsorptionGainHF);
        e.effectf(e.effect, AL_REVERB_ROOM_ROLLOFF_FACTOR, p.flRoomRolloffFactor);
        e.effecti(e.effect, AL_REVERB_DECAY_HFLIMIT, p.iDecayHFLimit);
    }
    e.sloti(e.slot, AL_EFFECTSLOT_EFFECT, ALint(e.effect)); // (re)loads the changed effect
}

void AudioSystem::route(unsigned source, bool insideListenerFrame, bool listenerInside) {
    if (!efx_) return;
    const Efx& e = *efx_;
    const bool muffle = listenerInside && !insideListenerFrame;
    alSourcei(source, AL_DIRECT_FILTER, ALint(muffle ? e.muffled : AL_FILTER_NULL));
    alSource3i(source, AL_AUXILIARY_SEND_FILTER, ALint(e.slot), 0, ALint(insideListenerFrame ? e.dimSend : AL_FILTER_NULL));
}

// The Doppler factor c / (c + dr/dt), dr/dt the rate the source's distance grows; smoothed, and
// a jump (the camera switched, a teleport) only resets it.
double AudioSystem::dopplerShift(double& lastDistance, double& shift, double distance, double dt) const {
    constexpr double c = 343.0;
    double target = 1.0;
    if (const float dop = doppler.load(); dop > 0.0f && lastDistance >= 0.0 && dt > 1e-4) {
        const double rate = (distance - lastDistance) / dt;
        if (std::abs(rate) < 200.0) target = c / (c + double(dop) * rate);
    }
    lastDistance = distance;
    shift += (target - shift) * std::min(1.0, dt * 10.0);
    return shift;
}

AudioSystem::AudioSystem() = default;

AudioSystem::~AudioSystem() {
    quit_ = true;
    if (thread_.joinable()) thread_.join();
    if (!context_) return;
    for (Stream& st : streams_) destroy(st);
    for (unsigned v : voices_) {
        alSourceStop(v);
        alDeleteSources(1, &v);
    }
    for (Buffer& b : buffers_)
        if (b.al) alDeleteBuffers(1, &b.al);
    if (efx_) {
        efx_->deleteSlots(1, &efx_->slot);
        efx_->deleteEffects(1, &efx_->effect);
        efx_->deleteFilters(1, &efx_->muffled);
        efx_->deleteFilters(1, &efx_->dimSend);
        efx_.reset();
    }
    alcMakeContextCurrent(nullptr);
    alcDestroyContext(static_cast<ALCcontext*>(context_));
    alcCloseDevice(static_cast<ALCdevice*>(device_));
}

bool AudioSystem::init(int voices) {
#if defined(__linux__)
    // OpenAL Soft's PipeWire and PulseAudio streams take the application's name from these (an
    // explicit one in the environment wins)
    if (!applicationName.empty()) {
        setenv("PIPEWIRE_PROPS", std::format("{{ application.name = \"{}\" }}", applicationName).c_str(), 0);
        setenv("PULSE_PROP", std::format("application.name='{}'", applicationName).c_str(), 0);
    }
#endif
    ALCdevice* dev = alcOpenDevice(nullptr);
    if (!dev) {
        log::warn("audio: no output device, sound disabled");
        return false;
    }
    const ALCint attrs[] = {ALC_MAX_AUXILIARY_SENDS, 1, 0};
    ALCcontext* ctx = alcCreateContext(dev, alcIsExtensionPresent(dev, "ALC_EXT_EFX") ? attrs : nullptr);
    if (!ctx || !alcMakeContextCurrent(ctx)) {
        if (ctx) alcDestroyContext(ctx);
        alcCloseDevice(dev);
        log::warn("audio: cannot create an OpenAL context, sound disabled");
        return false;
    }
    device_ = dev, context_ = ctx;
    alDistanceModel(AL_NONE); // attenuation is computed here (openBVE model)
    alListener3f(AL_POSITION, 0, 0, 0);
    const ALfloat ori[6] = {0, 0, -1, 0, 1, 0};
    alListenerfv(AL_ORIENTATION, ori);
    for (int i = 0; i < voices; ++i) {
        ALuint s = 0;
        alGenSources(1, &s);
        if (alGetError() != AL_NO_ERROR) break;
        alSourcei(s, AL_SOURCE_RELATIVE, AL_TRUE);
        alSourcef(s, AL_MAX_GAIN, 8.0f);
        voices_.push_back(s);
    }
    voiceOwner_.assign(voices_.size(), 0);
    initEffects();
    const char* name = alcGetString(dev, ALC_DEVICE_SPECIFIER);
    log::info("audio: OpenAL {} ({} voices)", name ? name : "?", voices_.size());
    thread_ = std::thread([this] { run(); });
    return true;
}

// The audio thread: the per-frame work about 200 times a second, from the latest listener and
// frames, whatever the game's frame rate (streams are refilled as their buffers drain).
void AudioSystem::run() {
    if (onThreadStart) onThreadStart();
    auto last = std::chrono::steady_clock::now();
    while (!quit_) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        const auto now = std::chrono::steady_clock::now();
        const double dt = std::min(0.1, std::chrono::duration<double>(now - last).count());
        last = now;
        std::lock_guard lock(mutex_);
        if (placed_) step(dt);
    }
}

SoundBufferId AudioSystem::load(const std::filesystem::path& file) {
    std::lock_guard lock(mutex_);
    if (!context_ || file.empty()) return -1;
    const std::string key = file.string();
    if (auto it = byPath_.find(key); it != byPath_.end()) return it->second;
    PCMMono16 pcm;
    std::string err;
    SoundBufferId id = -1;
    if (!loadWav(file, pcm, err) || pcm.samples.empty() || pcm.sampleRate <= 0) {
        log::warn("audio: {}: {}", file.string(), err.empty() ? "no samples" : err);
    } else {
        Buffer b;
        alGenBuffers(1, &b.al);
        alBufferData(b.al, AL_FORMAT_MONO16, pcm.samples.data(), ALsizei(pcm.samples.size() * sizeof(int16_t)), pcm.sampleRate);
        if (alGetError() == AL_NO_ERROR) {
            b.duration = pcm.duration();
            id = SoundBufferId(buffers_.size());
            buffers_.push_back(b);
        } else {
            alDeleteBuffers(1, &b.al);
        }
    }
    byPath_[key] = id;
    return id;
}

double AudioSystem::duration(SoundBufferId b) const {
    std::lock_guard lock(mutex_);
    return b >= 0 && std::size_t(b) < buffers_.size() ? buffers_[std::size_t(b)].duration : 0.0;
}

AudioSystem::Sound* AudioSystem::find(SoundId s) {
    if (!s) return nullptr;
    for (Sound& x : sounds_)
        if (x.id == s) return &x;
    return nullptr;
}
const AudioSystem::Sound* AudioSystem::find(SoundId s) const { return const_cast<AudioSystem*>(this)->find(s); }

SoundId AudioSystem::play(SoundBufferId buffer, const SoundAnchor& at, double radius, double pitch, double volume, bool looped) {
    std::lock_guard lock(mutex_);
    if (!context_ || buffer < 0 || std::size_t(buffer) >= buffers_.size()) return 0;
    Sound s;
    s.id = nextId_++;
    if (!nextId_) nextId_ = 1;
    s.buffer = buffer, s.at = at, s.radius = radius, s.pitch = pitch, s.volume = volume, s.looped = looped;
    sounds_.push_back(s);
    return s.id;
}

void AudioSystem::set(SoundId id, double pitch, double volume) {
    std::lock_guard lock(mutex_);
    if (Sound* s = find(id)) s->pitch = pitch, s->volume = volume;
}
void AudioSystem::setVolume(SoundId id, double volume) {
    std::lock_guard lock(mutex_);
    if (Sound* s = find(id)) s->volume = volume;
    else if (Stream* st = findStream(id)) st->volume = volume;
}
void AudioSystem::setAnchor(SoundId id, const SoundAnchor& at) {
    std::lock_guard lock(mutex_);
    if (Sound* s = find(id)) s->at = at;
    else if (Stream* st = findStream(id)) st->at = at;
}
void AudioSystem::stop(SoundId id) {
    std::lock_guard lock(mutex_);
    if (Sound* s = find(id)) s->stopped = true;
    else if (Stream* st = findStream(id)) st->stopped = true;
}
bool AudioSystem::playing(SoundId id) const {
    std::lock_guard lock(mutex_);
    if (const Sound* s = find(id)) return !s->stopped;
    for (const Stream& st : streams_)
        if (st.id == id) return !st.stopped;
    return false;
}
void AudioSystem::stopAll() {
    std::lock_guard lock(mutex_);
    for (Sound& s : sounds_) s.stopped = true;
    for (Stream& st : streams_) st.stopped = true;
}

AudioSystem::Stream* AudioSystem::findStream(SoundId id) {
    if (!id) return nullptr;
    for (Stream& st : streams_)
        if (st.id == id) return &st;
    return nullptr;
}

SoundId AudioSystem::playStream(int sampleRate, StreamFill fill, const SoundAnchor& at, double radius, double volume, double latency) {
    std::lock_guard lock(mutex_);
    if (!context_ || !fill || sampleRate <= 0) return 0;
    Stream st;
    alGenSources(1, &st.source);
    if (alGetError() != AL_NO_ERROR) return 0;
    alSourcei(st.source, AL_SOURCE_RELATIVE, AL_TRUE);
    alSourcef(st.source, AL_MAX_GAIN, 8.0f);
    alSourcef(st.source, AL_GAIN, 0.0f);
    // 4 buffers covering `latency`: refilled once a buffer has been played
    constexpr int kBuffers = 4;
    const int perBuffer = std::max(256, int(std::lround(std::clamp(latency, 0.02, 1.0) * sampleRate / kBuffers)));
    st.buffers.resize(kBuffers);
    alGenBuffers(kBuffers, st.buffers.data());
    st.scratch.resize(std::size_t(perBuffer));
    st.sampleRate = sampleRate, st.fill = std::move(fill), st.at = at, st.radius = radius, st.volume = volume;
    st.id = nextId_++;
    if (!nextId_) nextId_ = 1;
    for (ALuint b : st.buffers) {
        st.fill(st.scratch);
        alBufferData(b, AL_FORMAT_MONO16, st.scratch.data(), ALsizei(st.scratch.size() * sizeof(int16_t)), st.sampleRate);
    }
    alSourceQueueBuffers(st.source, ALsizei(st.buffers.size()), st.buffers.data());
    alSourcePlay(st.source);
    streams_.push_back(std::move(st));
    return streams_.back().id;
}

void AudioSystem::refill(Stream& st) {
    ALint done = 0;
    alGetSourcei(st.source, AL_BUFFERS_PROCESSED, &done);
    while (done-- > 0) {
        ALuint b = 0;
        alSourceUnqueueBuffers(st.source, 1, &b);
        st.fill(st.scratch);
        alBufferData(b, AL_FORMAT_MONO16, st.scratch.data(), ALsizei(st.scratch.size() * sizeof(int16_t)), st.sampleRate);
        alSourceQueueBuffers(st.source, 1, &b);
    }
    ALint state = 0;
    alGetSourcei(st.source, AL_SOURCE_STATE, &state);
    if (state != AL_PLAYING) alSourcePlay(st.source); // underrun (a long frame): resume
}

void AudioSystem::destroy(Stream& st) {
    alSourceStop(st.source);
    alSourcei(st.source, AL_BUFFER, 0);
    alDeleteSources(1, &st.source);
    alDeleteBuffers(ALsizei(st.buffers.size()), st.buffers.data());
    st.source = 0;
}

void AudioSystem::update(double, const AudioListener& listener, std::span<const AudioFrame> frames) {
    if (!context_) return;
    std::lock_guard lock(mutex_);
    listener_ = listener;
    frames_.assign(frames.begin(), frames.end());
    placed_ = true;
}

void AudioSystem::step(double dt) {
    const AudioListener& listener = listener_;
    const std::span<const AudioFrame> frames = frames_;
    // 1. advance cursors, drop finished sounds, compute gains
    std::vector<glm::vec3>& rel = rel_;
    rel.assign(sounds_.size(), glm::vec3(0.0f));
    for (std::size_t i = 0; i < sounds_.size(); ++i) {
        Sound& s = sounds_[i];
        const double len = buffers_[std::size_t(s.buffer)].duration;
        if (s.voice >= 0) { // the real source tells where it is
            ALint state = 0;
            alGetSourcei(voices_[std::size_t(s.voice)], AL_SOURCE_STATE, &state);
            if (state == AL_STOPPED && !s.looped) s.stopped = true;
            ALfloat off = 0;
            alGetSourcef(voices_[std::size_t(s.voice)], AL_SEC_OFFSET, &off);
            s.cursor = off;
        } else {
            s.cursor += dt * std::clamp(s.pitch, 0.01, 8.0);
            if (s.cursor >= len) {
                if (s.looped && len > 0) s.cursor = std::fmod(s.cursor, len);
                else s.stopped = true;
            }
        }
        s.gain = anchoredGain(s.at, s.radius, s.volume, listener, frames, rel[i]);
        dopplerShift(s.distance, s.shift, glm::length(glm::dvec3(rel[i])), dt);
    }
    if (efx_) updateEffects(dt);
    // release voices of stopped sounds, erase them
    for (std::size_t i = 0; i < sounds_.size();) {
        if (sounds_[i].stopped) {
            if (sounds_[i].voice >= 0) {
                alSourceStop(voices_[std::size_t(sounds_[i].voice)]);
                alSourcei(voices_[std::size_t(sounds_[i].voice)], AL_BUFFER, 0);
                voiceOwner_[std::size_t(sounds_[i].voice)] = 0;
            }
            sounds_[i] = sounds_.back();
            rel[i] = rel.back();
            sounds_.pop_back();
            rel.pop_back();
        } else {
            ++i;
        }
    }
    // 2. the loudest sounds get real voices
    std::vector<std::size_t>& order = order_;
    order.resize(sounds_.size());
    for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
    const std::size_t n = std::min(voices_.size(), order.size());
    std::partial_sort(order.begin(), order.begin() + std::ptrdiff_t(n), order.end(),
                      [&](std::size_t a, std::size_t b) { return sounds_[a].gain > sounds_[b].gain; });
    std::vector<char>& keep = keep_;
    keep.assign(sounds_.size(), 0);
    for (std::size_t k = 0; k < n; ++k)
        if (sounds_[order[k]].gain > 1e-4) keep[order[k]] = 1;
    for (std::size_t i = 0; i < sounds_.size(); ++i) { // demote
        Sound& s = sounds_[i];
        if (s.voice >= 0 && !keep[i]) {
            alSourceStop(voices_[std::size_t(s.voice)]);
            alSourcei(voices_[std::size_t(s.voice)], AL_BUFFER, 0);
            voiceOwner_[std::size_t(s.voice)] = 0;
            s.voice = -1;
        }
    }
    int audible = 0;
    const float master = muted ? 0.0f : masterVolume.load();
    // streams: own voices, always running
    for (std::size_t i = 0; i < streams_.size();) {
        Stream& st = streams_[i];
        if (st.stopped) {
            destroy(st);
            streams_[i] = std::move(streams_.back());
            streams_.pop_back();
            continue;
        }
        glm::vec3 r;
        const double g = anchoredGain(st.at, st.radius, st.volume, listener, frames, r);
        alSourcef(st.source, AL_GAIN, float(g) * master);
        alSource3f(st.source, AL_POSITION, r.x, r.y, r.z);
        const bool inside = listener.insideFrame >= 0 && st.at.frame == listener.insideFrame;
        alSourcef(st.source, AL_PITCH, float(inside ? 1.0 : dopplerShift(st.distance, st.shift, glm::length(glm::dvec3(r)), dt)));
        route(st.source, inside, listener.insideFrame >= 0);
        refill(st);
        if (g > 1e-4) ++audible;
        ++i;
    }
    for (std::size_t i = 0; i < sounds_.size(); ++i) {
        Sound& s = sounds_[i];
        if (!keep[i]) continue;
        ++audible;
        bool start = false;
        if (s.voice < 0) {
            for (std::size_t v = 0; v < voices_.size(); ++v)
                if (!voiceOwner_[v]) {
                    s.voice = int(v);
                    voiceOwner_[v] = s.id;
                    break;
                }
            if (s.voice < 0) continue;
            const ALuint src = voices_[std::size_t(s.voice)];
            alSourcei(src, AL_BUFFER, ALint(buffers_[std::size_t(s.buffer)].al));
            alSourcei(src, AL_LOOPING, s.looped ? AL_TRUE : AL_FALSE);
            alSourcef(src, AL_SEC_OFFSET, float(s.cursor));
            start = true;
        }
        const ALuint src = voices_[std::size_t(s.voice)];
        const bool inside = listener.insideFrame >= 0 && s.at.frame == listener.insideFrame;
        alSourcef(src, AL_GAIN, float(s.gain) * master);
        alSourcef(src, AL_PITCH, float(std::clamp(s.pitch * (inside ? 1.0 : s.shift), 0.01, 8.0)));
        route(src, inside, listener.insideFrame >= 0);
        alSource3f(src, AL_POSITION, rel[i].x, rel[i].y, rel[i].z);
        if (start) alSourcePlay(src);
    }
    audible_ = audible;
}

} // namespace phx

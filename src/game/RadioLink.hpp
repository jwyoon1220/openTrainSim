#pragma once
// The train radio: the procedures with the dispatcher (radio::RadioDesk, AI or human), its
// voices (speech synthesis of the dispatcher, the driver's microphone and its recogniser) and,
// in multiplayer, the voice chat and the human dispatcher's spoken orders.
#include "net/Protocol.hpp"
#include "net/Voice.hpp"
#include "radio/Radio.hpp"
#include "util/Config.hpp"

#include <future>
#include <memory>
#include <optional>
#include <string>

namespace ots {

class Mic;
class SoundManager;
namespace net {
class SessionClient;
}
namespace voice {
class TTS;
class STT;
}

class RadioLink {
public:
    // Null when the radio procedures can't be loaded (logged).
    static std::unique_ptr<RadioLink> create(const Route& route, Simulation& sim, const Config& cfg, net::SessionClient* session);
    ~RadioLink();

    [[nodiscard]] const std::string& trainNumber() const { return desk_->trainNumber; }
    void call();                  // Y: call the dispatcher (request departure)
    void reply(int option);       // U / I: answer, or (the dispatcher) send / drop the order heard
    // Once per frame after the simulation step. `ptt`: the talk key is held.
    void update(double dt, bool ptt, SoundManager& sound);

private:
    RadioLink(Simulation& sim, net::SessionClient* session);
    void heard(const std::string& text);
    void scriptedTest(double dt, SoundManager& sound); // OTS_RADIO_TEST

    Simulation& sim_;
    net::SessionClient* session_;
    std::unique_ptr<radio::RadioDesk> desk_;
    std::unique_ptr<voice::TTS> tts_;
    std::unique_ptr<voice::STT> stt_;
    std::unique_ptr<Mic> mic_;
    std::future<Expected<std::unique_ptr<voice::STT>>> sttLoading_;
    std::future<Expected<std::unique_ptr<voice::TTS>>> ttsLoading_; // (destroyed first: waits for a load still running)
    net::VoiceEncoder voiceOut_;
    net::VoiceMixer voiceIn_;
    bool liveRadio_ = false;
    std::optional<std::pair<std::string, net::DispatchMessage>> pendingOrder_; // the dispatcher's words, awaiting U
    // OTS_RADIO_TEST
    bool test_ = false;
    double testNext_ = 0.0;
    int testStep_ = 0, testHeard_ = 0;
};

} // namespace ots

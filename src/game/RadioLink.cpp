#include "phx/memory/Tag.hpp"
#include "game/RadioLink.hpp"

#include "audio/Mic.hpp"
#include "audio/SoundManager.hpp"
#include "net/Session.hpp"
#include "phx/core/Log.hpp"
#include "voice/NLP.hpp"
#include "voice/STT.hpp"
#include "voice/TTS.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <format>

namespace ots {

std::unique_ptr<RadioLink> RadioLink::create(const Route& route, Simulation& sim, const Config& cfg, net::SessionClient* session) {
    auto d = radio::RadioDesk::load(route);
    if (!d) {
        log::warn("Radio: {}", d.error());
        return nullptr;
    }
    std::unique_ptr<RadioLink> r(new RadioLink(sim, session));
    r->desk_ = std::move(*d);
    radio::RadioDesk& desk = *r->desk_;
    desk.trainNumber = cfg.get("radio", "trainNumber", radio::routeTrainNumber(route));
    log::info("Radio: train {}", desk.trainNumber.empty() ? "(no number)" : desk.trainNumber);
    RadioLink* self = r.get();
    desk.onLine = [self](const radio::LogEntry& e) {
        Simulation& sim = self->sim_;
        const std::string line = std::format("[{}] {}", radio::speakerName(e.speaker), e.text);
        log::info("Radio: {}", line);
        sim.messages.push_back({line, e.speaker == radio::Speaker::Dispatcher ? 2 : 0, 6.0, sim.time + 6.0});
        const auto choices = self->desk_->driverChoices();
        if (!choices.empty() && e.speaker == radio::Speaker::Dispatcher) {
            std::string hint;
            for (std::size_t i = 0; i < choices.size() && i < 2; ++i) hint += std::format("{}[{}] {}", i ? "   " : "", i == 0 ? 'U' : 'I', choices[i]);
            sim.messages.push_back({hint, 1, 8.0, sim.time + 8.0});
        }
        if (self->tts_ && e.speaker == radio::Speaker::Dispatcher) self->tts_->say(voice::speakable(e.text));
    };
    // voices: synthesis of the dispatcher, the driver's microphone and its recogniser
    r->test_ = std::getenv("OTS_RADIO_TEST") != nullptr;
    if (cfg.getBool("radio", "voice", true)) {
        // synthesis loads in the background (onnxruntime makes ~2.5 million allocations building
        // the model: not on the loading path); lines spoken before it is ready stay text only
        r->ttsLoading_ = std::async(std::launch::async, [] {
            PHX_MEM_TAG("voice.tts");
            return voice::TTS::start(voice::defaultTtsSettings());
        });
        // speech recognition (whisper on the GPU, ~1.5 GB of VRAM) only when asked for: off by
        // default ([radio] speechRecognition); the microphone stays for multiplayer voice chat
        r->mic_ = Mic::open();
        if ((r->mic_ && cfg.getBool("radio", "speechRecognition", false)) || r->test_)
            r->sttLoading_ = std::async(std::launch::async, [] { return voice::STT::start(voice::defaultSttSettings()); }); // ~8 s: model + GPU kernels
    }
    if (session) {
        session->onVoice = [self](std::span<const u8> d) { self->voiceIn_.receive(d); };
        session->onRadio = [self](const net::RadioText& t) {
            log::info("Radio from {}: {}", t.from, t.text);
            self->sim_.messages.push_back({"[관제] " + t.text, 2, 6.0, self->sim_.time + 6.0});
            if (self->tts_) self->tts_->say(voice::speakable(t.text));
        };
    }
    return r;
}

RadioLink::RadioLink(Simulation& sim, net::SessionClient* session) : sim_(sim), session_(session) {}
RadioLink::~RadioLink() = default;

void RadioLink::call() { desk_->call(sim_); }

void RadioLink::reply(int option) {
    if (pendingOrder_ && session_) { // the dispatcher: U sends the order heard, I drops it
        const net::DispatchMessage& d = pendingOrder_->second;
        if (option == 0) session_->sendDispatch(d.section, d.order, d.speedLimit);
        pendingOrder_.reset();
        return;
    }
    desk_->reply(sim_, option);
}

void RadioLink::heard(const std::string& text) {
    if (session_ && session_->role() == net::Role::Dispatcher) {
        // the human dispatcher's words become an order, sent after confirmation (U)
        const voice::Recognition r = desk_->nlp().recognise(text, {"order_stop", "order_slow", "release", "grant_departure", "hold_departure"});
        const auto target = std::ranges::find_if(session_->roster, [](const net::PlayerInfo& p) { return p.role == net::Role::Driver; });
        const PlayerTrain* pt = target == session_->roster.end() ? nullptr : sim_.player(target->id);
        const auto section = pt ? sim_.route.sectionAt(pt->train->routePosition(pt->train->front)) : std::nullopt;
        if (r.intent && section) {
            net::DispatchMessage d{u32(*section), DispatchOrder::None, std::nullopt, 0};
            const u32 next = u32(std::min(*section + 1, sim_.sections.size() - 1));
            if (*r.intent == "order_stop") d.order = DispatchOrder::Stop;
            else if (*r.intent == "order_slow") d.speedLimit = r.analysis.slots.speed.value_or(30.0) / 3.6;
            else if (*r.intent == "grant_departure") d.order = DispatchOrder::Proceed, d.section = next;
            else if (*r.intent == "hold_departure") d.order = DispatchOrder::Hold, d.section = next;
            pendingOrder_ = {*r.intent, d};
            sim_.messages.push_back({std::format("[U] {} → {} (구간 {}) 송신", text, target->name, d.section), 1, 10.0, sim_.time + 10.0});
        }
        session_->sendRadio(0, 0, text); // the transcript for the log
        return;
    }
    if (!text.empty()) desk_->hear(sim_, text);
}

void RadioLink::scriptedTest(double dt, SoundManager& sound) {
    // a scripted exchange through the whole voice path: the driver's lines are synthesised and
    // fed to the recogniser as if spoken into the microphone
    if (!test_ || !stt_ || !tts_ || sound.radioBusy()) return;
    const auto& n = desk_->conversation().node();
    const bool myTurn = testStep_ == 0 ? !n : n && n->speaker == radio::Speaker::Driver && testHeard_ == testStep_;
    if ((testNext_ += dt) <= 1.0 || testStep_ >= 3 || !myTurn) return;
    testNext_ = 0.0;
    if (testStep_ == 0 && sim_.nextStation) sim_.time = std::max(sim_.time, sim_.route.stations[*sim_.nextStation].departure.value_or(sim_.time));
    static radio::PhraseBank bank = *radio::PhraseBank::load(radio::contentDir() / "radio/phrases.ko.json");
    const char* intents[] = {"call_dispatch", "request_departure", "readback_departure"};
    const std::string line = bank.compose(intents[testStep_++], radio::trainFields(sim_, desk_->trainNumber), radio::Speaker::Driver);
    if (auto p = tts_->synthesise(voice::speakable(line))) {
        log::info("Radio test: driver says \"{}\"", line);
        stt_->recognise(voice::resample(p->samples, p->sampleRate, 16000), desk_->recognitionPrompt(sim_));
    }
}

void RadioLink::update(double dt, bool ptt, SoundManager& sound) {
    // a human dispatcher in the session replaces the AI one
    desk_->aiDispatcher = !session_ || std::ranges::none_of(session_->roster, [](const net::PlayerInfo& p) { return p.role == net::Role::Dispatcher; });
    // orders from the network for the section the train is in: the dispatcher's line
    const auto here = sim_.route.sectionAt(sim_.train->routePosition(sim_.train->front));
    for (const SimEvent& e : sim_.events)
        if (e.kind == SimEvent::Kind::Dispatch && e.remote && here && e.subject == *here) desk_->ordered(sim_, e.order, e.speedLimit);
    desk_->update(sim_, sim_.paused ? 0.0 : dt);
    if (ttsLoading_.valid() && ttsLoading_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        if (auto t = ttsLoading_.get()) tts_ = std::move(*t), log::info("Radio: speech synthesis ready");
        else log::info("Radio: {} (text only)", t.error());
    }
    if (sttLoading_.valid() && sttLoading_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        if (auto s = sttLoading_.get()) stt_ = std::move(*s), log::info("Radio: speech recognition ready{}", mic_ ? " (hold G to talk on " + mic_->name() + ")" : "");
        else log::info("Radio: {} (answer with U / I)", s.error());
    }
    scriptedTest(dt, sound);
    // push-to-talk: record while the key is held, recognise on release
    if (stt_) {
        if (mic_) {
            const bool online = session_ && session_->joined();
            if (ptt && !mic_->recording()) mic_->start();
            mic_->update();
            if (online && mic_->recording())
                for (const auto& d : voiceOut_.push(mic_->takeNew(), session_->playerId())) session_->sendVoice(d);
            if (online && !ptt && mic_->recording())
                for (const auto& d : voiceOut_.finish(session_->playerId())) session_->sendVoice(d);
            if (!ptt && mic_->recording()) {
                const std::vector<float> said = voice::trimSilence(mic_->stop(), 16000);
                if (!said.empty()) stt_->recognise(said, desk_->recognitionPrompt(sim_));
            }
        }
        while (auto h = stt_->poll()) {
            log::info("Radio: heard \"{}\" ({:.2f} s)", h->text, h->seconds);
            heard(h->text);
            ++testHeard_;
        }
    }
    if (tts_)
        while (auto pcm = tts_->poll()) sound.playRadio(voice::radioTransmission(*pcm, 22050, u32(sim_.tick)), 22050);
    if (session_ && !liveRadio_) {
        liveRadio_ = true;
        sound.startLiveRadio([this](std::span<short> out) { voiceIn_.read({reinterpret_cast<std::int16_t*>(out.data()), out.size()}); }, net::kVoiceRate);
    }
}

} // namespace ots

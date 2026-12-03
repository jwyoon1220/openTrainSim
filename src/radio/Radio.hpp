#pragma once
// Radio procedures between a driver and the dispatcher (content/radio/*.json).
//
// A procedure is a state machine: each node says who speaks and which intents may follow, each
// option names the next node and an action (proceed / hold / stop / slow / release) applied to
// the simulation. The AI dispatcher and a human one use the same procedures; the AI chooses an
// option by its `when` condition. Spoken text comes from the phrase bank: several phrasings per
// intent, recently used ones avoided, slots ({train}, {station}, {speed}) filled in.
#include "sim/World.hpp"
#include "voice/NLP.hpp"
#include "util/Expected.hpp"

#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <random>

namespace ots::radio {

enum class Speaker : u8 { Driver, Dispatcher };
const char* speakerName(Speaker s);

struct Option {
    std::string intent, next, action; // next empty: the procedure ends
    std::string when;                 // AI dispatcher: "clear", "blocked", "" (always)
};
struct Node {
    std::string id;
    Speaker speaker = Speaker::Driver;
    std::vector<Option> options;
    double timeout = 0.0;  // s without an answer → onTimeout (0: wait forever)
    std::string onTimeout; // node, or empty: the procedure is abandoned
};
struct Procedure {
    std::string id, title, start;
    std::map<std::string, Node> nodes;
};

std::filesystem::path contentDir(); // <exe>/content when deployed, else the source tree
Expected<std::vector<Procedure>> loadProcedures(const std::filesystem::path& file);

using Fields = std::map<std::string, std::string>; // train, station, speed …

class PhraseBank {
public:
    static Expected<PhraseBank> load(const std::filesystem::path& file);
    // A phrasing of `intent` with the fields filled in; avoids the last two used for it.
    [[nodiscard]] std::string compose(const std::string& intent, const Fields& f, Speaker speaker = Speaker::Dispatcher);
    std::mt19937 rng{0x5eed};

private:
    std::map<std::string, std::vector<std::string>> phrases_;
    std::map<Speaker, std::vector<std::string>> closings_;
    std::map<std::string, std::deque<std::size_t>> recent_;
};

struct LogEntry {
    double time = 0.0;
    Speaker speaker = Speaker::Driver;
    std::string text, intent;
};

class Conversation {
public:
    explicit Conversation(const std::vector<Procedure>& procedures) : procs_(procedures) {}
    bool begin(std::string_view procedure);
    [[nodiscard]] bool active() const { return node_ != nullptr; }
    [[nodiscard]] const Node* node() const { return node_; }
    [[nodiscard]] const Procedure* procedure() const { return proc_; }
    // Intents `who` may say now (empty: not their turn).
    [[nodiscard]] std::vector<std::string> expected(Speaker who) const;
    // A recognised turn. Returns the option taken (its action is the caller's to apply), or
    // null when the intent does not fit here.
    const Option* say(Speaker who, const std::string& intent);
    void update(double dt);
    void end() { node_ = nullptr, proc_ = nullptr; }
    int misunderstood = 0;
    int timeouts = 0; // in this procedure: after two the procedure is dropped (no endless reminders) // consecutive failed recognitions at this node (2 → offer buttons)

private:
    const std::vector<Procedure>& procs_;
    const Procedure* proc_ = nullptr;
    const Node* node_ = nullptr;
    double waited_ = 0.0;
};

// AI dispatcher's choice at a dispatcher node: the first option whose condition holds.
const Option* chooseAi(const Node& node, const std::function<bool(std::string_view)>& condition);
// The stopping station the local train stands at (stopped in its platform window), if any.
// Passing stations and stations not reached yet never count.
std::optional<std::size_t> stoppedAt(const Simulation& sim);
// Conditions about the local train: "clear" = may depart now (timetable, signal ahead not held
// by another train), "blocked" = the opposite.
bool trainCondition(const Simulation& sim, std::string_view when);
// Applies an option's action to the section ahead of the local train ("slow" uses `speedKmh`).
void applyAction(Simulation& sim, std::string_view action, std::optional<double> speedKmh);
// A station's spoken name: "seoul[서울역]" → 서울, "대전역" → 대전.
std::string stationName(std::string_view routeName);
// Fields for phrases about the local train.
Fields trainFields(const Simulation& sim, const std::string& train, std::optional<double> speedKmh = std::nullopt);
// The train number a route implies: the digits of the file name ("KTX005.csv" → 005), else
// "#015열차" in Route.Comment; empty when there is none.
std::string routeTrainNumber(const Route& route);

// The local train's radio: procedures with the dispatcher (AI, or a human over the network),
// the driver's turns by voice (recognised text) or by choice keys, the dispatcher's lines from
// the phrase bank, and the log shown on the HUD.
class RadioDesk {
public:
    static Expected<std::unique_ptr<RadioDesk>> load(const Route& route, const std::filesystem::path& content = contentDir());
    // Driver: starts a departure request (or the call, whichever the procedure begins with).
    void call(Simulation& sim);
    // Driver: says the n-th expected reply (keys, the fallback without a microphone).
    void reply(Simulation& sim, std::size_t n);
    // Driver: a recognised utterance. False: not understood (the dispatcher asks again).
    bool hear(Simulation& sim, std::string_view text);
    // AI dispatcher turns (after a short pause), timeouts.
    void update(Simulation& sim, double dt);
    // A dispatcher order applied from elsewhere (server console, human dispatcher): the
    // matching procedure starts with the dispatcher's line.
    void ordered(Simulation& sim, DispatchOrder order, std::optional<double> speedLimit);

    [[nodiscard]] const Conversation& conversation() const { return conv_; }
    [[nodiscard]] std::vector<std::string> driverChoices() const; // texts for the choice keys
    [[nodiscard]] std::string recognitionPrompt(const Simulation& sim) const;          // STT bias for the next turn
    [[nodiscard]] voice::NLP& nlp() { return nlp_; }
    std::vector<LogEntry> log;
    std::function<void(const LogEntry&)> onLine; // HUD, speech
    bool aiDispatcher = true;
    std::string trainNumber = "101"; // as spoken ("005"); heard numbers are compared by value

private:
    RadioDesk() : conv_(procs_) {}
    void speak(Simulation& sim, Speaker who, const std::string& intent, std::optional<double> speedKmh = std::nullopt, const Fields& extra = {});
    // After the driver's turn: checks a departure request (place, repeat) — false: answered and ended.
    bool checkRequest(Simulation& sim, const std::string& intent);
    std::optional<std::size_t> grantedAt_; // station the departure was granted at
    std::vector<Procedure> procs_;
    Conversation conv_;
    PhraseBank bank_;
    voice::NLP nlp_;
    double aiWait_ = 0.0;
    std::optional<double> orderSpeed_;
};

} // namespace ots::radio

#include "radio/Radio.hpp"

#include "util/JSON.hpp"
#include "util/Platform.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <format>

namespace ots::radio {

const char* speakerName(Speaker s) { return s == Speaker::Driver ? "기관사" : "관제"; }

std::filesystem::path contentDir() {
    const std::filesystem::path deployed = executableDir() / "content";
    std::error_code ec;
    if (std::filesystem::is_directory(deployed, ec)) return deployed;
    return OTS_CONTENT_DIR;
}

Expected<std::vector<Procedure>> loadProcedures(const std::filesystem::path& file) {
    auto j = JSON::parseFile(file);
    if (!j) return Unexpected(std::format("{}: {}", file.string(), j.error()));
    std::vector<Procedure> out;
    for (const auto& [id, p] : (*j)["procedures"].members()) {
        Procedure& proc = out.emplace_back();
        proc.id = id;
        proc.title = p.str("title", id);
        proc.start = p.str("start");
        for (const auto& [nid, n] : p["nodes"].members()) {
            Node& node = proc.nodes[nid];
            node.id = nid;
            node.speaker = n.str("speaker") == "dispatcher" ? Speaker::Dispatcher : Speaker::Driver;
            node.timeout = n.num("timeout", 0.0);
            node.onTimeout = n.str("onTimeout");
            for (const JSON& o : n["options"].items()) node.options.push_back({o.str("intent"), o.str("next"), o.str("action"), o.str("when")});
        }
        // references must exist
        if (!proc.nodes.contains(proc.start)) return Unexpected(std::format("procedure {}: start node '{}' missing", id, proc.start));
        for (const auto& [nid, n] : proc.nodes) {
            for (const Option& o : n.options)
                if (!o.next.empty() && !proc.nodes.contains(o.next)) return Unexpected(std::format("procedure {}.{}: next node '{}' missing", id, nid, o.next));
            if (!n.onTimeout.empty() && !proc.nodes.contains(n.onTimeout)) return Unexpected(std::format("procedure {}.{}: timeout node '{}' missing", id, nid, n.onTimeout));
        }
    }
    return out;
}

// ---- phrases -----------------------------------------------------------------------------

Expected<PhraseBank> PhraseBank::load(const std::filesystem::path& file) {
    auto j = JSON::parseFile(file);
    if (!j) return Unexpected(std::format("{}: {}", file.string(), j.error()));
    PhraseBank b;
    for (const auto& [intent, list] : (*j)["phrases"].members())
        for (const JSON& p : list.items()) b.phrases_[intent].push_back(p.string());
    for (const JSON& c : (*j)["closings"]["dispatcher"].items()) b.closings_[Speaker::Dispatcher].push_back(c.string());
    for (const JSON& c : (*j)["closings"]["driver"].items()) b.closings_[Speaker::Driver].push_back(c.string());
    return b;
}

std::string PhraseBank::compose(const std::string& intent, const Fields& f, Speaker speaker) {
    const auto it = phrases_.find(intent);
    if (it == phrases_.end() || it->second.empty()) return intent;
    const std::vector<std::string>& list = it->second;
    // usable: every {field} it names is known; prefer ones not used lately
    std::vector<std::size_t> usable, fresh;
    for (std::size_t i = 0; i < list.size(); ++i) {
        bool ok = true;
        for (std::size_t p = list[i].find('{'); p != std::string::npos && ok; p = list[i].find('{', p + 1)) {
            const std::size_t q = list[i].find('}', p);
            ok = q != std::string::npos && f.contains(list[i].substr(p + 1, q - p - 1));
        }
        if (ok) usable.push_back(i);
    }
    if (usable.empty()) return intent;
    std::deque<std::size_t>& recent = recent_[intent];
    for (std::size_t i : usable)
        if (std::ranges::find(recent, i) == recent.end()) fresh.push_back(i);
    const std::vector<std::size_t>& pool = fresh.empty() ? usable : fresh;
    const std::size_t pick = pool[std::uniform_int_distribution<std::size_t>(0, pool.size() - 1)(rng)];
    recent.push_back(pick);
    while (recent.size() > std::min<std::size_t>(2, list.size() - 1)) recent.pop_front();
    std::string s = list[pick];
    for (const auto& [k, v] : f)
        for (std::size_t p; (p = s.find("{" + k + "}")) != std::string::npos;) s.replace(p, k.size() + 2, v);
    // closing word ("이상.", "수고하십시오.") now and then, only after a full stop
    const std::vector<std::string>& closings = closings_[speaker];
    if (!closings.empty() && s.ends_with('.') && std::uniform_int_distribution<int>(0, 2)(rng) == 0)
        s += " " + closings[std::uniform_int_distribution<std::size_t>(0, closings.size() - 1)(rng)];
    return s;
}

// ---- conversation ------------------------------------------------------------------------

bool Conversation::begin(std::string_view id) {
    const auto it = std::ranges::find(procs_, id, &Procedure::id);
    if (it == procs_.end()) return false;
    proc_ = &*it;
    node_ = &proc_->nodes.at(proc_->start);
    waited_ = 0.0;
    misunderstood = 0;
    timeouts = 0;
    return true;
}

std::vector<std::string> Conversation::expected(Speaker who) const {
    std::vector<std::string> out;
    if (node_ && node_->speaker == who)
        for (const Option& o : node_->options) out.push_back(o.intent);
    return out;
}

const Option* Conversation::say(Speaker who, const std::string& intent) {
    if (!node_ || node_->speaker != who) return nullptr;
    const auto it = std::ranges::find(node_->options, intent, &Option::intent);
    if (it == node_->options.end()) return nullptr;
    const Option* o = &*it;
    node_ = o->next.empty() ? nullptr : &proc_->nodes.at(o->next);
    if (!node_) proc_ = nullptr;
    waited_ = 0.0;
    misunderstood = 0;
    return o;
}

void Conversation::update(double dt) {
    if (!node_ || node_->timeout <= 0.0) return;
    waited_ += dt;
    if (waited_ < node_->timeout) return;
    waited_ = 0.0;
    if (node_->onTimeout.empty() || ++timeouts > 2) node_ = nullptr, proc_ = nullptr;
    else node_ = &proc_->nodes.at(node_->onTimeout);
}

// ---- AI dispatcher -----------------------------------------------------------------------

const Option* chooseAi(const Node& node, const std::function<bool(std::string_view)>& condition) {
    for (const Option& o : node.options)
        if (o.when.empty() || condition(o.when)) return &o;
    return nullptr;
}

bool trainCondition(const Simulation& sim, std::string_view when) {
    bool clear = true;
    if (const auto here = stoppedAt(sim)) {
        const Station& st = sim.route.stations[*here];
        if (st.departure && sim.time < *st.departure - 30.0) clear = false; // too early for the timetable
        if (st.terminal) clear = false;
    } else {
        clear = false; // not standing at a stopping station: nothing to depart from
    }
    // the next section held by another train (not by the departure hold the permission lifts)
    if (const auto sig = sim.signalAhead(); sig && sig->section < sim.sections.size()) {
        const std::size_t s = sig->section;
        const double start = sim.sections[s].trackPos;
        const double end = std::min(sim.route.sectionEnd(s), 1e18);
        bool occupied = false;
        sim.forEachTrain([&](const TrainSim& t, auto&&, bool) {
            if (&t != sim.train.get() && t.rear() < end && t.front > start) occupied = true;
        });
        if (occupied) clear = false;
        if (s < sim.dispatchState.size() && sim.dispatchState[s].order == DispatchOrder::Stop) clear = false;
    }
    if (when == "clear") return clear;
    if (when == "blocked") return !clear;
    return false;
}

void applyAction(Simulation& sim, std::string_view action, std::optional<double> speedKmh) {
    if (action.empty()) return;
    auto sig = sim.signalAhead();
    if (sig && sig->section >= sim.sections.size()) sig.reset(); // the world runtime's: no dispatcher orders on it yet
    const auto here = sim.route.sectionAt(sim.train->front);
    if (action == "proceed" && sig) sim.dispatch(sig->section, DispatchOrder::Proceed);
    else if (action == "hold" && sig) sim.dispatch(sig->section, DispatchOrder::Hold);
    else if (action == "stop" && here) sim.dispatch(*here, DispatchOrder::Stop);
    else if (action == "slow" && here) sim.dispatch(*here, DispatchOrder::None, speedKmh.value_or(30.0) / 3.6);
    else if (action == "release" && here) sim.dispatch(*here, DispatchOrder::None);
}

std::string stationName(std::string_view n) {
    if (const std::size_t a = n.find('['), b = n.find(']'); a != std::string_view::npos && b > a + 1) n = n.substr(a + 1, b - a - 1);
    while (!n.empty() && n.back() == ' ') n.remove_suffix(1);
    if (n.ends_with("역") && n.size() > std::string_view("역").size()) n.remove_suffix(std::string_view("역").size());
    return std::string(n);
}

std::optional<std::size_t> stoppedAt(const Simulation& sim) {
    if (std::abs(sim.train->speed) > 0.3) return std::nullopt;
    const int cars = int(sim.train->def().cars.size());
    for (std::size_t i = 0; i < sim.route.stations.size(); ++i) {
        const Station& s = sim.route.stations[i];
        if (!s.stopsHere() || sim.stations[i].passed) continue;
        const StopPoint* sp = s.stopFor(cars);
        const double fwd = sp ? sp->forward : 5.0, back = sp ? sp->backward : 5.0;
        const double d = sim.distanceToStop(i);
        if (d <= back + 10.0 && d >= -fwd - 10.0) return i;
        // arrived there but placed past the stop (a train longer than the line's start allows): still alongside the platform
        if (sim.stations[i].arrived && d <= back + 10.0 && d >= -sim.train->length()) return i;
    }
    return std::nullopt;
}

std::string routeTrainNumber(const Route& route) {
    auto digitsAfter = [](std::string_view s, std::size_t from) {
        std::size_t a = from;
        while (a < s.size() && !std::isdigit(static_cast<unsigned char>(s[a]))) ++a;
        std::size_t b = a;
        while (b < s.size() && std::isdigit(static_cast<unsigned char>(s[b]))) ++b;
        return std::string(s.substr(a, b - a));
    };
    // the file name first: add-ons often copy the comment between variants (KTX005.csv saying "#015")
    if (std::string n = digitsAfter(route.file.stem().string(), 0); !n.empty() && n.size() <= 5) return n;
    if (const std::size_t h = route.comment.find('#'); h != std::string::npos)
        if (std::string n = digitsAfter(route.comment, h); !n.empty() && n.size() <= 5) return n;
    return {};
}

// ---- radio desk --------------------------------------------------------------------------

Expected<std::unique_ptr<RadioDesk>> RadioDesk::load(const Route& route, const std::filesystem::path& content) {
    std::unique_ptr<RadioDesk> d(new RadioDesk());
    auto procs = loadProcedures(content / "radio/procedures.ko.json");
    if (!procs) return Unexpected(procs.error());
    d->procs_ = std::move(*procs);
    auto bank = PhraseBank::load(content / "radio/phrases.ko.json");
    if (!bank) return Unexpected(bank.error());
    d->bank_ = std::move(*bank);
    d->bank_.rng.seed(std::random_device{}());
    auto nlp = voice::NLP::load(content / "nlp/ko");
    if (!nlp) return Unexpected(nlp.error());
    d->nlp_ = std::move(*nlp);
    for (const Station& s : route.stations) d->nlp_.addStation(stationName(s.name));
    return d;
}

void RadioDesk::speak(Simulation& sim, Speaker who, const std::string& intent, std::optional<double> speedKmh, const Fields& extra) {
    Fields f = trainFields(sim, trainNumber, speedKmh);
    for (const auto& [k, v] : extra) f[k] = v;
    LogEntry e{sim.time, who, bank_.compose(intent, f, who), intent};
    if (onLine) onLine(e);
    log.push_back(std::move(e));
    if (log.size() > 200) log.erase(log.begin());
}

void RadioDesk::call(Simulation& sim) {
    if (conv_.active()) return;
    conv_.begin("departure");
    reply(sim, 0); // "관제실, 여기 101열차."
}

std::vector<std::string> RadioDesk::driverChoices() const {
    std::vector<std::string> out;
    for (const std::string& intent : conv_.expected(Speaker::Driver)) out.push_back(nlp_.vocabularyFor({intent}));
    return out;
}

std::string RadioDesk::recognitionPrompt(const Simulation& sim) const {
    std::vector<std::string> e = conv_.expected(Speaker::Driver);
    for (const Procedure& p : procs_)
        if (const Node& n = p.nodes.at(p.start); n.speaker == Speaker::Driver)
            for (const Option& o : n.options)
                if (std::ranges::find(e, o.intent) == e.end()) e.push_back(o.intent);
    // the examples with this train's number and the station it stands at: whisper writes what
    // its prompt makes likely
    std::string p = nlp_.vocabularyFor(e);
    const std::string number = trainNumber.empty() ? std::string("101") : trainNumber;
    for (std::size_t i; (i = p.find("101")) != std::string::npos;) p.replace(i, 3, number);
    if (const auto here = stoppedAt(sim)) {
        const std::string name = stationName(sim.route.stations[*here].shownName());
        for (std::size_t i; (i = p.find("대전역")) != std::string::npos;) p.replace(i, std::string("대전역").size(), name + "역");
    }
    return "관제실, 여기 " + number + "열차. " + p;
}

void RadioDesk::reply(Simulation& sim, std::size_t n) {
    const std::vector<std::string> choices = conv_.expected(Speaker::Driver);
    if (n >= choices.size()) return;
    speak(sim, Speaker::Driver, choices[n], orderSpeed_ ? std::optional(*orderSpeed_) : std::nullopt);
    if (const Option* o = conv_.say(Speaker::Driver, choices[n])) {
        applyAction(sim, o->action, orderSpeed_);
        checkRequest(sim, choices[n]);
    }
    aiWait_ = 0.0;
}

bool RadioDesk::hear(Simulation& sim, std::string_view text) {
    // what fits the current step, and what opens a procedure: a driver may always start anew
    // (a call, a fault report) instead of answering — the dispatcher follows the driver
    std::vector<std::string> choices = conv_.expected(Speaker::Driver);
    const std::vector<std::string> current = choices;
    std::map<std::string, std::string> starts; // intent → procedure the driver can open with it
    for (const Procedure& p : procs_)
        if (const Node& n = p.nodes.at(p.start); n.speaker == Speaker::Driver)
            for (const Option& o : n.options)
                if (starts.emplace(o.intent, p.id).second && std::ranges::find(choices, o.intent) == choices.end()) choices.push_back(o.intent);
    if (choices.empty()) return false;
    const voice::Recognition r = nlp_.recognise(text, choices);
    if (r.intent && std::ranges::find(current, *r.intent) == current.end()) conv_.begin(starts.at(*r.intent));
    LogEntry e{sim.time, Speaker::Driver, std::string(text), r.intent.value_or("")};
    if (onLine) onLine(e);
    log.push_back(std::move(e));
    if (!r.intent) {
        ++conv_.misunderstood;
        speak(sim, Speaker::Dispatcher, "repeat");
        return false;
    }
    // a wrong train number: the dispatcher does not act on it
    if (const auto heard = r.analysis.slots.train; heard && !trainNumber.empty() && *heard != std::stoi(trainNumber)) {
        if (conv_.procedure() && conv_.procedure()->id == "departure" && conv_.node() && conv_.node()->id == "call") conv_.end();
        speak(sim, Speaker::Dispatcher, "wrong_train", std::nullopt, {{"heard", std::to_string(*heard)}});
        return true;
    }
    if (const Option* o = conv_.say(Speaker::Driver, *r.intent)) {
        applyAction(sim, o->action, r.analysis.slots.speed ? r.analysis.slots.speed : orderSpeed_);
        checkRequest(sim, *r.intent);
    }
    aiWait_ = 0.0;
    return true;
}

bool RadioDesk::checkRequest(Simulation& sim, const std::string& intent) {
    if (intent != "request_departure") return true;
    const auto here = stoppedAt(sim);
    if (grantedAt_ && here != grantedAt_) grantedAt_.reset(); // left that station
    const char* answer = nullptr;
    if (!here) answer = "not_at_station";
    else if (sim.route.stations[*here].terminal) answer = "terminal";
    else if (grantedAt_ == here) answer = "already_granted";
    if (!answer) return true;
    conv_.end();
    speak(sim, Speaker::Dispatcher, answer);
    return false;
}

void RadioDesk::update(Simulation& sim, double dt) {
    conv_.update(dt);
    const Node* n = conv_.node();
    if (!aiDispatcher || !n || n->speaker != Speaker::Dispatcher) return;
    if ((aiWait_ += dt) < 1.5) return; // a moment to answer, as a person would
    aiWait_ = 0.0;
    const Option* o = chooseAi(*n, [&](std::string_view w) { return trainCondition(sim, w); });
    if (!o) return;
    const std::string intent = o->intent;
    const std::string action = o->action;
    speak(sim, Speaker::Dispatcher, intent, orderSpeed_);
    conv_.say(Speaker::Dispatcher, intent);
    applyAction(sim, action, orderSpeed_);
    if (action == "proceed") grantedAt_ = stoppedAt(sim);
    if (!conv_.active()) orderSpeed_.reset();
}

void RadioDesk::ordered(Simulation& sim, DispatchOrder order, std::optional<double> speedLimit) {
    const char* proc = order == DispatchOrder::Stop ? "stop_order" : speedLimit ? "slow_order" : order == DispatchOrder::None ? "release_order" : nullptr;
    if (!proc || !conv_.begin(proc)) return;
    orderSpeed_ = speedLimit ? std::optional(*speedLimit * 3.6) : std::nullopt;
    const Node* n = conv_.node();
    if (n && n->speaker == Speaker::Dispatcher && !n->options.empty()) {
        speak(sim, Speaker::Dispatcher, n->options.front().intent, orderSpeed_);
        conv_.say(Speaker::Dispatcher, n->options.front().intent); // the order itself is already applied
    }
}

Fields trainFields(const Simulation& sim, const std::string& train, std::optional<double> speedKmh) {
    Fields f{{"train", train.empty() ? std::string("본") : train}};
    std::optional<std::size_t> st = stoppedAt(sim); // only where the train stands; never a passing or later station
    if (st && *st < sim.route.stations.size() && !sim.route.stations[*st].name.empty()) f["station"] = stationName(sim.route.stations[*st].shownName());
    if (speedKmh) f["speed"] = std::format("{:.0f}", *speedKmh);
    return f;
}

} // namespace ots::radio

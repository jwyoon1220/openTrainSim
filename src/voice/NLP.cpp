#include "voice/NLP.hpp"

#include "util/JSON.hpp"

#include <algorithm>
#include <cmath>
#include <format>

namespace ots::voice {

// ---- UTF-8 / Hangul ----------------------------------------------------------------------

std::u32string toUtf32(std::string_view s) {
    std::u32string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size();) {
        const u8 c = u8(s[i]);
        u32 cp = c;
        int n = 0;
        if (c >= 0xf0) cp = c & 0x07, n = 3;
        else if (c >= 0xe0) cp = c & 0x0f, n = 2;
        else if (c >= 0xc0) cp = c & 0x1f, n = 1;
        ++i;
        for (int k = 0; k < n && i < s.size(); ++k, ++i) cp = cp << 6 | (u8(s[i]) & 0x3f);
        out += char32_t(cp);
    }
    return out;
}

std::string toUtf8(std::u32string_view s) {
    std::string out;
    for (char32_t c : s) {
        if (c < 0x80) out += char(c);
        else if (c < 0x800) out += char(0xc0 | c >> 6), out += char(0x80 | (c & 0x3f));
        else if (c < 0x10000) out += char(0xe0 | c >> 12), out += char(0x80 | (c >> 6 & 0x3f)), out += char(0x80 | (c & 0x3f));
        else out += char(0xf0 | c >> 18), out += char(0x80 | (c >> 12 & 0x3f)), out += char(0x80 | (c >> 6 & 0x3f)), out += char(0x80 | (c & 0x3f));
    }
    return out;
}

static bool isSyllable(char32_t c) { return c >= 0xAC00 && c <= 0xD7A3; }

std::u32string jamo(std::u32string_view s) {
    std::u32string out;
    for (char32_t c : s) {
        if (!isSyllable(c)) {
            out += c;
            continue;
        }
        const u32 i = u32(c - 0xAC00);
        out += char32_t(0x1100 + i / 588);
        out += char32_t(0x1161 + i % 588 / 28);
        if (i % 28) out += char32_t(0x11A7 + i % 28);
    }
    return out;
}

double jamoDistance(std::string_view a, std::string_view b) {
    const std::u32string x = jamo(toUtf32(a)), y = jamo(toUtf32(b));
    if (x.empty() && y.empty()) return 0.0;
    std::vector<std::size_t> row(y.size() + 1);
    for (std::size_t j = 0; j <= y.size(); ++j) row[j] = j;
    for (std::size_t i = 1; i <= x.size(); ++i) {
        std::size_t diag = row[0];
        row[0] = i;
        for (std::size_t j = 1; j <= y.size(); ++j) {
            const std::size_t up = row[j];
            row[j] = std::min({row[j] + 1, row[j - 1] + 1, diag + (x[i - 1] == y[j - 1] ? 0 : 1)});
            diag = up;
        }
    }
    return double(row[y.size()]) / double(std::max(x.size(), y.size()));
}

// ---- numerals ----------------------------------------------------------------------------

namespace {

int digitOf(char32_t c) {
    switch (c) {
    case U'영': case U'공': return 0;
    case U'일': return 1;
    case U'이': return 2;
    case U'삼': return 3;
    case U'사': return 4;
    case U'오': return 5;
    case U'육': case U'륙': return 6;
    case U'칠': return 7;
    case U'팔': return 8;
    case U'구': return 9;
    default: return -1;
    }
}
int unitOf(char32_t c) { return c == U'십' ? 10 : c == U'백' ? 100 : c == U'천' ? 1000 : c == U'만' ? 10000 : 0; }

// what may follow a single numeral syllable ("오 번", "삼호", "칠분")
bool counterAfter(std::u32string_view rest) {
    for (std::u32string_view c : {U"번", U"호", U"분", U"시", U"키로", U"킬로", U"선", U"열차", U"량", U"초", U"km", U"편"})
        if (rest.starts_with(c)) return true;
    return false;
}

std::string convertToken(const std::string& token, const std::unordered_set<std::string>& keep) {
    if (keep.contains(token)) return token;
    std::u32string t = toUtf32(token);
    // "100일" (the recogniser wrote 백 as digits): 100 + 1
    std::size_t d = 0;
    while (d < t.size() && t[d] >= U'0' && t[d] <= U'9') ++d;
    if (d > 0 && d < t.size() && digitOf(t[d]) >= 0) {
        std::size_t e = d;
        while (e < t.size() && digitOf(t[e]) >= 0) ++e;
        const long base = std::atol(toUtf8(t.substr(0, d)).c_str());
        long tail = 0;
        for (std::size_t k = d; k < e; ++k) tail = tail * 10 + digitOf(t[k]);
        long scale = 1;
        for (std::size_t k = d; k < e; ++k) scale *= 10;
        if (base % scale == 0 && tail < scale) return std::to_string(base + tail) + toUtf8(t.substr(e));
    }
    std::size_t n = 0;
    bool unit = false;
    while (n < t.size() && (digitOf(t[n]) >= 0 || unitOf(t[n]))) unit = unit || unitOf(t[n]), ++n;
    if (n == 0) return token;
    const std::u32string_view rest = std::u32string_view(t).substr(n);
    // a word that only starts like a numeral ("이상", "사고", "구간"): leave it
    if (n == 1 && !unit && !counterAfter(rest) && !rest.empty()) return token;
    if (n == 1 && !unit && rest.empty()) return token; // "이", "오" alone are words too
    if (keep.contains(toUtf8(t.substr(0, n)))) return token;
    std::string digits;
    if (unit) {
        long total = 0, section = 0, cur = 0;
        bool hasCur = false;
        for (std::size_t i = 0; i < n; ++i) {
            if (const int d = digitOf(t[i]); d >= 0) {
                cur = hasCur ? cur * 10 + d : d;
                hasCur = true;
            } else if (const int u = unitOf(t[i]); u == 10000) {
                const long chunk = section + (hasCur ? cur : 0);
                total += (chunk ? chunk : 1) * 10000, section = cur = 0, hasCur = false;
            } else {
                section += (hasCur ? cur : 1) * u, cur = 0, hasCur = false;
            }
        }
        digits = std::to_string(total + section + (hasCur ? cur : 0));
    } else {
        for (std::size_t i = 0; i < n; ++i) digits += char('0' + digitOf(t[i]));
    }
    return digits + toUtf8(rest);
}

std::vector<std::string> split(std::string_view s) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : s) {
        if (c == ' ') {
            if (!cur.empty()) out.push_back(std::move(cur)), cur.clear();
        } else cur += c;
    }
    if (!cur.empty()) out.push_back(std::move(cur));
    return out;
}

bool endsWith(const std::string& s, const std::string& suffix) { return s.size() > suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0; }

} // namespace

std::string speakable(std::string_view text) {
    static constexpr const char* digit[] = {"공", "일", "이", "삼", "사", "오", "육", "칠", "팔", "구"};
    auto sino = [](long v) {
        static constexpr const char* d[] = {"", "일", "이", "삼", "사", "오", "육", "칠", "팔", "구"};
        if (v == 0) return std::string("영");
        std::string out;
        const std::pair<long, const char*> units[] = {{10000, "만"}, {1000, "천"}, {100, "백"}, {10, "십"}};
        for (auto [u, name] : units)
            if (v >= u) {
                const long q = v / u;
                if (q > 1 || u == 10000) out += d[q % 10];
                out += name;
                v %= u;
            }
        return out + d[v];
    };
    std::string out;
    for (std::size_t i = 0; i < text.size();) {
        if (text[i] < '0' || text[i] > '9') {
            out += text[i++];
            continue;
        }
        std::size_t j = i;
        while (j < text.size() && text[j] >= '0' && text[j] <= '9') ++j;
        const std::string_view num = text.substr(i, j - i), after = text.substr(j);
        const bool train = after.starts_with("열차") || after.starts_with(" 열차") || after.starts_with("호") || num.size() >= 3;
        if (train) {
            for (char c : num) out += digit[c - '0'];
            if (after.starts_with("열차")) out += ' ';
        } else {
            out += sino(std::atol(std::string(num).c_str()));
            if (after.starts_with("킬로") || after.starts_with("km")) out += ' ';
        }
        i = j;
    }
    return out;
}

std::string normaliseNumbers(std::string_view s, const std::unordered_set<std::string>& keep) {
    std::string out;
    bool prevDigits = false; // the last token was digits only: a number read in pieces ("공공 오열차")
    for (const std::string& t : split(s)) {
        const std::string c = convertToken(t, keep);
        const bool startsDigit = !c.empty() && c[0] >= '0' && c[0] <= '9';
        if (!(prevDigits && startsDigit) && !out.empty()) out += ' ';
        out += c;
        prevDigits = !c.empty() && std::ranges::all_of(c, [](char ch) { return ch >= '0' && ch <= '9'; });
    }
    return out;
}

// ---- dictionaries ------------------------------------------------------------------------

Expected<NLP> NLP::load(const std::filesystem::path& dir) {
    NLP n;
    auto list = [&](const char* file, std::vector<std::string>& out) -> Expected<void> {
        auto j = JSON::parseFile(dir / file);
        if (!j) return Unexpected(std::format("{}: {}", file, j.error()));
        for (const JSON& v : (*j)["list"].items()) out.push_back(v.string());
        std::ranges::sort(out, [](const std::string& a, const std::string& b) { return a.size() > b.size(); }); // longest match first
        for (const JSON& v : (*j)["keep"].items()) n.keepWhole_.insert(v.string());
        return {};
    };
    if (auto r = list("particles.json", n.particles_); !r) return Unexpected(r.error());
    if (auto r = list("endings.json", n.endings_); !r) return Unexpected(r.error());
    auto syn = JSON::parseFile(dir / "synonyms.json");
    if (!syn) return Unexpected("synonyms.json: " + syn.error());
    for (const auto& [lemma, words] : (*syn)["lemmas"].members()) {
        n.vocabulary_.insert(lemma);
        n.synonyms_[lemma] = lemma;
        for (const JSON& w : words.items()) n.synonyms_[w.string()] = lemma, n.vocabulary_.insert(w.string());
    }
    for (const JSON& w : (*syn)["fillers"].items()) n.fillers_.insert(w.string());
    for (const JSON& w : (*syn)["keep"].items()) n.keepWhole_.insert(w.string()), n.vocabulary_.insert(w.string());
    auto in = JSON::parseFile(dir / "intents.json");
    if (!in) return Unexpected("intents.json: " + in.error());
    for (const auto& [name, def] : (*in)["intents"].members()) {
        Intent& it = n.intents_[name];
        for (const auto& [lemma, w] : def["keywords"].members()) it.keywords[lemma] = w.number(1.0), n.vocabulary_.insert(lemma);
        for (const JSON& s : def["slots"].items()) it.slots.push_back(s.string());
        for (const JSON& e : def["examples"].items()) it.examples.push_back(e.string());
    }
    return n;
}

void NLP::addStation(const std::string& name) {
    std::string s = name;
    std::erase(s, ' ');
    if (s.empty()) return;
    if (endsWith(s, "역")) s.resize(s.size() - std::string("역").size());
    stations_.insert(s);
    vocabulary_.insert(s);
    keepWhole_.insert(s);
}

void NLP::addTerm(const std::string& word, const std::string& lemma) {
    synonyms_[word] = lemma;
    vocabulary_.insert(word);
    vocabulary_.insert(lemma);
}

std::string NLP::lemmaOf(const std::string& w) const {
    const auto it = synonyms_.find(w);
    return it == synonyms_.end() ? w : it->second;
}

// The dictionary form of a token: the token itself when known, else after removing an
// ending and/or a particle (longest first), preferring a known result.
std::string NLP::stem(const std::string& token) const {
    if (vocabulary_.contains(token) || keepWhole_.contains(token)) return token;
    std::string fallback;
    auto strip = [&](const std::string& t, const std::vector<std::string>& list, std::vector<std::string>& out) {
        for (const std::string& e : list)
            if (endsWith(t, e) || t == e) out.push_back(t.substr(0, t.size() - e.size()));
    };
    std::vector<std::string> a, b;
    strip(token, endings_, a);
    strip(token, particles_, a);
    for (const std::string& s : a) {
        if (s.empty() || vocabulary_.contains(s)) return s;
        strip(s, particles_, b); // "출발을요" → 출발을 → 출발
        strip(s, endings_, b);
    }
    for (const std::string& s : b)
        if (s.empty() || vocabulary_.contains(s)) return s;
    if (!a.empty()) fallback = a.front(); // longest ending / particle removed
    return fallback.empty() ? token : fallback;
}

std::optional<std::string> NLP::correct(const std::string& word) const {
    if (toUtf32(word).size() < 2) return std::nullopt;
    double best = 1.0;
    const std::string* hit = nullptr;
    for (const std::string& v : vocabulary_) {
        const double d = jamoDistance(word, v);
        if (d < best) best = d, hit = &v;
    }
    if (hit && best <= 0.34) return *hit;
    return std::nullopt;
}

Analysis NLP::analyse(std::string_view sentence) const {
    Analysis a;
    // punctuation → spaces; ASCII lower case
    std::u32string wide = toUtf32(sentence);
    for (char32_t& c : wide) {
        if (std::u32string_view(U".,?!~\"'()[]:;…·-").find(c) != std::u32string_view::npos) c = U' ';
        else if (c >= U'A' && c <= U'Z') c = c - U'A' + U'a';
    }
    const std::string clean = toUtf8(wide);
    a.normalised = normaliseNumbers(clean, keepWhole_);
    const std::vector<std::string> tokens = split(a.normalised);
    for (std::size_t i = 0; i < tokens.size(); ++i) {
        const std::string& t = tokens[i];
        if (fillers_.contains(t)) continue;
        // numbers and their units
        if (!t.empty() && t[0] >= '0' && t[0] <= '9') {
            std::size_t k = 0;
            while (k < t.size() && t[k] >= '0' && t[k] <= '9') ++k;
            const int value = std::atoi(t.substr(0, k).c_str());
            std::string unit = t.substr(k);
            const std::string next = i + 1 < tokens.size() ? tokens[i + 1] : std::string();
            if (!unit.empty() && !unit.starts_with("열차")) { // "101여차", "5열체이다": the recogniser's 열차
                const std::u32string u = toUtf32(unit);
                for (std::size_t n = 2; n <= std::min<std::size_t>(3, u.size()); ++n)
                    if (jamoDistance(toUtf8(u.substr(0, n)), "열차") <= 0.4) {
                        unit = "열차" + toUtf8(u.substr(n));
                        break;
                    }
            }
            const std::string prev = i > 0 ? lemmaOf(stem(tokens[i - 1])) : std::string();
            auto is = [&](const std::string& s, std::initializer_list<const char*> l) {
                return std::ranges::any_of(l, [&](const char* p) { return s.starts_with(p); });
            };
            if (is(unit, {"열차", "호", "편"}) || (unit.empty() && is(next, {"열차", "호"}))) a.slots.train = value;
            else if (is(unit, {"km", "키로", "킬로"}) || (unit.empty() && is(next, {"km", "키로", "킬로"})) || (i > 0 && tokens[i - 1] == "시속")) a.slots.speed = value;
            else a.slots.number = value;
            if (!unit.empty()) {
                const std::string u = lemmaOf(stem(unit));
                if (u == "열차") a.lemmas.push_back(u);
            }
            a.lemmas.push_back("#");
            continue;
        }
        std::string s = stem(t);
        if (s.empty()) continue; // a bare ending ("하겠습니다") or particle
        std::string w = t; // station names: with or without 역 / particles
        for (std::string cand : {t, s}) {
            if (endsWith(cand, "역")) cand.resize(cand.size() - std::string("역").size());
            if (stations_.contains(cand)) {
                a.slots.station = cand;
                s = cand;
                break;
            }
        }
        if (!vocabulary_.contains(s) && !a.slots.station.has_value()) {
            if (const auto c = correct(s)) {
                s = *c;
                if (stations_.contains(s)) a.slots.station = s;
            }
        }
        a.lemmas.push_back(lemmaOf(s));
    }
    // a lone number next to "열차" elsewhere: the train
    if (!a.slots.train && a.slots.number && std::ranges::find(a.lemmas, "열차") != a.lemmas.end()) a.slots.train = a.slots.number, a.slots.number.reset();
    return a;
}

Recognition NLP::recognise(std::string_view sentence, const std::vector<std::string>& candidates) const {
    Recognition r;
    r.analysis = analyse(sentence);
    const std::unordered_set<std::string> present(r.analysis.lemmas.begin(), r.analysis.lemmas.end());
    auto score = [&](const Intent& in) {
        std::vector<double> pos;
        double got = 0.0;
        for (const auto& [lemma, w] : in.keywords) {
            if (w > 0) pos.push_back(w);
            if (present.contains(lemma)) got += w;
        }
        std::ranges::sort(pos, std::greater{});
        // saying the two strongest words is enough
        const double full = pos.empty() ? 1.0 : pos[0] + (pos.size() > 1 ? pos[1] : 0.0);
        double s = std::max(0.0, got) / full;
        for (const std::string& slot : in.slots) {
            const Slots& v = r.analysis.slots;
            if ((slot == "train" && v.train) || (slot == "speed" && v.speed) || (slot == "station" && v.station) || (slot == "number" && v.number)) s += 0.1;
        }
        return std::min(s, 1.2);
    };
    for (const auto& [name, in] : intents_)
        if (candidates.empty() || std::ranges::find(candidates, name) != candidates.end()) r.ranked.push_back({name, score(in)});
    std::ranges::sort(r.ranked, std::greater{}, &IntentScore::score);
    if (!r.ranked.empty()) {
        const double best = r.ranked[0].score, second = r.ranked.size() > 1 ? r.ranked[1].score : 0.0;
        if (best >= acceptScore && best - second >= acceptMargin) r.intent = r.ranked[0].intent;
        else r.ambiguous = true;
    }
    return r;
}

std::string NLP::vocabularyFor(const std::vector<std::string>& intents) const {
    std::string out;
    for (const std::string& name : intents)
        if (const auto it = intents_.find(name); it != intents_.end())
            for (const std::string& e : it->second.examples) out += (out.empty() ? "" : " ") + e;
    return out;
}

} // namespace ots::voice

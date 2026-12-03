#pragma once
// Radio phrase understanding without a language model: rules and dictionaries only
// (content/nlp/ko/*.json).
//
//   normalise   punctuation, spacing, Korean numerals → digits ("삼백이십" → 320, "일공일" → 101)
//   morphology  longest-match particle and ending removal ("출발하겠습니다" → 출발),
//               domain words (stations from the route, railway terms) kept whole
//   lemmas      synonyms folded to one meaning (승인 / 좋습니다 / 오케이 → 허가)
//   correction  unknown words snapped to the nearest known word by jamo edit distance
//   intent      only the intents the radio procedure expects now are scored (keyword weights,
//               slots); a low or ambiguous score asks for a repeat
#include "phx/core/Types.hpp"
#include "util/Expected.hpp"

#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace ots::voice {

using namespace phx;

// ---- Hangul helpers ----------------------------------------------------------------------
std::u32string toUtf32(std::string_view s);
std::string toUtf8(std::u32string_view s);
// Syllables → conjoining jamo (initial, medial, final), other characters unchanged.
std::u32string jamo(std::u32string_view s);
// Levenshtein distance over jamo, divided by the longer length (0 equal … 1 unrelated).
double jamoDistance(std::string_view a, std::string_view b);
// Korean numerals in `s` → digits, skipping words in `keep` (e.g. 공사, 이상).
std::string normaliseNumbers(std::string_view s, const std::unordered_set<std::string>& keep = {});

// Text for the speech synthesiser: train numbers digit by digit as on the radio
// ("101열차" → "일공일 열차"), other numbers in Sino-Korean ("30킬로" → "삼십 킬로").
std::string speakable(std::string_view text);

struct Slots {
    std::optional<int> train;       // 열차 번호
    std::optional<double> speed;    // km/h
    std::optional<std::string> station;
    std::optional<int> number;      // any other number (section, track)
};

struct Analysis {
    std::string normalised;
    std::vector<std::string> lemmas; // in order
    Slots slots;
};

struct IntentScore {
    std::string intent;
    double score = 0.0;
};
struct Recognition {
    std::optional<std::string> intent; // accepted
    std::vector<IntentScore> ranked;   // candidates, best first
    Analysis analysis;
    bool ambiguous = false;            // ask for a repeat
};

class NLP {
public:
    // Loads particles.json, endings.json, synonyms.json, intents.json from `dir`.
    static Expected<NLP> load(const std::filesystem::path& dir);
    // Route vocabulary (station names), kept whole and used for corrections.
    void addStation(const std::string& name);
    void addTerm(const std::string& word, const std::string& lemma);

    [[nodiscard]] Analysis analyse(std::string_view sentence) const;
    // Scores `candidates` (all intents when empty).
    [[nodiscard]] Recognition recognise(std::string_view sentence, const std::vector<std::string>& candidates = {}) const;
    // Words that describe the expected intents (whisper initial prompt).
    [[nodiscard]] std::string vocabularyFor(const std::vector<std::string>& intents) const;

    double acceptScore = 0.5;   // fraction of the intent's keyword weight
    double acceptMargin = 0.12; // over the runner-up

private:
    struct Intent {
        std::map<std::string, double> keywords; // lemma → weight (negative: speaks against it)
        std::vector<std::string> slots;         // slots that add confidence when present
        std::vector<std::string> examples;      // phrasing hints for the recogniser prompt
    };
    [[nodiscard]] std::string lemmaOf(const std::string& word) const;
    [[nodiscard]] std::string stem(const std::string& token) const;
    [[nodiscard]] std::optional<std::string> correct(const std::string& word) const;
    std::vector<std::string> particles_, endings_; // longest first
    std::unordered_map<std::string, std::string> synonyms_; // surface → lemma
    std::unordered_set<std::string> vocabulary_;            // known stems (lemmas, surfaces, stations)
    std::unordered_set<std::string> stations_;
    std::unordered_set<std::string> fillers_;
    std::unordered_set<std::string> keepWhole_;             // not numerals, not stripped
    std::map<std::string, Intent> intents_;
};

} // namespace ots::voice

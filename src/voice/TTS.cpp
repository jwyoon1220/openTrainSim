#include "voice/TTS.hpp"

#include "util/Platform.hpp"

#include "phx/core/Log.hpp"
#include "phx/core/WAV.hpp"
#include "util/Text.hpp"

#include <sherpa-onnx/c-api.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>
#include <fstream>
#include <random>

#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace ots::voice {

namespace fs = std::filesystem;

struct TTS::Api {
    decltype(&SherpaOnnxCreateOfflineTts) create = nullptr;
    decltype(&SherpaOnnxDestroyOfflineTts) destroy = nullptr;
    decltype(&SherpaOnnxOfflineTtsSampleRate) sampleRate = nullptr;
    decltype(&SherpaOnnxOfflineTtsGenerateWithConfig) generate = nullptr;
    decltype(&SherpaOnnxDestroyOfflineTtsGeneratedAudio) destroyAudio = nullptr;
};

namespace {

void* openLibrary(const fs::path& p) {
#ifdef _WIN32
    return LoadLibraryExW(p.wstring().c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
#else
    return dlopen(p.string().c_str(), RTLD_NOW | RTLD_LOCAL);
#endif
}
void* symbol(void* lib, const char* name) {
#ifdef _WIN32
    return reinterpret_cast<void*>(GetProcAddress(static_cast<HMODULE>(lib), name));
#else
    return dlsym(lib, name);
#endif
}
std::string libraryError() {
#ifdef _WIN32
    return std::format("error {}", GetLastError());
#else
    const char* e = dlerror();
    return e ? e : "unknown";
#endif
}

// text → file name: punctuation and spaces removed
std::string clipKey(const std::string& text) {
    std::string k;
    for (char c : text)
        if (!std::strchr(" .,?!~\"'()[]:;-", c)) k += c;
    return k;
}

u64 fnv(std::string_view s) {
    u64 h = 1469598103934665603ull;
    for (char c : s) h = (h ^ u8(c)) * 1099511628211ull;
    return h;
}

fs::path firstExisting(std::initializer_list<fs::path> list) {
    std::error_code ec;
    for (const fs::path& p : list)
        if (fs::exists(p, ec)) return p;
    return {};
}

} // namespace

TTSSettings defaultTtsSettings() {
    TTSSettings s;
    const fs::path base = firstExisting({executableDir() / "data/voice", fs::path(OTS_CONTENT_DIR) / "../data/voice"});
    std::error_code ec;
    if (!base.empty()) {
        for (const auto& e : fs::directory_iterator(base, ec)) {
            const std::string n = e.path().filename().string();
#ifdef _WIN32
            const char* libName = "sherpa-onnx-c-api.dll";
            const fs::path lib = e.path() / "lib" / libName;
            const fs::path lib2 = e.path() / "bin" / libName;
#else
            const fs::path lib = e.path() / "lib/libsherpa-onnx-c-api.so";
            const fs::path lib2 = lib;
#endif
            if (n.starts_with("sherpa-onnx-v")) s.library = fs::exists(lib, ec) ? lib : lib2;
            else if (n.find("supertonic") != std::string::npos && e.is_directory(ec)) s.model = e.path();
        }
        s.clips = base / "clips";
    }
    s.cache = userCacheDir() / "tts";
    return s;
}

TTS::~TTS() {
    {
        std::lock_guard l(m_);
        quit_ = true;
    }
    cv_.notify_all();
    worker_.join();
    if (tts_ && api_) api_->destroy(static_cast<const SherpaOnnxOfflineTts*>(tts_));
    // the library stays loaded: onnxruntime does not like being unloaded
}

Expected<std::unique_ptr<TTS>> TTS::start(const TTSSettings& settings) {
    if (settings.library.empty() || settings.model.empty()) return Unexpected("no speech synthesis installed (tools/FetchVoice.sh)");
    std::unique_ptr<TTS> t(new TTS());
    t->s_ = settings;
    t->lib_ = openLibrary(settings.library);
    if (!t->lib_) return Unexpected(std::format("{}: {}", settings.library.string(), libraryError()));
    t->api_ = std::make_unique<Api>();
    Api& a = *t->api_;
    a.create = reinterpret_cast<decltype(a.create)>(symbol(t->lib_, "SherpaOnnxCreateOfflineTts"));
    a.destroy = reinterpret_cast<decltype(a.destroy)>(symbol(t->lib_, "SherpaOnnxDestroyOfflineTts"));
    a.sampleRate = reinterpret_cast<decltype(a.sampleRate)>(symbol(t->lib_, "SherpaOnnxOfflineTtsSampleRate"));
    a.generate = reinterpret_cast<decltype(a.generate)>(symbol(t->lib_, "SherpaOnnxOfflineTtsGenerateWithConfig"));
    a.destroyAudio = reinterpret_cast<decltype(a.destroyAudio)>(symbol(t->lib_, "SherpaOnnxDestroyOfflineTtsGeneratedAudio"));
    if (!a.create || !a.destroy || !a.sampleRate || !a.generate || !a.destroyAudio) return Unexpected("sherpa-onnx: missing functions (version?)");

    const fs::path& m = settings.model;
    const std::string dp = (m / "duration_predictor.int8.onnx").string(), te = (m / "text_encoder.int8.onnx").string(),
                      ve = (m / "vector_estimator.int8.onnx").string(), vo = (m / "vocoder.int8.onnx").string(), js = (m / "tts.json").string(),
                      ui = (m / "unicode_indexer.bin").string(), vs = (m / "voice.bin").string();
    SherpaOnnxOfflineTtsConfig cfg{};
    cfg.model.supertonic = {dp.c_str(), te.c_str(), ve.c_str(), vo.c_str(), js.c_str(), ui.c_str(), vs.c_str()};
    cfg.model.num_threads = settings.threads;
    cfg.model.provider = "cpu";
    cfg.max_num_sentences = 1;
    cfg.silence_scale = 0.2f;
    t->tts_ = a.create(&cfg);
    if (!t->tts_) return Unexpected(std::format("sherpa-onnx could not load the model in {}", m.string()));
    t->rate_ = a.sampleRate(static_cast<const SherpaOnnxOfflineTts*>(t->tts_));
    t->worker_ = phx::kernel::ServiceThread("phx-tts", [p = t.get()](std::stop_token) { p->run(); });
    return t;
}

std::optional<PCM> TTS::fromClip(const std::string& text) const {
    if (s_.clips.empty()) return std::nullopt;
    const fs::path f = s_.clips / fs::u8path(clipKey(text) + ".wav");
    std::error_code ec;
    if (!fs::exists(f, ec)) return std::nullopt;
    auto p = readWav(f);
    if (!p) return phx::log::warn("{}: {}", f.string(), p.error()), std::nullopt;
    return std::move(*p);
}

static std::string cacheName(const TTSSettings& s, const std::string& text) {
    return std::format("{:016x}.f32", fnv(std::format("{}|{}|{}|{}|{}", text, s.lang, s.speed, s.steps, s.model.filename().string())));
}

std::optional<PCM> TTS::fromCache(const std::string& text) const {
    if (s_.cache.empty()) return std::nullopt;
    const auto bytes = readBinaryFile(s_.cache / cacheName(s_, text));
    std::int32_t rate = 0;
    if (!bytes || bytes->size() < 4) return std::nullopt;
    std::memcpy(&rate, bytes->data(), 4);
    if (rate <= 0) return std::nullopt;
    PCM p;
    p.sampleRate = rate;
    p.samples.resize((bytes->size() - 4) / 4);
    std::memcpy(p.samples.data(), bytes->data() + 4, p.samples.size() * 4);
    return p;
}

void TTS::toCache(const std::string& text, const PCM& p) const {
    if (s_.cache.empty()) return;
    std::error_code ec;
    fs::create_directories(s_.cache, ec);
    const fs::path f = s_.cache / cacheName(s_, text), tmp = fs::path(f).concat(".tmp");
    {
        std::ofstream o(tmp, std::ios::binary | std::ios::trunc);
        const std::int32_t rate = p.sampleRate;
        o.write(reinterpret_cast<const char*>(&rate), 4);
        o.write(reinterpret_cast<const char*>(p.samples.data()), std::streamsize(p.samples.size() * 4));
        if (!o) return;
    }
    fs::rename(tmp, f, ec);
}

Expected<PCM> TTS::synthesise(const std::string& text) {
    if (auto c = fromClip(text)) return std::move(*c);
    if (auto c = fromCache(text)) return std::move(*c);
    const auto t0 = std::chrono::steady_clock::now();
    const std::string extra = std::format(R"({{"lang":"{}"}})", s_.lang);
    SherpaOnnxGenerationConfig g{};
    g.speed = s_.speed;
    g.sid = 0;
    g.num_steps = s_.steps;
    g.silence_scale = 0.2f;
    g.extra = extra.c_str();
    const SherpaOnnxGeneratedAudio* a = api_->generate(static_cast<const SherpaOnnxOfflineTts*>(tts_), text.c_str(), &g, nullptr, nullptr);
    if (!a || a->n <= 0) {
        if (a) api_->destroyAudio(a);
        return Unexpected(std::format("synthesis failed: {}", text));
    }
    PCM p;
    p.samples.assign(a->samples, a->samples + a->n);
    p.sampleRate = a->sample_rate;
    api_->destroyAudio(a);
    lastSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    toCache(text, p);
    return p;
}

void TTS::say(std::string text) {
    {
        std::lock_guard l(m_);
        todo_.push_back(std::move(text));
    }
    cv_.notify_one();
}

std::optional<PCM> TTS::poll() {
    std::lock_guard l(m_);
    if (done_.empty()) return std::nullopt;
    PCM p = std::move(done_.front());
    done_.pop_front();
    return p;
}

void TTS::run() {
    for (;;) {
        std::string text;
        {
            std::unique_lock l(m_);
            cv_.wait(l, [&] { return quit_ || !todo_.empty(); });
            if (quit_) return;
            text = std::move(todo_.front());
            todo_.pop_front();
        }
        auto p = synthesise(text);
        if (!p) {
            phx::log::warn("TTS: {}", p.error());
            continue;
        }
        std::lock_guard l(m_);
        done_.push_back(std::move(*p));
    }
}

// ---- radio filter ------------------------------------------------------------------------

namespace {

struct Biquad {
    double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0, z1 = 0, z2 = 0;
    static Biquad make(bool highPass, double f, double rate, double q = 0.7071) {
        const double w = 2.0 * 3.14159265358979 * f / rate, c = std::cos(w), al = std::sin(w) / (2.0 * q), a0 = 1.0 + al;
        Biquad b;
        if (highPass) b.b0 = (1 + c) / 2 / a0, b.b1 = -(1 + c) / a0, b.b2 = (1 + c) / 2 / a0;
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

std::vector<std::int16_t> radioTransmission(const PCM& voice, int outRate, u32 seed) {
    std::mt19937 rng(seed);
    std::normal_distribution<double> noise(0.0, 1.0);
    // resample (linear: the band ends at 3.4 kHz anyway)
    std::vector<double> v;
    if (voice.sampleRate > 0 && !voice.samples.empty()) {
        const double step = double(voice.sampleRate) / outRate;
        const std::size_t n = std::size_t(double(voice.samples.size()) / step);
        v.resize(n);
        for (std::size_t i = 0; i < n; ++i) {
            const double x = double(i) * step;
            const std::size_t k = std::size_t(x);
            const double f = x - double(k);
            const double a = voice.samples[std::min(k, voice.samples.size() - 1)], b = voice.samples[std::min(k + 1, voice.samples.size() - 1)];
            v[i] = a + (b - a) * f;
        }
    }
    // level: RMS of the voiced part → a fixed loudness
    double sum = 0;
    std::size_t voiced = 0;
    for (double x : v)
        if (std::abs(x) > 0.01) sum += x * x, ++voiced;
    const double rms = voiced ? std::sqrt(sum / double(voiced)) : 1.0;
    const double gain = 0.16 / std::max(rms, 1e-4);
    const auto ms = [&](double t) { return std::size_t(t * outRate / 1000.0); };
    std::vector<double> out;
    out.reserve(v.size() + ms(600));
    // key-up: carrier noise and a click
    for (std::size_t i = 0; i < ms(90); ++i) out.push_back(noise(rng) * 0.05 + (i < ms(4) ? 0.5 * std::sin(i * 0.9) : 0.0));
    for (double x : v) out.push_back(x * gain + noise(rng) * 0.012);
    // roger beep, then the squelch tail
    for (std::size_t i = 0; i < ms(110); ++i) out.push_back(0.18 * std::sin(2.0 * 3.14159265358979 * 1750.0 * double(i) / outRate) + noise(rng) * 0.01);
    for (std::size_t i = 0, n = ms(220); i < n; ++i) out.push_back(noise(rng) * 0.22 * (1.0 - double(i) / double(n)));
    // band 300–3400 Hz (two sections each side), soft saturation
    Biquad h1 = Biquad::make(true, 300, outRate), h2 = Biquad::make(true, 300, outRate), l1 = Biquad::make(false, 3400, outRate), l2 = Biquad::make(false, 3400, outRate);
    std::vector<std::int16_t> pcm(out.size());
    const double drive = 1.8, norm = std::tanh(drive);
    for (std::size_t i = 0; i < out.size(); ++i) {
        const double y = l2(l1(h2(h1(out[i]))));
        pcm[i] = std::int16_t(std::clamp(std::tanh(y * drive * 2.2) / norm * 0.8, -1.0, 1.0) * 32767.0);
    }
    return pcm;
}

// ---- WAV ---------------------------------------------------------------------------------

Expected<PCM> readWav(const fs::path& file) {
    phx::PCMMono16 w;
    std::string error;
    if (!phx::loadWav(file, w, error)) return Unexpected("WAV: " + error);
    PCM out;
    out.sampleRate = w.sampleRate;
    out.samples.resize(w.samples.size());
    std::ranges::transform(w.samples, out.samples.begin(), [](std::int16_t v) { return float(v) / 32768.0f; });
    return out;
}

bool writeWav(const fs::path& file, std::span<const std::int16_t> s, int rate) { return phx::writeWav(file, s, rate); }

} // namespace ots::voice

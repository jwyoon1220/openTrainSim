#include "voice/STT.hpp"

#include "util/Platform.hpp"

#include "phx/core/Log.hpp"

#include <whisper.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>

namespace ots::voice {

namespace fs = std::filesystem;

// whisper.cpp, loaded at run time (see cmake/Voice.cmake)
namespace {
struct WhisperApi {
    decltype(&whisper_log_set) logSet = nullptr;
    decltype(&whisper_context_default_params) contextDefaults = nullptr;
    decltype(&whisper_init_from_file_with_params) init = nullptr;
    decltype(&whisper_free) free = nullptr;
    decltype(&whisper_full_default_params) fullDefaults = nullptr;
    decltype(&whisper_full) full = nullptr;
    decltype(&whisper_full_n_segments) segments = nullptr;
    decltype(&whisper_full_get_segment_text) segmentText = nullptr;
    bool ok = false;
    std::string error;
};
const WhisperApi& whisperApi() {
    static const WhisperApi api = [] {
        WhisperApi a;
        std::error_code ec;
        fs::path lib = executableDir() / fs::path(OTS_WHISPER_LIB).filename();
        if (!fs::exists(lib, ec)) lib = OTS_WHISPER_LIB;
#ifdef _WIN32
        void* h = LoadLibraryExW(lib.wstring().c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        auto sym = [&](const char* n) { return reinterpret_cast<void*>(GetProcAddress(static_cast<HMODULE>(h), n)); };
#else
#if defined(__SANITIZE_ADDRESS__)
        constexpr int kDeepBind = 0; // the sanitizer runtime refuses RTLD_DEEPBIND (sanitizer builds only)
#else
        constexpr int kDeepBind = RTLD_DEEPBIND;
#endif
        void* h = dlopen(lib.string().c_str(), RTLD_NOW | RTLD_LOCAL | kDeepBind);
        auto sym = [&](const char* n) { return dlsym(h, n); };
#endif
        if (!h) {
#ifndef _WIN32
            a.error = dlerror();
#endif
            a.error = "cannot load " + lib.string() + " " + a.error;
            return a;
        }
        a.logSet = reinterpret_cast<decltype(a.logSet)>(sym("whisper_log_set"));
        a.contextDefaults = reinterpret_cast<decltype(a.contextDefaults)>(sym("whisper_context_default_params"));
        a.init = reinterpret_cast<decltype(a.init)>(sym("whisper_init_from_file_with_params"));
        a.free = reinterpret_cast<decltype(a.free)>(sym("whisper_free"));
        a.fullDefaults = reinterpret_cast<decltype(a.fullDefaults)>(sym("whisper_full_default_params"));
        a.full = reinterpret_cast<decltype(a.full)>(sym("whisper_full"));
        a.segments = reinterpret_cast<decltype(a.segments)>(sym("whisper_full_n_segments"));
        a.segmentText = reinterpret_cast<decltype(a.segmentText)>(sym("whisper_full_get_segment_text"));
        a.ok = a.logSet && a.contextDefaults && a.init && a.free && a.fullDefaults && a.full && a.segments && a.segmentText;
        if (!a.ok) a.error = "whisper: missing functions";
        return a;
    }();
    return api;
}
} // namespace

STTSettings defaultSttSettings() {
    STTSettings s;
    std::error_code ec;
    for (const fs::path& base : {executableDir() / "data/voice", fs::path(OTS_CONTENT_DIR) / "../data/voice"}) {
        if (!fs::is_directory(base, ec)) continue;
        std::vector<fs::path> models;
        for (const auto& e : fs::directory_iterator(base, ec))
            if (e.path().filename().string().starts_with("ggml-") && e.path().extension() == ".bin") models.push_back(e.path());
        std::ranges::sort(models);
        if (!models.empty()) {
            s.model = models.front();
            break;
        }
    }
    // on the GPU the CPU threads only feed it (and ggml's spin-waiting threads would take cores from the game)
    s.threads = 2;
    // overrides (tests, tuning): OTS_STT_MODEL=<file>, OTS_STT_GPU=0/1, OTS_STT_BEAM=n, OTS_STT_THREADS=n
    if (const char* m = std::getenv("OTS_STT_MODEL"); m && *m) s.model = m;
    if (const char* g = std::getenv("OTS_STT_GPU"); g && *g) s.gpu = *g != '0';
    if (const char* b = std::getenv("OTS_STT_BEAM"); b && *b) s.beam = std::max(1, std::atoi(b));
    if (const char* t = std::getenv("OTS_STT_THREADS"); t && *t) s.threads = std::max(1, std::atoi(t));
    else if (!s.gpu) s.threads = std::clamp(int(std::thread::hardware_concurrency()) / 2, 2, 8);
    if (const char* c = std::getenv("OTS_STT_FULLCTX"); c && *c == '1') s.fitContext = false;
    return s;
}

STT::~STT() {
    {
        std::lock_guard l(m_);
        quit_ = true;
    }
    cv_.notify_all();
    worker_.join();
    if (ctx_) whisperApi().free(ctx_);
}

Expected<std::unique_ptr<STT>> STT::start(const STTSettings& settings) {
    std::error_code ec;
    if (settings.model.empty() || !fs::exists(settings.model, ec)) return Unexpected("no speech recognition model (tools/FetchVoice.sh)");
    const WhisperApi& w = whisperApi();
    if (!w.ok) return Unexpected(w.error);
    std::unique_ptr<STT> s(new STT());
    s->s_ = settings;
    w.logSet([](ggml_log_level level, const char* text, void*) {
        if (level >= GGML_LOG_LEVEL_ERROR) phx::log::warn("whisper: {}", text);
    }, nullptr);
    whisper_context_params cp = w.contextDefaults();
    cp.use_gpu = settings.gpu;
    cp.flash_attn = settings.gpu;
    phx::log::info("Speech recognition: {} ({}, beam {}, {} threads{})", settings.model.filename().string(), settings.gpu ? "GPU" : "CPU", settings.beam, settings.threads, settings.fitContext ? ", fitted context" : "");
    s->ctx_ = w.init(settings.model.string().c_str(), cp);
    if (!s->ctx_) return Unexpected("whisper: cannot load " + settings.model.string());
    const std::vector<float> silence(16000, 0.0f); // first run compiles GPU kernels: do it now
    s->recogniseNow(silence, {});
    s->worker_ = phx::kernel::ServiceThread("phx-stt", [p = s.get()](std::stop_token) { p->run(); });
    return s;
}

STTResult STT::recogniseNow(std::span<const float> samples, const std::string& prompt) {
    std::lock_guard lock(run_);
    const auto t0 = std::chrono::steady_clock::now();
    const WhisperApi& w = whisperApi();
    whisper_full_params p = w.fullDefaults(s_.beam > 1 ? WHISPER_SAMPLING_BEAM_SEARCH : WHISPER_SAMPLING_GREEDY);
    p.beam_search.beam_size = s_.beam;
    p.language = s_.language.c_str();
    p.n_threads = s_.threads;
    // whisper pads every clip to 30 s and encodes all of it; a radio phrase is a few seconds, so
    // encode only that much (50 frames per second, some margin): a fraction of the GPU work
    if (s_.fitContext) p.audio_ctx = std::clamp(int(double(samples.size()) / 16000.0 * 50.0) + 128, 384, 1500);
    p.translate = false;
    p.no_context = true;
    p.single_segment = true;
    p.no_timestamps = true;
    p.print_progress = p.print_realtime = p.print_special = p.print_timestamps = false;
    p.suppress_blank = true;
    p.initial_prompt = prompt.empty() ? nullptr : prompt.c_str();
    p.temperature_inc = 0.0f; // no fallback re-decodes: radio phrases are short
    STTResult r;
    if (w.full(ctx_, p, samples.data(), int(samples.size())) == 0)
        for (int i = 0, n = w.segments(ctx_); i < n; ++i) r.text += w.segmentText(ctx_, i);
    while (!r.text.empty() && r.text.front() == ' ') r.text.erase(r.text.begin());
    r.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    return r;
}

void STT::recognise(std::vector<float> samples, std::string prompt) {
    {
        std::lock_guard l(m_);
        todo_.emplace_back(std::move(samples), std::move(prompt));
    }
    cv_.notify_one();
}

std::optional<STTResult> STT::poll() {
    std::lock_guard l(m_);
    if (done_.empty()) return std::nullopt;
    STTResult r = std::move(done_.front());
    done_.pop_front();
    return r;
}

void STT::run() {
#ifdef __linux__
    setpriority(PRIO_PROCESS, pid_t(syscall(SYS_gettid)), 10); // below the game; ggml's threads inherit it
#endif
    for (;;) {
        std::pair<std::vector<float>, std::string> job;
        {
            std::unique_lock l(m_);
            cv_.wait(l, [&] { return quit_ || !todo_.empty(); });
            if (quit_) return;
            job = std::move(todo_.front());
            todo_.pop_front();
        }
        STTResult r = recogniseNow(job.first, job.second);
        std::lock_guard l(m_);
        done_.push_back(std::move(r));
    }
}

std::vector<float> resample(std::span<const float> in, int from, int to) {
    if (from == to || in.empty()) return {in.begin(), in.end()};
    // windowed-sinc would be better; a 2-tap box pre-filter + linear is enough for speech
    const double step = double(from) / to;
    std::vector<float> out(std::size_t(double(in.size()) / step));
    const int taps = std::max(1, int(step));
    for (std::size_t i = 0; i < out.size(); ++i) {
        const double x = double(i) * step;
        const std::size_t k = std::size_t(x);
        double acc = 0;
        int n = 0;
        for (int t = 0; t < taps && k + std::size_t(t) < in.size(); ++t, ++n) acc += in[k + std::size_t(t)];
        out[i] = float(n ? acc / n : 0.0);
    }
    return out;
}

std::vector<float> trimSilence(std::span<const float> s, int rate) {
    const std::size_t win = std::size_t(rate / 50); // 20 ms
    if (s.size() < win * 3) return {};
    std::vector<double> e;
    for (std::size_t i = 0; i + win <= s.size(); i += win) {
        double sum = 0;
        for (std::size_t k = 0; k < win; ++k) sum += double(s[i + k]) * s[i + k];
        e.push_back(std::sqrt(sum / double(win)));
    }
    std::vector<double> sorted = e;
    std::ranges::sort(sorted);
    const double floor = sorted[sorted.size() / 10];               // quietest 10 %: background
    const double threshold = std::max(floor * 3.0, 0.008);
    std::size_t first = e.size(), last = 0, voiced = 0;
    for (std::size_t i = 0; i < e.size(); ++i)
        if (e[i] > threshold) first = std::min(first, i), last = i, ++voiced;
    if (voiced < 8) return {}; // under 160 ms of speech
    const std::size_t pad = 10; // 200 ms either side
    const std::size_t a = (first > pad ? first - pad : 0) * win, b = std::min(s.size(), (last + pad + 1) * win);
    return {s.begin() + std::ptrdiff_t(a), s.begin() + std::ptrdiff_t(b)};
}

} // namespace ots::voice

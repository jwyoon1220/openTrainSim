#pragma once
// A frame trace in the Chrome trace event format (chrome://tracing, ui.perfetto.dev): every CPU
// stage of every frame on the main (game) thread's row, the render thread's stages on its own
// row, every GPU pass on the GPU's row. Kept in memory
// (the last kMax events) and written at the end (openTrainSim --trace out.json).
#include <chrono>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

namespace ots {

class TraceWriter {
public:
    using Clock = std::chrono::steady_clock;
    static constexpr std::size_t kMax = 400000;
    enum Row : int { Main = 1, Gpu = 2, Render = 3 };
    explicit TraceWriter(std::filesystem::path file) : file_(std::move(file)), epoch_(Clock::now()) {}
    ~TraceWriter() { write(); }
    TraceWriter(const TraceWriter&) = delete;
    TraceWriter& operator=(const TraceWriter&) = delete;

    [[nodiscard]] double us(Clock::time_point t) const { return std::chrono::duration<double, std::micro>(t - epoch_).count(); }
    void add(std::string_view name, Row row, double startUs, double durationUs) {
        events_.push_back({std::string(name), row, startUs, durationUs});
        if (events_.size() > kMax) events_.pop_front();
    }
    bool write() const {
        std::ofstream out(file_, std::ios::binary);
        if (!out) return false;
        out << "{\"traceEvents\":[\n";
        out << "{\"name\":\"thread_name\",\"ph\":\"M\",\"pid\":1,\"tid\":1,\"args\":{\"name\":\"main (CPU)\"}},\n";
        out << "{\"name\":\"thread_name\",\"ph\":\"M\",\"pid\":1,\"tid\":2,\"args\":{\"name\":\"GPU\"}},\n";
        out << "{\"name\":\"thread_name\",\"ph\":\"M\",\"pid\":1,\"tid\":3,\"args\":{\"name\":\"render thread (CPU)\"}}";
        for (const Event& e : events_)
            out << ",\n{\"name\":\"" << e.name << "\",\"ph\":\"X\",\"pid\":1,\"tid\":" << int(e.row) << ",\"ts\":" << std::fixed << e.start << ",\"dur\":" << e.duration << "}";
        out << "\n]}\n";
        return bool(out);
    }

private:
    struct Event {
        std::string name;
        Row row;
        double start, duration;
    };
    std::filesystem::path file_;
    Clock::time_point epoch_;
    std::deque<Event> events_;
};

} // namespace ots

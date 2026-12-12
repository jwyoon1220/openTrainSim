// phxctl: looks into running PHX runtimes (docs/engine-kernel.md 6.9). Every runtime listens on
// 127.0.0.1 (the port is in <temp>/phx-<pid>.port) and answers one command per connection with
// the kernel's diagnostics snapshot (JSON) — the same data the in-game monitor shows.
//
//   phxctl ps                              running runtimes
//   phxctl [--pid N | --port N] <view>     modules services threads sched objects ipc resources
//                                          counters sections events memory gc top json
//   phxctl [--pid N | --port N] inspect <handle>   what a handle (hex) names
//   phxctl [--pid N | --port N] shutdown   asks the runtime to shut down
//   phxctl [--pid N | --port N] event <text>
// Without --pid/--port: the only running runtime (or the newest, with a note).
#include "phx/abi/Handle.h"
#include "phx/host/Host.hpp"
#include "util/JSON.hpp"

#include <array>
#include <algorithm>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <format>
#include <string>
#include <vector>

using ots::JSON;

namespace {

const PhxOsalApi& O() { return phx::host::osal(); }

struct Runtime {
    uint64_t pid = 0;
    unsigned port = 0;
};

std::string tempDir() {
    char b[1024];
    uint64_t n = 0;
    return O().tempDirectory(b, sizeof b, &n) == PHX_OK ? std::string(b, std::size_t(n)) : std::string("/tmp");
}

std::vector<Runtime> runtimes() {
    std::vector<Runtime> out;
    const std::string dir = tempDir();
    PhxOsalDirectory* d = nullptr;
    if (O().directoryOpen({dir.data(), dir.size()}, &d) != PHX_OK) return out;
    PhxDirectoryEntry e{};
    while (O().directoryNext(d, &e) != PHX_E_NOT_FOUND) {
        const std::string name = e.name;
        if (!name.starts_with("phx-") || !name.ends_with(".port")) continue;
        Runtime r;
        r.pid = std::strtoull(name.c_str() + 4, nullptr, 10);
        const std::string path = dir + "/" + name;
        PhxOsalFile* f = nullptr;
        if (O().fileOpen({path.data(), path.size()}, PHX_FILE_READ, &f) != PHX_OK) continue;
        char b[32]{};
        uint64_t got = 0;
        O().fileRead(f, b, sizeof b - 1, &got);
        O().fileClose(f);
        r.port = unsigned(std::strtoul(b, nullptr, 10));
        if (r.port) out.push_back(r);
    }
    O().directoryClose(d);
    std::ranges::sort(out, {}, &Runtime::pid);
    return out;
}

// One command, the whole answer ("" if the runtime does not answer: a stale port file).
std::string ask(unsigned port, const std::string& command) {
    PhxOsalSocket* s = nullptr;
    if (O().socketCreate(PHX_SOCKET_TCP, &s) != PHX_OK) return {};
    const PhxSocketAddress a{{127, 0, 0, 1}, uint16_t(port), 0};
    std::string answer;
    if (O().socketConnect(s, &a) == PHX_OK) {
        const std::string line = command + "\n";
        uint64_t n = 0;
        O().socketSend(s, line.data(), line.size(), &n);
        char b[65536];
        while (O().socketReceive(s, b, sizeof b, &n) == PHX_OK && n > 0) answer.append(b, std::size_t(n));
    }
    O().socketClose(s);
    return answer;
}

std::string col(const std::string& s, std::size_t w) { return s.size() >= w ? s.substr(0, w - 1) + " " : s + std::string(w - s.size(), ' '); }
std::string num(double v) { return std::format("{:.0f}", v); }
std::string bytes(double b) { return b >= 1048576.0 ? std::format("{:.1f} MB", b / 1048576.0) : std::format("{:.0f} KB", b / 1024.0); }

void table(const JSON& rows, const std::vector<std::pair<std::string, std::size_t>>& cols) {
    std::string h;
    for (const auto& [name, w] : cols) h += col(name, w);
    std::puts(h.c_str());
    for (const JSON& r : rows.items()) {
        std::string line;
        for (const auto& [name, w] : cols) {
            const JSON& v = r[name];
            line += col(v.isString() ? v.string() : v.isBool() ? (v.boolean() ? "yes" : "no") : v.isNumber() ? (v.number() == double((long long)v.number()) ? std::format("{}", (long long)v.number()) : std::format("{:.2f}", v.number())) : "", w);
        }
        std::puts(line.c_str());
    }
}

int view(const JSON& j, const std::string& what) {
    const JSON& rt = j["runtime"];
    if (what == "modules") table(j["modules"], {{"name", 22}, {"version", 9}, {"state", 12}, {"handle", 18}, {"path", 60}});
    else if (what == "services") table(j["services"], {{"name", 22}, {"version", 9}, {"owner", 18}});
    else if (what == "threads") {
        table(j["threads"], {{"id", 5}, {"role", 12}, {"name", 26}, {"osId", 10}});
        if (j["oversubscribed"].boolean()) std::puts("(more busy threads than hardware threads)");
    } else if (what == "sched") {
        const JSON& s = j["scheduler"];
        std::printf("workers %s, running %s, deferred by reservation %s / by budget %s, jobs %s, steals %s\n", num(s.num("workers", 0)).c_str(), num(s.num("running", 0)).c_str(),
                    num(s.num("deferredByReservation", 0)).c_str(), num(s.num("deferredByBudget", 0)).c_str(), num(s.num("jobs", 0)).c_str(), num(s.num("steals", 0)).c_str());
        table(s["levels"], {{"level", 10}, {"queued", 8}, {"submitted", 11}, {"executed", 10}, {"cancelled", 11}, {"waitAvgUs", 11}, {"waitMaxUs", 11}, {"runAvgUs", 10}});
    } else if (what == "objects") {
        table(j["objects"], {{"kind", 6}, {"name", 16}, {"owner", 14}, {"live", 8}, {"created", 9}, {"destroyed", 11}, {"staleAccesses", 15}});
        for (const auto& [section, v] : j["sections"].members())
            if (v.has("objects")) std::printf("-- %s\n", section.c_str()), table(v["objects"], {{"kind", 6}, {"name", 16}, {"owner", 14}, {"live", 8}, {"created", 9}, {"destroyed", 11}, {"staleAccesses", 15}});
    } else if (what == "ipc") table(j["ipc"], {{"port", 22}, {"capacity", 10}, {"depth", 7}, {"sent", 10}, {"received", 10}, {"rejectedFull", 14}, {"highWater", 10}});
    else if (what == "resources") table(j["resources"], {{"pool", 22}, {"count", 9}, {"cpuBytes", 12}, {"gpuBytes", 12}, {"pending", 9}});
    else if (what == "counters") table(j["counters"], {{"name", 32}, {"kind", 9}, {"owner", 16}, {"value", 14}});
    else if (what == "events") {
        for (const JSON& e : j["events"].items()) std::printf("%9.3f %-5s %-12s %s\n", e.num("t", 0), e.str("level").c_str(), e.str("source").c_str(), e.str("text").c_str());
    } else if (what == "sections") {
        for (const auto& [section, v] : j["sections"].members()) std::printf("%s\n", section.c_str());
    } else if (what == "memory") {
        const JSON& m = j["sections"]["memory"];
        if (m.isNull()) std::puts("no memory section (the allocator registry is not running in this runtime)");
        else table(m["allocators"], {{"name", 24}, {"kind", 10}, {"owner", 14}, {"bytes", 14}, {"peak", 14}, {"allocations", 12}, {"budget", 14}});
        const JSON& h = j["sections"]["heap"];
        if (!h.isNull())
            std::printf("heap: %s, hardening %s, tracking %s%s, mapped %s, active %s, dirty %s, purged %s\n", h["replacesMalloc"].number() ? "malloc" : "explicit only",
                        num(h.num("hardenLevel", 0)).c_str(), std::array{"off", "counters", "full"}[std::size_t(h.num("tracking", 0)) % 3], h["policyLocked"].number() ? ", locked" : "",
                        bytes(h.num("mapped", 0)).c_str(), bytes(h.num("active", 0)).c_str(), bytes(h.num("dirty", 0)).c_str(), bytes(h.num("purged", 0)).c_str());
    } else if (what == "memory tags") {
        const JSON& h = j["sections"]["heap"];
        if (h.isNull()) std::puts("no heap section");
        else table(h["tags"], {{"name", 28}, {"allocations", 13}, {"bytes", 16}, {"frees", 13}, {"liveCount", 11}, {"liveBytes", 14}});
    } else if (what == "memory pools") {
        const JSON& h = j["sections"]["heap"];
        if (h.isNull()) std::puts("no heap section");
        else table(h["pools"], {{"name", 24}, {"blockSize", 10}, {"slabs", 8}, {"emptySlabs", 11}, {"live", 10}, {"allocations", 13}});
    } else if (what == "memory gpu") {
        const JSON& g = j["sections"]["gpu"];
        if (g.isNull()) std::puts("no gpu section (no renderer in this runtime)");
        else {
            table(g["heaps"], {{"heap", 6}, {"deviceLocal", 12}, {"usage", 14}, {"budget", 14}, {"blocks", 14}, {"allocations", 14}});
            table(g["uses"], {{"use", 10}, {"bytes", 14}, {"count", 8}, {"peak", 14}, {"budget", 14}});
            table(g["pools"], {{"name", 10}, {"blocks", 8}, {"blockBytes", 14}, {"allocations", 12}, {"allocationBytes", 16}});
        }
    } else if (what == "memory hot") {
        const JSON& h = j["sections"]["heap"];
        if (h.isNull() || h.num("tracking", 0) != 2) std::puts("full tracking is off (start the program with PHX_MEM_TRACK=full)");
        else
            for (const JSON& site : h["hot"].items()) {
                std::printf("%-20s ~%-10s %12s\n", site.str("tag").c_str(), num(site.num("count", 0)).c_str(), bytes(site.num("bytes", 0)).c_str());
                for (const JSON& f : site["stack"].items()) std::printf("    %s\n", f.string().c_str());
            }
    } else if (what == "memory leaks") {
        const JSON& h = j["sections"]["heap"];
        if (h.isNull()) std::puts("no heap section");
        else if (h.num("tracking", 0) != 2) std::puts("full tracking is off (start the program with PHX_MEM_TRACK=full)");
        else {
            std::printf("%s live allocations, %s tracked\n", num(h.num("trackedCount", 0)).c_str(), bytes(h.num("trackedBytes", 0)).c_str());
            for (const JSON& site : h["sites"].items()) {
                std::printf("%-20s x%-8s %12s\n", site.str("tag").c_str(), num(site.num("count", 0)).c_str(), bytes(site.num("bytes", 0)).c_str());
                for (const JSON& f : site["stack"].items()) std::printf("    %s\n", f.string().c_str());
            }
        }
    } else if (what == "gc") {
        const JSON& g = j["sections"]["gc"];
        if (g.isNull()) std::puts("no gc section (no managed heap in this runtime)");
        else
            for (const auto& [k, v] : g.members()) std::printf("%-20s %s\n", k.c_str(), v.isString() ? v.string().c_str() : std::format("{:g}", v.number()).c_str());
    } else if (what == "top") {
        std::printf("pid %s  up %.0f s  %s  %s\n", num(rt.num("pid", 0)).c_str(), rt.num("uptime", 0), rt.str("os").c_str(), rt.str("application").c_str());
        const JSON& g = j["sections"]["graphics"];
        if (!g.isNull())
            std::printf("frame %.2f ms (cpu %.2f, gpu %.2f)  draws %s  VRAM %s  pending tex %s mesh %s\n", g.num("frameMs", 0), g.num("cpuMs", 0), g.num("gpuMs", 0),
                        num(g.num("drawCalls", 0)).c_str(), bytes(g.num("vramBytes", 0)).c_str(), num(g.num("texturesPending", 0)).c_str(), num(g.num("meshesPending", 0)).c_str());
        const JSON& s = j["scheduler"];
        double queued = 0;
        for (const JSON& l : s["levels"].items()) queued += l.num("queued", 0);
        std::printf("threads %zu  workers %s  running %s  queued %s\n", j["threads"].size(), num(s.num("workers", 0)).c_str(), num(s.num("running", 0)).c_str(), num(queued).c_str());
        std::printf("modules %zu  services %zu  ipc ports %zu\n", j["modules"].size(), j["services"].size(), j["ipc"].size());
    } else if (what == "json") {
        return -1; // (printed raw by the caller)
    } else {
        std::fprintf(stderr, "unknown view %s\n", what.c_str());
        return 2;
    }
    return 0;
}

int inspect(const JSON& j, const std::string& text) {
    const PhxHandle h = std::strtoull(text.c_str(), nullptr, 16);
    std::printf("handle %016llx: index %u, generation %u, kind %u%s\n", (unsigned long long)h, phxHandleIndex(h), phxHandleGeneration(h), unsigned(phxHandleKind(h)),
                phxHandleIsWellFormed(h) ? "" : " (malformed: index, kind or generation reserved)");
    for (const JSON& t : j["objects"].items())
        if (unsigned(t.num("kind", 0)) == phxHandleKind(h))
            std::printf("type %s (owner %s): %s live, %s created, %s stale accesses\n", t.str("name").c_str(), t.str("owner").c_str(), num(t.num("live", 0)).c_str(),
                        num(t.num("created", 0)).c_str(), num(t.num("staleAccesses", 0)).c_str());
    for (const JSON& m : j["modules"].items())
        if (m.str("handle") == std::format("{:016x}", h)) std::printf("module %s (%s)\n", m.str("name").c_str(), m.str("state").c_str());
    return 0;
}

// phxctl profile status|start|stop|mode <m>|capture --frames N|--duration 10s|spike <ms> [windowMs]|top [N]|reset|export <file>
int profile(unsigned port, std::vector<std::string> a) {
    if (a.empty()) a.push_back("status");
    std::string cmd = "profile " + a[0];
    if (a[0] == "capture") {
        if (a.size() < 3) return std::fputs("phxctl profile capture --frames N | --duration 10s\n", stderr), 2;
        if (a[1] == "--frames") cmd += " frames " + a[2];
        else {
            const std::string& d = a[2];
            double v = std::stod(d);
            if (d.ends_with("ms")) {
            } else if (d.ends_with("s")) v *= 1000.0;
            else v *= 1000.0; // plain number: seconds
            cmd += std::format(" ms {:.0f}", v);
        }
    } else if (a[0] != "export")
        for (std::size_t i = 1; i < a.size(); ++i) cmd += " " + a[i];
    const std::string answer = ask(port, cmd);
    if (answer.empty()) return std::fputs("phxctl: no answer\n", stderr), 1;
    if (a[0] == "export") {
        const std::string file = a.size() > 1 ? a[1] : "trace.json";
        std::FILE* f = std::fopen(file.c_str(), "wb");
        if (!f) return std::fprintf(stderr, "phxctl: cannot write %s\n", file.c_str()), 1;
        std::fwrite(answer.data(), 1, answer.size(), f);
        std::fclose(f);
        const auto j = JSON::parse(answer);
        if (!j) return std::fputs("phxctl: the trace is not valid JSON\n", stderr), 1;
        const JSON& o = (*j)["otherData"];
        std::printf("%s: %s events (%s dropped), capture %s, %s (Perfetto / chrome://tracing)\n", file.c_str(), num(o.num("events", 0)).c_str(),
                    num(o.num("droppedEvents", 0)).c_str(), o.str("capture").c_str(), o.flag("complete", false) ? "complete" : "INCOMPLETE");
        return 0;
    }
    const auto j = JSON::parse(answer);
    if (!j) return std::fputs(answer.c_str(), stdout), 1;
    if (j->has("error")) return std::printf("%s\n", j->str("error").c_str()), 2;
    if (a[0] == "top") {
        std::printf("%-40s %10s %12s %12s %10s %10s\n", "FUNCTION", "CALLS", "INCL ms", "EXCL ms", "AVG us", "MAX us");
        for (const JSON& f : (*j)["functions"].items()) {
            const double calls = f.num("calls", 0), incl = f.num("inclusiveNs", 0), excl = f.num("exclusiveNs", 0);
            std::printf("%-40s %10.0f %12.3f %12.3f %10.2f %10.1f\n", f.str("name").substr(0, 40).c_str(), calls, incl * 1e-6, excl * 1e-6, calls ? incl * 1e-3 / calls : 0.0,
                        f.num("maxNs", 0) * 1e-3);
        }
        std::vector<double> fr;
        for (const JSON& v : (*j)["frames"].items()) fr.push_back(v.number(0));
        if (!fr.empty()) {
            std::ranges::sort(fr);
            auto q = [&](double p) { return fr[std::min(fr.size() - 1, std::size_t(double(fr.size()) * p))]; };
            std::printf("frames (last %zu): median %.3f  p95 %.3f  p99 %.3f  max %.3f ms\n", fr.size(), q(0.5), q(0.95), q(0.99), fr.back());
        }
        return 0;
    }
    const JSON& c = (*j)["capture"];
    std::printf("mode %s, %s threads | capture: %s%s, %s events, %s dropped, %s frames, %.1f ms (%s)\n", j->str("mode").c_str(), num(j->num("threads", 0)).c_str(),
                c.flag("running", false) ? "running" : "stopped", c.flag("complete", false) ? " complete" : "", num(c.num("events", 0)).c_str(), num(c.num("dropped", 0)).c_str(),
                num(c.num("frames", 0)).c_str(), c.num("durationMs", 0), c.str("reason").c_str());
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    std::vector<std::string> args(argv + 1, argv + argc);
    unsigned port = 0;
    uint64_t pid = 0;
    for (std::size_t i = 0; i + 1 < args.size();) {
        if (args[i] == "--port") port = unsigned(std::stoul(args[i + 1])), args.erase(args.begin() + long(i), args.begin() + long(i) + 2);
        else if (args[i] == "--pid") pid = std::stoull(args[i + 1]), args.erase(args.begin() + long(i), args.begin() + long(i) + 2);
        else ++i;
    }
    if (args.empty()) return std::puts("usage: phxctl ps | [--pid N|--port N] modules|services|threads|sched|objects|ipc|resources|counters|sections|events|memory [tags|pools|gpu|leaks|hot [reset]]|gc|top|json|inspect <h>|shutdown|event <text>|profile <status|start|stop|mode m|capture --frames N|--duration 10s|spike ms|top|reset|export file>"), 2;
    const std::vector<Runtime> all = runtimes();
    if (args[0] == "ps") {
        std::puts("PID      PORT   APPLICATION");
        for (const Runtime& r : all) {
            const auto j = JSON::parse(ask(r.port, "snapshot"));
            std::printf("%-8llu %-6u %s\n", (unsigned long long)r.pid, r.port, j ? (*j)["runtime"].str("application").c_str() : "(not answering: stale)");
        }
        return 0;
    }
    if (!port) {
        for (const Runtime& r : all)
            if (!pid || r.pid == pid) port = r.port;
        if (!port) return std::fputs("phxctl: no running PHX runtime (start one; or --port)\n", stderr), 1;
        if (!pid && all.size() > 1) std::fprintf(stderr, "(%zu runtimes: the newest; --pid chooses)\n", all.size());
    }
    if (args[0] == "profile") return profile(port, std::vector<std::string>(args.begin() + 1, args.end()));
    if (args[0] == "memory" && args.size() > 2 && args[1] == "hot" && args[2] == "reset") args = {"memory hot reset"};
    if (args[0] == "shutdown" || args[0] == "event" || args[0] == "memory hot reset") {
        std::string cmd = args[0];
        for (std::size_t i = 1; i < args.size(); ++i) cmd += " " + args[i];
        const std::string a = ask(port, cmd);
        std::puts(a.empty() ? "no answer" : a.c_str());
        return a.find("\"ok\"") == std::string::npos;
    }
    const std::string raw = ask(port, "snapshot");
    const auto j = JSON::parse(raw);
    if (!j) return std::fprintf(stderr, "phxctl: bad answer from port %u\n", port), 1;
    if (args[0] == "inspect") return args.size() < 2 ? 2 : inspect(*j, args[1]);
    const int r = view(*j, args[0] == "memory" && args.size() > 1 ? "memory " + args[1] : args[0]);
    if (r == -1) std::fputs(raw.c_str(), stdout);
    return r == -1 ? 0 : r;
}

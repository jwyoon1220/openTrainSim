// AI Debate Arena: Claude and Codex debate on a shared project; the browser (http://127.0.0.1:8765)
// shows it live. Codex always runs as its CLI. Claude either runs as its CLI too, or is an agent
// outside (a Claude Code session) that takes its turns over HTTP (or DebateArenaMcp):
//
//   GET  /state                      status, whose turn, the event log (the page polls it)
//   GET  /turns                      the finished and current turns as {who, round, text}
//   POST /action {"action": "start", "topic", "project", "mode", "rounds", "claude": "session" | "cli"}
//   POST /action {"action": "say", "text", "final": true|false}   (session Claude, on its turn)
//   POST /action {"action": "pause" | "resume" | "stop"}
//   POST /action {"action": "message", "text"}                    (the moderator)
//
// Loopback unless started with an address (DebateArena <port> 0.0.0.0); POSTs must be JSON and,
// from a browser, same-origin (Origin = the Host it was served from).
#include <json-c/json.h>

#include <arpa/inet.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using std::string;

namespace {

struct Turn {
    string who;
    int round = 0;
    string text;
    bool done = false;
};

std::mutex mu;
std::condition_variable said; // a session Claude's text arrived, or the debate was stopped
std::vector<string> events;   // JSON objects, for the page
std::vector<Turn> turns;
string status = "idle", topic, mode, project, waiting; // waiting: who must speak ("" none)
int rounds = 3, round_ = 0;
bool active = false, claudeSession = false, stopRequested = false;
std::atomic<bool> paused = false;
pid_t child = 0;

string quote(const string& s) {
    json_object* j = json_object_new_string_len(s.data(), int(s.size()));
    string r = json_object_to_json_string_ext(j, JSON_C_TO_STRING_PLAIN);
    json_object_put(j);
    return r;
}
string field(json_object* j, const char* k) {
    json_object* x;
    return json_object_object_get_ex(j, k, &x) && json_object_is_type(x, json_type_string) ? json_object_get_string(x) : "";
}

// (callers hold mu)
void emitLocked(const string& type, const string& who, const string& text, int round = 0) {
    events.push_back("{\"type\":" + quote(type) + ",\"who\":" + quote(who) + ",\"text\":" + quote(text) + ",\"round\":" + std::to_string(round) + "}");
}
void emit(const string& type, const string& who, const string& text, int round = 0) {
    std::lock_guard l(mu);
    emitLocked(type, who, text, round);
}
void setStatus(const string& s) {
    std::lock_guard l(mu);
    status = s;
}

void save() {
    std::lock_guard l(mu);
    fs::create_directories("DebateRecords");
    const auto now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    std::ofstream f("DebateRecords/" + std::to_string(now) + ".json");
    f << "{\"topic\":" << quote(topic) << ",\"mode\":" << quote(mode) << ",\"project\":" << quote(project) << ",\"status\":" << quote(status)
      << ",\"claude\":" << quote(claudeSession ? "session" : "cli") << ",\"events\":[";
    for (std::size_t i = 0; i < events.size(); ++i) f << (i ? "," : "") << events[i];
    f << "]}\n";
}

// One CLI turn: the prompt on stdin, its JSON event stream shown as it comes.
string runCli(const string& who, const string& prompt, int round) {
    int out[2], in[2];
    if (pipe(out) || pipe(in)) throw std::runtime_error("파이프 생성 실패");
    const pid_t pid = fork();
    if (pid < 0) throw std::runtime_error("프로세스 생성 실패");
    if (pid == 0) {
        dup2(in[0], 0), dup2(out[1], 1), dup2(out[1], 2);
        close(in[0]), close(in[1]), close(out[0]), close(out[1]);
        if (chdir(project.c_str())) _exit(126);
        if (who == "Claude")
            execlp("claude", "claude", "-p", "--output-format", "stream-json", "--verbose", "--include-partial-messages", "--restricted", "--permission-mode",
                   "dontAsk", "--tools", "Read,Glob,Grep", (char*)nullptr);
        else
            execlp("codex", "codex", "exec", "--json", "--sandbox", "read-only", "-c", "web_search=\"live\"", "--skip-git-repo-check", "-", (char*)nullptr);
        _exit(127);
    }
    {
        std::lock_guard l(mu);
        child = pid;
    }
    close(in[0]), close(out[1]);
    for (std::size_t off = 0; off < prompt.size();) {
        const ssize_t n = write(in[1], prompt.data() + off, prompt.size() - off);
        if (n <= 0) break;
        off += std::size_t(n);
    }
    close(in[1]);
    FILE* stream = fdopen(out[0], "r");
    char* line = nullptr;
    std::size_t cap = 0;
    string answer;
    bool partial = false;
    while (getline(&line, &cap, stream) > 0) {
        json_object* j = json_tokener_parse(line);
        if (!j) {
            emit("tool", who, line, round);
            continue;
        }
        const string type = field(j, "type");
        string text;
        json_object *x = nullptr, *y = nullptr;
        if (who == "Claude") {
            if (type == "stream_event" && json_object_object_get_ex(j, "event", &x) && field(x, "type") == "content_block_delta" &&
                json_object_object_get_ex(x, "delta", &y) && field(y, "type") == "text_delta") {
                text = field(y, "text"), partial = true;
            } else if (type == "assistant" && !partial && json_object_object_get_ex(j, "message", &x) && json_object_object_get_ex(x, "content", &y) &&
                       json_object_is_type(y, json_type_array)) {
                for (std::size_t i = 0; i < json_object_array_length(y); ++i)
                    if (json_object* b = json_object_array_get_idx(y, i); field(b, "type") == "text") text += field(b, "text");
            } else if (type == "result" && field(j, "subtype") != "success") {
                emit("error", who, field(j, "result"), round);
            }
        } else if (type == "item.completed" && json_object_object_get_ex(j, "item", &x)) {
            if (field(x, "type") == "agent_message") text = field(x, "text");
            else emit("tool", who, line, round);
        } else if (type == "item.started" && json_object_object_get_ex(j, "item", &x) && field(x, "type") != "agent_message") {
            emit("tool", who, line, round);
        }
        if (!text.empty()) {
            answer += text;
            std::lock_guard l(mu);
            emitLocked("delta", who, text, round);
            turns.back().text += text;
        }
        json_object_put(j);
    }
    free(line);
    fclose(stream);
    int st = 0;
    waitpid(pid, &st, 0);
    {
        std::lock_guard l(mu);
        child = 0;
        if (stopRequested) throw std::runtime_error("토론을 멈췄습니다");
    }
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) throw std::runtime_error(who + " CLI 실패 (종료 코드 " + std::to_string(WIFEXITED(st) ? WEXITSTATUS(st) : -1) + ")");
    if (answer.empty()) throw std::runtime_error(who + " CLI가 답변을 반환하지 않았습니다");
    return answer;
}

// A session Claude's turn: wait for its "say" with final = true.
string awaitSession(int round) {
    std::unique_lock l(mu);
    waiting = "Claude";
    status = "waiting";
    said.wait(l, [&] { return stopRequested || (!turns.empty() && turns.back().done); });
    waiting.clear();
    if (stopRequested) throw std::runtime_error("토론을 멈췄습니다");
    status = "running";
    (void)round;
    return turns.back().text;
}

void debate() {
    try {
        string history;
        for (int r = 1; r <= rounds + 1; ++r)
            for (int i = 0; i < 2; ++i) {
                while (paused) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(200));
                    std::lock_guard l(mu);
                    if (stopRequested) throw std::runtime_error("토론을 멈췄습니다");
                }
                const string who = i ? "Codex" : "Claude";
                const bool last = r > rounds;
                string moderator;
                {
                    std::lock_guard l(mu);
                    if (stopRequested) throw std::runtime_error("토론을 멈췄습니다");
                    status = "running", round_ = r;
                    emitLocked("turn", who, last ? "최종 결론 작성 중" : "발언 작성 중", r);
                    turns.push_back({who, r, "", false});
                    for (const string& e : events)
                        if (json_object* j = json_tokener_parse(e.c_str())) {
                            if (field(j, "type") == "user") moderator += "\n" + field(j, "text");
                            json_object_put(j);
                        }
                }
                string answer;
                if (who == "Claude" && claudeSession) {
                    answer = awaitSession(r);
                } else {
                    const string prompt = "당신은 " + who + "입니다. 한국어로 토론하세요. 작업 디렉터리는 공유 프로젝트입니다. 코드를 수정하지 말고, 필요한 경우 실제 파일을 읽고 근거 경로를 명시하세요. 상대의 주장에 직접 답하고 불확실성은 인정하세요.\n주제: " +
                                          topic + "\n모드: " + mode + (mode == "찬반 토론" ? (i ? " (반대 측)" : " (찬성 측)") : "") + "\n" +
                                          (last ? "최종 결론: 합의점, 남은 이견, 검증할 사항을 제시하세요." : "라운드 " + std::to_string(r) + "에서 주장 또는 반박을 작성하세요.") +
                                          "\n이전 발언:\n" + history + "\n사회자 지시:" + moderator;
                    answer = runCli(who, prompt, r);
                    std::lock_guard l(mu);
                    turns.back().done = true;
                }
                history += "\n" + who + ": " + answer + "\n";
                emit("end", who, "", r);
                save();
            }
        setStatus("complete");
        emit("notice", "시스템", "토론이 완료되었습니다.");
    } catch (const std::exception& e) {
        setStatus(stopRequested ? "stopped" : "error");
        emit("error", "시스템", e.what());
    }
    {
        std::lock_guard l(mu);
        active = false, waiting.clear();
    }
    save();
}

string snapshot() {
    std::lock_guard l(mu);
    string s = "{\"status\":" + quote(status) + ",\"waiting\":" + quote(waiting) + ",\"topic\":" + quote(topic) + ",\"mode\":" + quote(mode) +
               ",\"round\":" + std::to_string(round_) + ",\"rounds\":" + std::to_string(rounds) + ",\"claude\":" + quote(claudeSession ? "session" : "cli") +
               ",\"events\":[";
    for (std::size_t i = 0; i < events.size(); ++i) s += (i ? "," : "") + events[i];
    return s + "]}";
}

string turnsJson() {
    std::lock_guard l(mu);
    string s = "{\"status\":" + quote(status) + ",\"waiting\":" + quote(waiting) + ",\"turns\":[";
    for (std::size_t i = 0; i < turns.size(); ++i)
        s += string(i ? "," : "") + "{\"who\":" + quote(turns[i].who) + ",\"round\":" + std::to_string(turns[i].round) + ",\"done\":" + (turns[i].done ? "true" : "false") +
             ",\"text\":" + quote(turns[i].text) + "}";
    return s + "]}";
}

void reply(int fd, int code, const string& body, const string& type = "application/json") {
    const string h = "HTTP/1.1 " + std::to_string(code) + (code == 200 ? " OK" : " Bad Request") + "\r\nContent-Type: " + type +
                     "\r\nCache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\nContent-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
    for (std::size_t p = 0; p < h.size();) {
        const auto n = send(fd, h.data() + p, h.size() - p, MSG_NOSIGNAL);
        if (n <= 0) break;
        p += std::size_t(n);
    }
}

string act(json_object* j) {
    const string action = j ? field(j, "action") : "";
    if (action == "start") {
        const string t = field(j, "topic"), m = field(j, "mode"), path = field(j, "project"), who = field(j, "claude");
        json_object* x = nullptr;
        const int n = json_object_object_get_ex(j, "rounds", &x) ? json_object_get_int(x) : 3;
        std::lock_guard l(mu);
        if (active || t.empty() || t.size() > 20000 || !fs::is_directory(path) || n < 1 || n > 10 ||
            !(m == "자유 토론" || m == "찬반 토론" || m == "코드 리뷰" || m == "기술 검증"))
            return "이미 토론 중이거나 입력이 올바르지 않습니다";
        topic = t, mode = m, project = fs::absolute(path).string(), rounds = n, claudeSession = who == "session";
        events.clear(), turns.clear(), waiting.clear();
        active = true, paused = false, stopRequested = false, status = "running", round_ = 0;
        std::thread(debate).detach();
        return "";
    }
    if (action == "say") {
        const string text = field(j, "text");
        json_object* x = nullptr;
        const bool final = !json_object_object_get_ex(j, "final", &x) || json_object_get_boolean(x);
        {
            std::lock_guard l(mu);
            if (waiting != "Claude" || turns.empty() || turns.back().who != "Claude") return "지금은 Claude 차례가 아닙니다";
            if (text.size() > 200000) return "발언이 너무 깁니다";
            if (!text.empty()) emitLocked("delta", "Claude", text, turns.back().round), turns.back().text += text;
            if (final) {
                if (turns.back().text.empty()) return "빈 발언입니다";
                turns.back().done = true;
            }
        }
        if (final) said.notify_all();
        return "";
    }
    if (action == "pause") return paused = true, setStatus("paused"), "";
    if (action == "resume") return paused = false, setStatus("running"), "";
    if (action == "stop") {
        std::lock_guard l(mu);
        if (!active) return "진행 중인 토론이 없습니다";
        stopRequested = true;
        if (child > 0) kill(child, SIGTERM);
        said.notify_all();
        return "";
    }
    if (action == "message") {
        const string text = field(j, "text");
        if (text.empty() || text.size() > 4000) return "메시지가 올바르지 않습니다";
        emit("user", "사회자", text);
        save();
        return "";
    }
    return "알 수 없는 요청";
}

void serve(int fd) {
    timeval timeout{5, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    string req;
    char b[4096];
    std::size_t end;
    while ((end = req.find("\r\n\r\n")) == string::npos && req.size() < 65536) {
        const int n = int(recv(fd, b, sizeof(b), 0));
        if (n <= 0) return void(close(fd));
        req.append(b, std::size_t(n));
    }
    if (end == string::npos) return void(close(fd));
    const string head = req.substr(0, end);
    string body = req.substr(end + 4);
    std::size_t len = 0;
    for (const char* key : {"Content-Length:", "content-length:"})
        if (const auto pos = head.find(key); pos != string::npos) try {
                len = std::stoul(head.substr(pos + 15));
            } catch (...) {
            }
    if (len > 400000) return reply(fd, 400, "{}"), void(close(fd));
    while (body.size() < len) {
        const int n = int(recv(fd, b, std::min(sizeof(b), len - body.size()), 0));
        if (n <= 0) break;
        body.append(b, std::size_t(n));
    }
    if (head.starts_with("GET / ")) {
        std::ifstream f("Index.html");
        reply(fd, 200, string(std::istreambuf_iterator<char>(f), {}), "text/html; charset=utf-8");
    } else if (head.starts_with("GET /state ")) {
        reply(fd, 200, snapshot());
    } else if (head.starts_with("GET /turns ")) {
        reply(fd, 200, turnsJson());
    } else if (head.starts_with("POST /action ")) {
        // browser requests require same origin and a JSON content type
        const bool json = head.find("Content-Type: application/json") != string::npos || head.find("content-type: application/json") != string::npos;
        // same origin: the page's Origin must name the host it was served from (Host header)
        auto header = [&](const string& name) {
            for (const string& k : {name, string(1, char(std::tolower(name[0]))) + name.substr(1)})
                if (const auto p = head.find("\r\n" + k + ": "); p != string::npos) {
                    const auto from = p + 4 + k.size(), to = head.find("\r\n", from);
                    return head.substr(from, to == string::npos ? string::npos : to - from);
                }
            return string();
        };
        const string originValue = header("Origin");
        const bool origin = originValue.empty() || originValue == "http://" + header("Host");
        if (!json || !origin) return reply(fd, 400, "{}"), void(close(fd));
        json_object* j = json_tokener_parse(body.c_str());
        const string error = act(j);
        if (j) json_object_put(j);
        reply(fd, error.empty() ? 200 : 400, "{\"error\":" + quote(error) + "}");
    } else {
        reply(fd, 400, "{}");
    }
    close(fd);
}

} // namespace

int main(int argc, char** argv) {
    signal(SIGPIPE, SIG_IGN);
    // DebateArena [port] [address]: loopback unless an address is given (0.0.0.0: every interface)
    const int port = argc > 1 ? atoi(argv[1]) : 8765;
    const string address = argc > 2 ? argv[2] : "127.0.0.1";
    const int s = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in a{};
    a.sin_family = AF_INET, a.sin_port = htons(uint16_t(port)), a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (inet_pton(AF_INET, address.c_str(), &a.sin_addr) != 1) return std::cerr << "bad address " << address << std::endl, 1;
    if (bind(s, (sockaddr*)&a, sizeof(a)) || listen(s, 16)) return perror("listen"), 1;
    std::cout << "http://" << address << ":" << port << std::endl;
    for (;;)
        if (const int fd = accept(s, nullptr, nullptr); fd >= 0) std::thread(serve, fd).detach();
}

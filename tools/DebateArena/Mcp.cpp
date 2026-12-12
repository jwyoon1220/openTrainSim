// DebateArenaMcp: an MCP server (stdio, JSON-RPC 2.0, one message per line) that lets a Claude
// Code session take Claude's turns in a running DebateArena (Server.cpp) as tools:
//
//   debate_start      start a debate with Claude as this session (Codex runs as its CLI)
//   debate_wait_turn  block until it is Claude's turn (or the debate ends); returns what was
//                     said since Claude last spoke (Codex's reply, the moderator's messages)
//   debate_say        speak on Claude's turn (final = false: more text follows, shown live)
//   debate_state      status, round, whose turn
//   debate_stop       stop the debate
//
// Register: claude mcp add debate-arena -- <build>/DebateArenaMcp [port]
#include <json-c/json.h>

#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <iostream>
#include <string>
#include <thread>

using std::string;

namespace {

int port = 8765;

// One HTTP request to the arena on the loopback; the response body (empty: no server).
string http(const string& method, const string& path, const string& body = "") {
    const int s = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET, a.sin_port = htons(uint16_t(port)), a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(s, (sockaddr*)&a, sizeof(a))) return close(s), "";
    const string req = method + " " + path + " HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\nContent-Length: " + std::to_string(body.size()) +
                       "\r\nConnection: close\r\n\r\n" + body;
    for (std::size_t p = 0; p < req.size();) {
        const auto n = send(s, req.data() + p, req.size() - p, MSG_NOSIGNAL);
        if (n <= 0) break;
        p += std::size_t(n);
    }
    string res;
    char b[8192];
    for (ssize_t n; (n = recv(s, b, sizeof(b), 0)) > 0;) res.append(b, std::size_t(n));
    close(s);
    const auto end = res.find("\r\n\r\n");
    return end == string::npos ? "" : res.substr(end + 4);
}

string str(json_object* j, const char* k, const string& def = "") {
    json_object* x;
    return j && json_object_object_get_ex(j, k, &x) && json_object_is_type(x, json_type_string) ? json_object_get_string(x) : def;
}
int num(json_object* j, const char* k, int def) {
    json_object* x;
    return j && json_object_object_get_ex(j, k, &x) ? json_object_get_int(x) : def;
}

string post(json_object* body) {
    const string r = http("POST", "/action", json_object_to_json_string_ext(body, JSON_C_TO_STRING_PLAIN));
    json_object_put(body);
    if (r.empty()) return "DebateArena 서버에 연결할 수 없습니다 (127.0.0.1:" + std::to_string(port) + ")";
    json_object* j = json_tokener_parse(r.c_str());
    const string err = str(j, "error");
    if (j) json_object_put(j);
    return err;
}

// What was said since Claude's last finished turn, as text.
string sinceClaude(json_object* turns) {
    json_object* list = nullptr;
    if (!json_object_object_get_ex(turns, "turns", &list)) return "";
    const int n = int(json_object_array_length(list));
    int from = 0;
    for (int i = 0; i < n; ++i) {
        json_object* t = json_object_array_get_idx(list, std::size_t(i));
        json_object* d;
        if (str(t, "who") == "Claude" && json_object_object_get_ex(t, "done", &d) && json_object_get_boolean(d)) from = i + 1;
    }
    string out;
    for (int i = from; i < n; ++i) {
        json_object* t = json_object_array_get_idx(list, std::size_t(i));
        if (str(t, "who") == "Claude") continue;
        out += "[" + str(t, "who") + ", 라운드 " + std::to_string(num(t, "round", 0)) + "]\n" + str(t, "text") + "\n\n";
    }
    return out;
}

// Moderator messages (from the state's events).
string moderator() {
    const string s = http("GET", "/state");
    json_object* j = json_tokener_parse(s.c_str());
    string out;
    json_object* ev;
    if (j && json_object_object_get_ex(j, "events", &ev))
        for (std::size_t i = 0; i < json_object_array_length(ev); ++i)
            if (json_object* e = json_object_array_get_idx(ev, i); str(e, "type") == "user") out += "- " + str(e, "text") + "\n";
    if (j) json_object_put(j);
    return out;
}

// The tool's result text, or an error (second: true).
std::pair<string, bool> call(const string& name, json_object* args) {
    if (name == "debate_start") {
        json_object* b = json_object_new_object();
        json_object_object_add(b, "action", json_object_new_string("start"));
        json_object_object_add(b, "topic", json_object_new_string(str(args, "topic").c_str()));
        json_object_object_add(b, "project", json_object_new_string(str(args, "project").c_str()));
        json_object_object_add(b, "mode", json_object_new_string(str(args, "mode", "자유 토론").c_str()));
        json_object_object_add(b, "rounds", json_object_new_int(num(args, "rounds", 3)));
        json_object_object_add(b, "claude", json_object_new_string("session"));
        const string err = post(b);
        return err.empty() ? std::pair{string("토론을 시작했습니다. Claude가 먼저 발언합니다: debate_wait_turn 후 debate_say."), false} : std::pair{err, true};
    }
    if (name == "debate_say") {
        json_object* b = json_object_new_object();
        json_object_object_add(b, "action", json_object_new_string("say"));
        json_object_object_add(b, "text", json_object_new_string(str(args, "text").c_str()));
        json_object* f;
        json_object_object_add(b, "final", json_object_new_boolean(!(args && json_object_object_get_ex(args, "final", &f)) || json_object_get_boolean(f)));
        const string err = post(b);
        return err.empty() ? std::pair{string("전달했습니다."), false} : std::pair{err, true};
    }
    if (name == "debate_stop") {
        json_object* b = json_object_new_object();
        json_object_object_add(b, "action", json_object_new_string("stop"));
        const string err = post(b);
        return err.empty() ? std::pair{string("중지했습니다."), false} : std::pair{err, true};
    }
    if (name == "debate_state") {
        const string s = http("GET", "/state");
        if (s.empty()) return {"DebateArena 서버에 연결할 수 없습니다", true};
        json_object* j = json_tokener_parse(s.c_str());
        const string out = "상태: " + str(j, "status") + ", 차례: " + (str(j, "waiting").empty() ? string("-") : str(j, "waiting")) + ", 라운드 " + std::to_string(num(j, "round", 0)) + "/" +
                           std::to_string(num(j, "rounds", 0)) + " (+최종 결론), 주제: " + str(j, "topic");
        if (j) json_object_put(j);
        return {out, false};
    }
    if (name == "debate_wait_turn") {
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(std::clamp(num(args, "timeout_seconds", 600), 5, 3600));
        while (std::chrono::steady_clock::now() < until) {
            const string s = http("GET", "/turns");
            if (s.empty()) return {"DebateArena 서버에 연결할 수 없습니다", true};
            json_object* j = json_tokener_parse(s.c_str());
            const string status = str(j, "status"), waiting = str(j, "waiting");
            if (waiting == "Claude" || status == "complete" || status == "error" || status == "stopped" || status == "idle") {
                string out = waiting == "Claude" ? "Claude 차례입니다.\n\n" : "토론이 끝났습니다 (" + status + ").\n\n";
                out += sinceClaude(j);
                if (const string m = moderator(); !m.empty()) out += "사회자 지시:\n" + m;
                json_object_put(j);
                return {out, false};
            }
            if (j) json_object_put(j);
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
        }
        return {"아직 Claude 차례가 아닙니다 (시간 초과). 다시 기다리세요.", false};
    }
    return {"알 수 없는 도구: " + name, true};
}

json_object* tool(const char* name, const char* description, json_object* properties, std::initializer_list<const char*> required) {
    json_object* t = json_object_new_object();
    json_object_object_add(t, "name", json_object_new_string(name));
    json_object_object_add(t, "description", json_object_new_string(description));
    json_object* schema = json_object_new_object();
    json_object_object_add(schema, "type", json_object_new_string("object"));
    json_object_object_add(schema, "properties", properties);
    json_object* req = json_object_new_array();
    for (const char* r : required) json_object_array_add(req, json_object_new_string(r));
    json_object_object_add(schema, "required", req);
    json_object_object_add(t, "inputSchema", schema);
    return t;
}
json_object* prop(const char* type, const char* description) {
    json_object* p = json_object_new_object();
    json_object_object_add(p, "type", json_object_new_string(type));
    json_object_object_add(p, "description", json_object_new_string(description));
    return p;
}

json_object* tools() {
    json_object* list = json_object_new_array();
    json_object* p = json_object_new_object();
    json_object_object_add(p, "topic", prop("string", "토론 주제"));
    json_object_object_add(p, "project", prop("string", "공유 프로젝트 절대 경로 (Codex가 읽음)"));
    json_object_object_add(p, "mode", prop("string", "자유 토론 | 찬반 토론 | 코드 리뷰 | 기술 검증"));
    json_object_object_add(p, "rounds", prop("integer", "라운드 수 1–10 (그 뒤 최종 결론 한 번)"));
    json_object_array_add(list, tool("debate_start", "DebateArena에서 Codex와 토론을 시작합니다. Claude 몫은 이 세션이 debate_say로 말합니다.", p, {"topic", "project"}));
    p = json_object_new_object();
    json_object_object_add(p, "timeout_seconds", prop("integer", "최대 대기 초 (기본 600)"));
    json_object_array_add(list, tool("debate_wait_turn", "Claude 차례가 될 때까지 기다리고, 그동안 Codex와 사회자가 한 말을 돌려줍니다.", p, {}));
    p = json_object_new_object();
    json_object_object_add(p, "text", prop("string", "발언 내용 (한국어)"));
    json_object_object_add(p, "final", prop("boolean", "false면 이어서 더 보냄 (기본 true: 차례 끝)"));
    json_object_array_add(list, tool("debate_say", "Claude 차례에 발언합니다. 화면(http://127.0.0.1:8765)에 바로 보입니다.", p, {"text"}));
    json_object_array_add(list, tool("debate_state", "토론 상태, 라운드, 차례를 봅니다.", json_object_new_object(), {}));
    json_object_array_add(list, tool("debate_stop", "토론을 중지합니다.", json_object_new_object(), {}));
    return list;
}

void respond(json_object* id, json_object* result) {
    json_object* r = json_object_new_object();
    json_object_object_add(r, "jsonrpc", json_object_new_string("2.0"));
    json_object_object_add(r, "id", json_object_get(id));
    json_object_object_add(r, "result", result);
    std::cout << json_object_to_json_string_ext(r, JSON_C_TO_STRING_PLAIN) << "\n" << std::flush;
    json_object_put(r);
}

} // namespace

int main(int argc, char** argv) {
    if (argc > 1) port = atoi(argv[1]);
    for (string line; std::getline(std::cin, line);) {
        json_object* msg = json_tokener_parse(line.c_str());
        if (!msg) continue;
        const string method = str(msg, "method");
        json_object* id = nullptr;
        const bool request = json_object_object_get_ex(msg, "id", &id);
        json_object* params = nullptr;
        json_object_object_get_ex(msg, "params", &params);
        if (!request) { // notifications
            json_object_put(msg);
            continue;
        }
        if (method == "initialize") {
            json_object* r = json_object_new_object();
            json_object_object_add(r, "protocolVersion", json_object_new_string(str(params, "protocolVersion", "2025-06-18").c_str()));
            json_object* caps = json_object_new_object();
            json_object_object_add(caps, "tools", json_object_new_object());
            json_object_object_add(r, "capabilities", caps);
            json_object* info = json_object_new_object();
            json_object_object_add(info, "name", json_object_new_string("debate-arena"));
            json_object_object_add(info, "version", json_object_new_string("1.0"));
            json_object_object_add(r, "serverInfo", info);
            respond(id, r);
        } else if (method == "tools/list") {
            json_object* r = json_object_new_object();
            json_object_object_add(r, "tools", tools());
            respond(id, r);
        } else if (method == "tools/call") {
            json_object* args = nullptr;
            json_object_object_get_ex(params, "arguments", &args);
            const auto [text, error] = call(str(params, "name"), args);
            json_object* r = json_object_new_object();
            json_object* content = json_object_new_array();
            json_object* c = json_object_new_object();
            json_object_object_add(c, "type", json_object_new_string("text"));
            json_object_object_add(c, "text", json_object_new_string(text.c_str()));
            json_object_array_add(content, c);
            json_object_object_add(r, "content", content);
            json_object_object_add(r, "isError", json_object_new_boolean(error));
            respond(id, r);
        } else if (method == "ping") {
            respond(id, json_object_new_object());
        } else {
            json_object* r = json_object_new_object();
            json_object_object_add(r, "jsonrpc", json_object_new_string("2.0"));
            json_object_object_add(r, "id", json_object_get(id));
            json_object* e = json_object_new_object();
            json_object_object_add(e, "code", json_object_new_int(-32601));
            json_object_object_add(e, "message", json_object_new_string("method not found"));
            json_object_object_add(r, "error", e);
            std::cout << json_object_to_json_string_ext(r, JSON_C_TO_STRING_PLAIN) << "\n" << std::flush;
            json_object_put(r);
        }
        json_object_put(msg);
    }
}

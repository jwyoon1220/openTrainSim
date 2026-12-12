// An application module for the runtime's own tests: booted by phxboot, it checks what it was
// given (arguments, boot info, kernel tables) and exercises every OSAL area through the kernel's
// OSAL table — threads, synchronisation, files, directories, libraries, processes, sockets,
// virtual memory, clocks. run() returns the number of failed checks (0: all passed).
//
//   phxboot --phx-app phx_boot_test_app [check...]     (no check: all of them)
#include "phx/abi/Module.h"
#include "phx/abi/Diagnostics.h"
#include "phx/abi/Ipc.h"
#include "phx/abi/Memory.h"
#include "phx/abi/Object.h"
#include "phx/abi/Scheduler.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <format>
#include <string>
#include <vector>

namespace {

const PhxKernelApi* K = nullptr;
const PhxOsalApi* O = nullptr;
HModule gSelf{};
int failures = 0;

void log(PhxLogLevel level, const std::string& s) { K->log(level, phxStr("boot-test"), {s.data(), s.size()}); }
#define CHECK(...)                                                                         \
    do {                                                                                   \
        if (!(__VA_ARGS__)) {                                                              \
            ++failures;                                                                    \
            log(PHX_LOG_ERROR, std::format("{}:{}: {}", __FILE__, __LINE__, #__VA_ARGS__)); \
        }                                                                                  \
    } while (0)

std::string tempDir() {
    char b[1024];
    uint64_t n = 0;
    O->tempDirectory(b, sizeof b, &n);
    return std::string(b);
}
PhxStringView sv(const std::string& s) { return {s.data(), s.size()}; }

// ---------------------------------------------------------------- checks

void checkBoot(int argc, const char* const* argv) {
    CHECK(K->boot && K->boot->osal == O);
    CHECK(argc >= 1 && std::string(argv[0]).find("phx_boot_test_app") != std::string::npos);
    PhxOsalInfo info{};
    info.header.size = sizeof info;
    CHECK(O->getInfo(&info) == PHX_OK);
    CHECK(info.os == K->boot->os && info.logicalCpus >= 1 && info.pageSize >= 4096);
    PhxOsalInfo small{};
    small.header.size = 8; // a caller that only knows the header: refused, not overrun
    CHECK(O->getInfo(&small) == PHX_E_INVALID_ARGUMENT);
}

void checkClock() {
    const uint64_t a = O->monotonicNs();
    O->sleepNs(2000000);
    const uint64_t b = O->monotonicNs();
    CHECK(b - a >= 1500000 && b - a < 1000000000ull);
    CHECK(O->wallClockNs() > 1700000000ull * 1000000000ull); // after 2023
}

struct ThreadShared {
    PhxOsalMutex* m;
    PhxOsalCondition* c;
    PhxOsalSemaphore* s;
    PhxOsalEvent* e;
    int counter = 0;
    bool ready = false;
};
void checkThreads() {
    ThreadShared sh{};
    CHECK(O->mutexCreate(&sh.m) == PHX_OK && O->conditionCreate(&sh.c) == PHX_OK && O->semaphoreCreate(0, &sh.s) == PHX_OK &&
          O->eventCreate(1, 0, &sh.e) == PHX_OK);
    // 8 threads × 10000 increments under the mutex
    std::vector<PhxOsalThread*> ts(8);
    for (auto& t : ts)
        CHECK(O->threadCreate(
                  [](void* p) {
                      auto* s = static_cast<ThreadShared*>(p);
                      for (int i = 0; i < 10000; ++i) O->mutexLock(s->m), ++s->counter, O->mutexUnlock(s->m);
                      O->semaphorePost(s->s, 1);
                      O->eventWait(s->e, PHX_WAIT_FOREVER); // manual reset: all pass once set
                  },
                  &sh, phxStr("phx-test"), &t) == PHX_OK);
    for (int i = 0; i < 8; ++i) CHECK(O->semaphoreWait(sh.s, 5000000000ull) == PHX_OK);
    CHECK(O->semaphoreWait(sh.s, 1000000) == PHX_E_TIMEOUT);
    O->eventSet(sh.e);
    for (PhxOsalThread* t : ts) CHECK(O->threadJoin(t) == PHX_OK);
    CHECK(sh.counter == 80000);
    // condition: a waiter released by a signal; and a timed wait that times out
    PhxOsalThread* t = nullptr;
    CHECK(O->threadCreate(
              [](void* p) {
                  auto* s = static_cast<ThreadShared*>(p);
                  O->mutexLock(s->m);
                  s->ready = true;
                  O->conditionSignal(s->c);
                  O->mutexUnlock(s->m);
              },
              &sh, phxStr("phx-cond"), &t) == PHX_OK);
    O->mutexLock(sh.m);
    while (!sh.ready) CHECK(O->conditionWait(sh.c, sh.m, 5000000000ull) == PHX_OK);
    CHECK(O->conditionWait(sh.c, sh.m, 1000000) == PHX_E_TIMEOUT);
    O->mutexUnlock(sh.m);
    CHECK(O->threadJoin(t) == PHX_OK);
    CHECK(O->mutexTryLock(sh.m) == 1);
    O->mutexUnlock(sh.m);
    // auto-reset event: one wait passes, the next times out
    PhxOsalEvent* ar = nullptr;
    CHECK(O->eventCreate(0, 1, &ar) == PHX_OK);
    CHECK(O->eventWait(ar, 0) == PHX_OK);
    CHECK(O->eventWait(ar, 1000000) == PHX_E_TIMEOUT);
    O->eventDestroy(ar);
    CHECK(O->threadSetName(phxStr("phx-main")) == PHX_OK);
    CHECK(O->threadCurrentId() != 0);
    O->eventDestroy(sh.e), O->semaphoreDestroy(sh.s), O->conditionDestroy(sh.c), O->mutexDestroy(sh.m);
}

void checkFiles() {
    const std::string dir = tempDir() + "/phx-osal-test-" + std::to_string(O->processCurrentId());
    CHECK(O->directoryCreate(sv(dir)) == PHX_OK);
    CHECK(O->directoryCreate(sv(dir)) == PHX_OK); // exists: fine
    const std::string file = dir + "/a.bin";
    PhxOsalFile* f = nullptr;
    CHECK(O->fileOpen(sv(file), PHX_FILE_WRITE, &f) == PHX_OK);
    const char text[] = "PHX runtime";
    uint64_t done = 0;
    CHECK(O->fileWrite(f, text, sizeof text - 1, &done) == PHX_OK && done == sizeof text - 1);
    O->fileClose(f);
    CHECK(O->fileOpen(sv(file), PHX_FILE_APPEND, &f) == PHX_OK);
    CHECK(O->fileWrite(f, "!", 1, &done) == PHX_OK);
    O->fileClose(f);
    CHECK(O->fileOpen(sv(file), PHX_FILE_READ, &f) == PHX_OK);
    uint64_t size = 0;
    CHECK(O->fileSize(f, &size) == PHX_OK && size == sizeof text);
    uint64_t pos = 0;
    CHECK(O->fileSeek(f, 4, PHX_SEEK_SET, &pos) == PHX_OK && pos == 4);
    char b[32]{};
    CHECK(O->fileRead(f, b, sizeof b, &done) == PHX_OK && done == sizeof text - 4 && std::string(b, done) == "runtime!");
    CHECK(O->fileRead(f, b, sizeof b, &done) == PHX_OK && done == 0); // end
    O->fileClose(f);
    uint32_t isDir = 0;
    CHECK(O->pathStatus(sv(file), &isDir, &size) == PHX_OK && !isDir && size == sizeof text);
    CHECK(O->pathStatus(sv(dir), &isDir, nullptr) == PHX_OK && isDir);
    CHECK(O->pathStatus(phxStr("/definitely/not/here"), nullptr, nullptr) == PHX_E_NOT_FOUND);
    CHECK(O->fileOpen(phxStr("/definitely/not/here"), PHX_FILE_READ, &f) == PHX_E_NOT_FOUND);
    CHECK(O->fileRename(sv(file), sv(dir + "/b.bin")) == PHX_OK);
    PhxOsalDirectory* d = nullptr;
    CHECK(O->directoryOpen(sv(dir), &d) == PHX_OK);
    PhxDirectoryEntry e{};
    int entries = 0;
    while (O->directoryNext(d, &e) == PHX_OK) {
        ++entries;
        CHECK(std::string(e.name) == "b.bin" && !e.isDirectory && e.size == sizeof text);
    }
    O->directoryClose(d);
    CHECK(entries == 1);
    CHECK(O->directoryRemove(sv(dir)) != PHX_OK); // not empty
    CHECK(O->fileRemove(sv(dir + "/b.bin")) == PHX_OK);
    CHECK(O->directoryRemove(sv(dir)) == PHX_OK);
    char exe[2048];
    uint64_t n = 0;
    CHECK(O->executablePath(exe, sizeof exe, &n) == PHX_OK && n > 0);
    CHECK(O->executablePath(exe, 2, &n) == PHX_E_BUFFER_TOO_SMALL && n > 2);
}

void checkLibrary() {
    const std::string dir(K->boot->runtimeDirectory.data, std::size_t(K->boot->runtimeDirectory.length));
    const std::string osal = dir + "/" + (std::strcmp(O->librarySuffix(), ".dll") ? "libphxosal" : "phxosal") + O->librarySuffix();
    PhxOsalLibrary* l = nullptr;
    CHECK(O->libraryOpen(sv(osal), &l) == PHX_OK);
    void* sym = nullptr;
    CHECK(l && O->librarySymbol(l, phxStr("phxOsalQuery"), &sym) == PHX_OK && sym);
    CHECK(l && O->librarySymbol(l, phxStr("noSuchSymbol"), &sym) == PHX_E_NOT_FOUND);
    char b[256];
    uint64_t n = 0;
    CHECK(O->lastError(b, sizeof b, &n) == PHX_OK && n > 0);
    if (l) O->libraryClose(l);
    CHECK(O->libraryOpen(phxStr("/no/such/library.so"), &l) == PHX_E_NOT_FOUND);
}

void checkProcess() {
#if defined(_WIN32)
    const PhxStringView argv[] = {phxStr("cmd"), phxStr("/c"), phxStr("exit 3")};
#else
    const PhxStringView argv[] = {phxStr("sh"), phxStr("-c"), phxStr("exit 3")};
#endif
    PhxOsalProcess* p = nullptr;
    CHECK(O->processSpawn(argv, 3, &p) == PHX_OK);
    int32_t code = -1;
    CHECK(p && O->processWait(p, 10000000000ull, &code) == PHX_OK && code == 3);
    if (p) O->processClose(p);
#if !defined(_WIN32)
    const PhxStringView sleeper[] = {phxStr("sleep"), phxStr("10")};
    CHECK(O->processSpawn(sleeper, 2, &p) == PHX_OK);
    CHECK(p && O->processWait(p, 50000000, &code) == PHX_E_TIMEOUT);
    CHECK(p && O->processTerminate(p) == PHX_OK);
    CHECK(p && O->processWait(p, 5000000000ull, &code) == PHX_OK && code < 0); // killed by a signal
    if (p) O->processClose(p);
#endif
    CHECK(O->processSpawn(nullptr, 0, &p) == PHX_E_INVALID_ARGUMENT);
}

void checkSockets() {
    // TCP: a listener on an ephemeral loopback port, a client, data both ways, close
    PhxOsalSocket *server = nullptr, *client = nullptr, *peer = nullptr;
    CHECK(O->socketCreate(PHX_SOCKET_TCP, &server) == PHX_OK);
    PhxSocketAddress addr{{127, 0, 0, 1}, 0, 0};
    CHECK(O->socketBind(server, &addr) == PHX_OK && O->socketListen(server, 4) == PHX_OK);
    CHECK(O->socketLocalAddress(server, &addr) == PHX_OK && addr.port != 0);
    CHECK(O->socketCreate(PHX_SOCKET_TCP, &client) == PHX_OK && O->socketConnect(client, &addr) == PHX_OK);
    PhxSocketAddress from{};
    CHECK(O->socketAccept(server, &peer, &from) == PHX_OK && from.ipv4[0] == 127);
    uint64_t n = 0;
    CHECK(O->socketSend(client, "ping", 4, &n) == PHX_OK && n == 4);
    char b[16]{};
    CHECK(O->socketReceive(peer, b, sizeof b, &n) == PHX_OK && std::string(b, n) == "ping");
    CHECK(O->socketSetNonBlocking(peer, 1) == PHX_OK);
    CHECK(O->socketReceive(peer, b, sizeof b, &n) == PHX_E_WOULD_BLOCK);
    O->socketClose(client);
    CHECK(O->socketSetNonBlocking(peer, 0) == PHX_OK);
    CHECK(O->socketReceive(peer, b, sizeof b, &n) == PHX_E_CLOSED && n == 0);
    O->socketClose(peer), O->socketClose(server);
    // UDP
    PhxOsalSocket *u1 = nullptr, *u2 = nullptr;
    PhxSocketAddress a1{{127, 0, 0, 1}, 0, 0};
    CHECK(O->socketCreate(PHX_SOCKET_UDP, &u1) == PHX_OK && O->socketBind(u1, &a1) == PHX_OK && O->socketLocalAddress(u1, &a1) == PHX_OK);
    CHECK(O->socketCreate(PHX_SOCKET_UDP, &u2) == PHX_OK);
    CHECK(O->socketSendTo(u2, "datagram", 8, &a1) == PHX_OK);
    CHECK(O->socketReceiveFrom(u1, b, sizeof b, &n, &from) == PHX_OK && std::string(b, n) == "datagram");
    O->socketClose(u1), O->socketClose(u2);
}

void checkMemory() {
    PhxOsalInfo info{};
    info.header.size = sizeof info;
    O->getInfo(&info);
    const uint64_t g = info.allocationGranularity, size = 64 * g;
    void* p = nullptr;
    CHECK(O->memoryReserve(size, &p) == PHX_OK && p);
    if (!p) return;
    auto* bytes = static_cast<uint8_t*>(p);
    CHECK(O->memoryCommit(bytes + g, 2 * g) == PHX_OK);
    CHECK(bytes[g] == 0);                          // zeroed
    std::memset(bytes + g, 0xAB, std::size_t(2 * g)); // writable
    CHECK(O->memoryProtect(bytes + g, g, PHX_PROTECT_READ) == PHX_OK);
    CHECK(bytes[g] == 0xAB);
    CHECK(O->memoryProtect(bytes + g, g, PHX_PROTECT_READ_WRITE) == PHX_OK);
    CHECK(O->memoryDecommit(bytes + g, 2 * g) == PHX_OK);
    CHECK(O->memoryCommit(bytes + g, g) == PHX_OK && bytes[g] == 0); // fresh pages after a decommit
    CHECK(O->memoryRelease(p, size) == PHX_OK);
}

void checkWindow() {
    // v1 backends may not offer windows: then they say so instead of failing oddly
    PhxOsalWindow* w = nullptr;
    const PhxWindowDesc desc{64, 64, phxStr("phx")};
    const PhxResult r = O->windowCreate(&desc, &w);
    CHECK(r == PHX_OK || r == PHX_E_UNSUPPORTED);
    if (r == PHX_OK) O->windowDestroy(w);
}

void checkExec() {
    const PhxSchedulerApi* S = K->scheduler;
    const PhxThreadApi* T = K->threads;
    CHECK(S && T && phxAbiAccepts(&S->header, 1, sizeof(PhxSchedulerApi)) && phxAbiAccepts(&T->header, 1, sizeof(PhxThreadApi)));
    if (!S || !T) return;
    static std::atomic<int> counter;
    counter = 0;
    for (int i = 0; i < 1000; ++i) CHECK(S->submit([](void*) { ++counter; }, nullptr, uint32_t(i % PHX_TASK_LEVELS), nullptr) == PHX_OK);
    S->waitIdle();
    CHECK(counter == 1000);
    // parallelFor: every index once
    static std::atomic<uint64_t> sum;
    sum = 0;
    S->parallelFor(10000, 64, [](void*, uint32_t b, uint32_t e) {
        uint64_t s = 0;
        for (uint32_t i = b; i < e; ++i) s += i;
        sum += s;
    }, nullptr);
    CHECK(sum == 10000ull * 9999ull / 2);
    // a ticket: cancel a task held behind a blocked foreground task when there is one worker... (we
    // cannot pin the worker count from outside: just check the calls on a finished task)
    PhxTask* t = nullptr;
    CHECK(S->submit([](void*) {}, nullptr, PHX_TASK_IDLE, &t) == PHX_OK && t);
    S->waitIdle();
    CHECK(S->cancel(t) == 0 && S->raise(t, PHX_TASK_CRITICAL) == 0); // already ran
    S->releaseTask(t);
    PhxSchedulerLoad l{};
    l.header.size = sizeof l;
    CHECK(S->load(&l) == PHX_OK && l.workers >= 1 && l.running == 0);
    PhxSchedulerStats st{};
    st.header.size = sizeof st;
    CHECK(S->stats(&st) == PHX_OK && st.executed[0] + st.executed[5] >= 300);
    // the registry: the supervisor and the workers
    uint32_t supervisors = 0, workers = 0;
    for (uint32_t i = 0; i < T->count(); ++i) {
        PhxThreadInfo info{};
        info.header.size = sizeof info;
        if (T->describe(i, &info) != PHX_OK) continue;
        supervisors += info.role == PHX_THREAD_SUPERVISOR, workers += info.role == PHX_THREAD_WORKER;
    }
    CHECK(supervisors == 1 && workers == l.workers);
    // a GC-role service thread that runs until asked to stop
    static std::atomic<int> loops;
    loops = 0;
    PhxServiceThread* svc = nullptr;
    CHECK(T->startService(phxStr("phx-test-gc"), PHX_THREAD_MEMORY, [](void*, PhxServiceThread* self) {
        while (!K->threads->stopRequested(self)) ++loops, O->sleepNs(100000);
    }, nullptr, &svc) == PHX_OK);
    while (loops < 3) O->sleepNs(100000);
    T->joinService(svc);
    CHECK(T->startService(phxStr("x"), PHX_THREAD_WORKER, [](void*, PhxServiceThread*) {}, nullptr, &svc) == PHX_E_INVALID_ARGUMENT);
}

std::string modulePath(const char* name) {
    const std::string dir(K->boot->runtimeDirectory.data, std::size_t(K->boot->runtimeDirectory.length));
    const bool win = !std::strcmp(O->librarySuffix(), ".dll");
    return dir + "/" + (win ? "" : "lib") + name + O->librarySuffix();
}

struct Adder {
    PhxAbiHeader header;
    int32_t(PHX_CALL* add)(int32_t, int32_t);
};
struct Doubler {
    PhxAbiHeader header;
    int32_t(PHX_CALL* twice)(int32_t);
};

void checkModules() {
    const PhxModuleManagerApi* M = K->modules;
    const PhxServiceApi* S = K->services;
    CHECK(M && S);
    if (!M || !S) return;
    HModule a{}, b{};
    // b needs a running first
    CHECK(M->load(sv(modulePath("phx_test_module_b")), &b) == PHX_E_NOT_FOUND);
    CHECK(M->load(sv(modulePath("phx_test_module_a")), &a) == PHX_OK);
    CHECK(M->load(sv(modulePath("phx_test_module_a")), &a) == PHX_E_BUSY); // loaded already
    CHECK(M->load(sv(modulePath("phx_test_module_b")), &b) == PHX_OK);
    const void* t = nullptr;
    HService svc{};
    CHECK(S->findService(phxStr("phx.test.doubler"), PHX_VERSION(1, 0), &t, &svc) == PHX_OK && t);
    if (t) CHECK(static_cast<const Doubler*>(t)->twice(21) == 42); // b → a through their services
    CHECK(S->findService(phxStr("phx.test.adder"), PHX_VERSION(1, 3), &t, &svc) == PHX_E_NOT_FOUND); // a offers 1.2
    CHECK(S->findService(phxStr("phx.test.adder"), PHX_VERSION(2, 0), &t, &svc) == PHX_E_NOT_FOUND);
    // the list: the application itself, then a, then b, all running
    bool sawA = false, sawB = false;
    for (uint32_t i = 0; i < M->count(); ++i) {
        PhxModuleInfo info{};
        info.header.size = sizeof info;
        if (M->info(i, &info) != PHX_OK) continue;
        sawA = sawA || (std::string(info.name) == "phx.test.a" && info.state == PHX_MODULE_RUNNING);
        sawB = sawB || (std::string(info.name) == "phx.test.b" && info.state == PHX_MODULE_RUNNING);
    }
    CHECK(sawA && sawB);
    CHECK(M->unload(a, 1000000000ull) == PHX_E_BUSY); // b depends on it
    CHECK(M->unload(b, 1000000000ull) == PHX_OK);
    CHECK(S->findService(phxStr("phx.test.doubler"), PHX_VERSION(1, 0), &t, &svc) == PHX_E_NOT_FOUND); // gone with b
    CHECK(M->unload(b, 1000000000ull) == PHX_E_STALE_HANDLE);
    CHECK(M->unload(a, 1000000000ull) == PHX_OK);
    HModule found{};
    CHECK(M->find(phxStr("phx.test.a"), &found) == PHX_E_NOT_FOUND);
    CHECK(M->find(phxStr("phx.boot-test"), &found) == PHX_OK); // the application is a module too
    CHECK(M->load(phxStr("/no/such/module.so"), &a) == PHX_E_NOT_FOUND);
}

int destroyedOrder[2] = {0, 0}, destroyedCount = 0;
void checkObjects() {
    const PhxObjectApi* B = K->objects;
    CHECK(B && phxAbiAccepts(&B->header, 1, sizeof(PhxObjectApi)));
    if (!B) return;
    const uint32_t kParent = PHX_KIND_FIRST_APP + 10, kChild = PHX_KIND_FIRST_APP + 11;
    CHECK(B->registerType(kParent, phxStr("TestParent"), gSelf) == PHX_OK);
    PhxHandle parent = 0, child = 0;
    auto destructor = [](void* user, PhxHandle) { destroyedOrder[destroyedCount++] = int(reinterpret_cast<intptr_t>(user)); };
    CHECK(B->create(kParent, 0, destructor, reinterpret_cast<void*>(intptr_t(1)), &parent) == PHX_OK);
    CHECK(B->create(kChild, parent, destructor, reinterpret_cast<void*>(intptr_t(2)), &child) == PHX_OK);
    CHECK(B->release(parent) == PHX_OK && B->isAlive(parent)); // held by its child
    CHECK(B->release(child) == PHX_OK);
    CHECK(destroyedCount == 2 && destroyedOrder[0] == 2 && destroyedOrder[1] == 1);
    CHECK(!B->isAlive(child) && B->release(child) == PHX_E_STALE_HANDLE);
    bool listed = false;
    uint64_t childStale = 0;
    for (uint32_t i = 0; i < B->typeCount(); ++i) {
        PhxObjectTypeInfo info{};
        info.header.size = sizeof info;
        if (B->describeType(i, &info) != PHX_OK) continue;
        if (std::string(info.name) == "TestParent") listed = info.created == 1 && info.live == 0 && std::string(info.owner) == "phx.boot-test";
        if (info.kind == kChild) childStale = info.staleAccesses; // the release of the dead child above
    }
    CHECK(listed && childStale >= 1);
}

void checkIpc() {
    const PhxIpcApi* I = K->ipc;
    CHECK(I && phxAbiAccepts(&I->header, 1, sizeof(PhxIpcApi)));
    if (!I) return;
    HPort p{};
    CHECK(I->createPort(phxStr("boot.ipc"), 2, &p) == PHX_OK);
    PhxMessageHeader h{PHX_MESSAGE_VERSION, 0, 5, 7, 1, 1, 0, 0};
    CHECK(I->send(p, &h, "hello") == PHX_OK && I->send(p, &h, "hello") == PHX_OK);
    CHECK(I->send(p, &h, "hello") == PHX_E_FULL);
    PhxMessageHeader got{};
    char b[8]{};
    uint64_t n = 0;
    CHECK(I->receive(p, 0, &got, b, 2, &n) == PHX_E_BUFFER_TOO_SMALL && n == 5);
    CHECK(I->receive(p, 0, &got, b, sizeof b, &n) == PHX_OK && n == 5 && std::string(b, 5) == "hello" && got.type == 7);
    CHECK(I->receive(p, 0, &got, b, sizeof b, &n) == PHX_OK);
    // a request answered from a scheduler task
    static HPort sp;
    sp = p;
    CHECK(K->scheduler->submit([](void*) {
        PhxMessageHeader q{};
        char buf[8];
        uint64_t len = 0;
        if (K->ipc->receive(sp, 5000000000ull, &q, buf, sizeof buf, &len) == PHX_OK) K->ipc->reply(q.correlationId, PHX_OK, "pong", 4);
    }, nullptr, PHX_TASK_NEAR, nullptr) == PHX_OK);
    PhxRequest* r = nullptr;
    PhxMessageHeader rh{PHX_MESSAGE_VERSION, 0, 4, 8, 1, 2, 0, 0};
    CHECK(I->request(p, &rh, "ping", &r) == PHX_OK && r);
    PhxResult result = PHX_E_INTERNAL;
    CHECK(r && I->requestWait(r, 5000000000ull, &result, b, sizeof b, &n) == PHX_OK && result == PHX_OK && n == 4 && std::string(b, 4) == "pong");
    if (r) I->requestRelease(r);
    // a request still queued when the port closes: PHX_E_CLOSED
    CHECK(I->request(p, &rh, "ping", &r) == PHX_OK);
    CHECK(I->closePort(p) == PHX_OK);
    CHECK(r && I->requestWait(r, 0, &result, nullptr, 0, &n) == PHX_OK && result == PHX_E_CLOSED);
    if (r) I->requestRelease(r);
    // a channel and a shared buffer
    HChannel c{};
    CHECK(I->createChannel(4, 4, &c) == PHX_OK);
    uint32_t v = 99, w = 0;
    CHECK(I->channelPush(c, &v) == PHX_OK && I->channelPop(c, &w) == PHX_OK && w == 99 && I->channelPop(c, &w) == PHX_E_WOULD_BLOCK);
    CHECK(I->destroyChannel(c) == PHX_OK && I->channelPush(c, &v) == PHX_E_STALE_HANDLE);
    HSharedBuffer sb{};
    CHECK(I->createSharedBuffer(8, &sb) == PHX_OK);
    void* wblock = nullptr;
    CHECK(I->beginWrite(sb, &wblock) == PHX_OK && wblock);
    if (wblock) std::memcpy(wblock, "snapshot", 8);
    CHECK(I->publishBuffer(sb) == PHX_OK);
    const void* rblock = nullptr;
    uint32_t fresh = 0;
    CHECK(I->acquireLatest(sb, &rblock, &fresh) == PHX_OK && fresh && std::memcmp(rblock, "snapshot", 8) == 0);
    CHECK(I->destroySharedBuffer(sb) == PHX_OK);
}

void checkGc() {
    const PhxMemoryApi* M = K->memory;
    const PhxGcApi* G = K->gc;
    CHECK(M && G);
    if (!M || !G) return;
    // an allocator through the ABI, with a budget that raises pressure (published on an IPC topic)
    HPort watch{};
    K->ipc->createPort(phxStr(""), 8, &watch);
    K->ipc->subscribe(phxStr("phx.memory.pressure"), watch);
    HAllocator pool{};
    CHECK(M->createAllocator(phxStr("boot.pool"), PHX_ALLOCATOR_POOL, 64, 0, gSelf, &pool) == PHX_OK);
    CHECK(M->setBudget(pool, 64) == PHX_OK);
    void* a = M->allocate(pool, 64, 8);
    void* b = M->allocate(pool, 64, 8);
    CHECK(a && b);
    PhxMessageHeader h{};
    char name[32]{};
    uint64_t n = 0;
    CHECK(K->ipc->receive(watch, 1000000000ull, &h, name, sizeof name, &n) == PHX_OK && std::string(name, n) == "boot.pool");
    PhxAllocatorStats st{};
    st.header.size = sizeof st;
    CHECK(M->stats(pool, &st) == PHX_OK && st.bytes == 128 && st.overBudget == 1);
    CHECK(M->destroyAllocator(pool) == PHX_E_BUSY);
    M->free(pool, a, 64), M->free(pool, b, 64);
    CHECK(M->destroyAllocator(pool) == PHX_OK);
    K->ipc->closePort(watch);
    // the managed heap: garbage goes when the GC thread runs a cycle
    static int finalized;
    finalized = 0;
    const PhxManagedType t = G->registerType(phxStr("BootNode"), 16, 1, [](void*, HManaged) { ++finalized; });
    HManaged keep{}, garbage{};
    CHECK(G->create(t, &keep) == PHX_OK && G->create(t, &garbage) == PHX_OK);
    CHECK(G->removeRoot(garbage) == PHX_OK);
    PhxGcStats gs{};
    gs.header.size = sizeof gs;
    G->stats(&gs);
    const uint64_t cycles = gs.cycles;
    G->requestCycle();
    for (int i = 0; i < 500 && gs.cycles == cycles; ++i) O->sleepNs(2000000), G->stats(&gs);
    CHECK(gs.cycles > cycles && finalized == 1 && !G->payload(garbage) && G->payload(keep));
    G->removeRoot(keep);
    // the GC thread is registered with its role
    bool gcThread = false;
    for (uint32_t i = 0; i < K->threads->count(); ++i) {
        PhxThreadInfo ti{};
        ti.header.size = sizeof ti;
        if (K->threads->describe(i, &ti) == PHX_OK) gcThread = gcThread || ti.role == PHX_THREAD_MEMORY;
    }
    CHECK(gcThread);
}

PhxResult PHX_CALL initialize(const PhxKernelApi* kernel, HModule self) {
    gSelf = self;
    if (!kernel || !phxAbiAccepts(&kernel->header, PHX_KERNEL_ABI_MAJOR, sizeof(PhxKernelApi))) return PHX_E_VERSION_MISMATCH;
    K = kernel, O = kernel->osal;
    return PHX_OK;
}

int32_t PHX_CALL run(int32_t argc, const char* const* argv) {
    std::vector<std::string> only(argv + 1, argv + argc);
    auto want = [&](const char* name) { return only.empty() || std::ranges::find(only, name) != only.end(); };
    struct Check {
        const char* name;
        void (*fn)();
    };
    if (std::ranges::find(only, "wait") != only.end()) only.clear(), only.push_back("wait"); // (nothing else)
    if (want("boot")) checkBoot(argc, argv);
    for (const Check& c : {Check{"clock", checkClock}, {"threads", checkThreads}, {"files", checkFiles}, {"library", checkLibrary},
                           {"process", checkProcess}, {"sockets", checkSockets}, {"memory", checkMemory}, {"window", checkWindow}, {"exec", checkExec}, {"modules", checkModules}, {"objects", checkObjects}, {"ipc", checkIpc}, {"gc", checkGc}}) {
        if (!want(c.name)) continue;
        const int before = failures;
        c.fn();
        log(failures == before ? PHX_LOG_INFO : PHX_LOG_ERROR, std::format("{}: {}", c.name, failures == before ? "ok" : "FAILED"));
    }
    if (std::ranges::find(only, "exit7") != only.end()) return 7; // (the exit code reaches the shell)
    // "wait": stay up (with a counter and an event) until the runtime is asked to shut down
    // (phxctl shutdown), at most 20 s: the diagnostics end-to-end test
    if (std::ranges::find(only, "wait") != only.end()) {
        const PhxDiagnosticsApi* D = K->diagnostics;
        CHECK(D != nullptr);
        if (!D) return failures;
        const PhxCounterId c = D->registerCounter(phxStr("boot.test.waiting"), PHX_GAUGE, gSelf);
        D->event(PHX_LOG_INFO, phxStr("boot-test"), phxStr("waiting for shutdown"));
        const uint64_t until = O->monotonicNs() + 20000000000ull;
        for (int64_t n = 0; !K->shutdownRequested() && O->monotonicNs() < until; ++n) D->set(c, n), O->sleepNs(10000000);
        return K->shutdownRequested() ? failures : failures + 1;
    }
    return failures;
}

const PhxModuleApi kModule = {
    {PHX_MODULE_ABI_VERSION, sizeof(PhxModuleApi)}, "phx.boot-test", PHX_VERSION(1, 0), 0, nullptr, initialize, nullptr, nullptr, nullptr, nullptr, run,
};

} // namespace

PHX_EXTERN_C PHX_EXPORT PhxResult PHX_CALL phxModuleQuery(uint32_t kernelAbiMajor, const PhxModuleApi** out) {
    if (kernelAbiMajor != PHX_KERNEL_ABI_MAJOR) return PHX_E_VERSION_MISMATCH;
    *out = &kModule;
    return PHX_OK;
}

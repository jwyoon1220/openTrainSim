#include "phx/osal/SecureRandom.hpp"
#include "phx/osal/VirtualMemory.hpp"
// The POSIX part of the OSAL backends (Linux, Darwin): included by Linux.cpp / Darwin.cpp, which
// add what differs (CPU affinity, the executable path, the OS name) and export phxOsalQuery.
// Native objects (pthread_t, file descriptors, DIR*, pid_t) never leave this file.
#include "phx/abi/Osal.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <new>
#include <string>
#include <vector>

extern char** environ;

struct PhxOsalThread {
    pthread_t thread;
    PhxThreadMain main;
    void* user;
    std::string name;
};
struct PhxOsalMutex {
    pthread_mutex_t m;
};
struct PhxOsalCondition {
    pthread_cond_t c;
};
struct PhxOsalSemaphore {
    pthread_mutex_t m;
    pthread_cond_t c;
    uint64_t count;
};
struct PhxOsalEvent {
    pthread_mutex_t m;
    pthread_cond_t c;
    bool manual, set;
};
struct PhxOsalFile {
    int fd;
};
struct PhxOsalDirectory {
    DIR* dir;
    std::string path;
};
struct PhxOsalLibrary {
    void* handle;
};
struct PhxOsalProcess {
    pid_t pid;
    bool reaped;
    int status;
};
struct PhxOsalSocket {
    int fd;
};
#include "phx/osal/GlfwWindowTypes.inl"

namespace phx::osal {

thread_local std::string tLastError;

inline std::string str(PhxStringView s) { return s.data ? std::string(s.data, std::size_t(s.length)) : std::string(); }
inline PhxResult fail(PhxResult r, std::string what) {
    tLastError = std::move(what);
    return r;
}
inline PhxResult fromErrno(int e, const char* what) {
    tLastError = std::string(what) + ": " + std::strerror(e);
    switch (e) {
    case ENOENT: return PHX_E_NOT_FOUND;
    case EACCES:
    case EPERM: return PHX_E_ACCESS;
    case ENOMEM: return PHX_E_OUT_OF_MEMORY;
    case EAGAIN:
#if EAGAIN != EWOULDBLOCK
    case EWOULDBLOCK:
#endif
        return PHX_E_WOULD_BLOCK;
    case EINVAL: return PHX_E_INVALID_ARGUMENT;
    case ETIMEDOUT: return PHX_E_TIMEOUT;
    case EPIPE:
    case ECONNRESET: return PHX_E_CLOSED;
    case EBUSY: return PHX_E_BUSY;
    default: return PHX_E_IO;
    }
}
inline PhxResult copyOut(const std::string& s, char* buffer, uint64_t capacity, uint64_t* length) {
    if (length) *length = s.size();
    if (!buffer || capacity < s.size() + 1) return PHX_E_BUFFER_TOO_SMALL;
    std::memcpy(buffer, s.data(), s.size());
    buffer[s.size()] = 0;
    return PHX_OK;
}
// An absolute CLOCK_REALTIME deadline `ns` from now (pthread_cond_timedwait).
inline timespec deadline(uint64_t ns) {
    timespec t{};
    clock_gettime(CLOCK_REALTIME, &t);
    const uint64_t total = uint64_t(t.tv_nsec) + ns % 1000000000ull;
    t.tv_sec += time_t(ns / 1000000000ull + total / 1000000000ull);
    t.tv_nsec = long(total % 1000000000ull);
    return t;
}
// Waits on `c` until pred() or the timeout; the mutex is held.
template <class Pred> PhxResult waitFor(pthread_cond_t* c, pthread_mutex_t* m, uint64_t timeoutNs, Pred pred) {
    if (timeoutNs == PHX_WAIT_FOREVER) {
        while (!pred()) pthread_cond_wait(c, m);
        return PHX_OK;
    }
    const timespec until = deadline(timeoutNs);
    while (!pred())
        if (pthread_cond_timedwait(c, m, &until) == ETIMEDOUT) return pred() ? PHX_OK : PHX_E_TIMEOUT;
    return PHX_OK;
}

// ---------------------------------------------------------------- Clock

uint64_t PHX_CALL monotonicNs() {
    timespec t{};
    clock_gettime(CLOCK_MONOTONIC, &t);
    return uint64_t(t.tv_sec) * 1000000000ull + uint64_t(t.tv_nsec);
}
uint64_t PHX_CALL wallClockNs() {
    timespec t{};
    clock_gettime(CLOCK_REALTIME, &t);
    return uint64_t(t.tv_sec) * 1000000000ull + uint64_t(t.tv_nsec);
}
void PHX_CALL sleepNs(uint64_t ns) {
    timespec t{time_t(ns / 1000000000ull), long(ns % 1000000000ull)};
    while (nanosleep(&t, &t) == -1 && errno == EINTR) {
    }
}

// ---------------------------------------------------------------- Thread

void setOwnThreadName(const std::string& name); // per platform

void* threadTrampoline(void* p) {
    auto* t = static_cast<PhxOsalThread*>(p);
    if (!t->name.empty()) setOwnThreadName(t->name);
    t->main(t->user);
    return nullptr;
}
PhxResult PHX_CALL threadCreate(PhxThreadMain main, void* user, PhxStringView name, PhxOsalThread** out) {
    if (!main || !out) return PHX_E_INVALID_ARGUMENT;
    auto* t = new (std::nothrow) PhxOsalThread{{}, main, user, str(name)};
    if (!t) return PHX_E_OUT_OF_MEMORY;
    if (const int e = pthread_create(&t->thread, nullptr, threadTrampoline, t)) {
        delete t;
        return fromErrno(e, "pthread_create");
    }
    *out = t;
    return PHX_OK;
}
PhxResult PHX_CALL threadJoin(PhxOsalThread* t) {
    if (!t) return PHX_E_INVALID_ARGUMENT;
    const int e = pthread_join(t->thread, nullptr);
    delete t;
    return e ? fromErrno(e, "pthread_join") : PHX_OK;
}
PhxResult PHX_CALL threadDetach(PhxOsalThread* t) {
    if (!t) return PHX_E_INVALID_ARGUMENT;
    // the trampoline still reads t: leak the small record rather than free it under the thread
    const int e = pthread_detach(t->thread);
    return e ? fromErrno(e, "pthread_detach") : PHX_OK;
}
PhxResult PHX_CALL threadSetName(PhxStringView name) {
    setOwnThreadName(str(name));
    return PHX_OK;
}
void PHX_CALL threadYield() { sched_yield(); }

// ---------------------------------------------------------------- Mutex, Condition, Semaphore, Event

PhxResult PHX_CALL mutexCreate(PhxOsalMutex** out) {
    if (!out) return PHX_E_INVALID_ARGUMENT;
    auto* m = new (std::nothrow) PhxOsalMutex;
    if (!m) return PHX_E_OUT_OF_MEMORY;
    pthread_mutex_init(&m->m, nullptr);
    *out = m;
    return PHX_OK;
}
void PHX_CALL mutexDestroy(PhxOsalMutex* m) {
    if (!m) return;
    pthread_mutex_destroy(&m->m);
    delete m;
}
void PHX_CALL mutexLock(PhxOsalMutex* m) { pthread_mutex_lock(&m->m); }
uint32_t PHX_CALL mutexTryLock(PhxOsalMutex* m) { return pthread_mutex_trylock(&m->m) == 0; }
void PHX_CALL mutexUnlock(PhxOsalMutex* m) { pthread_mutex_unlock(&m->m); }

PhxResult PHX_CALL conditionCreate(PhxOsalCondition** out) {
    if (!out) return PHX_E_INVALID_ARGUMENT;
    auto* c = new (std::nothrow) PhxOsalCondition;
    if (!c) return PHX_E_OUT_OF_MEMORY;
    pthread_cond_init(&c->c, nullptr);
    *out = c;
    return PHX_OK;
}
void PHX_CALL conditionDestroy(PhxOsalCondition* c) {
    if (!c) return;
    pthread_cond_destroy(&c->c);
    delete c;
}
PhxResult PHX_CALL conditionWait(PhxOsalCondition* c, PhxOsalMutex* m, uint64_t timeoutNs) {
    if (timeoutNs == PHX_WAIT_FOREVER) return pthread_cond_wait(&c->c, &m->m) ? PHX_E_INTERNAL : PHX_OK;
    const timespec until = deadline(timeoutNs);
    const int e = pthread_cond_timedwait(&c->c, &m->m, &until);
    return e == ETIMEDOUT ? PHX_E_TIMEOUT : e ? PHX_E_INTERNAL : PHX_OK;
}
void PHX_CALL conditionSignal(PhxOsalCondition* c) { pthread_cond_signal(&c->c); }
void PHX_CALL conditionBroadcast(PhxOsalCondition* c) { pthread_cond_broadcast(&c->c); }

PhxResult PHX_CALL semaphoreCreate(uint32_t initial, PhxOsalSemaphore** out) {
    if (!out) return PHX_E_INVALID_ARGUMENT;
    auto* s = new (std::nothrow) PhxOsalSemaphore;
    if (!s) return PHX_E_OUT_OF_MEMORY;
    pthread_mutex_init(&s->m, nullptr), pthread_cond_init(&s->c, nullptr), s->count = initial;
    *out = s;
    return PHX_OK;
}
void PHX_CALL semaphoreDestroy(PhxOsalSemaphore* s) {
    if (!s) return;
    pthread_cond_destroy(&s->c), pthread_mutex_destroy(&s->m);
    delete s;
}
PhxResult PHX_CALL semaphoreWait(PhxOsalSemaphore* s, uint64_t timeoutNs) {
    pthread_mutex_lock(&s->m);
    const PhxResult r = waitFor(&s->c, &s->m, timeoutNs, [&] { return s->count > 0; });
    if (r == PHX_OK) --s->count;
    pthread_mutex_unlock(&s->m);
    return r;
}
void PHX_CALL semaphorePost(PhxOsalSemaphore* s, uint32_t count) {
    pthread_mutex_lock(&s->m);
    s->count += count;
    pthread_mutex_unlock(&s->m);
    if (count == 1) pthread_cond_signal(&s->c);
    else pthread_cond_broadcast(&s->c);
}

PhxResult PHX_CALL eventCreate(uint32_t manualReset, uint32_t initiallySet, PhxOsalEvent** out) {
    if (!out) return PHX_E_INVALID_ARGUMENT;
    auto* e = new (std::nothrow) PhxOsalEvent;
    if (!e) return PHX_E_OUT_OF_MEMORY;
    pthread_mutex_init(&e->m, nullptr), pthread_cond_init(&e->c, nullptr), e->manual = manualReset != 0, e->set = initiallySet != 0;
    *out = e;
    return PHX_OK;
}
void PHX_CALL eventDestroy(PhxOsalEvent* e) {
    if (!e) return;
    pthread_cond_destroy(&e->c), pthread_mutex_destroy(&e->m);
    delete e;
}
void PHX_CALL eventSet(PhxOsalEvent* e) {
    pthread_mutex_lock(&e->m);
    e->set = true;
    pthread_mutex_unlock(&e->m);
    if (e->manual) pthread_cond_broadcast(&e->c);
    else pthread_cond_signal(&e->c);
}
void PHX_CALL eventReset(PhxOsalEvent* e) {
    pthread_mutex_lock(&e->m);
    e->set = false;
    pthread_mutex_unlock(&e->m);
}
PhxResult PHX_CALL eventWait(PhxOsalEvent* e, uint64_t timeoutNs) {
    pthread_mutex_lock(&e->m);
    const PhxResult r = waitFor(&e->c, &e->m, timeoutNs, [&] { return e->set; });
    if (r == PHX_OK && !e->manual) e->set = false;
    pthread_mutex_unlock(&e->m);
    return r;
}

// ---------------------------------------------------------------- File, Directory

PhxResult PHX_CALL fileOpen(PhxStringView path, uint32_t mode, PhxOsalFile** out) {
    if (!out) return PHX_E_INVALID_ARGUMENT;
    int flags = O_CLOEXEC;
    if (mode == PHX_FILE_READ) flags |= O_RDONLY;
    else if (mode == PHX_FILE_WRITE) flags |= O_WRONLY | O_CREAT | O_TRUNC;
    else if (mode == PHX_FILE_APPEND) flags |= O_WRONLY | O_CREAT | O_APPEND;
    else if (mode == PHX_FILE_READ_WRITE) flags |= O_RDWR;
    else return fail(PHX_E_INVALID_ARGUMENT, "fileOpen: mode");
    const std::string p = str(path);
    const int fd = open(p.c_str(), flags, 0644);
    if (fd < 0) return fromErrno(errno, ("open " + p).c_str());
    *out = new PhxOsalFile{fd};
    return PHX_OK;
}
PhxResult PHX_CALL fileRead(PhxOsalFile* f, void* buffer, uint64_t size, uint64_t* done) {
    ssize_t n;
    while ((n = ::read(f->fd, buffer, std::size_t(size))) < 0 && errno == EINTR) {
    }
    if (n < 0) return fromErrno(errno, "read");
    if (done) *done = uint64_t(n);
    return PHX_OK;
}
PhxResult PHX_CALL fileWrite(PhxOsalFile* f, const void* data, uint64_t size, uint64_t* done) {
    ssize_t n;
    while ((n = ::write(f->fd, data, std::size_t(size))) < 0 && errno == EINTR) {
    }
    if (n < 0) return fromErrno(errno, "write");
    if (done) *done = uint64_t(n);
    return PHX_OK;
}
PhxResult PHX_CALL fileSeek(PhxOsalFile* f, int64_t offset, uint32_t from, uint64_t* position) {
    const int whence = from == PHX_SEEK_SET ? SEEK_SET : from == PHX_SEEK_CURRENT ? SEEK_CUR : SEEK_END;
    const off_t p = lseek(f->fd, off_t(offset), whence);
    if (p < 0) return fromErrno(errno, "lseek");
    if (position) *position = uint64_t(p);
    return PHX_OK;
}
PhxResult PHX_CALL fileSize(PhxOsalFile* f, uint64_t* size) {
    struct stat st{};
    if (fstat(f->fd, &st)) return fromErrno(errno, "fstat");
    *size = uint64_t(st.st_size);
    return PHX_OK;
}
PhxResult PHX_CALL fileFlush(PhxOsalFile* f) { return fsync(f->fd) ? fromErrno(errno, "fsync") : PHX_OK; }
void PHX_CALL fileClose(PhxOsalFile* f) {
    if (!f) return;
    close(f->fd);
    delete f;
}
PhxResult PHX_CALL fileRemove(PhxStringView path) { return unlink(str(path).c_str()) ? fromErrno(errno, "unlink") : PHX_OK; }
PhxResult PHX_CALL fileRename(PhxStringView from, PhxStringView to) { return rename(str(from).c_str(), str(to).c_str()) ? fromErrno(errno, "rename") : PHX_OK; }

PhxResult PHX_CALL directoryOpen(PhxStringView path, PhxOsalDirectory** out) {
    const std::string p = str(path);
    DIR* d = opendir(p.c_str());
    if (!d) return fromErrno(errno, ("opendir " + p).c_str());
    *out = new PhxOsalDirectory{d, p};
    return PHX_OK;
}
PhxResult PHX_CALL directoryNext(PhxOsalDirectory* d, PhxDirectoryEntry* entry) {
    for (;;) {
        errno = 0;
        const dirent* e = readdir(d->dir);
        if (!e) return errno ? fromErrno(errno, "readdir") : PHX_E_NOT_FOUND;
        if (!std::strcmp(e->d_name, ".") || !std::strcmp(e->d_name, "..")) continue;
        const std::size_t n = std::strlen(e->d_name);
        struct stat st{};
        const bool known = stat((d->path + "/" + e->d_name).c_str(), &st) == 0;
        entry->isDirectory = known && S_ISDIR(st.st_mode);
        entry->size = known ? uint64_t(st.st_size) : 0;
        entry->reserved = 0;
        if (n + 1 > sizeof entry->name) {
            entry->name[0] = 0;
            return PHX_E_BUFFER_TOO_SMALL;
        }
        std::memcpy(entry->name, e->d_name, n + 1);
        return PHX_OK;
    }
}
void PHX_CALL directoryClose(PhxOsalDirectory* d) {
    if (!d) return;
    closedir(d->dir);
    delete d;
}
PhxResult PHX_CALL directoryCreate(PhxStringView path) {
    if (mkdir(str(path).c_str(), 0755) == 0 || errno == EEXIST) return PHX_OK;
    return fromErrno(errno, "mkdir");
}
PhxResult PHX_CALL directoryRemove(PhxStringView path) { return rmdir(str(path).c_str()) ? fromErrno(errno, "rmdir") : PHX_OK; }
PhxResult PHX_CALL pathStatus(PhxStringView path, uint32_t* isDirectory, uint64_t* size) {
    struct stat st{};
    if (stat(str(path).c_str(), &st)) return fromErrno(errno, "stat");
    if (isDirectory) *isDirectory = S_ISDIR(st.st_mode);
    if (size) *size = uint64_t(st.st_size);
    return PHX_OK;
}
PhxResult PHX_CALL tempDirectory(char* buffer, uint64_t capacity, uint64_t* length) {
    const char* t = std::getenv("TMPDIR");
    return copyOut(t && *t ? t : "/tmp", buffer, capacity, length);
}

// ---------------------------------------------------------------- Library

PhxResult PHX_CALL libraryOpen(PhxStringView path, PhxOsalLibrary** out) {
    const std::string p = str(path);
    void* h = dlopen(p.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!h) return fail(PHX_E_NOT_FOUND, dlerror());
    *out = new PhxOsalLibrary{h};
    return PHX_OK;
}
PhxResult PHX_CALL librarySymbol(PhxOsalLibrary* l, PhxStringView name, void** out) {
    dlerror();
    void* s = dlsym(l->handle, str(name).c_str());
    if (!s) return fail(PHX_E_NOT_FOUND, "symbol " + str(name) + " not found");
    *out = s;
    return PHX_OK;
}
void PHX_CALL libraryClose(PhxOsalLibrary* l) {
    if (!l) return;
    dlclose(l->handle);
    delete l;
}
PhxResult PHX_CALL lastError(char* buffer, uint64_t capacity, uint64_t* length) { return copyOut(tLastError, buffer, capacity, length); }

// ---------------------------------------------------------------- Process

PhxResult PHX_CALL processSpawn(const PhxStringView* argv, uint32_t argc, PhxOsalProcess** out) {
    if (!argv || argc == 0 || !out) return PHX_E_INVALID_ARGUMENT;
    std::vector<std::string> args;
    for (uint32_t i = 0; i < argc; ++i) args.push_back(str(argv[i]));
    std::vector<char*> ptrs;
    for (std::string& a : args) ptrs.push_back(a.data());
    ptrs.push_back(nullptr);
    pid_t pid = 0;
    if (const int e = posix_spawnp(&pid, ptrs[0], nullptr, nullptr, ptrs.data(), environ)) return fromErrno(e, ("spawn " + args[0]).c_str());
    *out = new PhxOsalProcess{pid, false, 0};
    return PHX_OK;
}
PhxResult PHX_CALL processWait(PhxOsalProcess* p, uint64_t timeoutNs, int32_t* exitCode) {
    if (!p->reaped) {
        const uint64_t until = timeoutNs == PHX_WAIT_FOREVER ? UINT64_MAX : monotonicNs() + timeoutNs;
        for (;;) {
            const pid_t r = waitpid(p->pid, &p->status, timeoutNs == PHX_WAIT_FOREVER ? 0 : WNOHANG);
            if (r == p->pid) break;
            if (r < 0 && errno != EINTR) return fromErrno(errno, "waitpid");
            if (monotonicNs() >= until) return PHX_E_TIMEOUT;
            if (r == 0) sleepNs(1000000);
        }
        p->reaped = true;
    }
    if (exitCode) *exitCode = WIFEXITED(p->status) ? WEXITSTATUS(p->status) : WIFSIGNALED(p->status) ? -WTERMSIG(p->status) : -1;
    return PHX_OK;
}
PhxResult PHX_CALL processTerminate(PhxOsalProcess* p) {
    if (p->reaped) return PHX_OK;
    return kill(p->pid, SIGTERM) ? fromErrno(errno, "kill") : PHX_OK;
}
void PHX_CALL processClose(PhxOsalProcess* p) {
    if (!p) return;
    if (!p->reaped) waitpid(p->pid, &p->status, WNOHANG);
    delete p;
}
uint64_t PHX_CALL processCurrentId() { return uint64_t(getpid()); }

// ---------------------------------------------------------------- Socket

sockaddr_in toNative(const PhxSocketAddress& a) {
    sockaddr_in s{};
    s.sin_family = AF_INET;
    s.sin_port = htons(a.port);
    std::memcpy(&s.sin_addr.s_addr, a.ipv4, 4);
    return s;
}
PhxSocketAddress fromNative(const sockaddr_in& s) {
    PhxSocketAddress a{};
    std::memcpy(a.ipv4, &s.sin_addr.s_addr, 4);
    a.port = ntohs(s.sin_port);
    return a;
}
PhxResult PHX_CALL socketCreate(uint32_t type, PhxOsalSocket** out) {
    if (type != PHX_SOCKET_TCP && type != PHX_SOCKET_UDP) return PHX_E_INVALID_ARGUMENT;
    const int fd = socket(AF_INET, type == PHX_SOCKET_TCP ? SOCK_STREAM : SOCK_DGRAM, 0);
    if (fd < 0) return fromErrno(errno, "socket");
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    const int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
#ifdef SO_NOSIGPIPE
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
    *out = new PhxOsalSocket{fd};
    return PHX_OK;
}
void PHX_CALL socketClose(PhxOsalSocket* s) {
    if (!s) return;
    close(s->fd);
    delete s;
}
PhxResult PHX_CALL socketSetNonBlocking(PhxOsalSocket* s, uint32_t nonBlocking) {
    const int f = fcntl(s->fd, F_GETFL, 0);
    return fcntl(s->fd, F_SETFL, nonBlocking ? f | O_NONBLOCK : f & ~O_NONBLOCK) ? fromErrno(errno, "fcntl") : PHX_OK;
}
PhxResult PHX_CALL socketBind(PhxOsalSocket* s, const PhxSocketAddress* address) {
    const sockaddr_in a = toNative(*address);
    return bind(s->fd, reinterpret_cast<const sockaddr*>(&a), sizeof a) ? fromErrno(errno, "bind") : PHX_OK;
}
PhxResult PHX_CALL socketLocalAddress(PhxOsalSocket* s, PhxSocketAddress* out) {
    sockaddr_in a{};
    socklen_t n = sizeof a;
    if (getsockname(s->fd, reinterpret_cast<sockaddr*>(&a), &n)) return fromErrno(errno, "getsockname");
    *out = fromNative(a);
    return PHX_OK;
}
PhxResult PHX_CALL socketListen(PhxOsalSocket* s, uint32_t backlog) { return listen(s->fd, int(backlog)) ? fromErrno(errno, "listen") : PHX_OK; }
PhxResult PHX_CALL socketAccept(PhxOsalSocket* s, PhxOsalSocket** out, PhxSocketAddress* peer) {
    sockaddr_in a{};
    socklen_t n = sizeof a;
    int fd;
    while ((fd = accept(s->fd, reinterpret_cast<sockaddr*>(&a), &n)) < 0 && errno == EINTR) {
    }
    if (fd < 0) return fromErrno(errno, "accept");
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    if (peer) *peer = fromNative(a);
    *out = new PhxOsalSocket{fd};
    return PHX_OK;
}
PhxResult PHX_CALL socketConnect(PhxOsalSocket* s, const PhxSocketAddress* address) {
    const sockaddr_in a = toNative(*address);
    if (connect(s->fd, reinterpret_cast<const sockaddr*>(&a), sizeof a) == 0) return PHX_OK;
    return errno == EINPROGRESS ? PHX_E_WOULD_BLOCK : fromErrno(errno, "connect");
}
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif
PhxResult PHX_CALL socketSend(PhxOsalSocket* s, const void* data, uint64_t size, uint64_t* sent) {
    ssize_t n;
    while ((n = send(s->fd, data, std::size_t(size), MSG_NOSIGNAL)) < 0 && errno == EINTR) {
    }
    if (n < 0) return fromErrno(errno, "send");
    if (sent) *sent = uint64_t(n);
    return PHX_OK;
}
PhxResult PHX_CALL socketReceive(PhxOsalSocket* s, void* buffer, uint64_t capacity, uint64_t* received) {
    ssize_t n;
    while ((n = recv(s->fd, buffer, std::size_t(capacity), 0)) < 0 && errno == EINTR) {
    }
    if (n < 0) return fromErrno(errno, "recv");
    if (received) *received = uint64_t(n);
    return n == 0 && capacity > 0 ? PHX_E_CLOSED : PHX_OK;
}
PhxResult PHX_CALL socketSendTo(PhxOsalSocket* s, const void* data, uint64_t size, const PhxSocketAddress* to) {
    const sockaddr_in a = toNative(*to);
    return sendto(s->fd, data, std::size_t(size), MSG_NOSIGNAL, reinterpret_cast<const sockaddr*>(&a), sizeof a) < 0 ? fromErrno(errno, "sendto") : PHX_OK;
}
PhxResult PHX_CALL socketReceiveFrom(PhxOsalSocket* s, void* buffer, uint64_t capacity, uint64_t* received, PhxSocketAddress* from) {
    sockaddr_in a{};
    socklen_t n = sizeof a;
    const ssize_t r = recvfrom(s->fd, buffer, std::size_t(capacity), 0, reinterpret_cast<sockaddr*>(&a), &n);
    if (r < 0) return fromErrno(errno, "recvfrom");
    if (received) *received = uint64_t(r);
    if (from) *from = fromNative(a);
    return PHX_OK;
}

// ---------------------------------------------------------------- VirtualMemory (phx/osal/VirtualMemory)

PhxResult PHX_CALL memoryReserve(uint64_t size, void** out) {
    if (!(*out = vm::reserve(std::size_t(size)))) return fromErrno(errno, "mmap");
    return PHX_OK;
}
PhxResult PHX_CALL memoryReserveAligned(uint64_t size, uint64_t alignment, void** out) {
    if (!(*out = vm::reserveAligned(std::size_t(size), std::size_t(alignment)))) return fromErrno(errno, "mmap");
    return PHX_OK;
}
PhxResult PHX_CALL memoryCommit(void* address, uint64_t size) { return vm::commit(address, std::size_t(size)) ? PHX_OK : fromErrno(errno, "mprotect"); }
PhxResult PHX_CALL memoryDecommit(void* address, uint64_t size) { return vm::decommit(address, std::size_t(size)) ? PHX_OK : fromErrno(errno, "mmap decommit"); }
PhxResult PHX_CALL memoryPurge(void* address, uint64_t size) { return vm::purge(address, std::size_t(size)) ? PHX_OK : fromErrno(errno, "madvise"); }
PhxResult PHX_CALL randomBytes(void* out, uint64_t size) { return out && phx::osal::secureRandom(out, std::size_t(size)) ? PHX_OK : fromErrno(errno, "getrandom"); }
PhxResult PHX_CALL memoryRelease(void* address, uint64_t size) { return vm::release(address, std::size_t(size)) ? PHX_OK : fromErrno(errno, "munmap"); }
PhxResult PHX_CALL memoryProtect(void* address, uint64_t size, uint32_t protection) {
    return vm::protect(address, std::size_t(size), protection) ? PHX_OK : fromErrno(errno, "mprotect");
}

// ---------------------------------------------------------------- Window

#include "phx/osal/GlfwWindow.inl"

// ---------------------------------------------------------------- the table (platform parts from the including file)

PhxResult PHX_CALL getInfo(PhxOsalInfo* out);
PhxResult PHX_CALL threadSetAffinity(uint64_t cpuMask);
uint64_t PHX_CALL threadCurrentId();
PhxResult PHX_CALL executablePath(char* buffer, uint64_t capacity, uint64_t* length);
const char* PHX_CALL librarySuffix();

inline PhxResult fillInfo(PhxOsalInfo* out, uint32_t os, const char* backend) {
    if (!out || out->header.size < sizeof(PhxOsalInfo)) return PHX_E_INVALID_ARGUMENT;
    out->header.abiVersion = PHX_OSAL_ABI_VERSION;
    out->header.size = sizeof(PhxOsalInfo);
    out->os = os;
#if defined(__x86_64__)
    out->arch = PHX_ARCH_X86_64;
#elif defined(__aarch64__)
    out->arch = PHX_ARCH_ARM64;
#else
    out->arch = PHX_ARCH_UNKNOWN;
#endif
    const long cpus = sysconf(_SC_NPROCESSORS_ONLN), page = sysconf(_SC_PAGESIZE);
    out->logicalCpus = uint32_t(cpus > 0 ? cpus : 1);
    out->pageSize = out->allocationGranularity = uint32_t(page > 0 ? page : 4096);
    out->reserved = 0;
    utsname u{};
    uname(&u);
    std::snprintf(out->osName, sizeof out->osName, "%s %s", u.sysname, u.release);
    std::snprintf(out->backendName, sizeof out->backendName, "%s", backend);
    return PHX_OK;
}

inline const PhxOsalApi kApi = {
    {PHX_OSAL_ABI_VERSION, sizeof(PhxOsalApi)},
    getInfo,
    monotonicNs, wallClockNs, sleepNs,
    threadCreate, threadJoin, threadDetach, threadSetName, threadSetAffinity, threadCurrentId, threadYield,
    mutexCreate, mutexDestroy, mutexLock, mutexTryLock, mutexUnlock,
    conditionCreate, conditionDestroy, conditionWait, conditionSignal, conditionBroadcast,
    semaphoreCreate, semaphoreDestroy, semaphoreWait, semaphorePost,
    eventCreate, eventDestroy, eventSet, eventReset, eventWait,
    fileOpen, fileRead, fileWrite, fileSeek, fileSize, fileFlush, fileClose, fileRemove, fileRename,
    directoryOpen, directoryNext, directoryClose, directoryCreate, directoryRemove, pathStatus, executablePath, tempDirectory,
    libraryOpen, librarySymbol, libraryClose, lastError, librarySuffix,
    processSpawn, processWait, processTerminate, processClose, processCurrentId,
    socketCreate, socketClose, socketSetNonBlocking, socketBind, socketLocalAddress, socketListen, socketAccept, socketConnect, socketSend, socketReceive,
    socketSendTo, socketReceiveFrom,
    memoryReserve, memoryCommit, memoryDecommit, memoryRelease, memoryProtect,
    windowCreate, windowDestroy, windowPumpEvents, windowShouldClose, windowFramebufferSize, windowNative,
    memoryReserveAligned, memoryPurge, randomBytes,
};

} // namespace phx::osal

#ifdef PHX_OSAL_STATIC // linked into a program (phx/host): not exported
PHX_EXTERN_C PhxResult PHX_CALL phxOsalStaticQuery(uint32_t requestedMajor, const PhxOsalApi** out) {
#else
PHX_EXTERN_C PHX_EXPORT PhxResult PHX_CALL phxOsalQuery(uint32_t requestedMajor, const PhxOsalApi** out) {
#endif
    if (!out) return PHX_E_INVALID_ARGUMENT;
    if (requestedMajor != PHX_OSAL_ABI_MAJOR) return PHX_E_VERSION_MISMATCH;
    *out = &phx::osal::kApi;
    return PHX_OK;
}

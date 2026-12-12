// OSAL backend for Windows (phxosal.dll), on Win32. HANDLE, SOCKET and HWND stay in this file.
// Written to the same contract as the POSIX backend but not run on this project's Linux
// development machine; the Windows CI builds it (docs/engine-kernel.md 6.2).
#include "phx/osal/SecureRandom.hpp"
#include "phx/osal/VirtualMemory.hpp"
#include "phx/abi/Osal.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <new>
#include <string>
#include <vector>

struct PhxOsalThread {
    HANDLE handle;
    PhxThreadMain main;
    void* user;
    std::wstring name;
};
struct PhxOsalMutex {
    SRWLOCK lock;
};
struct PhxOsalCondition {
    CONDITION_VARIABLE cv;
};
struct PhxOsalSemaphore {
    HANDLE handle;
};
struct PhxOsalEvent {
    HANDLE handle;
};
struct PhxOsalFile {
    HANDLE handle;
};
struct PhxOsalDirectory {
    HANDLE find;
    WIN32_FIND_DATAW data;
    bool first;
};
struct PhxOsalLibrary {
    HMODULE module;
};
struct PhxOsalProcess {
    PROCESS_INFORMATION info;
};
struct PhxOsalSocket {
    SOCKET s;
};
#include "phx/osal/GlfwWindowTypes.inl"

namespace phx::osal {
namespace {

thread_local std::string tLastError;

std::wstring wide(PhxStringView s) {
    if (!s.data || s.length == 0) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data, int(s.length), nullptr, 0);
    std::wstring w(std::size_t(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data, int(s.length), w.data(), n);
    return w;
}
std::string narrow(const wchar_t* w) {
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    std::string s(std::size_t(n > 0 ? n - 1 : 0), '\0');
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    return s;
}
PhxResult fromError(DWORD e, const char* what) {
    tLastError = std::string(what) + ": error " + std::to_string(e);
    switch (e) {
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND:
    case ERROR_MOD_NOT_FOUND:
    case ERROR_PROC_NOT_FOUND: return PHX_E_NOT_FOUND;
    case ERROR_ACCESS_DENIED: return PHX_E_ACCESS;
    case ERROR_NOT_ENOUGH_MEMORY:
    case ERROR_OUTOFMEMORY: return PHX_E_OUT_OF_MEMORY;
    case WAIT_TIMEOUT: return PHX_E_TIMEOUT;
    default: return PHX_E_IO;
    }
}
PhxResult fromWsa(const char* what) {
    const int e = WSAGetLastError();
    tLastError = std::string(what) + ": WSA error " + std::to_string(e);
    if (e == WSAEWOULDBLOCK || e == WSAEINPROGRESS) return PHX_E_WOULD_BLOCK;
    if (e == WSAECONNRESET || e == WSAESHUTDOWN) return PHX_E_CLOSED;
    return PHX_E_IO;
}
PhxResult copyOut(const std::string& s, char* buffer, uint64_t capacity, uint64_t* length) {
    if (length) *length = s.size();
    if (!buffer || capacity < s.size() + 1) return PHX_E_BUFFER_TOO_SMALL;
    std::memcpy(buffer, s.data(), s.size());
    buffer[s.size()] = 0;
    return PHX_OK;
}
DWORD millis(uint64_t ns) { return ns == PHX_WAIT_FOREVER ? INFINITE : DWORD(std::min<uint64_t>(ns / 1000000ull, INFINITE - 1)); }
PhxResult waitResult(DWORD r) { return r == WAIT_OBJECT_0 ? PHX_OK : r == WAIT_TIMEOUT ? PHX_E_TIMEOUT : fromError(GetLastError(), "wait"); }

// ---- Info, Clock
PhxResult PHX_CALL getInfo(PhxOsalInfo* out) {
    if (!out || out->header.size < sizeof(PhxOsalInfo)) return PHX_E_INVALID_ARGUMENT;
    SYSTEM_INFO si{};
    GetNativeSystemInfo(&si);
    out->header = {PHX_OSAL_ABI_VERSION, sizeof(PhxOsalInfo)};
    out->os = PHX_OS_WINDOWS;
    out->arch = si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_AMD64 ? PHX_ARCH_X86_64 : si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_ARM64 ? PHX_ARCH_ARM64 : PHX_ARCH_UNKNOWN;
    out->logicalCpus = si.dwNumberOfProcessors;
    out->pageSize = si.dwPageSize;
    out->allocationGranularity = si.dwAllocationGranularity;
    out->reserved = 0;
    std::snprintf(out->osName, sizeof out->osName, "Windows");
    std::snprintf(out->backendName, sizeof out->backendName, "phxosal-windows");
    return PHX_OK;
}
uint64_t PHX_CALL monotonicNs() {
    static const LARGE_INTEGER freq = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return f;
    }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return uint64_t(c.QuadPart / freq.QuadPart) * 1000000000ull + uint64_t(c.QuadPart % freq.QuadPart) * 1000000000ull / uint64_t(freq.QuadPart);
}
uint64_t PHX_CALL wallClockNs() {
    FILETIME ft;
    GetSystemTimePreciseAsFileTime(&ft);
    const uint64_t t = (uint64_t(ft.dwHighDateTime) << 32) | ft.dwLowDateTime; // 100 ns since 1601
    return (t - 116444736000000000ull) * 100ull;
}
void PHX_CALL sleepNs(uint64_t ns) { Sleep(DWORD(ns / 1000000ull)); }

// ---- Thread
DWORD WINAPI trampoline(void* p) {
    auto* t = static_cast<PhxOsalThread*>(p);
    if (!t->name.empty()) SetThreadDescription(GetCurrentThread(), t->name.c_str());
    t->main(t->user);
    return 0;
}
PhxResult PHX_CALL threadCreate(PhxThreadMain main, void* user, PhxStringView name, PhxOsalThread** out) {
    if (!main || !out) return PHX_E_INVALID_ARGUMENT;
    auto* t = new (std::nothrow) PhxOsalThread{nullptr, main, user, wide(name)};
    if (!t) return PHX_E_OUT_OF_MEMORY;
    t->handle = CreateThread(nullptr, 0, trampoline, t, 0, nullptr);
    if (!t->handle) {
        delete t;
        return fromError(GetLastError(), "CreateThread");
    }
    *out = t;
    return PHX_OK;
}
PhxResult PHX_CALL threadJoin(PhxOsalThread* t) {
    if (!t) return PHX_E_INVALID_ARGUMENT;
    WaitForSingleObject(t->handle, INFINITE);
    CloseHandle(t->handle);
    delete t;
    return PHX_OK;
}
PhxResult PHX_CALL threadDetach(PhxOsalThread* t) {
    if (!t) return PHX_E_INVALID_ARGUMENT;
    CloseHandle(t->handle); // the record stays: the trampoline may still read it
    return PHX_OK;
}
PhxResult PHX_CALL threadSetName(PhxStringView name) { return SUCCEEDED(SetThreadDescription(GetCurrentThread(), wide(name).c_str())) ? PHX_OK : PHX_E_IO; }
PhxResult PHX_CALL threadSetAffinity(uint64_t mask) { return SetThreadAffinityMask(GetCurrentThread(), mask ? DWORD_PTR(mask) : ~DWORD_PTR(0)) ? PHX_OK : fromError(GetLastError(), "SetThreadAffinityMask"); }
uint64_t PHX_CALL threadCurrentId() { return GetCurrentThreadId(); }
void PHX_CALL threadYield() { SwitchToThread(); }

// ---- Mutex, Condition, Semaphore, Event
PhxResult PHX_CALL mutexCreate(PhxOsalMutex** out) {
    auto* m = new (std::nothrow) PhxOsalMutex;
    if (!m) return PHX_E_OUT_OF_MEMORY;
    InitializeSRWLock(&m->lock);
    *out = m;
    return PHX_OK;
}
void PHX_CALL mutexDestroy(PhxOsalMutex* m) { delete m; }
void PHX_CALL mutexLock(PhxOsalMutex* m) { AcquireSRWLockExclusive(&m->lock); }
uint32_t PHX_CALL mutexTryLock(PhxOsalMutex* m) { return TryAcquireSRWLockExclusive(&m->lock) != 0; }
void PHX_CALL mutexUnlock(PhxOsalMutex* m) { ReleaseSRWLockExclusive(&m->lock); }
PhxResult PHX_CALL conditionCreate(PhxOsalCondition** out) {
    auto* c = new (std::nothrow) PhxOsalCondition;
    if (!c) return PHX_E_OUT_OF_MEMORY;
    InitializeConditionVariable(&c->cv);
    *out = c;
    return PHX_OK;
}
void PHX_CALL conditionDestroy(PhxOsalCondition* c) { delete c; }
PhxResult PHX_CALL conditionWait(PhxOsalCondition* c, PhxOsalMutex* m, uint64_t timeoutNs) {
    if (SleepConditionVariableSRW(&c->cv, &m->lock, millis(timeoutNs), 0)) return PHX_OK;
    return GetLastError() == ERROR_TIMEOUT ? PHX_E_TIMEOUT : fromError(GetLastError(), "SleepConditionVariableSRW");
}
void PHX_CALL conditionSignal(PhxOsalCondition* c) { WakeConditionVariable(&c->cv); }
void PHX_CALL conditionBroadcast(PhxOsalCondition* c) { WakeAllConditionVariable(&c->cv); }
PhxResult PHX_CALL semaphoreCreate(uint32_t initial, PhxOsalSemaphore** out) {
    HANDLE h = CreateSemaphoreW(nullptr, LONG(initial), LONG_MAX, nullptr);
    if (!h) return fromError(GetLastError(), "CreateSemaphore");
    *out = new PhxOsalSemaphore{h};
    return PHX_OK;
}
void PHX_CALL semaphoreDestroy(PhxOsalSemaphore* s) {
    if (!s) return;
    CloseHandle(s->handle);
    delete s;
}
PhxResult PHX_CALL semaphoreWait(PhxOsalSemaphore* s, uint64_t timeoutNs) { return waitResult(WaitForSingleObject(s->handle, millis(timeoutNs))); }
void PHX_CALL semaphorePost(PhxOsalSemaphore* s, uint32_t count) { ReleaseSemaphore(s->handle, LONG(count), nullptr); }
PhxResult PHX_CALL eventCreate(uint32_t manualReset, uint32_t initiallySet, PhxOsalEvent** out) {
    HANDLE h = CreateEventW(nullptr, manualReset ? TRUE : FALSE, initiallySet ? TRUE : FALSE, nullptr);
    if (!h) return fromError(GetLastError(), "CreateEvent");
    *out = new PhxOsalEvent{h};
    return PHX_OK;
}
void PHX_CALL eventDestroy(PhxOsalEvent* e) {
    if (!e) return;
    CloseHandle(e->handle);
    delete e;
}
void PHX_CALL eventSet(PhxOsalEvent* e) { SetEvent(e->handle); }
void PHX_CALL eventReset(PhxOsalEvent* e) { ResetEvent(e->handle); }
PhxResult PHX_CALL eventWait(PhxOsalEvent* e, uint64_t timeoutNs) { return waitResult(WaitForSingleObject(e->handle, millis(timeoutNs))); }

// ---- File, Directory
PhxResult PHX_CALL fileOpen(PhxStringView path, uint32_t mode, PhxOsalFile** out) {
    DWORD access = 0, create = 0;
    if (mode == PHX_FILE_READ) access = GENERIC_READ, create = OPEN_EXISTING;
    else if (mode == PHX_FILE_WRITE) access = GENERIC_WRITE, create = CREATE_ALWAYS;
    else if (mode == PHX_FILE_APPEND) access = FILE_APPEND_DATA, create = OPEN_ALWAYS;
    else if (mode == PHX_FILE_READ_WRITE) access = GENERIC_READ | GENERIC_WRITE, create = OPEN_EXISTING;
    else return PHX_E_INVALID_ARGUMENT;
    HANDLE h = CreateFileW(wide(path).c_str(), access, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, create, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return fromError(GetLastError(), "CreateFile");
    *out = new PhxOsalFile{h};
    return PHX_OK;
}
PhxResult PHX_CALL fileRead(PhxOsalFile* f, void* buffer, uint64_t size, uint64_t* done) {
    DWORD n = 0;
    if (!ReadFile(f->handle, buffer, DWORD(std::min<uint64_t>(size, 0x7FFFFFFF)), &n, nullptr)) return fromError(GetLastError(), "ReadFile");
    if (done) *done = n;
    return PHX_OK;
}
PhxResult PHX_CALL fileWrite(PhxOsalFile* f, const void* data, uint64_t size, uint64_t* done) {
    DWORD n = 0;
    if (!WriteFile(f->handle, data, DWORD(std::min<uint64_t>(size, 0x7FFFFFFF)), &n, nullptr)) return fromError(GetLastError(), "WriteFile");
    if (done) *done = n;
    return PHX_OK;
}
PhxResult PHX_CALL fileSeek(PhxOsalFile* f, int64_t offset, uint32_t from, uint64_t* position) {
    LARGE_INTEGER d, p;
    d.QuadPart = offset;
    if (!SetFilePointerEx(f->handle, d, &p, from == PHX_SEEK_SET ? FILE_BEGIN : from == PHX_SEEK_CURRENT ? FILE_CURRENT : FILE_END)) return fromError(GetLastError(), "SetFilePointerEx");
    if (position) *position = uint64_t(p.QuadPart);
    return PHX_OK;
}
PhxResult PHX_CALL fileSize(PhxOsalFile* f, uint64_t* size) {
    LARGE_INTEGER s;
    if (!GetFileSizeEx(f->handle, &s)) return fromError(GetLastError(), "GetFileSizeEx");
    *size = uint64_t(s.QuadPart);
    return PHX_OK;
}
PhxResult PHX_CALL fileFlush(PhxOsalFile* f) { return FlushFileBuffers(f->handle) ? PHX_OK : fromError(GetLastError(), "FlushFileBuffers"); }
void PHX_CALL fileClose(PhxOsalFile* f) {
    if (!f) return;
    CloseHandle(f->handle);
    delete f;
}
PhxResult PHX_CALL fileRemove(PhxStringView path) { return DeleteFileW(wide(path).c_str()) ? PHX_OK : fromError(GetLastError(), "DeleteFile"); }
PhxResult PHX_CALL fileRename(PhxStringView from, PhxStringView to) { return MoveFileExW(wide(from).c_str(), wide(to).c_str(), MOVEFILE_REPLACE_EXISTING) ? PHX_OK : fromError(GetLastError(), "MoveFileEx"); }
PhxResult PHX_CALL directoryOpen(PhxStringView path, PhxOsalDirectory** out) {
    auto* d = new PhxOsalDirectory{};
    d->find = FindFirstFileW((wide(path) + L"\\*").c_str(), &d->data);
    if (d->find == INVALID_HANDLE_VALUE) {
        delete d;
        return fromError(GetLastError(), "FindFirstFile");
    }
    d->first = true;
    *out = d;
    return PHX_OK;
}
PhxResult PHX_CALL directoryNext(PhxOsalDirectory* d, PhxDirectoryEntry* e) {
    for (;;) {
        if (!d->first && !FindNextFileW(d->find, &d->data)) return GetLastError() == ERROR_NO_MORE_FILES ? PHX_E_NOT_FOUND : fromError(GetLastError(), "FindNextFile");
        d->first = false;
        if (!wcscmp(d->data.cFileName, L".") || !wcscmp(d->data.cFileName, L"..")) continue;
        const std::string n = narrow(d->data.cFileName);
        e->isDirectory = (d->data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        e->size = (uint64_t(d->data.nFileSizeHigh) << 32) | d->data.nFileSizeLow;
        e->reserved = 0;
        if (n.size() + 1 > sizeof e->name) return e->name[0] = 0, PHX_E_BUFFER_TOO_SMALL;
        std::memcpy(e->name, n.c_str(), n.size() + 1);
        return PHX_OK;
    }
}
void PHX_CALL directoryClose(PhxOsalDirectory* d) {
    if (!d) return;
    FindClose(d->find);
    delete d;
}
PhxResult PHX_CALL directoryCreate(PhxStringView path) { return CreateDirectoryW(wide(path).c_str(), nullptr) || GetLastError() == ERROR_ALREADY_EXISTS ? PHX_OK : fromError(GetLastError(), "CreateDirectory"); }
PhxResult PHX_CALL directoryRemove(PhxStringView path) { return RemoveDirectoryW(wide(path).c_str()) ? PHX_OK : fromError(GetLastError(), "RemoveDirectory"); }
PhxResult PHX_CALL pathStatus(PhxStringView path, uint32_t* isDirectory, uint64_t* size) {
    WIN32_FILE_ATTRIBUTE_DATA a{};
    if (!GetFileAttributesExW(wide(path).c_str(), GetFileExInfoStandard, &a)) return fromError(GetLastError(), "GetFileAttributesEx");
    if (isDirectory) *isDirectory = (a.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    if (size) *size = (uint64_t(a.nFileSizeHigh) << 32) | a.nFileSizeLow;
    return PHX_OK;
}
PhxResult PHX_CALL executablePath(char* buffer, uint64_t capacity, uint64_t* length) {
    wchar_t p[32768];
    const DWORD n = GetModuleFileNameW(nullptr, p, 32768);
    if (n == 0) return fromError(GetLastError(), "GetModuleFileName");
    return copyOut(narrow(p), buffer, capacity, length);
}
PhxResult PHX_CALL tempDirectory(char* buffer, uint64_t capacity, uint64_t* length) {
    wchar_t p[MAX_PATH + 1];
    if (!GetTempPathW(MAX_PATH + 1, p)) return fromError(GetLastError(), "GetTempPath");
    return copyOut(narrow(p), buffer, capacity, length);
}

// ---- Library
PhxResult PHX_CALL libraryOpen(PhxStringView path, PhxOsalLibrary** out) {
    HMODULE m = LoadLibraryExW(wide(path).c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!m) return fromError(GetLastError(), "LoadLibrary");
    *out = new PhxOsalLibrary{m};
    return PHX_OK;
}
PhxResult PHX_CALL librarySymbol(PhxOsalLibrary* l, PhxStringView name, void** out) {
    const std::string n(name.data, std::size_t(name.length));
    FARPROC p = GetProcAddress(l->module, n.c_str());
    if (!p) return fromError(GetLastError(), ("GetProcAddress " + n).c_str());
    *out = reinterpret_cast<void*>(p);
    return PHX_OK;
}
void PHX_CALL libraryClose(PhxOsalLibrary* l) {
    if (!l) return;
    FreeLibrary(l->module);
    delete l;
}
PhxResult PHX_CALL lastError(char* buffer, uint64_t capacity, uint64_t* length) { return copyOut(tLastError, buffer, capacity, length); }
const char* PHX_CALL librarySuffix() { return ".dll"; }

// ---- Process
std::wstring quoteArg(const std::wstring& a) {
    if (!a.empty() && a.find_first_of(L" \t\"") == std::wstring::npos) return a;
    std::wstring q = L"\"";
    for (std::size_t i = 0; i < a.size(); ++i) {
        std::size_t slashes = 0;
        while (i < a.size() && a[i] == L'\\') ++slashes, ++i;
        if (i == a.size()) q.append(slashes * 2, L'\\');
        else if (a[i] == L'"') q.append(slashes * 2 + 1, L'\\'), q += L'"';
        else q.append(slashes, L'\\'), q += a[i];
    }
    return q + L"\"";
}
PhxResult PHX_CALL processSpawn(const PhxStringView* argv, uint32_t argc, PhxOsalProcess** out) {
    if (!argv || argc == 0) return PHX_E_INVALID_ARGUMENT;
    std::wstring cmd;
    for (uint32_t i = 0; i < argc; ++i) cmd += (i ? L" " : L"") + quoteArg(wide(argv[i]));
    STARTUPINFOW si{};
    si.cb = sizeof si;
    auto* p = new PhxOsalProcess{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &p->info)) {
        delete p;
        return fromError(GetLastError(), "CreateProcess");
    }
    CloseHandle(p->info.hThread);
    *out = p;
    return PHX_OK;
}
PhxResult PHX_CALL processWait(PhxOsalProcess* p, uint64_t timeoutNs, int32_t* exitCode) {
    const PhxResult r = waitResult(WaitForSingleObject(p->info.hProcess, millis(timeoutNs)));
    if (r != PHX_OK) return r;
    DWORD code = 0;
    GetExitCodeProcess(p->info.hProcess, &code);
    if (exitCode) *exitCode = int32_t(code);
    return PHX_OK;
}
PhxResult PHX_CALL processTerminate(PhxOsalProcess* p) { return TerminateProcess(p->info.hProcess, 1) ? PHX_OK : fromError(GetLastError(), "TerminateProcess"); }
void PHX_CALL processClose(PhxOsalProcess* p) {
    if (!p) return;
    CloseHandle(p->info.hProcess);
    delete p;
}
uint64_t PHX_CALL processCurrentId() { return GetCurrentProcessId(); }

// ---- Socket
bool wsaStarted = [] {
    WSADATA d;
    return WSAStartup(MAKEWORD(2, 2), &d) == 0;
}();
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
    const SOCKET s = socket(AF_INET, type == PHX_SOCKET_TCP ? SOCK_STREAM : SOCK_DGRAM, 0);
    if (s == INVALID_SOCKET) return fromWsa("socket");
    *out = new PhxOsalSocket{s};
    return PHX_OK;
}
void PHX_CALL socketClose(PhxOsalSocket* s) {
    if (!s) return;
    closesocket(s->s);
    delete s;
}
PhxResult PHX_CALL socketSetNonBlocking(PhxOsalSocket* s, uint32_t nb) {
    u_long v = nb ? 1 : 0;
    return ioctlsocket(s->s, FIONBIO, &v) ? fromWsa("ioctlsocket") : PHX_OK;
}
PhxResult PHX_CALL socketBind(PhxOsalSocket* s, const PhxSocketAddress* a) {
    const sockaddr_in n = toNative(*a);
    return bind(s->s, reinterpret_cast<const sockaddr*>(&n), sizeof n) ? fromWsa("bind") : PHX_OK;
}
PhxResult PHX_CALL socketLocalAddress(PhxOsalSocket* s, PhxSocketAddress* out) {
    sockaddr_in a{};
    int n = sizeof a;
    if (getsockname(s->s, reinterpret_cast<sockaddr*>(&a), &n)) return fromWsa("getsockname");
    *out = fromNative(a);
    return PHX_OK;
}
PhxResult PHX_CALL socketListen(PhxOsalSocket* s, uint32_t backlog) { return listen(s->s, int(backlog)) ? fromWsa("listen") : PHX_OK; }
PhxResult PHX_CALL socketAccept(PhxOsalSocket* s, PhxOsalSocket** out, PhxSocketAddress* peer) {
    sockaddr_in a{};
    int n = sizeof a;
    const SOCKET c = accept(s->s, reinterpret_cast<sockaddr*>(&a), &n);
    if (c == INVALID_SOCKET) return fromWsa("accept");
    if (peer) *peer = fromNative(a);
    *out = new PhxOsalSocket{c};
    return PHX_OK;
}
PhxResult PHX_CALL socketConnect(PhxOsalSocket* s, const PhxSocketAddress* a) {
    const sockaddr_in n = toNative(*a);
    return connect(s->s, reinterpret_cast<const sockaddr*>(&n), sizeof n) ? fromWsa("connect") : PHX_OK;
}
PhxResult PHX_CALL socketSend(PhxOsalSocket* s, const void* d, uint64_t size, uint64_t* sent) {
    const int n = send(s->s, static_cast<const char*>(d), int(std::min<uint64_t>(size, 0x7FFFFFFF)), 0);
    if (n == SOCKET_ERROR) return fromWsa("send");
    if (sent) *sent = uint64_t(n);
    return PHX_OK;
}
PhxResult PHX_CALL socketReceive(PhxOsalSocket* s, void* b, uint64_t cap, uint64_t* got) {
    const int n = recv(s->s, static_cast<char*>(b), int(std::min<uint64_t>(cap, 0x7FFFFFFF)), 0);
    if (n == SOCKET_ERROR) return fromWsa("recv");
    if (got) *got = uint64_t(n);
    return n == 0 && cap > 0 ? PHX_E_CLOSED : PHX_OK;
}
PhxResult PHX_CALL socketSendTo(PhxOsalSocket* s, const void* d, uint64_t size, const PhxSocketAddress* to) {
    const sockaddr_in n = toNative(*to);
    return sendto(s->s, static_cast<const char*>(d), int(size), 0, reinterpret_cast<const sockaddr*>(&n), sizeof n) == SOCKET_ERROR ? fromWsa("sendto") : PHX_OK;
}
PhxResult PHX_CALL socketReceiveFrom(PhxOsalSocket* s, void* b, uint64_t cap, uint64_t* got, PhxSocketAddress* from) {
    sockaddr_in a{};
    int n = sizeof a;
    const int r = recvfrom(s->s, static_cast<char*>(b), int(cap), 0, reinterpret_cast<sockaddr*>(&a), &n);
    if (r == SOCKET_ERROR) return fromWsa("recvfrom");
    if (got) *got = uint64_t(r);
    if (from) *from = fromNative(a);
    return PHX_OK;
}

// ---- VirtualMemory (phx/osal/VirtualMemory)
PhxResult PHX_CALL memoryReserve(uint64_t size, void** out) {
    if (!(*out = vm::reserve(SIZE_T(size)))) return fromError(GetLastError(), "VirtualAlloc reserve");
    return PHX_OK;
}
PhxResult PHX_CALL memoryReserveAligned(uint64_t size, uint64_t alignment, void** out) {
    if (!(*out = vm::reserveAligned(SIZE_T(size), SIZE_T(alignment)))) return fromError(GetLastError(), "VirtualAlloc reserve");
    return PHX_OK;
}
PhxResult PHX_CALL memoryCommit(void* a, uint64_t size) { return vm::commit(a, SIZE_T(size)) ? PHX_OK : fromError(GetLastError(), "VirtualAlloc commit"); }
PhxResult PHX_CALL memoryDecommit(void* a, uint64_t size) { return vm::decommit(a, SIZE_T(size)) ? PHX_OK : fromError(GetLastError(), "VirtualFree decommit"); }
PhxResult PHX_CALL memoryPurge(void* a, uint64_t size) { return vm::purge(a, SIZE_T(size)) ? PHX_OK : fromError(GetLastError(), "VirtualAlloc reset"); }
PhxResult PHX_CALL randomBytes(void* out, uint64_t size) { return out && phx::osal::secureRandom(out, std::size_t(size)) ? PHX_OK : PHX_E_IO; }
PhxResult PHX_CALL memoryRelease(void* a, uint64_t size) { return vm::release(a, SIZE_T(size)) ? PHX_OK : fromError(GetLastError(), "VirtualFree release"); }
PhxResult PHX_CALL memoryProtect(void* a, uint64_t size, uint32_t prot) {
    const uint32_t bits = prot == PHX_PROTECT_READ ? 1u : prot == PHX_PROTECT_READ_WRITE ? 3u : prot == PHX_PROTECT_READ_EXECUTE ? 5u : 0u;
    return vm::protect(a, SIZE_T(size), bits) ? PHX_OK : fromError(GetLastError(), "VirtualProtect");
}

// ---- Window
PhxResult fail(PhxResult r, std::string what) {
    tLastError = std::move(what);
    return r;
}
#include "phx/osal/GlfwWindow.inl"

const PhxOsalApi kApi = {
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

} // namespace
} // namespace phx::osal

#ifdef PHX_OSAL_STATIC
PHX_EXTERN_C PhxResult PHX_CALL phxOsalStaticQuery(uint32_t requestedMajor, const PhxOsalApi** out) {
#else
PHX_EXTERN_C PHX_EXPORT PhxResult PHX_CALL phxOsalQuery(uint32_t requestedMajor, const PhxOsalApi** out) {
#endif
    if (!out) return PHX_E_INVALID_ARGUMENT;
    if (requestedMajor != PHX_OSAL_ABI_MAJOR) return PHX_E_VERSION_MISMATCH;
    *out = &phx::osal::kApi;
    return PHX_OK;
}

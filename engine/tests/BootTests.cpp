// The boot protocol end to end (docs/engine-kernel.md 5, 8 "1"): phxboot with the real OSAL and
// kernel runs the test application to exit code 0 (and passes its exit code through); broken or
// missing backends, kernels and applications are refused with the documented exit codes.
//
//   phx_boot_tests <directory of phxboot and the libraries>
#include "phx/abi/Boot.h"

#include <cstdio>
#include <cstdlib>
#include <string>
#if !defined(_WIN32)
#include <sys/wait.h>
#endif

namespace {
std::string dir;
int failures = 0;

int run(const std::string& args) {
#if defined(_WIN32)
    const std::string cmd = "\"" + dir + "\\phxboot.exe\" " + args + " >NUL 2>&1";
    return std::system(cmd.c_str());
#else
    const std::string cmd = "'" + dir + "/phxboot' " + args + " >/dev/null 2>&1";
    const int s = std::system(cmd.c_str());
    return WIFEXITED(s) ? WEXITSTATUS(s) : -1;
#endif
}
void expect(const char* what, const std::string& args, int code) {
    const int got = run(args);
    std::printf("%s %-44s exit %d (expected %d)\n", got == code ? "ok  " : "FAIL", what, got, code);
    if (got != code) ++failures;
}
std::string lib(const char* name) {
#if defined(_WIN32)
    return dir + "\\" + name + ".dll";
#elif defined(__APPLE__)
    return dir + "/lib" + name + ".dylib";
#else
    return dir + "/lib" + name + ".so";
#endif
}
} // namespace

int main(int argc, char** argv) {
    if (argc < 2) return std::puts("usage: phx_boot_tests <runtime directory>"), 2;
    dir = argv[1];
    const std::string app = "--phx-app phx_boot_test_app";
    expect("boots and every OSAL check passes", app, 0);
    expect("the application's exit code comes back", app + " exit7", 7);
    expect("arguments reach the application", app + " boot clock", 0);
    expect("no application", "", PHX_BOOT_EXIT_USAGE);
    expect("missing application", "--phx-app no_such_app", PHX_BOOT_EXIT_APPLICATION);
    expect("application that is not a module", app.substr(0, 10) + lib("phxosal"), PHX_BOOT_EXIT_APPLICATION);
    expect("missing OSAL backend", app + " --phx-osal " + lib("no_such_osal"), PHX_BOOT_EXIT_OSAL);
    expect("OSAL refusing the major version", app + " --phx-osal " + lib("phx_fake_osal_major"), PHX_BOOT_EXIT_OSAL);
    expect("OSAL table shorter than the major's", app + " --phx-osal " + lib("phx_fake_osal_short"), PHX_BOOT_EXIT_OSAL);
    expect("library without phxOsalQuery", app + " --phx-osal " + lib("phx_fake_osal_nosymbol"), PHX_BOOT_EXIT_OSAL);
    expect("missing kernel", app + " --phx-kernel " + lib("no_such_kernel"), PHX_BOOT_EXIT_KERNEL);
    expect("kernel without entry points", app + " --phx-kernel " + lib("phxosal"), PHX_BOOT_EXIT_KERNEL);
    std::printf("boot tests: %d failed\n", failures);
    return failures ? 1 : 0;
}

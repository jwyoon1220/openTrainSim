#include "game/LoadingScreen.hpp"

#include "phx/memory/Heap.h"

#include <GLFW/glfw3.h>
#include <stb_easy_font.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <exception>
#include <thread>

namespace ots {
namespace {
// Resolve GL through GLFW: the rest of the renderer remains Vulkan-only, and no GL SDK or
// platform-specific loader is needed. The temporary context uses the compatibility profile.
struct GL {
    using Enum = unsigned int;
    void (*clearColor)(float, float, float, float) = nullptr;
    void (*clear)(Enum) = nullptr;
    void (*viewport)(int, int, int, int) = nullptr;
    void (*matrixMode)(Enum) = nullptr;
    void (*loadIdentity)() = nullptr;
    void (*ortho)(double, double, double, double, double, double) = nullptr;
    void (*color3f)(float, float, float) = nullptr;
    void (*begin)(Enum) = nullptr;
    void (*vertex2f)(float, float) = nullptr;
    void (*end)() = nullptr;

    bool load() {
#define LOAD(field, name) field = reinterpret_cast<decltype(field)>(glfwGetProcAddress(name)); if (!field) return false
        LOAD(clearColor, "glClearColor"); LOAD(clear, "glClear"); LOAD(viewport, "glViewport");
        LOAD(matrixMode, "glMatrixMode"); LOAD(loadIdentity, "glLoadIdentity"); LOAD(ortho, "glOrtho");
        LOAD(color3f, "glColor3f"); LOAD(begin, "glBegin"); LOAD(vertex2f, "glVertex2f"); LOAD(end, "glEnd");
#undef LOAD
        return true;
    }
    void rect(float x, float y, float w, float h) const {
        begin(7); vertex2f(x, y); vertex2f(x + w, y); vertex2f(x + w, y + h); vertex2f(x, y + h); end();
    }
    void text(float x, float y, char* s) const {
        alignas(float) char vertices[16384];
        const int quads = stb_easy_font_print(x, y, s, nullptr, vertices, sizeof(vertices));
        const float* v = reinterpret_cast<const float*>(vertices);
        begin(7);
        for (int i = 0; i < quads * 4; ++i) vertex2f(v[i * 4], v[i * 4 + 1]);
        end();
    }
};
}

void withLoadingScreen(const std::function<void()>& work) {
    if (!glfwInit()) { work(); return; }
    glfwDefaultWindowHints();
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 2);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 1);
    glfwWindowHint(GLFW_RESIZABLE, GLFW_FALSE);
    GLFWwindow* window = glfwCreateWindow(640, 260, "openTrainSim - Loading", nullptr, nullptr);
    if (!window) { glfwTerminate(); work(); return; }
    glfwMakeContextCurrent(window);
    GL gl;
    if (!gl.load()) { glfwDestroyWindow(window); glfwTerminate(); work(); return; }
    glfwSwapInterval(1);
    std::atomic<bool> done{false};
    std::exception_ptr error;
    std::thread loader([&] {
        try { work(); } catch (...) { error = std::current_exception(); }
        done.store(true, std::memory_order_release);
        glfwPostEmptyEvent();
    });
    const auto start = std::chrono::steady_clock::now();
    while (!done.load(std::memory_order_acquire)) {
        glfwPollEvents();
        // Loading cannot yet be cancelled safely; keep the window open until work has stopped.
        if (glfwWindowShouldClose(window)) glfwSetWindowShouldClose(window, GLFW_FALSE);
        int w = 0, h = 0;
        glfwGetFramebufferSize(window, &w, &h);
        if (w > 0 && h > 0) {
            gl.viewport(0, 0, w, h);
            gl.matrixMode(0x1701); gl.loadIdentity(); gl.ortho(0, 640, 260, 0, -1, 1);
            gl.matrixMode(0x1700); gl.loadIdentity();
            gl.clearColor(0.09f, 0.095f, 0.11f, 1); gl.clear(0x4000);
            gl.color3f(.92f, .92f, .92f);
            char title[] = "openTrainSim  -  EARLY LOADING";
            char stage[] = "Preparing route, terrain and train data...";
            gl.text(30, 30, title); gl.text(30, 74, stage);
            gl.color3f(.24f, .25f, .27f); gl.rect(30, 105, 580, 14);
            const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
            const float phase = float(seconds - 2.0 * int(seconds / 2.0));
            gl.color3f(.43f, .72f, .23f); gl.rect(30 + 470 * (phase < 1 ? phase : 2 - phase), 105, 110, 14);
            PhxHeapStats heap{}; phxHeapStats(&heap);
            char memory[180];
            std::snprintf(memory, sizeof(memory), "PHX heap: %.1f MiB active / %.1f MiB mapped   tracking: %s", double(heap.active) / 1048576.0,
                          double(heap.mapped) / 1048576.0, heap.tracking == 2 ? "full" : heap.tracking == 1 ? "counters" : "off");
            gl.color3f(.75f, .75f, .75f); gl.text(30, 150, memory);
            char elapsed[80]; std::snprintf(elapsed, sizeof(elapsed), "Elapsed: %.0f seconds", seconds); gl.text(30, 177, elapsed);
            glfwSwapBuffers(window);
        }
        glfwWaitEventsTimeout(0.05);
    }
    loader.join();
    glfwDestroyWindow(window);
    glfwTerminate();
    if (error) std::rethrow_exception(error);
}
}

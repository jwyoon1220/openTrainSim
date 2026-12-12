// OSAL windows on GLFW (included by the backends). GLFW is the backend's implementation detail;
// windowNative hands out the GLFWwindow* for graphics (Vulkan surface, input) — usable only by
// code linked against the same GLFW. So a dynamically loaded backend offers windows only when
// GLFW is a shared library (PHX_OSAL_GLFW_SHARED: one GLFW per process); otherwise (a static GLFW
// would be a second copy) it answers PHX_E_UNSUPPORTED and the program creates its window itself.
// The static backend linked into a program (PHX_OSAL_STATIC) always shares the program's GLFW.
// Main thread only, as GLFW.
// (The struct and GLFW's header: GlfwWindowTypes.inl, at global scope before this.)
#if defined(PHX_OSAL_STATIC) || defined(PHX_OSAL_GLFW_SHARED)

namespace {
int gGlfwUsers = 0; // windows alive (glfwTerminate after the last)
}

PhxResult PHX_CALL windowCreate(const PhxWindowDesc* desc, PhxOsalWindow** out) {
    if (!desc || !out || desc->width == 0 || desc->height == 0) return PHX_E_INVALID_ARGUMENT;
    if (gGlfwUsers == 0 && !glfwInit()) return fail(PHX_E_UNSUPPORTED, "glfwInit failed (no display?)");
    glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API); // Vulkan: no GL context
    glfwWindowHint(GLFW_RESIZABLE, GLFW_TRUE);
    const std::string title = desc->title.data ? std::string(desc->title.data, std::size_t(desc->title.length)) : std::string("PHX");
    GLFWwindow* w = glfwCreateWindow(int(desc->width), int(desc->height), title.c_str(), nullptr, nullptr);
    if (!w) {
        if (gGlfwUsers == 0) glfwTerminate();
        return fail(PHX_E_UNSUPPORTED, "glfwCreateWindow failed");
    }
    ++gGlfwUsers;
    *out = new PhxOsalWindow{w};
    return PHX_OK;
}
void PHX_CALL windowDestroy(PhxOsalWindow* w) {
    if (!w) return;
    glfwDestroyWindow(w->window);
    delete w;
    if (--gGlfwUsers == 0) glfwTerminate();
}
PhxResult PHX_CALL windowPumpEvents() {
    if (gGlfwUsers == 0) return PHX_E_UNSUPPORTED;
    glfwPollEvents();
    return PHX_OK;
}
uint32_t PHX_CALL windowShouldClose(PhxOsalWindow* w) { return !w || glfwWindowShouldClose(w->window); }
PhxResult PHX_CALL windowFramebufferSize(PhxOsalWindow* w, uint32_t* width, uint32_t* height) {
    if (!w) return PHX_E_INVALID_ARGUMENT;
    int fw = 0, fh = 0;
    glfwGetFramebufferSize(w->window, &fw, &fh);
    if (width) *width = uint32_t(fw);
    if (height) *height = uint32_t(fh);
    return PHX_OK;
}
PhxResult PHX_CALL windowNative(PhxOsalWindow* w, void** out) {
    if (!w || !out) return PHX_E_INVALID_ARGUMENT;
    *out = w->window;
    return PHX_OK;
}
#else
PhxResult PHX_CALL windowCreate(const PhxWindowDesc*, PhxOsalWindow**) {
    return fail(PHX_E_UNSUPPORTED, "windows: this backend's GLFW would not be the program's (static GLFW)");
}
void PHX_CALL windowDestroy(PhxOsalWindow*) {}
PhxResult PHX_CALL windowPumpEvents() { return PHX_E_UNSUPPORTED; }
uint32_t PHX_CALL windowShouldClose(PhxOsalWindow*) { return 1; }
PhxResult PHX_CALL windowFramebufferSize(PhxOsalWindow*, uint32_t*, uint32_t*) { return PHX_E_UNSUPPORTED; }
PhxResult PHX_CALL windowNative(PhxOsalWindow*, void**) { return PHX_E_UNSUPPORTED; }
#endif

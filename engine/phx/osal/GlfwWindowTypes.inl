// The OSAL window object on GLFW (global scope; GlfwWindow.inl has the functions).
#if defined(PHX_OSAL_STATIC) || defined(PHX_OSAL_GLFW_SHARED)
#ifndef GLFW_INCLUDE_NONE
#define GLFW_INCLUDE_NONE
#endif
#include <GLFW/glfw3.h>

struct PhxOsalWindow {
    GLFWwindow* window;
};
#endif

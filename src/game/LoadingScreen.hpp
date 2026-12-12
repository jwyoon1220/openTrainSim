#pragma once

#include <functional>

namespace ots {
// The window and its event loop stay on the calling (GLFW main) thread. Returns false if the
// window could not be created; work is then run synchronously.
void withLoadingScreen(const std::function<void()>& work);
}

// A unit built as if PHX_PROFILE were OFF: its macros must compile to nothing (ProfilerTests).
#undef PHX_PROFILE_ENABLED
#define PHX_PROFILE_ENABLED 0
#include "phx/profile/Profiler.hpp"

int profilerDisabledTU() {
    PHX_PROFILE_SCOPE("disabled.scope");
    PHX_PROFILE_WAIT("disabled.wait");
    return 42 + int(PHX_PROFILE_NAME("disabled.name")); // (0 when compiled out)
}

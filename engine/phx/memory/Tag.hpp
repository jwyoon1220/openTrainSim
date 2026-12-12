#pragma once
// Allocation tags (the memory debugger, docs/engine-kernel.md "메모리 디버거"): the thread's
// current tag is recorded with every allocation of the general-purpose heap — in its canary, so a
// free on any thread is counted under the tag it was made with. Threads start tagged with their
// role ("thread.render"); scopes narrow it:
//
//     PHX_MEM_TAG("route.load");  // until the end of the enclosing block
//
// The same name gives the same tag (up to 255). phxctl memory tags lists them, profiler counters
// mem.tag.<name> carry their live bytes.
#include "phx/memory/Heap.h"

#include <cstdint>

namespace phx::mem {

inline std::uint32_t tag(const char* name) { return phxHeapTagRegister(name); }

class TagScope {
public:
    explicit TagScope(std::uint32_t tag) : previous_(phxHeapTagSet(tag)) {}
    ~TagScope() { phxHeapTagSet(previous_); }
    TagScope(const TagScope&) = delete;
    TagScope& operator=(const TagScope&) = delete;

private:
    std::uint32_t previous_;
};

} // namespace phx::mem

#define PHX_MEM_TAG_CAT2(a, b) a##b
#define PHX_MEM_TAG_CAT(a, b) PHX_MEM_TAG_CAT2(a, b)
// (the name is registered once per call site)
#define PHX_MEM_TAG(name)                                                                                              \
    static const std::uint32_t PHX_MEM_TAG_CAT(phxMemTagId_, __LINE__) = ::phx::mem::tag(name);                        \
    ::phx::mem::TagScope PHX_MEM_TAG_CAT(phxMemTagScope_, __LINE__)(PHX_MEM_TAG_CAT(phxMemTagId_, __LINE__))

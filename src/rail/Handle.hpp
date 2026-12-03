#pragma once
// Typed runtime handles of the railway model (docs/railway-world-architecture-spec.md §4.3):
// an index into one table of a compiled topology. Handles of different kinds do not mix, and
// 0xFFFFFFFF is the invalid handle, so a table holds at most 0xFFFFFFFE entries.
#include "phx/core/Types.hpp"

#include <compare>
#include <cstddef>

namespace ots::rail {
using phx::u32;
using phx::u8;

template <class Tag>
struct Handle {
    static constexpr u32 kInvalid = 0xFFFFFFFFu;
    u32 v = kInvalid;
    constexpr Handle() = default;
    explicit constexpr Handle(u32 index) : v(index) {}
    [[nodiscard]] constexpr bool valid() const { return v != kInvalid; }
    [[nodiscard]] constexpr u32 index() const { return v; }
    friend constexpr auto operator<=>(Handle, Handle) = default;
};

using NodeHandle = Handle<struct NodeTag>;
using EdgeHandle = Handle<struct EdgeTag>;
using PortHandle = Handle<struct PortTag>;
using SwitchHandle = Handle<struct SwitchTag>;

// Largest number of entries a table may hold (one below the invalid handle).
inline constexpr std::size_t kMaxEntries = std::size_t(Handle<void>::kInvalid) - 1;

} // namespace ots::rail

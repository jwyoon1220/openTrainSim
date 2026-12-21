#pragma once
// ots_check modes for compiled worlds (tools/CheckWorld.cpp).
#include <span>
#include <string_view>

namespace ots::check {
int compileCheck(std::span<const std::string_view> args);
int worldSelftest(std::span<const std::string_view> args);
int worldRoute(std::span<const std::string_view> args);
int worldTraffic(std::span<const std::string_view> args);
int worldSignals(std::span<const std::string_view> args);
} // namespace ots::check

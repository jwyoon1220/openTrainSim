#include "game/Gamepad.hpp"

#include "phx/core/Log.hpp"
#include "util/JSON.hpp"

#include <GLFW/glfw3.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace ots {

namespace {
// Input names of a mapping file (GLFW's standard layout, Xbox names).
constexpr std::array<const char*, Gamepad::kInputs> kInputNames{"a",          "b",           "x",         "y",       "leftBumper", "rightBumper",
                                                                "back",       "start",       "guide",     "leftThumb", "rightThumb", "dpadUp",
                                                                "dpadRight",  "dpadDown",    "dpadLeft",  "leftTrigger", "rightTrigger"};

double shape(double v, double dead) { // dead zone, then rescaled to 0..1, squared for fine aim
    const double a = std::abs(v);
    if (a <= dead) return 0.0;
    const double t = (a - dead) / (1.0 - dead);
    return std::copysign(t * t, v);
}
} // namespace

Gamepad::Gamepad() {
    auto set = [&](int input, Command c, bool repeat = false) { map_[std::size_t(input)] = {c, repeat}; };
    // a driving layout: triggers notch power / brake up (held: on), bumpers notch them back
    set(kRightTrigger, Command::PowerIncrease, true);
    set(GLFW_GAMEPAD_BUTTON_RIGHT_BUMPER, Command::PowerDecrease, true);
    set(kLeftTrigger, Command::BrakeIncrease, true);
    set(GLFW_GAMEPAD_BUTTON_LEFT_BUMPER, Command::BrakeDecrease, true);
    set(GLFW_GAMEPAD_BUTTON_A, Command::HornPrimary);
    set(GLFW_GAMEPAD_BUTTON_B, Command::BrakeEmergency);
    set(GLFW_GAMEPAD_BUTTON_X, Command::DoorsLeft);
    set(GLFW_GAMEPAD_BUTTON_Y, Command::DoorsRight);
    set(GLFW_GAMEPAD_BUTTON_DPAD_UP, Command::ReverserForward);
    set(GLFW_GAMEPAD_BUTTON_DPAD_DOWN, Command::ReverserBackward);
    set(GLFW_GAMEPAD_BUTTON_DPAD_LEFT, Command::SecurityS); // the safety system's acknowledge
    set(GLFW_GAMEPAD_BUTTON_DPAD_RIGHT, Command::SecurityA1);
    set(GLFW_GAMEPAD_BUTTON_BACK, Command::CameraExterior);
    set(GLFW_GAMEPAD_BUTTON_START, Command::MiscPause);
    set(GLFW_GAMEPAD_BUTTON_LEFT_THUMB, Command::CameraInterior);
    set(GLFW_GAMEPAD_BUTTON_RIGHT_THUMB, Command::CameraReset);
    set(GLFW_GAMEPAD_BUTTON_GUIDE, Command::PlayerInteract);
}

// { "deadZone": 0.2, "lookSpeed": 2.5, "repeat": 0.25,
//   "buttons": { "a": "HORN_PRIMARY", "rightTrigger": { "command": "POWER_INCREASE", "repeat": true }, "x": null } }
std::string Gamepad::loadMapping(const std::filesystem::path& file) {
    auto j = JSON::parseFile(file);
    if (!j) return j.error();
    deadZone = std::clamp(j->num("deadZone", deadZone), 0.0, 0.9);
    lookSpeed = j->num("lookSpeed", lookSpeed);
    repeatDelay_ = std::clamp(j->num("repeat", repeatDelay_), 0.05, 2.0);
    for (const auto& [key, v] : (*j)["buttons"].members()) {
        const auto it = std::ranges::find_if(kInputNames, [&](const char* n) { return key == n; });
        if (it == kInputNames.end()) return "unknown input \"" + key + "\"";
        Binding& b = map_[std::size_t(it - kInputNames.begin())];
        if (v.isNull()) {
            b = {};
            continue;
        }
        const std::string name = v.isString() ? v.string() : v.str("command");
        const auto c = commandFromName(name);
        if (!c) return "unknown command \"" + name + "\"";
        b = {*c, v.isObject() ? v.flag("repeat", false) : false};
    }
    return {};
}

const Gamepad::Frame& Gamepad::poll(double dt) {
    frame_.pressed.clear(), frame_.released.clear();
    frame_.look = frame_.move = glm::dvec2(0.0);
    if (pad_ < 0 || !glfwJoystickIsGamepad(pad_)) {
        pad_ = -1;
        for (int j = GLFW_JOYSTICK_1; j <= GLFW_JOYSTICK_LAST; ++j)
            if (glfwJoystickIsGamepad(j)) {
                pad_ = j;
                const char* n = glfwGetGamepadName(j);
                name_ = n ? n : "gamepad";
                phx::log::info("Gamepad: {}", name_);
                break;
            }
    }
    GLFWgamepadstate st{};
    frame_.connected = pad_ >= 0 && glfwGetGamepadState(pad_, &st);
    if (!frame_.connected) {
        for (int i = 0; i < kInputs; ++i) // a pad pulled out: everything let go
            if (down_[std::size_t(i)] && map_[std::size_t(i)].command) frame_.released.push_back(*map_[std::size_t(i)].command);
        down_.fill(false);
        return frame_;
    }
    for (int i = 0; i < kInputs; ++i) {
        const bool now = i < kButtons ? st.buttons[i] == GLFW_PRESS
                                      : st.axes[i == kLeftTrigger ? GLFW_GAMEPAD_AXIS_LEFT_TRIGGER : GLFW_GAMEPAD_AXIS_RIGHT_TRIGGER] > 0.0f; // −1 rest, 1 full
        const Binding& b = map_[std::size_t(i)];
        bool& was = down_[std::size_t(i)];
        double& at = repeatAt_[std::size_t(i)];
        if (b.command) {
            if (now && !was) frame_.pressed.push_back(*b.command), at = repeatDelay_ * 2.0; // first repeat a little later
            else if (now && b.repeat && (at -= dt) <= 0.0) frame_.pressed.push_back(*b.command), at = repeatDelay_;
            else if (!now && was) frame_.released.push_back(*b.command);
        }
        was = now;
    }
    frame_.look = {shape(st.axes[GLFW_GAMEPAD_AXIS_RIGHT_X], deadZone), -shape(st.axes[GLFW_GAMEPAD_AXIS_RIGHT_Y], deadZone)};
    frame_.move = {shape(st.axes[GLFW_GAMEPAD_AXIS_LEFT_X], deadZone), -shape(st.axes[GLFW_GAMEPAD_AXIS_LEFT_Y], deadZone)};
    return frame_;
}

bool Gamepad::held(Command c) const {
    for (int i = 0; i < kInputs; ++i)
        if (down_[std::size_t(i)] && map_[std::size_t(i)].command == c) return true;
    return false;
}

} // namespace ots

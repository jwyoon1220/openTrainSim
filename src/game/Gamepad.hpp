#pragma once
// Gamepads (docs/architecture.md "입력"): GLFW's standard mapping (SDL's controller database, so
// Xbox / PlayStation / Switch pads read the same). Buttons and triggers give the same commands
// as keys (openBVE names, so a mapping file reads like controls.cfg); the right stick looks
// around, the left one walks / moves the free camera. The mapping: built-in defaults, else
// <config dir>/gamepad.json or [input] gamepad = <file>.
#include "bve/Controls.hpp"

#include <glm/vec2.hpp>

#include <array>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace ots {

class Gamepad {
public:
    // Inputs: the 15 GLFW buttons, then the two triggers as buttons.
    static constexpr int kButtons = 15, kLeftTrigger = 15, kRightTrigger = 16, kInputs = 17;

    Gamepad();
    // Reads a mapping file over the defaults; an error message, or empty.
    std::string loadMapping(const std::filesystem::path& file);

    struct Frame {
        std::vector<Command> pressed, released; // this frame (with auto repeat for repeating inputs)
        glm::dvec2 look{0.0}, move{0.0};        // sticks, dead zone removed (−1..1; move.y forward)
        bool connected = false;
    };
    // Polls the first connected pad. `dt`: real seconds since the last poll (auto repeat).
    const Frame& poll(double dt);
    [[nodiscard]] const std::string& name() const { return name_; }
    // Is an input bound to `c` held now (horns)?
    [[nodiscard]] bool held(Command c) const;

    double deadZone = 0.2;
    double lookSpeed = 2.5; // rad/s at full deflection

private:
    struct Binding {
        std::optional<Command> command;
        bool repeat = false; // held: the command again every repeatDelay
    };
    std::array<Binding, kInputs> map_{};
    std::array<bool, kInputs> down_{};
    std::array<double, kInputs> repeatAt_{};
    double repeatDelay_ = 0.25;
    int pad_ = -1;
    std::string name_;
    Frame frame_;
};

} // namespace ots

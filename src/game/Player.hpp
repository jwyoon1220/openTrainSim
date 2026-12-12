#pragma once
// The player, separate from the train: in a train (driving it), on foot beside the line, in
// the CTC control room, or flying free over the railway (a spectator: no train of their own). A driver walks to the cab and boards with E; on openBVE routes (no
// track network to stand beside) the player stays the train's driver as openBVE has it.
#include "game/Camera.hpp"

#include <string>

namespace ots {

namespace ctc {
class ControlCenter;
}

enum class Place { Train, Foot, ControlRoom, Fly };

// A body walking somewhere: eye position (world, or centre coordinates in the control room)
// and where it looks.
struct Body {
    glm::dvec3 eye{0.0};
    double yaw = 0.0, pitch = 0.0;
    double trackGuess = 0.0; // nearest track position (streaming, ground height)
};

struct PlayerRules {
    bool walkable = false;   // native route: the player may leave the train
    bool dispatcher = false; // this player is the dispatcher (no train of their own)
    bool online = false;     // multiplayer: the control room only for the dispatcher
};

class Player {
public:
    Player(const Simulation& sim, const ctc::ControlCenter* centre, PlayerRules rules) : sim_(sim), centre_(centre), rules_(rules) {}

    [[nodiscard]] Place place() const { return place_; }
    [[nodiscard]] bool inTrain() const { return place_ == Place::Train; }
    [[nodiscard]] const PlayerRules& rules() const { return rules_; }

    // What E does from here, and the prompt for it (empty: nothing).
    enum class Interaction { None, Board, Alight, EnterCentre, LeaveCentre, BackToCab };
    [[nodiscard]] Interaction interaction() const;
    [[nodiscard]] std::string prompt() const;
    // Does it; returns a message for the HUD (empty: none).
    std::string interact();
    // F7: straight into the control room and back (single player).
    std::string toggleControlRoom();

    void standBesideTrain();      // on foot next to the cab (the platform side of the next stop)
    void enterControlRoom();      // at the entrance of the control room
    // Flying free from this eye and heading (a spectator's camera: WASD along the look, the move
    // up / down keys straight up and down, Shift fast; never below the ground).
    void fly(const glm::dvec3& eye, double yaw, double pitch);
    // Looking around / walking with the current input (not in a train).
    void steer(const LookInput& in, bool run, double dt);
    [[nodiscard]] CameraState pose(double fovDeg) const;
    [[nodiscard]] const Body& controlRoomBody() const { return room_; }
    Body& controlRoomBody() { return room_; }

private:
    [[nodiscard]] double groundAt(const glm::dvec3& p);
    [[nodiscard]] glm::dvec3 centreDoor() const; // outside the control centre's entrance (world)
    const Simulation& sim_;
    const ctc::ControlCenter* centre_;
    PlayerRules rules_;
    Place place_ = Place::Train;
    Place beforeCentre_ = Place::Train;
    Body foot_, room_;
    bool roomEntered_ = false;
};

} // namespace ots

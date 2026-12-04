#pragma once
// The acoustic space along a route (docs/architecture.md "사운드"): which reverb the listener
// hears at a track position. Tunnels are the blocks with tunnel objects (a file name with
// "tunnel" / "터널", the terrain's generated linings too), stations the platform lengths around
// their stop points; the rest is open air.
#include "phx/audio/AudioSystem.hpp"

#include <vector>

namespace ots {

struct Route;
class ObjectLibrary;

class AcousticMap {
public:
    AcousticMap() = default;
    AcousticMap(const Route& route, const ObjectLibrary& lib);
    [[nodiscard]] phx::AcousticSpace at(double trackPos) const;
    [[nodiscard]] bool empty() const { return blocks_.empty(); }

private:
    std::vector<phx::AcousticSpace> blocks_;
    double blockLength_ = 25.0;
};

} // namespace ots

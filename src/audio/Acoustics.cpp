#include "audio/Acoustics.hpp"

#include "bve/ObjectLibrary.hpp"
#include "bve/Route.hpp"
#include "phx/core/Log.hpp"

#include <algorithm>
#include <cmath>

namespace ots {

namespace {
bool tunnelObject(const ObjectRecord& r) {
    const std::string p = r.path.generic_string();
    std::string lower(p.size(), ' ');
    std::ranges::transform(p, lower.begin(), [](char c) { return char(std::tolower(static_cast<unsigned char>(c))); });
    return lower.find("tunnel") != std::string::npos || p.find("터널") != std::string::npos;
}
} // namespace

AcousticMap::AcousticMap(const Route& route, const ObjectLibrary& lib) : blockLength_(route.blockLength) {
    blocks_.assign(route.blocks.size(), phx::AcousticSpace::Open);
    // stations first: a tunnel station is a tunnel
    for (const Station& s : route.stations) {
        if (s.line != 0) continue;
        double lo = s.trackPos, hi = s.trackPos;
        for (const StopPoint& p : s.stops) lo = std::min(lo, p.trackPos), hi = std::max(hi, p.trackPos);
        const int b0 = std::max(0, int(std::floor((lo - 250.0) / blockLength_))), b1 = std::min(int(blocks_.size()) - 1, int(std::floor((hi + 50.0) / blockLength_)));
        for (int b = b0; b <= b1; ++b) blocks_[std::size_t(b)] = phx::AcousticSpace::Station;
    }
    for (std::size_t b = 0; b < route.blocks.size(); ++b) {
        const RouteBlock& blk = route.blocks[b];
        for (u32 i = 0; i < blk.placementCount; ++i)
            if (tunnelObject(lib[route.placements[blk.firstPlacement + i].object])) {
                blocks_[b] = phx::AcousticSpace::Tunnel;
                break;
            }
    }
    const auto km = [&](phx::AcousticSpace s) { return double(std::ranges::count(blocks_, s)) * blockLength_ / 1000.0; };
    phx::log::info("sound: acoustics {:.1f} km tunnel, {:.1f} km station", km(phx::AcousticSpace::Tunnel), km(phx::AcousticSpace::Station));
}

phx::AcousticSpace AcousticMap::at(double trackPos) const {
    if (blocks_.empty() || trackPos < 0.0) return phx::AcousticSpace::Open;
    const auto b = std::size_t(trackPos / blockLength_);
    return b < blocks_.size() ? blocks_[b] : phx::AcousticSpace::Open;
}

} // namespace ots

#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iterator>
#include <map>
#include <utility>
#include <vector>

namespace ots::terrain {

// A circle intersects one contiguous run of squares in each column. Merge
// adjacent runs immediately, including when a line loops back on itself.
class TileCoverage {
    using Coord = std::int64_t;
    using Runs = std::map<Coord, Coord>; // inclusive first and last row
    std::map<Coord, Runs> columns_;

public:
    void add(double px, double pz, double size, double width) {
        const Coord cx = Coord(std::floor(px / size)), cz = Coord(std::floor(pz / size));
        const Coord r = Coord(std::ceil(width / size)) + 1;
        const auto gap = [size](Coord cell, double p) {
            const double lo = double(cell) * size;
            return std::max({lo - p, p - (lo + size), 0.0});
        };
        for (Coord x = cx - r; x <= cx + r; ++x) {
            const double dx = gap(x, px);
            const auto inside = [&](Coord z) {
                const double dz = gap(z, pz);
                return dx * dx + dz * dz < width * width;
            };
            if (!inside(cz)) continue;
            Coord first = cz - r, last = cz + r;
            while (first < cz && !inside(first)) ++first;
            while (last > cz && !inside(last)) --last;

            Runs& runs = columns_[x];
            auto it = runs.upper_bound(first);
            if (it != runs.begin() && std::prev(it)->second >= first - 1) {
                --it;
                if (it->second >= last) continue;
                first = it->first;
            }
            while (it != runs.end() && it->first <= last + 1) {
                last = std::max(last, it->second);
                it = runs.erase(it);
            }
            runs.emplace_hint(it, first, last);
        }
    }

    [[nodiscard]] std::vector<std::pair<Coord, Coord>> tiles() const {
        std::size_t total = 0;
        for (const auto& column : columns_)
            for (auto [first, last] : column.second) total += std::size_t(last - first + 1);
        std::vector<std::pair<Coord, Coord>> out;
        out.reserve(total);
        for (const auto& [x, runs] : columns_)
            for (auto [first, last] : runs)
                for (Coord z = first; z <= last; ++z) out.emplace_back(x, z);
        return out;
    }
};

} // namespace ots::terrain

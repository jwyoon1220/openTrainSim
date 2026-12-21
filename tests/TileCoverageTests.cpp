#include "terrain/TileCoverage.hpp"

#include <cstdio>
#include <random>
#include <set>

int main() {
    using Coord = std::int64_t;
    std::mt19937 rng(20261221);
    for (const double size : {7.5, 32.0, 256.0}) {
        ots::terrain::TileCoverage coverage;
        std::set<std::pair<Coord, Coord>> expected;
        std::size_t hits = 0;
        for (int i = 0; i < 1000; ++i) {
            const double px = (int(rng() % 1001) - 500) * size * 0.25;
            const double pz = (int(rng() % 1001) - 500) * size * 0.25;
            const double width = (1 + rng() % 64) * size * 0.25;
            coverage.add(px, pz, size, width);
            coverage.add(px, pz, size, width);
            const Coord cx = Coord(std::floor(px / size)), cz = Coord(std::floor(pz / size));
            const Coord r = Coord(std::ceil(width / size)) + 1;
            for (Coord x = cx - r; x <= cx + r; ++x)
                for (Coord z = cz - r; z <= cz + r; ++z) {
                    const double dx = std::max({x * size - px, px - (x * size + size), 0.0});
                    const double dz = std::max({z * size - pz, pz - (z * size + size), 0.0});
                    if (dx * dx + dz * dz < width * width) {
                        expected.emplace(x, z);
                        ++hits;
                    }
                }
        }
        const auto tiles = coverage.tiles();
        if (!std::ranges::equal(tiles, expected)) return 1;
        std::printf("tile %.1f: %zu hits, %zu unique\n", size, hits * 2, tiles.size());
    }
}

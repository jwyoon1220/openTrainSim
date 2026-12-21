#pragma once
// Photographic textures and recorded sounds downloaded by tools/FetchAssets.sh into data/assets/
// (docs/architecture.md "외부 에셋"; not part of the repository). Procedural meshes use them when
// they are there and fall back to their own generated textures and synthesised sounds when not.
//
//   data/assets/textures/<id>/<id>_1K-JPG_{Color,NormalGL,Roughness,AmbientOcclusion}.jpg
//       (ambientCG sets). The ORM texture the renderer wants (R occlusion, G roughness, B metallic)
//       is composed once into the user cache.
//   data/assets/sounds/<name>.wav
//
// data/assets is looked for next to the working directory and the executable (as data/sky);
// OTS_NO_EXTERNAL_ASSETS=1 ignores it (tools/visual-regression.sh).
// Thread-safe: meshes are built on loader threads.
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ots::assets {

struct TextureSet {
    std::string albedo, normal, orm; // absolute paths; normal / orm may be empty
    double tile = 1.0;               // metres one repeat of the texture covers
};

// The downloaded set `id` (e.g. "Rocks006"), laid `tile` m per repeat, its roughness raised to
// `roughMin` … 1; null if it is not there.
const TextureSet* texture(std::string_view id, double tile, double roughMin = 0.0);

// The game's own screen-door sounds (a world's operator may name its own: world.json "operator"):
// the downloaded door motor recording if there is one, else a synthesised one written once into
// the user cache. `which`: "psd-open", "psd-close", "psd-chime" (the closing warning, always
// synthesised: a recorded chime is an operator's).
std::filesystem::path sound(std::string_view which);
// The ambience recordings of a category, data/assets/sounds/ambience/<category>/*.wav, sorted
// (empty without them: the ambience is then synthesised; docs/ambience.md).
[[nodiscard]] std::vector<std::filesystem::path> ambienceClips(std::string_view category);

} // namespace ots::assets

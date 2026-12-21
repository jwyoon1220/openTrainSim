#pragma once
// What the renderer is asked to do and what it reports (docs/architecture.md "렌더러 구조"):
// settings, the camera of a frame, statistics. Plain types shared by the renderer's modules and
// the game (render/Renderer.hpp includes this).
#include "render/MeshCache.hpp"
#include "render/TextureCache.hpp"
#include "sky/Atmosphere.hpp"
#include "util/ThreadPool.hpp"

#include <array>
#include <optional>
#include <string>
#include <string_view>

namespace ots {

// Anti-aliasing / upscaling choice of the settings window.
enum class AAMode : u8 {
    Off, Msaa2, Msaa4, Msaa8, Fxaa, Taa, Ssaa,
    FsrQuality, FsrBalanced, FsrPerformance, FsrUltra,
    Dlaa, DlssQuality, DlssBalanced, DlssPerformance, DlssUltra,
    Count
};
std::string_view aaModeName(AAMode m);
std::string_view aaModeKey(AAMode m); // config value
std::optional<AAMode> parseAaMode(std::string_view s);
inline bool isDlssMode(AAMode m) { return m >= AAMode::Dlaa; }

// Physical sky replacing openBVE's background images: sun / moon from the date, time and
// place, atmospheric scattering, star maps.
struct SkySettings {
    bool enabled = true;
    CivilDate date;            // the simulation's date
    SkyPlace place;
    std::string starMap;       // NASA SVS Deep Star Maps 2020 (EXR, J2000 equatorial)
    std::string milkyWayMap;   // ESA Gaia EDR3 colour map (PNG, galactic)
    u32 starMapSize = 8192;    // texels (width)
    f32 starMapHdrScale = 1.0f; // the 2020 maps are clipped at 1
    f32 stars = 1.0f;          // brightness multipliers (0 = off)
    f32 milkyWay = 1.0f;
};

// The weather the renderer shows (docs/architecture.md "날씨"): all 0..1 except fog.
struct Weather {
    f32 cloudCover = 0.0f; // clear … overcast (sky, clouds, the sun's light and shadows)
    f32 rain = 0.0f;       // drops falling; wet surfaces follow it (wetness)
    f32 snow = 0.0f;       // flakes falling and lying on what faces up
    f32 fog = 0.0f;        // 0 none … 1 thick (visibility ≈ 150 m)
    f32 wind = 8.0f;           // m/s at the clouds' height (they drift with it)
    f32 windDirection = 250.0f; // degrees, where it blows from (in the route's plane: 0 = from +z)
    // A named preset: clear, fair, cloudy, overcast, rain, storm, snow, fog. False: unknown.
    static bool preset(std::string_view name, Weather& out);
};

struct RenderSettings {
    AAMode aa = AAMode::Msaa4;
    u32 frameGen = 0;         // generated frames per rendered frame (DLSS-G), 0 = off
    bool vsync = true;
    bool validation = false;
    f32 viewDistance = 32000.0f;
    // Far view (LOD, docs/architecture.md "먼 거리"): static objects smaller on screen than this
    // radius (px) are not drawn; animated objects and signal heads only within detailDistance (m).
    f32 lodMinPixels = 0.6f;
    f32 detailDistance = 3000.0f;
    // The Earth's curvature (with standard refraction): far geometry sinks below the camera's
    // horizontal plane by d² (1 − 0.13) / 2R, 7 m at 10 km. Off: a flat world.
    bool earthCurvature = true;
    u32 uploadMBPerFrame = 48;
    f32 streamBudgetMs = 2.0f; // CPU time a frame spends making uploaded images and meshes resident (0: no limit)
    TextureSettings textures;
    GeometrySettings geometry;
    // sun shadows (cascaded shadow maps)
    bool shadows = true;
    u32 shadowResolution = 2048; // per cascade (4 cascades in a 2×2 atlas)
    f32 shadowDistance = 250.0f; // m
    f32 shadowStrength = 1.0f;   // 0..1
    bool cabSunlight = true;     // the hidden driver car body shades the cab (light through the windows)
    // screen-space ambient occlusion
    bool ssao = true;
    f32 ssaoRadius = 1.2f;   // m
    f32 ssaoStrength = 1.0f;
    // global illumination (render/GlobalIllumination: probe volumes traced with hardware ray
    // queries; without them the sky's light alone), shadows of lamps (headlights) by ray queries,
    // the eye's adaptation to the scene (render/Exposure)
    bool gi = true;
    bool lampShadows = true;
    bool autoExposure = true;
    // lighting and output grade (0 = off)
    f32 hemisphere = 1.0f;   // sky / ground ambient
    f32 specular = 0.15f;    // sun highlight
    f32 bloom = 0.6f;
    f32 saturation = 1.1f;   // 1 = unchanged
    f32 contrast = 0.2f;     // S-curve amount
    f32 vignette = 0.12f;
    f32 exposure = 1.0f;     // × the sky's own exposure (scene → display), 1 = as the eye adapts
    Weather weather;
    bool shaderReload = false; // pipelines made again when a .spv changes (development)
    SkySettings sky;
};

struct CameraState {
    glm::dvec3 position{0.0};
    glm::dvec3 X{1, 0, 0}, Y{0, 1, 0}, Z{0, 0, 1}; // right, up, forward
    f32 fovY = 0.87f;                              // radians
    double trackPosition = 0.0;                    // for streaming
    bool interior = true;                          // draw the cab, hide the driver car exterior
};

struct RenderStats {
    u32 drawCalls = 0, instances = 0, placementsVisible = 0, animatedEvaluated = 0;
    f32 cpuMs = 0.0f;
    std::size_t textureBytes = 0, textureRawBytes = 0, textureCount = 0, texturesPending = 0, texturesPartial = 0, textureUpgrades = 0;
    std::size_t vertexBytes = 0, indexBytes = 0, vertexCapacity = 0, indexCapacity = 0;
    std::size_t meshesResident = 0, meshesPending = 0;
    std::size_t vramUsage = 0, vramBudget = 0;
    std::array<f32, 8> gpuMs{}; // smoothed per pass, see kGpuPassNames
    bool gpuTimed = false;      // timestamps supported and read back
    ThreadPool::Load jobs;      // streaming workers
    u32 presentedPerFrame = 1;  // 1 + DLSS-G generated frames
    // ray tracing and GI (0 without ray queries)
    bool rayQuery = false, gi = false;
    u32 rayObjects = 0, rayPending = 0;
    std::size_t blasBytes = 0;
    f32 adaptation = 1.0f, sceneLuminance = 0.0f; // the eye's adaptation (render/Exposure)
};

inline constexpr std::array<std::string_view, 8> kGpuPassNames{"gi", "shadow", "scene", "ssao", "aa", "post", "ui", "present"};

} // namespace ots

#include "render/FrameLighting.hpp"

#include "phx/core/Log.hpp"
#include "util/Platform.hpp"
#include "util/Paths.hpp"
#include "phx/core/PNG.hpp"
#include "render/LightList.hpp"
#include "render/RenderTargets.hpp"
#include "render/SkyEnvironment.hpp"
#include "sim/World.hpp"
#include "world/WorldScene.hpp"

#include <cmath>
#include <cstdlib>

namespace ots {

namespace {
constexpr f32 kPi = 3.14159265f;

// The clouds' noise (shaders/Clouds.glsl): 256² texels, every channel tileable. R and B: heaps
// (fbm of periodic value noise, billowed: rounder tops); G: fine detail; A: the coverage map.
std::filesystem::path cloudNoiseFile() {
    const std::filesystem::path file = userCacheDir() / "clouds" / "v1" / "noise.png";
    if (fileExists(file)) return file;
    constexpr int n = 256;
    auto hash = [](int x, int y, int seed) {
        u32 h = u32(x) * 374761393u + u32(y) * 668265263u + u32(seed) * 2246822519u;
        h = (h ^ (h >> 13)) * 1274126177u;
        return f32((h ^ (h >> 16)) & 0xFFFFFF) / f32(0xFFFFFF);
    };
    auto value = [&](f32 x, f32 y, int period, int seed) { // periodic over `period` cells
        const int x0 = int(std::floor(x)), y0 = int(std::floor(y));
        f32 fx = x - f32(x0), fy = y - f32(y0);
        fx = fx * fx * (3.0f - 2.0f * fx), fy = fy * fy * (3.0f - 2.0f * fy);
        auto h = [&](int i, int j) { return hash(((i % period) + period) % period, ((j % period) + period) % period, seed); };
        return glm::mix(glm::mix(h(x0, y0), h(x0 + 1, y0), fx), glm::mix(h(x0, y0 + 1), h(x0 + 1, y0 + 1), fx), fy);
    };
    auto fbm = [&](int x, int y, int cells, int octaves, int seed, bool billow) {
        f32 sum = 0.0f, amp = 0.5f, norm = 0.0f;
        for (int o = 0; o < octaves; ++o, cells *= 2, amp *= 0.5f) {
            f32 v = value(f32(x) * f32(cells) / n, f32(y) * f32(cells) / n, cells, seed + o);
            if (billow) v = 1.0f - std::abs(2.0f * v - 1.0f);
            sum += amp * v, norm += amp;
        }
        return sum / norm;
    };
    std::vector<u8> px(std::size_t(n) * n * 4);
    for (int y = 0; y < n; ++y)
        for (int x = 0; x < n; ++x) {
            u8* p = &px[(std::size_t(y) * n + std::size_t(x)) * 4];
            auto b = [](f32 v) { return u8(std::clamp(v * 255.0f + 0.5f, 0.0f, 255.0f)); };
            p[0] = b(0.55f * fbm(x, y, 4, 5, 11, false) + 0.45f * fbm(x, y, 8, 4, 31, true));
            p[1] = b(fbm(x, y, 16, 4, 53, true));
            p[2] = b(0.5f * fbm(x, y, 4, 5, 71, false) + 0.5f * fbm(x, y, 8, 4, 97, true));
            p[3] = b(fbm(x, y, 2, 3, 131, false));
        }
    std::error_code ec;
    std::filesystem::create_directories(file.parent_path(), ec);
    if (!phx::writePngRgba(pathString(file), n, n, px.data())) log::warn("Clouds: cannot write {}", pathString(file));
    return file;
}
// The clouds' 3D noise (shaders/Clouds.glsl cloudVol): 64³ voxels, tileable on every axis, as an
// atlas of 8 × 8 slices of 66² (a texel of the opposite side around each, so the bilinear lookup
// wraps). R: Perlin-Worley (the heaps' billowed body), G, B, A: Worley at 2×, 4×, 8× that
// frequency (inverted: 1 at the cells' centres), what erodes their edges into cauliflower.
std::filesystem::path cloudVolumeFile() {
    const std::filesystem::path file = userCacheDir() / "clouds" / "v1" / "volume.png";
    if (fileExists(file)) return file;
    constexpr int n = 64, tile = n + 2, atlas = tile * 8;
    auto hash3 = [](int x, int y, int z, int seed) {
        u32 h = u32(x) * 374761393u + u32(y) * 668265263u + u32(z) * 1274126177u + u32(seed) * 2246822519u;
        h = (h ^ (h >> 13)) * 1274126177u;
        h ^= h >> 16;
        return h;
    };
    auto unit = [](u32 h) { return f32(h & 0xFFFFFF) / f32(0xFFFFFF); };
    auto wrap = [](int i, int p) { return ((i % p) + p) % p; };
    // gradient noise, periodic over `p` cells
    auto perlin = [&](glm::vec3 q, int p, int seed) {
        const glm::ivec3 c(glm::floor(q));
        const glm::vec3 f = q - glm::vec3(c), u = f * f * f * (f * (f * 6.0f - 15.0f) + 10.0f);
        auto grad = [&](int i, int j, int k, glm::vec3 d) {
            const u32 h = hash3(wrap(c.x + i, p), wrap(c.y + j, p), wrap(c.z + k, p), seed);
            const f32 th = unit(h) * 6.2831853f, z = unit(h >> 8 ^ h * 2654435761u) * 2.0f - 1.0f, r = std::sqrt(std::max(0.0f, 1.0f - z * z));
            return glm::dot(glm::vec3(r * std::cos(th), r * std::sin(th), z), d);
        };
        f32 v[2][2][2];
        for (int i = 0; i < 2; ++i)
            for (int j = 0; j < 2; ++j)
                for (int k = 0; k < 2; ++k) v[i][j][k] = grad(i, j, k, f - glm::vec3(i, j, k));
        const f32 x00 = glm::mix(v[0][0][0], v[1][0][0], u.x), x10 = glm::mix(v[0][1][0], v[1][1][0], u.x);
        const f32 x01 = glm::mix(v[0][0][1], v[1][0][1], u.x), x11 = glm::mix(v[0][1][1], v[1][1][1], u.x);
        return glm::mix(glm::mix(x00, x10, u.y), glm::mix(x01, x11, u.y), u.z); // about −0.9 … 0.9
    };
    // 1 − distance to the nearest feature point (one per cell), periodic over `p` cells
    auto worley = [&](glm::vec3 q, int p, int seed) {
        const glm::ivec3 c(glm::floor(q));
        f32 best = 9.0f;
        for (int i = -1; i <= 1; ++i)
            for (int j = -1; j <= 1; ++j)
                for (int k = -1; k <= 1; ++k) {
                    const glm::ivec3 cc = c + glm::ivec3(i, j, k);
                    const u32 h = hash3(wrap(cc.x, p), wrap(cc.y, p), wrap(cc.z, p), seed);
                    const glm::vec3 fp = glm::vec3(cc) + glm::vec3(unit(h), unit(h * 747796405u + 1u), unit(h * 2891336453u + 7u));
                    best = std::min(best, glm::length(fp - q));
                }
        return std::clamp(1.0f - best, 0.0f, 1.0f);
    };
    auto worleyFbm = [&](glm::vec3 t, int f, int seed) {
        return worley(t * f32(f), f, seed) * 0.625f + worley(t * f32(2 * f), 2 * f, seed + 1) * 0.25f + worley(t * f32(4 * f), 4 * f, seed + 2) * 0.125f;
    };
    auto remap = [](f32 v, f32 a, f32 b, f32 c, f32 d) { return c + (v - a) / (b - a) * (d - c); };
    std::vector<u8> vox(std::size_t(n) * n * n * 4);
    auto b8 = [](f32 v) { return u8(std::clamp(v * 255.0f + 0.5f, 0.0f, 255.0f)); };
    for (int z = 0; z < n; ++z)
        for (int y = 0; y < n; ++y)
            for (int x = 0; x < n; ++x) {
                const glm::vec3 t = (glm::vec3(x, y, z) + 0.5f) / f32(n); // 0..1: one period
                f32 pf = 0.0f, amp = 1.0f, norm = 0.0f;
                for (int o = 0, f = 4; o < 4; ++o, f *= 2, amp *= 0.5f) pf += amp * perlin(t * f32(f), f, 11 + o), norm += amp;
                pf = std::clamp(pf / norm * 0.9f + 0.5f, 0.0f, 1.0f);
                const f32 w = worleyFbm(t, 4, 41);
                const f32 pw = std::clamp(remap(pf, w - 1.0f, 1.0f, 0.0f, 1.0f), 0.0f, 1.0f); // Perlin-Worley
                u8* p = &vox[((std::size_t(z) * n + std::size_t(y)) * n + std::size_t(x)) * 4];
                p[0] = b8(pw), p[1] = b8(worleyFbm(t, 8, 61)), p[2] = b8(worleyFbm(t, 16, 71)), p[3] = b8(worleyFbm(t, 32, 81));
            }
    std::vector<u8> px(std::size_t(atlas) * atlas * 4);
    for (int z = 0; z < n; ++z)
        for (int j = 0; j < tile; ++j)
            for (int i = 0; i < tile; ++i) {
                const int x = wrap(i - 1, n), y = wrap(j - 1, n);
                const u8* s = &vox[((std::size_t(z) * n + std::size_t(y)) * n + std::size_t(x)) * 4];
                u8* d = &px[((std::size_t((z / 8) * tile + j)) * atlas + std::size_t((z % 8) * tile + i)) * 4];
                std::copy(s, s + 4, d);
            }
    std::error_code ec;
    std::filesystem::create_directories(file.parent_path(), ec);
    if (!phx::writePngRgba(pathString(file), atlas, atlas, px.data())) log::warn("Clouds: cannot write {}", pathString(file));
    return file;
}
glm::vec3 unpackRgb(u32 c) { return glm::vec3(f32(c & 0xFF), f32((c >> 8) & 0xFF), f32((c >> 16) & 0xFF)) / 255.0f; }
} // namespace

bool Weather::preset(std::string_view name, Weather& w) {
    w = {};
    if (name == "clear") return true;
    if (name == "fair") return w.cloudCover = 0.35f, true; // fair-weather cumulus
    if (name == "cloudy") return w.cloudCover = 0.5f, true;
    if (name == "overcast") return w.cloudCover = 1.0f, true;
    if (name == "rain") return w.cloudCover = 1.0f, w.rain = 0.6f, w.fog = 0.15f, true;
    if (name == "storm") return w.cloudCover = 1.0f, w.rain = 1.0f, w.fog = 0.35f, w.wind = 20.0f, true;
    if (name == "snow") return w.cloudCover = 0.9f, w.snow = 0.7f, w.fog = 0.2f, true;
    if (name == "fog") return w.cloudCover = 0.7f, w.fog = 1.0f, true;
    return false;
}

void FrameLighting::update(const Simulation& sim, const FrameView& view, const RenderSettings& settings, RenderTargets& targets) {
    // the physical sky: sun / moon and the light they give (the sky itself is evaluated per pixel)
    physical_ = settings.sky.enabled;
    if (physical_ && std::abs(sim.time - skyTime_) > 2.0) {
        skyTime_ = sim.time;
        skyPos_ = skyPositions(settings.sky.date, sim.time, settings.sky.place);
        skyLight_ = skyLighting(skyPos_, sim.route.ambient, sim.route.diffuse);
    }
    clear_ = unpackRgb(sim.route.fogAt(view.trackPosition).color);

    // the sun's shadow cascades (before gathering: they decide which objects cast)
    cascadeCount_ = 0;
    const glm::vec3 routeLight = glm::length(sim.route.lightDirection) > 0.0f ? glm::normalize(sim.route.lightDirection) : glm::vec3(0, 1, 0);
    const glm::vec3 toLight = physical_ ? skyLight_.lightDirection : routeLight;
    if (settings.shadows && toLight.y > 0.02f) {
        targets.ensureShadowAtlas(settings.shadowResolution);
        ShadowCascadeInput in;
        in.camera = view.camera;
        in.forward = glm::vec3(view.Z);
        in.fovY = view.fovY;
        in.aspect = view.aspect;
        in.nearPlane = kNearPlane;
        in.distance = std::min(settings.shadowDistance, settings.viewDistance);
        in.toLight = toLight;
        in.resolution = targets.shadowAtlasSize() / 2;
        computeShadowCascades(in, cascades_);
        cascadeCount_ = kCascades;
    }
}

GPUFrame FrameLighting::constants(const Simulation& sim, const FrameView& view, const RenderSettings& settings, const RenderTargets& targets, u32 slot,
                                  double frameSeconds) {
    const Route& route = sim.route;
    const RenderPath& path = targets.path();
    GPUFrame fr{};
    // the camera
    fr.viewProj = view.viewProjJ;
    fr.viewProjNoJitter = view.viewProj;
    fr.prevViewProj = view.prev.valid ? view.prev.viewProj : view.viewProj;
    fr.cameraMotion = glm::vec4(glm::vec3(view.cameraMotion()), 0.0f);
    fr.lighting = glm::vec4(settings.hemisphere, settings.specular, view.curvature, 0.0f);

    // the light: the physical sky's, or the route's
    fr.lightDir = glm::vec4(physical_ ? skyLight_.lightDirection : route.lightDirection, 0.0f);
    fr.ambient = glm::vec4(physical_ ? skyLight_.ambient : route.ambient, 1.0f);
    fr.diffuse = glm::vec4(physical_ ? skyLight_.diffuse : route.diffuse, 1.0f);
    const Fog fog = route.fogAt(view.trackPosition);
    fr.fog = glm::vec4(fog.start, fog.end, fog.end > fog.start ? 1.0f : 0.0f, path.msaa() ? 1.0f : 0.0f);
    fr.fogColor = glm::vec4(physical_ ? skyLight_.fogColor : clear_, 1.0f);
    if (physical_) {
        if (!std::exchange(skyMapsRequested_, true)) {
            const SkySettings& ss = settings.sky;
            if (!ss.starMap.empty() && ss.stars > 0.0f) starMap_ = textures_.acquireRaw(ss.starMap, ss.starMapSize, ss.starMapHdrScale);
            if (!ss.milkyWayMap.empty() && ss.milkyWay > 0.0f) milkyWayMap_ = textures_.acquireRaw(ss.milkyWayMap, 8192, 0.0f);
        }
        fr.invViewProj = glm::inverse(view.viewProjJ);
        fr.equatorialFromWorld = glm::mat4(glm::mat3(skyPos_.equatorialFromWorld));
        fr.sunDir = glm::vec4(glm::vec3(skyPos_.sun), f32(skyPos_.moonIllumination));
        fr.moonDir = glm::vec4(glm::vec3(skyPos_.moon), 0.0f);
        fr.sky = glm::vec4(1.0f, skyLight_.exposure, settings.sky.stars, settings.sky.milkyWay);
        const u32 starSlot = starMap_ != kNone ? textures_.slot(starMap_, false) : 0;
        const u32 gaiaSlot = milkyWayMap_ != kNone ? textures_.slot(milkyWayMap_, false) : 0;
        if (cloudNoise_ == kNone) cloudNoise_ = textures_.acquireRaw(pathString(cloudNoiseFile()), 256, 0.0f, JobPriority::Near);
        const u32 noiseSlot = textures_.slot(cloudNoise_, false); // (repeating sampler; 0 until loaded: no clouds yet)
        fr.skyMaps = glm::vec4(f32(starSlot), f32(gaiaSlot), settings.sky.starMapHdrScale, f32(noiseSlot));
        if (cloudVolume_ == kNone) cloudVolume_ = textures_.acquireRaw(pathString(cloudVolumeFile()), 528, 0.0f, JobPriority::Near);
        fr.cloudVolume = glm::vec2(f32(textures_.slot(cloudVolume_, false)), 0.0f);
        fr.fogSun = glm::vec4(skyLight_.fogSun, 1.0f);
    }
    // the openBVE background image (replaced by the physical sky)
    updateBackground(sim, view);
    {
        const auto bg = route.backgroundAt(view.trackPosition);
        const f32 radius = 1000.0f;
        const int reps = bg && *bg < route.backgrounds.size() ? route.backgrounds[*bg].repetitions : 6;
        fr.background = glm::vec4(radius, -0.125f * radius, 0.375f * radius, f32(reps));
        fr.misc = glm::vec4(f32(textures_.slot(background_, false)), 1.0f, f32(sim.time), path.mipBias);
    }
    // sun shadows
    for (u32 k = 0; k < cascadeCount_; ++k) {
        fr.shadow[k] = cascades_[k].viewProj;
        fr.shadowCascade[k] = glm::vec4(cascades_[k].texelWorld, cascades_[k].farSplit, 0.0f, 0.0f);
    }
    fr.shadowParams = glm::vec4(f32(cascadeCount_), f32(targets.shadowAtlasSize()), f32(targets.shadowSlot()),
                                std::clamp(settings.shadowStrength * (physical_ ? skyLight_.shadowStrength : 1.0f), 0.0f, 1.0f));
    // image-based light: the physical sky's (SkyEnvironment, made on the GPU), or the route's
    // own light as irradiance (openBVE: colour × (ambient + diffuse · n·l) = albedo / π × these)
    const bool skyLit = physical_ && sky_.ready();
    fr.env = glm::vec4(f32(sky_.firstSlot()), f32(SkyEnvironment::kLevels), settings.exposure, skyLit ? 1.0f : 0.0f);
    fr.routeSun = glm::vec4(route.diffuse * kPi, 0.0f);
    fr.routeAmbient = glm::vec4(route.ambient * kPi, 1.0f);
    fr.envLight = sky_.light();
    // weather: wet surfaces follow the rain (wetting in a minute, drying in ten)
    {
        const Weather& w = settings.weather;
        const f32 step = f32(std::clamp(frameSeconds, 0.0, 0.5));
        wetness_ = w.rain > wetness_ ? std::min(w.rain, wetness_ + step / 60.0f) : std::max(w.rain, wetness_ - step / 600.0f);
        if (static const bool instant = std::getenv("OTS_WEATHER_INSTANT") != nullptr; instant) wetness_ = w.rain; // scripted runs: no waiting
        fr.weather = glm::vec4(w.cloudCover, std::min(1.0f, wetness_ * 1.2f), w.snow, w.fog > 0.0f ? 0.02f * w.fog * w.fog + 0.0005f * w.fog : 0.0f);
    }
    cloudConstants(fr, sim, view, settings.weather, frameSeconds);
    fr.post = glm::vec4(settings.bloom, settings.saturation, settings.contrast, settings.vignette);
    // the lamps, clustered on the GPU
    gatherLamps(sim, view);
    fr.lights = lamps_.prepare(slot, path.render);

    if (static const bool debug = std::getenv("OTS_ENV_DEBUG") != nullptr; debug && view.frame % 120 == 60) {
        const auto e = sky_.readLight();
        log::info("env: sky L00 {:.4f} {:.4f} {:.4f}  sun E {:.3f} {:.3f} {:.3f}  moon E {:.5f}  exposure {:.3f}  sun y {:.3f}", e[0].x, e[0].y, e[0].z, e[9].x,
                  e[9].y, e[9].z, e[10].y, e[9].w, skyPos_.sun.y);
    }
    return fr;
}

// The cloud layer for the weather (shaders/Clouds.glsl): fair-weather cumulus at 1.5 km, lower
// and thicker and darker rain clouds, an even stratus sheet when it is overcast; the field drifts
// with the wind over simulated time and the coverage eases towards the weather's in a minute.
void FrameLighting::cloudConstants(GPUFrame& fr, const Simulation& sim, const FrameView& view, const Weather& w, double frameSeconds) {
    if (cloudCover_ < 0.0f || std::getenv("OTS_WEATHER_INSTANT")) cloudCover_ = w.cloudCover;
    cloudCover_ += (w.cloudCover - cloudCover_) * f32(std::min(1.0, std::clamp(frameSeconds, 0.0, 0.5) / 60.0));
    const double dt = cloudTime_ < 0.0 ? 0.0 : std::clamp(sim.time - cloudTime_, 0.0, 600.0);
    cloudTime_ = sim.time;
    const double from = glm::radians(double(w.windDirection)); // the wind blows towards the opposite way
    const glm::dvec2 wind = -glm::dvec2(std::sin(from), std::cos(from)) * double(w.wind);
    cloudDrift_ += wind * dt;
    // Integrate a weaker ground wind so a change in direction never teleports particles.
    constexpr double kBox = 40.0; // Precip.vert
    const glm::dvec2 groundWind = wind * 0.2;
    precipDrift_ = glm::mod(precipDrift_ + groundWind * dt, glm::dvec2(kBox));
    fr.precipWind = glm::vec2(groundWind);
    const double fall = w.snow > w.rain ? 1.1 : 8.5;
    const glm::dvec3 offset(precipDrift_.x, -fall * sim.time, precipDrift_.y);
    fr.precipitation = glm::vec4(glm::vec3(glm::mod(view.camera - offset, glm::dvec3(kBox))), w.rain);
    cloudDrift_ = glm::mod(cloudDrift_, glm::dvec2(kCloudPeriod));
    const f32 c = cloudCover_, rain = std::max(w.rain, w.snow);
    const f32 stratus = glm::smoothstep(0.65f, 0.95f, c);
    const f32 base = 1500.0f - 800.0f * w.rain - 300.0f * std::max(0.0f, c - 0.7f) / 0.3f;
    const f32 thickness = 1100.0f + 900.0f * rain - 400.0f * stratus * (1.0f - rain);
    fr.clouds = glm::vec4(base, thickness, fr.skyMaps.w > 0.0f ? c : 0.0f, std::clamp(rain + std::max(0.0f, c - 0.85f) * 2.0f, 0.0f, 1.0f));
    const glm::dvec2 at = glm::mod(glm::dvec2(view.camera.x, view.camera.z) + cloudDrift_, glm::dvec2(kCloudPeriod));
    fr.cloudOffset = glm::vec4(f32(at.x), f32(at.y), f32(view.camera.y), stratus);
}

void FrameLighting::updateBackground(const Simulation& sim, const FrameView& view) {
    if (physical_) return;
    const auto bg = sim.route.backgroundAt(view.trackPosition);
    const int index = bg && *bg < sim.route.backgrounds.size() ? int(*bg) : -1;
    if (index == backgroundIndex_) return;
    backgroundIndex_ = index;
    const TextureId old = background_;
    background_ = index >= 0 ? textures_.acquire(sim.route.backgrounds[std::size_t(index)].texture.string(), false, 0, 0, 0, JobPriority::Near) : kNone;
    textures_.release(old);
}

void FrameLighting::recordSky(VkCommandBuffer cmd, const RenderSettings& settings) {
    if (physical_) sky_.update(cmd, glm::vec3(skyPos_.sun), glm::vec3(skyPos_.moon), f32(skyPos_.moonIllumination), settings.weather.cloudCover);
}

void FrameLighting::gatherLamps(const Simulation& sim, const FrameView& view) {
    std::vector<Lamp>& lamps = lamps_.lamps;
    lamps.clear();
    // headlights: two spots low on the leading end of every train, aimed along the track (their
    // light only shows once the day is dim: radiant intensity in the sky's units). Their shadow
    // rays (one per lit pixel and lamp: ~14 ms at 3440×1382) only once it is dim enough for the
    // light to show — the same fade the platform lamps use.
    const bool dimForLamps = !physical_ || skyPos_.sun.y < 0.10;
    constexpr double kLampShadowNear = 40.0; // m: lamps nearer the eye cast no ray-traced shadow
    auto headlights = [&](const TrainSim& t) {
        if (t.cars.empty()) return;
        const int lead = t.heading >= 0 ? 0 : int(t.cars.size()) - 1;
        const CarPose& c = t.cars[std::size_t(lead)];
        const double half = 0.5 * t.def().cars[std::size_t(lead)].length;
        const glm::dvec3 fwd = c.Z * double(t.heading >= 0 ? 1 : -1);
        const glm::dvec3 nose = c.position + fwd * (half + 0.2) + c.Y * 1.1;
        if (glm::length(nose - view.camera) > view.viewDistance + 400.0) return;
        // one lamp, three emitters (two low, one high on the nose): one shadow ray for all three
        Lamp l;
        l.position = glm::vec3(nose - view.camera);
        l.direction = glm::normalize(glm::vec3(fwd - c.Y * 0.015));
        l.color = glm::vec3(0.55f, 0.52f, 0.46f) * 2.0f; // (as bright as the two lamps it replaced)
        l.range = 320.0f;
        l.cosOuter = 0.968f, l.cosInner = 0.995f; // 14.5° and 5.7°
        // (ray queries: what stands in the beam shades the track behind it). Not for lamps beside the
        // eye (the cab's own headlights): a shadow cast from where one looks falls behind what casts
        // it, out of sight, and those rays were most of the night's lamp cost (~2.6 ms at 1600×900).
        l.shadows = dimForLamps && glm::length(nose - view.camera) > kLampShadowNear;
        l.pairHalf = 0.75f, l.top = 1.6f;
        lamps.push_back(l);
    };
    if (sim.playerOnTrack()) headlights(*sim.train); // (the driven train's lamps stay on, as running lights)
    for (const TrafficTrain& t : sim.traffic)
        if (t.active()) headlights(t.train());
    for (const PlayerTrain& p : sim.players)
        if (p.present) headlights(*p.train);
    // the world's signal heads: a small lamp of their aspect's colour in front of the lens
    if (world_ && worldAspect_) {
        // platform lamps after dusk (fading in as the sun sets): warm white, down from under the heads
        const f32 dusk = physical_ ? f32(glm::smoothstep(0.10, -0.02, skyPos_.sun.y)) : 1.0f;
        world_->forEach([&](const world::ScenePlacement& p) {
            if (p.lamp) {
                if (dusk <= 0.0f || glm::length(p.position - view.camera) > 400.0) return;
                Lamp l;
                l.position = glm::vec3(p.position + p.rotation * *p.lamp - view.camera);
                l.color = glm::vec3(1.0f, 0.86f, 0.68f) * (0.0013f * dusk);
                l.range = 16.0f;
                l.direction = glm::vec3(-p.rotation[1]); // down, a wide cone (the housing hides the rest)
                l.cosOuter = 0.2f, l.cosInner = 0.55f;
                lamps.push_back(l);
                return;
            }
            if (!p.signal || glm::length(p.position - view.camera) > 600.0) return;
            const int a = worldAspect_(*p.signal);
            if (a < 0) return; // extinguished: no light
            Lamp l;
            // 3 m in front of the lens (0.6 m lit the head itself far past the eye's adaptation at night:
            // the lens and its housing went white): it lights the ground and the mast, not the lamps
            l.position = glm::vec3(p.position + p.rotation * glm::dvec3(0.0, 4.9, -3.0) - view.camera);
            const bool starting = world_->signalIsStarting(*p.signal); // (stop red, 출발진행 blue)
            l.color = (a == 0 ? glm::vec3(1.0f, 0.08f, 0.04f) : starting ? glm::vec3(0.1f, 0.35f, 1.0f) : a <= 2 ? glm::vec3(1.0f, 0.65f, 0.1f) : glm::vec3(0.15f, 1.0f, 0.55f)) * 0.0012f;
            l.range = 12.0f;
            lamps.push_back(l);
        });
    }
}

} // namespace ots

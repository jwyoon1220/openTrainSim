# Third-party software

openTrainSim is licensed under the GNU General Public License v3.0 or later (see `LICENSE`).
It uses the following third-party components, each under its own license. Components marked
"fetched" are downloaded at configure time and are not part of this repository.

| Component | Version | Use | License |
|---|---|---|---|
| [GLFW](https://www.glfw.org/) | 3.4 (system or fetched) | window, input | zlib |
| [volk](https://github.com/zeux/volk) | 1.4.304 (fetched) | Vulkan function loader | MIT |
| [Vulkan Memory Allocator](https://github.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator) | 3.3.0 (fetched) | GPU memory | MIT |
| [Vulkan headers](https://github.com/KhronosGroup/Vulkan-Headers) | system / Vulkan SDK, or 1.4.304 fetched | API | Apache-2.0 / MIT |
| [GLM](https://github.com/g-truc/glm) | system, or 1.0.3 fetched | math | MIT |
| [stb](https://github.com/nothings/stb) (stb_image, stb_dxt, stb_easy_font) | fetched | image decoding, BC compression, HUD font | MIT or public domain |
| [AMD FidelityFX FSR 1](https://github.com/GPUOpen-Effects/FidelityFX-FSR) | 1.0.2 (fetched) | FSR upscaling | MIT |
| [NVIDIA DLSS SDK](https://github.com/NVIDIA/DLSS) | 310.9.16 (fetched, optional: `PHX_DLSS`) | DLSS, frame generation | NVIDIA RTX SDK license (proprietary) |
| [OpenAL Soft](https://openal-soft.org/) | system, or 1.25.2 fetched (Windows: OpenAL32.dll); dynamically linked | sound output | LGPL-2.0-or-later |
| [tinyexr](https://github.com/syoyo/tinyexr) (with its bundled miniz) | 1.0.9 (fetched) | OpenEXR decoding (NASA star map) | BSD-3-Clause / MIT |
| [ngtcp2](https://github.com/ngtcp2/ngtcp2) | 1.25.0 (fetched) | QUIC transport (multiplayer) | MIT |
| [whisper.cpp](https://github.com/ggml-org/whisper.cpp) (with ggml) | 1.9.5 (fetched; shared library loaded at run time) | radio speech recognition | MIT |
| [SPIRV-Headers](https://github.com/KhronosGroup/SPIRV-Headers) | vulkan-sdk-1.4.357.0 (fetched if not installed) | ggml Vulkan build | MIT |
| [Opus](https://opus-codec.org/) | system, or 1.6.1 fetched | radio voice chat | BSD-3-Clause |
| [sherpa-onnx](https://github.com/k2-fsa/sherpa-onnx) C API header | 2.0.3 (vendored: `third_party/sherpa-onnx`; library loaded at run time from `data/voice/`) | radio speech synthesis | Apache-2.0 |
| [BoringSSL](https://boringssl.googlesource.com/boringssl) | 0.20261020.0 (fetched) | TLS 1.3, ECH, certificates | ISC / OpenSSL / SSLeay (see its LICENSE) |
| [cgltf](https://github.com/jkuhlmann/cgltf) | 1.14 (vendored: `third_party/cgltf`) | glTF 2.0 models (3D cabs) | MIT |
| iconv (glibc) | system (Linux; Windows uses its own code page API) | legacy code page decoding | LGPL-2.1-or-later |
| [Mono](https://www.mono-project.com/) | system (Linux: build + run time; Windows uses the .NET Framework) | train plugin host | MIT |
| OpenBveApi.dll ([openBVE](https://github.com/leezer3/OpenBVE)) | from an openBVE installation | train plugin API | public domain / BSD-2-Clause |

## Notes

- **openBVE.** Route, object, train, sound and plugin behaviour follow openBVE's documented
  formats and its source code, re-implemented in C++. openBVE was placed in the public domain by
  its original author; newer openBVE code is BSD-2-Clause.
- **NVIDIA DLSS SDK.** Proprietary. Its license allows shipping the runtime libraries with an
  application, limits DLSS to systems with NVIDIA GPUs, and requires notifying NVIDIA before a
  commercial release (https://developer.nvidia.com/sw-notification). Building with
  `-DPHX_DLSS=OFF` removes it entirely; FSR / TAA are used instead.
- **OpenAL Soft** is LGPL: keep it dynamically linked; if you ship its library, include its
  license and allow users to replace it.
- **Sky maps** (downloaded by `tools/FetchSky.sh` into `data/sky/`, not part of this
  repository): NASA/Goddard Space Flight Center Scientific Visualization Studio, *Deep Star Maps
  2020* (https://svs.gsfc.nasa.gov/4851), visualizations by Ernie Wright; ESA/Gaia/DPAC, *The
  colour of the sky from Gaia's Early Data Release 3*, acknowledgement A. Moitinho, licensed
  CC BY-SA 3.0 IGO.
- **Textures and sounds** (downloaded by `tools/FetchAssets.sh` into `data/assets/`, not part of
  this repository): ambientCG (https://ambientcg.com) materials `Rocks006`, `Tiles038` and
  `Concrete034`, CC0 1.0; "Train automatic inner door opening closing 02" by ezwa, Wikimedia
  Commons (https://commons.wikimedia.org/wiki/File:Train_automatic_inner_door_opening_closing_02.ogg),
  public domain. The screen doors were modelled after photographs of Suwon and Byeongjeom
  stations on Wikimedia Commons (by LERK, CC BY-SA 4.0); no part of those photographs is used.
- **Voice models** (downloaded by `tools/FetchVoice.sh` into `data/voice/`, not part of this
  repository): Supertonic-3 by Supertone Inc. (model: OpenRAIL-M, use restrictions apply; code:
  MIT); whisper large-v3-turbo by OpenAI (MIT), ggml conversion; sherpa-onnx shared library with
  onnxruntime (Apache-2.0 / MIT).
- **Map data** (`examples/routes/gyeongbu-sema-hwaseo/osm.json`,
  `examples/routes/gyeongbu-byeongjeom-seoul/osm.json`, the route and terrain files `ots_survey`
  makes from them, and the macro package `examples/world/GyeongbuOSM` that `ots_osm_import`
  makes): © OpenStreetMap contributors, Open Database License (ODbL,
  https://opendatacommons.org/licenses/odbl/). Anything derived from it must credit
  OpenStreetMap and stay under the ODbL.
- **Elevation tiles** (downloaded at run time into the cache, not part of this repository): AWS
  Open Data *Terrain Tiles* (https://registry.opendata.aws/terrain-tiles/), a composite of SRTM,
  GMTED and national DEMs; follow the attribution notes on that page.
- **Content.** Routes, trains and plugins (e.g. the `data/` add-on) belong to their authors and
  are not covered by this project's license.

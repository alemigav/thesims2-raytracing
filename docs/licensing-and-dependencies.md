# Licensing and Dependencies Review

Status: `IN PROGRESS` — facts recorded from the checkout and linked license texts; **not legal advice**. Distribution/commercial questions are flagged for qualified review (prompt §15).

## 1. NeoTS2 itself

- `LICENSE` (46 lines): **MIT License with the Commons Clause License Condition v1.0**.
  - Commons Clause (lines 1-22): the license grant **excludes the right to "Sell the Software"** — providing a product/service whose value derives entirely or substantially from NeoTS2's functionality, for a fee or other consideration. Mods/add-ons/content/tools that are not themselves NeoTS2 are excluded from the condition (lines 16-18).
  - `Software: NeoTS2`, `License: MIT`, `Licensor: Asli-s and NeoTS2 contributors` (lines 20-22); MIT text lines 26-46, copyright 2026.
- `README.md:119-123` repeats the summary. Do not describe NeoTS2 as unrestricted MIT.
- Consequence for this project: a modified NeoTS2 (including a native DXR backend) remains under this license; any distribution of an "Enhanced Edition" package for a fee needs qualified review of the Commons Clause. This audit makes no legal conclusion.

## 2. Bundled / required third-party components

| Component | Where | License | Notes for this project |
| --- | --- | --- | --- |
| SDL 3.4.22 | required, built by user | zlib license (`third_party/licenses/SDL3-LICENSE.txt`) | NeoTS2 applies `third_party/sdl/d3d12-descriptor-heap.patch` (and `vulkan-mip-size.patch` for Linux builds). Redistribution requires the SDL license notice; patched builds carry the marker macros |
| FreeType 2.13 | required, built by user | FreeType License / FTL (`third_party/licenses/FreeType-FTL.txt`); README notes portions © The FreeType Project | Runtime DLL/static; notice required |
| Dear ImGui | vendored `third_party/imgui` | MIT (`third_party/imgui/LICENSE.txt`) | UI only |
| stb_image / stb_dxt | `third_party/stb` | public domain / MIT (headers) | |
| Lua 5.0.3 | `third_party/lua-5.0.3` (+ `src/sim/lua_memory.c`) | MIT (`third_party/lua-5.0.3/COPYRIGHT`) | |
| Speex | `src/audio` sources? per `CMakeLists.txt:148-153` | BSD-style (`third_party/licenses/Speex-COPYING.txt`) | |
| minimp3 | header | CC0/MIT (`third_party/licenses/minimp3-LICENSE.txt`) | |
| Crashpad | Windows crash handler (`CMakeLists.txt:1206`) | Apache-2.0 + BSD variants (`third_party/licenses/crashpad/*`) | |
| Noto Sans fonts | `third_party/fonts` | SIL OFL 1.1 (`third_party/fonts/OFL.txt`) | |
| BugSplat | opt-in crash report upload (`README.md:69-79`) | service, not a bundled license | Third-party service; unrelated to rendering |

## 3. Components a DXR backend may add

| Candidate | Status | License/review notes |
| --- | --- | --- |
| Direct3D 12 / DXR runtime | OS-provided; headers from Windows SDK 10.0.26100.0 | No extra redistribution beyond the SDK; `d3d12.lib`, `dxgi.lib` |
| DXC (shader compiler) | build-time tool from Windows SDK (`dxc.exe` 1.9.2602.17) | Build-time only; DXC runtime (`dxcompiler.dll`) not needed at runtime if shaders are compiled ahead of time |
| DirectX Agility SDK (`D3D12Core.dll`) | **not required**, not selected | Would add its own redistribution license; only adopt if a needed feature is unavailable from the OS runtime — not the case for Tier 1.0 baseline per probe |
| NVIDIA NRD | optional, M8 evaluation only | License must be reviewed before adoption (see the NVIDIA NRD project's own license); not mandatory |
| DLSS / NGX | optional, M8 only | Separate SDK, hardware and deployment terms; not mandatory |
| NVIDIA ray-traced GI / direct-lighting SDKs | not planned | — |
| AI asset-enhancement tooling (offline) | not planned | Any library added must have its license recorded here before use |

No third-party SDK is required for the first DXR dispatch (prompt constraint 14).

## 4. Game data and copyrighted content

- NeoTS2 includes **no game files** (`README.md:10-11`); the user supplies The Sims 2 (here: Steam *The Sims Legacy Collection*).
- Never commit game files, extracted textures/meshes/saves, or custom-content payloads (prompt constraints 8-9). Test metadata and hashes only.
- Screenshots/readbacks stored as evidence must be checked against this rule before any public distribution; keep them in local, non-published artifact folders (or exclude via `.gitignore`).

## 5. Open review items

- Exact redistribution obligations of a patched SDL3.dll built from SDL 3.4.22 + the NeoTS2 patch (zlib notice + marker macros).
- Whether the Commons Clause affects a planned distribution of a DXR-enabled build (qualified review).
- License texts of any future denoiser/upscaler.

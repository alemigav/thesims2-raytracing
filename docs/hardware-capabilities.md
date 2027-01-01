# Hardware and Toolchain Capabilities

Measured on the development machine, 2026-12-30. Commands and raw output are reproduced so the report can be re-run.

## 1. Machine

| Item | Value | Source |
| --- | --- | --- |
| OS | Microsoft Windows 10 Pro 22H2, build 10.0.19045 | `Get-CimInstance Win32_OperatingSystem` |
| CPU | Intel Core i7-6700K @ 4.00 GHz, 4 cores / 8 threads | `Get-CimInstance Win32_Processor` |
| RAM | 16.0 GB | `Win32_OperatingSystem.TotalVisibleMemorySize` |
| GPU | NVIDIA GeForce Turing-class GPU, PCI `VEN_10DE&DEV_1F07`, subsystem `1511 19DA` | `Win32_VideoController`, DXGI probe |
| GPU driver | 32.0.16.1062, dated 2026-10-06 | `Win32_VideoController` |
| Dedicated VRAM | 8006 MB (DXGI `DedicatedVideoMemory`) | probe output |
| Second adapter | Microsoft Basic Render Driver (software, flags 0x2) | probe output |

Note: `Win32_VideoController.AdapterRAM` reported 4293918720 bytes (a known 32-bit clamp); the DXGI value 8006 MB is authoritative.

## 2. D3D12 / DXR runtime evidence

Probe source: `tools/dxr_probe/d3d12_caps_probe.cpp` (outside this clone, in the project folder). Built with MSVC 14.44.35207 (`cl /std:c++20`) and linked against `d3d12.lib dxgi.lib` from Windows SDK 10.0.26100.0. Read-only: it creates a device and queries features, then exits.

```
== DXGI adapters (high-performance order) ==
[0] NVIDIA GeForce Turing-class GPU | Vendor 0x10DE Device 0x1F07 | dedicated VRAM 8006 MB | flags 0x0
[1] Microsoft Basic Render Driver | Vendor 0x1414 Device 0x008C | dedicated VRAM 0 MB | flags 0x2 (SOFTWARE)

== D3D12 device on high-performance adapter 0 ==
D3D12CreateDevice(FL 12_0): OK
OPTIONS5: RaytracingTier=OTHER (12), RenderPassesTier=0, SRVOnlyTiledResourceTier3=1
OPTIONS4: Native16BitShaderOpsSupported=1, MSAA64KBAlignedTextureSupported=1, SharedResourceCompatibilityTier=2
OPTIONS: ResourceBindingTier=TIER_3, TiledResourcesTier=3, DoublePrecisionFloatShaderOps=1, MaxGPUVirtualAddressBitsPerResource=40
HighestShaderModel=6.5
ARCHITECTURE: TileBasedRenderer=0, UMA=0, CacheCoherentUMA=0
QI ID3D12Device5 (DXR): OK
QI ID3D12Device1: OK
CreateCommandQueue(DIRECT): OK
QI ID3D12GraphicsCommandList4 (DXR): OK
AS prebuild info query returned (ResultDataMaxSizeInBytes=640)
D3D12 debug layer: available
DXGI tearing support: 1
```

Interpretation:

- `RaytracingTier` is reported as **12**. The SDK header used (10.0.26100.0) knows `D3D12_RAYTRACING_TIER_NOT_SUPPORTED = 0`, `_1_0 = 10`, `_1_1 = 11`; 12 is newer than anything the header names. The probe therefore prints `OTHER (12)` — the numeric value is the evidence, not the label. Hardware ray tracing is supported, and Tier 1.1 features (and whatever the runtime calls tier 12) must still be gated by explicit runtime checks, not assumed.
- `ID3D12Device5` and `ID3D12GraphicsCommandList4` are available, so the DXR 1.0 API surface exists.
- `HighestShaderModel = 6.5` covers `lib_6_3` ray-tracing shader libraries for a Tier 1.0 baseline; `lib_6_6`/RayQuery would need SM 6.5+ runtime checks.
- `ResourceBindingTier = TIER_3`, `MaxGPUVirtualAddressBitsPerResource = 40` — no resource-binding constraints expected for descriptor heaps / GPU VAs.
- The D3D12 debug layer is installed (`D3D12GetDebugInterface` succeeded), so `--gpu-debug`-style validation is possible.
- `DXGI tearing support: 1` — `ALLOW_TEARING` present modes are possible, though the game currently waits for vblank by default.

Anti-cheat of scope: this probe is **not** the DXR smoke test (Milestone 1). It builds no acceleration structure, no shader, and dispatches nothing.

## 3. Build toolchain

| Item | Status | Evidence |
| --- | --- | --- |
| CMake | 4.4.2 (`C:\Program Files\CMake\bin\cmake.exe`) | `cmake --version` — satisfies upstream's `>= 3.20` |
| Git | 2.56.1.windows.1 | `git --version` |
| MSVC | 14.44.35207 in two Visual Studio trees: `…\Microsoft Visual Studio\2022\BuildTools` and `…\Microsoft Visual Studio\18\Community` | `cl.exe` found under both `VC\Tools\MSVC\14.44.35207\bin\Hostx64\x64` |
| `vswhere.exe` | missing (`vswhere exists: False` although the Installer folder exists) | affects nothing; CMake locates generators itself |
| Windows SDK | 10.0.26100.0 only | `C:\Program Files (x86)\Windows Kits\10\Include` |
| DXC | `dxc.exe` 1.9.2602.17 at `C:\Program Files (x86)\Windows Kits\10\bin\10.0.26100.0\x64\dxc.exe` | `dxc --version`; matches upstream's `find_program(NEOTS2_DXC dxc)` / SDK glob fallback at `CMakeLists.txt:938-945` |
| `cl` / `dxc` on PATH | **not** on PATH (`where cl` / `where dxc` fail) | build must run from a Developer Prompt or use the CMake Visual Studio generator |

## 4. Missing prerequisites for the upstream build

Upstream `BUILDING.md`/`README.md` requires **SDL 3 (patched)** and **FreeType 2.13**. Neither is installed:

- `find_package` inputs absent: no `C:\SDL3`, `C:\Libs\SDL3`, `C:\Program Files\SDL3`, no SDL3/FreeType under `C:\vcpkg\installed\x64-windows\include` (empty); no `SDL3`/`CMAKE`/`VCPKG`/`FREETYPE` environment variables.
- SDL 3.4.22 must be built **with** `third_party/sdl/d3d12-descriptor-heap.patch` (`third_party/sdl/README.md:61-77`), otherwise CMake stops with `FATAL_ERROR` unless `-DNEOTS2_ALLOW_ANY_SDL3=ON` is forced (which would make the build non-baseline; see `CMakeLists.txt:911-923`).
- Version resolved for the planned install: tag `release-3.4.22` → commit `4efb4a0d95e8187a77f2574d197e6843e483c5bf`, release published 2026-12-01, source archive `SDL3-3.4.22.tar.gz` (15,668,511 bytes) at `https://github.com/libsdl-org/SDL/releases/download/release-3.4.22/SDL3-3.4.22.tar.gz`.
- FreeType 2.13 source must be downloaded and built with CMake to obtain `freetype_DIR`.

## 5. Game data and saves

| Item | Value |
| --- | --- |
| Installation found | `G:\SteamLibrary\steamapps\common\The Sims Legacy Collection` (Steam library `G:\SteamLibrary` listed in `libraryfolders.vdf`) |
| Layout | `Deluxe`, `ExpansionPack`…`ExpansionPack7`, `ExpansionShared`, `GameData`, `SoundData`, `Template*`, `UserData*`, `Sims.exe` + Steam/DLSS/ReShade DLLs at root; pack content is stored in **FAR archives** (`Deluxe.far` 32 MB, `ExpansionPack.far` 92 MB, `ExpansionPack7.far` 192 MB, `GameData\Objects\Objects.far` 72 MB, `UIGraphics\UIGraphics.far` 53 MB, …), **no** `objects.package` / `TSData` tree anywhere (0 `.package` files) |
| Existing save folder | **not found** in `%USERPROFILE%\Documents\EA Games`, OneDrive Documents, or `Saved Games\EA Games` |
| Loader result at `1b67a931` | FAR folder `The Sims Legacy Collection` → `0 products`, `error: the main menu's UI script is missing` (no `.far` reader; `findProducts` at `src/content/install.cpp:223-315` only reads `objects.package`-style layouts). Unpacked folder `The Sims 2 Legacy Collection` (`Base\TSData`, `EP1..EP9\TSData`, `SP1..SP7\TSData`) → `16 products`, `230 UI and text packages, 13 font faces`, `6 neighborhoods` added; menu, N001 neighborhood and lot `N001_Lot82` rendered |
| Implication | Use `G:\SteamLibrary\steamapps\common\The Sims 2 Legacy Collection` (with the "2") as the install. Isolated save folder `baseline-save/` (project folder) is populated and used; the user's real saves (`UserData*` in the FAR folder) are untouched |

## 6. What still needs measuring at runtime (not yet known)

- Actual adapter chosen by SDL's D3D12 backend when NeoTS2 starts, and confirmation it matches adapter 0 here.
- `SDL_GetGPUDeviceProperties` name/driver reported by SDL (for comparison against DXGI values above).
- VRAM budget/usage under a real lot; acceleration-structure memory.
- GPU frame times, submission times — all `NOT STARTED` until the baseline build exists.

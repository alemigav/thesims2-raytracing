# Baseline — Build and Behaviour of Unmodified Upstream

Status: build step **VERIFIED**; runtime baseline **PARTIAL — VERIFIED for menu, neighborhood and lot renders; live-mode/save round-trip NOT VERIFIED** (2026-12-30).

- Built unmodified upstream at `1b67a931` (Release, VS 2022 generator, MSVC 14.44, SDK 10.0.26100.0) against SDL 3.4.22 + NeoTS2 D3D12 patch and FreeType 2.13.3 → `neots2.exe`, `neots2-launcher.exe`, 44 `.dxil` shaders, `SDL3.dll`; build log: 0 errors, 0 warnings.
- Two installs exist on this machine: `…\SteamLibrary\steamapps\common\The Sims Legacy Collection` (Steam, **FAR-archive** format: `Deluxe.far`, `ExpansionPack*.far`, `GameData\Objects\Objects.far`, no `TSData`/`objects.package`) and `…\SteamLibrary\steamapps\common\The Sims 2 Legacy Collection` (unpacked: `Base\TSData`, `EP1..EP9\TSData`, `SP1..SP7\TSData`, 7675 files). The checkout's `findProducts` (`src/content/install.cpp:223-315`) only reads the unpacked layout; the FAR install yields `0 products` / `error: the main menu's UI script is missing`. **Use the unpacked `The Sims 2 Legacy Collection` folder.**
- With the unpacked install: `16 products … (installed mask 0x37FFF)`, `230 UI and text packages, 13 font faces`, main menu renders (`artifacts/baseline/menu_neighborhoods.png`).
- With `--add-neighborhoods` the isolated save folder was filled: `6 neighborhoods` (E001, F001, G001, N001, N002, N003, Tutorial).
- Neighborhood `N001`: `neighborhood 128 x 128 tiles, Temperate, sea level 312.50, 26 lots (26 imposters), 763 plants (763 shown), 72 decorations (72 shown)`, `GPU upload: 1053 copies in 0.51 s, in one batch, video memory: 154 MB used of a 7.1 GB budget` (`artifacts/baseline/neighborhood_N001.png`).
- Lot `N001_Lot82.package` (`722 objects, 620 walls, 19 roofs, 9 terrain paints`): shot written after 140.4 s wall (first-run catalog reads; GPU device 2.0 s, shaders/pipelines 14.9 s; `GPU upload: 2123 copies in 0.91 s … 166 MB used`; `lot light (day): 0 lamps, 204 windows and doors, 24 rooms in 373.7 ms`) (`artifacts/baseline/lot_N001_Lot82.png`).
- SDL GPU/D3D12 init on the test GPU: `drawing with NVIDIA GeForce Turing-class GPU, driver 32.0.16.1062 (direct3d12)`; feature level 12_1, shader model 6.5, binding tier 3, 7.8 GB dedicated. Recurring non-fatal SDL warning: `CheckFeatureSupport for UnrestrictedBufferTextureCopyPitchSupported failed. You may need to provide a vendored D3D12Core.dll …` → upstream logs `copies from any row pitch: unknown`.

**Not verified yet:** interactive live mode (Sim animation / camera movement / input / audio), `neots2-launcher.exe` GUI, a save-and-reload round-trip, repeated lot load cycles. The shots above are `--shot` one-frame captures without live UI. Artifacts (screenshots, logs) are kept in the project-level `artifacts/baseline/` folder, outside the repo.

**Legacy Collection FAR note:** a FAR-only install is not loadable at this commit — no `.far` reader exists in `src/`; `Edition::LegacyCollection` is used only for folder discovery (`src/paths/windows_folders.cpp:149-216`).

## 1. Checkout state to build

- Repo: `thesims2-raytracing/` (cloned from `https://github.com/Asli-s/NeoTS2`).
- Commit to build: `1b67a931c3cab7180922a30505b5bc3db409cb8b` (`main`, 2026-12-30). Feature branch `feature/native-dxr-renderer` differs only by `docs/`.
- Re-verify before building: `git -C thesims2-raytracing rev-parse HEAD`, `git status --short`.

## 2. Prerequisites and current state

| Prerequisite | Required by | State on this machine (2026-12-30) |
| --- | --- | --- |
| CMake ≥ 3.20 | `BUILDING.md:9` | Present: 4.4.2 |
| Visual Studio 2022 + C++ workload | `BUILDING.md:10` | Present: VS 2022 BuildTools and VS 18 Community, MSVC 14.44.35207. `cl` not on PATH — use the CMake VS generator or a Developer Prompt |
| Windows SDK (DXC) | `BUILDING.md:10`, `CMakeLists.txt:938-945` | Present: 10.0.26100.0, `dxc.exe` 1.9.2602.17 |
| SDL 3.4.22 **with** `third_party/sdl/d3d12-descriptor-heap.patch` | `BUILDING.md:11`, `third_party/sdl/README.md:61-77`, `CMakeLists.txt:878-932` | Installed 2026-12-30: `deps\src\SDL3-3.4.22` (tag `release-3.4.22`, commit `4efb4a0d95e8187a77f2574d197e6843e483c5bf`), patch applied cleanly (`git apply` exit 0, all 4 markers in `SDL_version.h`), built with `-G "Visual Studio 17 2022" -A x64`, installed to `deps\install\sdl3` (SDL3.dll + `cmake\SDL3Config.cmake`) |
| FreeType 2.13 (CMake build) | `BUILDING.md:12` | Installed 2026-12-30: FreeType 2.13.3 source (`VER-2-13-3`), `-DFT_DISABLE_BROTLI/HARFBUZZ/BZIP2/PNG=ON`, installed to `deps\install\freetype` (`lib/cmake/freetype/freetype-config.cmake`) |
| Game data | `README.md:10-11,48-68` | Found but **unusable at this commit**: `G:\SteamLibrary\steamapps\common\The Sims Legacy Collection` is FAR-archive based (no `objects.package`/`TSData`). The checkout's loader finds 0 products. No unpacked install on this machine — see blocker above |
| Isolated test save folder | prompt constraint 8 | **Not created**. No `Documents\EA Games` exists. Create a dedicated folder (e.g. under the project directory) and pass `--user <folder>`; never write into a user save folder |

Do **not** use `-DNEOTS2_ALLOW_ANY_SDL3=ON` for the baseline (`CMakeLists.txt:911-923`; that produces a non-baseline build).

## 3. Planned commands (to run once SDL + FreeType are installed)

```powershell
# SDL (from unpacked SDL3-3.4.22 folder)
git apply <thesims2-raytracing>/third_party/sdl/d3d12-descriptor-heap.patch
cmake -S . -B build -G "Visual Studio 17 2022" -A x64 -DSDL_SHARED=ON -DSDL_STATIC=OFF -DSDL_TESTS=OFF -DSDL_TEST_LIBRARY=OFF -DSDL_EXAMPLES=OFF -DCMAKE_INSTALL_PREFIX=<sdl-install>
cmake --build build --config Release
cmake --install build --config Release

# NeoTS2 (unmodified upstream)
cmake -S thesims2-raytracing -B build-neots2 -DSDL3_DIR=<sdl-install>/cmake -Dfreetype_DIR=<freetype-build-or-install>/lib/cmake/freetype
cmake --build build-neots2 --config Release
```

Note: the SDL README's example uses generator `"Visual Studio 17 2022"`. This machine has VS 2022 **BuildTools** (MSVC 14.44) and VS 18 Community; pick the generator that `cmake -G` lists as available and record it. If the SDL patched build or NeoTS2 configure fails, record the exact error as the blocker; do not work around it silently.

## 4. Baseline acceptance checklist (to be filled with evidence)

| Item | Expected | Result |
| --- | --- | --- |
| Clean configure + build of unmodified upstream | exit 0 | VERIFIED — exit 0, 0 errors/warnings |
| `neots2-launcher.exe` starts | window opens | NOT VERIFIED (GUI not opened in this pass) |
| Select game installation | install path accepted | VERIFIED via CLI with unpacked `The Sims 2 Legacy Collection` |
| One neighborhood loads | reproducible N001-like scene | VERIFIED — N001, seed 1, `neighborhood_N001.png` |
| One furnished lot loads | reproducible lot | VERIFIED — `N001_Lot82.package`, 722 objects, `lot_N001_Lot82.png` |
| One live-mode scenario | Sim animates, camera moves | NOT VERIFIED (needs interactive/`--play` session) |
| UI, input, audio | functioning | NOT VERIFIED (main menu UI renders; live UI/input/audio not exercised) |
| Save in isolated folder, reload | round-trips; user folder untouched | PARTIAL — `--add-neighborhoods` wrote 6 neighborhoods into `baseline-save/`; in-game save/reload not exercised |
| Baseline screenshot (interior + exterior) | stored under `docs/artifacts/baseline/` | PARTIAL — menu, neighborhood, lot exterior saved in project-level `artifacts/baseline/` (outside repo); no interior/live screenshot yet |
| Log + commit + build config recorded | `docs/artifacts/baseline/` | VERIFIED — logs in `artifacts/baseline/`, commit `1b67a931`, commands in §6 |

Upstream limitations observed at baseline must be written down here and treated as **not** DXR regressions.

## 5. Known upstream constraints relevant to baseline runs

- The launcher does not modify save folders that contain files; it only sets up new/empty ones (`README.md:65-67`).
- `--renderer sdlgpu|gl2`, `--gpu-debug`, `--menu`, `--user`, `--shot`, `--bench` exist (`app/main.cpp:281-366,427-435`, `app/diagnostics.hpp:9`).
- ON THIS MACHINE: the only hardware adapter is the test GPU (plus Microsoft Basic Render Driver). SDL's D3D12 backend should select it, but this must be confirmed in the game log, not assumed.

## 6. Execution record (2026-12-30)

Commands actually run (PowerShell, project root `C:\Users\alemigav\XiaomiMiMoProjects\The Sims 2 Ray Tracing`):

1. SDL source: download `SDL3-3.4.22.tar.gz` (14.9 MB) -> extract -> `git apply thesims2-raytracing/third_party/sdl/d3d12-descriptor-heap.patch` (exit 0; `NEOTS2_D3D12_HEAP_FIX`, `_SUBMIT_UNLOCK`, `_HEAP_GUARD`, `_BLOCK_COPY` present).
2. `cmake -S deps/src/SDL3-3.4.22 -B deps/src/SDL3-3.4.22/build -G "Visual Studio 17 2022" -A x64 -DSDL_SHARED=ON -DSDL_STATIC=OFF -DSDL_TESTS=OFF -DSDL_TEST_LIBRARY=OFF -DSDL_EXAMPLES=OFF -DCMAKE_INSTALL_PREFIX=deps/install/sdl3` -> configure OK (30.2 s).
3. `cmake --build deps/src/SDL3-3.4.22/build --config Release --parallel` -> OK (56 s) -> `cmake --install ... --config Release --prefix deps/install/sdl3` -> exit 0.
4. FreeType: download `VER-2-13-3` archive -> extract -> `cmake -S ... -B build -G "Visual Studio 17 2022" -A x64 -DCMAKE_INSTALL_PREFIX=deps/install/freetype -DFT_DISABLE_BROTLI=ON -DFT_DISABLE_HARFBUZZ=ON -DFT_DISABLE_BZIP2=ON -DFT_DISABLE_PNG=ON` -> OK -> build Release (14 s) -> install exit 0.
5. NeoTS2: `cmake -S thesims2-raytracing -B thesims2-raytracing/build -G "Visual Studio 17 2022" -A x64 -DSDL3_DIR=.../deps/install/sdl3/cmake -Dfreetype_DIR=.../deps/install/freetype/lib/cmake/freetype` -> configure OK (31.3 s), "Window and input from sdl3".
6. `cmake --build thesims2-raytracing/build --config Release --target neots2 neots2-launcher --parallel` -> exit 0; log `thesims2-raytracing/build/build_release.log` (1047 lines, 0 errors, 0 warnings C*/LNK*); artifacts: `build/Release/neots2.exe` (19,465,216 B), `neots2-launcher.exe` (1,931,776 B), `shaders/*.dxil` x44, `SDL3.dll` (2,737,152 B).
7. Runtime attempt: `neots2.exe "<Steam Legacy Collection>" --menu --user baseline-save --size 1280 720 --shot menu.png` -> exit 1 after 18.6 s. Logs copied to project-level `artifacts/baseline/` (outside the repo; contain local paths). Renderer evidence: `graphics card: NVIDIA GeForce Turing-class GPU (PCI 10de:1f07), driver 32.0.16.1062 ... feature level 12_1, shader model 6.5, binding tier 3`; `renderer: the GPU device took 1.1 s and the shaders and pipelines 14.5 s`; `drawing with NVIDIA GeForce Turing-class GPU ... (direct3d12) in a 1280 x 720 window`. Warnings/errors: `fonts: the game's fonts can't be read`, `SDL: CheckFeatureSupport for UnrestrictedBufferTextureCopyPitchSupported failed. You may need to provide a vendored D3D12Core.dll ...` (upstream reports "copies from any row pitch: unknown"), `0 products` / `0 UI and text packages`, `error: the main menu's UI script is missing`.

Consequence: build step VERIFIED; runtime baseline BLOCKED on game-data layout (FAR archives not supported by this checkout). No renderer code was modified.

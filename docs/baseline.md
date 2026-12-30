# Baseline — Build and Behaviour of Unmodified Upstream

Status: `NOT STARTED` (blocked on missing build prerequisites). No build has been attempted and no game has been launched. This document is the execution plan plus the machine facts already gathered.

## 1. Checkout state to build

- Repo: `neots2-rtx/` (cloned from `https://github.com/Asli-s/NeoTS2`).
- Commit to build: `1b67a931c3cab7180922a30505b5bc3db409cb8b` (`main`, 2026-12-30). Feature branch `feature/native-dxr-renderer` differs only by `docs/`.
- Re-verify before building: `git -C neots2-rtx rev-parse HEAD`, `git status --short`.

## 2. Prerequisites and current state

| Prerequisite | Required by | State on this machine (2026-12-30) |
| --- | --- | --- |
| CMake ≥ 3.20 | `BUILDING.md:9` | Present: 4.4.2 |
| Visual Studio 2022 + C++ workload | `BUILDING.md:10` | Present: VS 2022 BuildTools and VS 18 Community, MSVC 14.44.35207. `cl` not on PATH — use the CMake VS generator or a Developer Prompt |
| Windows SDK (DXC) | `BUILDING.md:10`, `CMakeLists.txt:938-945` | Present: 10.0.26100.0, `dxc.exe` 1.9.2602.17 |
| SDL 3.4.22 **with** `third_party/sdl/d3d12-descriptor-heap.patch` | `BUILDING.md:11`, `third_party/sdl/README.md:61-77`, `CMakeLists.txt:878-932` | **Missing** — must download `SDL3-3.4.22.tar.gz` (tag `release-3.4.22`, commit `4efb4a0d95e8187a77f2574d197e6843e483c5bf`), `git apply` the patch, build shared x64 Release, install |
| FreeType 2.13 (CMake build) | `BUILDING.md:12` | **Missing** — download and build; `-Dfreetype_DIR=<...>/lib/cmake/freetype` |
| Game data | `README.md:10-11,48-68` | Found: `G:\SteamLibrary\steamapps\common\The Sims Legacy Collection` (Steam). Edition support for Legacy Collection must be confirmed in the checked-out loader; if unsupported, report and stop |
| Isolated test save folder | prompt constraint 8 | **Not created**. No `Documents\EA Games` exists. Create a dedicated folder (e.g. under the project directory) and pass `--user <folder>`; never write into a user save folder |

Do **not** use `-DNEOTS2_ALLOW_ANY_SDL3=ON` for the baseline (`CMakeLists.txt:911-923`; that produces a non-baseline build).

## 3. Planned commands (to run once SDL + FreeType are installed)

```powershell
# SDL (from unpacked SDL3-3.4.22 folder)
git apply <neots2-rtx>/third_party/sdl/d3d12-descriptor-heap.patch
cmake -S . -B build -G "Visual Studio 17 2022" -A x64 -DSDL_SHARED=ON -DSDL_STATIC=OFF -DSDL_TESTS=OFF -DSDL_TEST_LIBRARY=OFF -DSDL_EXAMPLES=OFF -DCMAKE_INSTALL_PREFIX=<sdl-install>
cmake --build build --config Release
cmake --install build --config Release

# NeoTS2 (unmodified upstream)
cmake -S neots2-rtx -B build-neots2 -DSDL3_DIR=<sdl-install>/cmake -Dfreetype_DIR=<freetype-build-or-install>/lib/cmake/freetype
cmake --build build-neots2 --config Release
```

Note: the SDL README's example uses generator `"Visual Studio 17 2022"`. This machine has VS 2022 **BuildTools** (MSVC 14.44) and VS 18 Community; pick the generator that `cmake -G` lists as available and record it. If the SDL patched build or NeoTS2 configure fails, record the exact error as the blocker; do not work around it silently.

## 4. Baseline acceptance checklist (to be filled with evidence)

| Item | Expected | Result |
| --- | --- | --- |
| Clean configure + build of unmodified upstream | exit 0 | NOT STARTED |
| `neots2-launcher.exe` starts | window opens | NOT STARTED |
| Select game installation | install path accepted | NOT STARTED |
| One neighborhood loads | reproducible N001-like scene | NOT STARTED |
| One furnished lot loads | reproducible lot | NOT STARTED |
| One live-mode scenario | Sim animates, camera moves | NOT STARTED |
| UI, input, audio | functioning | NOT STARTED |
| Save in isolated folder, reload | round-trips; user folder untouched | NOT STARTED |
| Baseline screenshot (interior + exterior) | stored under `docs/artifacts/baseline/` | NOT STARTED |
| Log + commit + build config recorded | `docs/artifacts/baseline/` | NOT STARTED |

Upstream limitations observed at baseline must be written down here and treated as **not** DXR regressions.

## 5. Known upstream constraints relevant to baseline runs

- The launcher does not modify save folders that contain files; it only sets up new/empty ones (`README.md:65-67`).
- `--renderer sdlgpu|gl2`, `--gpu-debug`, `--menu`, `--user`, `--shot`, `--bench` exist (`app/main.cpp:281-366,427-435`, `app/diagnostics.hpp:9`).
- ON THIS MACHINE: the only hardware adapter is the RTX 2070 (plus Microsoft Basic Render Driver). SDL's D3D12 backend should select it, but this must be confirmed in the game log, not assumed.

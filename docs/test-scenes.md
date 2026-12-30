# Test Scenes and Regression Suite

Status: `NOT STARTED` — none of the scenes has been run yet (baseline build missing). Game data available: Steam *The Sims Legacy Collection* at `G:\SteamLibrary\steamapps\common\The Sims Legacy Collection`. No save folder exists yet; create an isolated one.

## Planned scenes (prompt §13 list, limited to what works at the baseline commit)

| # | Scene | Purpose | Status |
| --- | --- | --- | --- |
| 1 | Small furnished interior, several materials and lights | first shadow / BLAS correctness | NOT STARTED |
| 2 | Room with windows and visible exterior | sun rays, exterior geometry in TLAS | NOT STARTED |
| 3 | Interior with reflective/mirror-like surfaces | reflection rays | NOT STARTED |
| 4 | Kitchen/bathroom with reflective + translucent surfaces | blending policy | NOT STARTED |
| 5 | Outdoor lot with trees, plants, alpha leaves | alpha-test any-hit | NOT STARTED |
| 6 | Night lot with several light sources | lamp shadow rays | NOT STARTED |
| 7 | Day-to-night transition | light updates / temporal reset | NOT STARTED |
| 8 | Snow / seasonal conditions | seasonal mesh swap | NOT STARTED |
| 9 | Sims walking, turning, sitting, interacting | animated geometry | NOT STARTED |
| 10 | Moving doors and furniture | TLAS transform updates | NOT STARTED |
| 11 | Wall cutaway / room visibility changes | ray visibility policy | NOT STARTED |
| 12 | Neighbourhood view and lot transition | imposters, scene swap/lifetime | NOT STARTED |
| 13 | Buy/Build mode, UI-heavy | UI/overlay parity | NOT STARTED |
| 14 | Repeated lot load/unload cycles | leak detection | NOT STARTED |
| 15 | Resize, minimise/restore, alt-tab, shutdown/restart | presentation lifecycle | NOT STARTED |

## Capture record per rendering test

Original renderer screenshot · DXR renderer screenshot · GPU/CPU frame times · resolution + internal tracing resolution · samples/bounces · VRAM + AS memory · DXR tier · known differences · UI/input/audio/simulation/save regression notes · logs + exact commit/build config.

Scene data is local-only and never committed; only the capture record (text) and non-proprietary metadata are kept in `docs/`.

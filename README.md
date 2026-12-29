# VitaTBDR

Clean-room MIT **data-driven PowerVR SGX543 TBDR optimizer** (`vitatbdr.suprx`) for PlayStation Vita.

`VitaTBDR` lets you strip redundant MSAA, kill wasted `FORCE_LOAD` / `FORCE_STORE` depth-stencil traffic, halve `DF32` depth stride, downscale fillrate-heavy render targets (SGX543 16px tile-aligned), and pace 30/60 FPS on GPU-bound retail Vita titles, Unity ports, or `vitaGL` ports via per-TitleID `.ini` profiles — with **zero binary patching or source recompilation**.

## Features

- **100% Clean-Room MIT / VitaSDK:** Built with `-nostdlib` + `taihen_stub` + standard VitaSDK stubs.
- **Freestanding Shared Rule Engine (`vtbdr_config.c`):** Zero-heap INI parser and per-pass matcher shared identically between host unit tests and the `-nostdlib` `.suprx` plugin.
- **Per-TitleID Configuration:** Loads `ux0:data/VitaTBDR/default.ini` followed by `ux0:data/VitaTBDR/<TITLEID>.ini` (or `ur0:data/VitaTBDR/`).
- **Declarative `[pass_0]`..`[pass_15]` Rules:** Match render passes by width/height range, color format (`rgba8`, `rgb565`, `fp16`), and MSAA mode (`none`, `2x`, `4x`), then override MSAA, depth load/store policy, resolution scale percentage, or pass skip.
- **Pass Discovery Logger:** Set `log_passes = 1` to dump observed render-target and pass signatures to `ux0:data/VitaTBDR/<TITLEID>_passes.log`.

## Installation (PS Vita / TaiHEN)

1. Copy `vitatbdr.suprx` to `ur0:tai/vitatbdr.suprx`.
2. Add under your target TitleID (or `*ALL`) in `ur0:tai/config.txt`:
   ```ini
   *PCSG00000
   ur0:tai/vitatbdr.suprx
   ```
3. Place `ux0:data/VitaTBDR/<TITLEID>.ini` (see [`presets/example_3d_title.ini`](presets/example_3d_title.ini)).

## Build

```bash
# Host unit tests (rule parser & pass matcher)
cmake -S . -B build-host -DVITATBDR_HOST_ONLY=ON -DCMAKE_BUILD_TYPE=Release
cmake --build build-host -j
ctest --test-dir build-host --output-on-failure

# PlayStation Vita (.suprx)
cmake -S . -B build-vita -DCMAKE_TOOLCHAIN_FILE="$VITASDK/share/vita.toolchain.cmake" -DCMAKE_BUILD_TYPE=Release
cmake --build build-vita -j
```

## License

MIT — Copyright (c) 2026 Sophie (`hypnomalice`).

# Ray Tracing for Wild Hearts (RTWH)

**Ray Tracing for Wild Hearts (RTWH)** is a rendering enhancement project for **WILD HEARTS**, shipped as a single `dxgi.dll`.

This release (**v0.2**) contains the **field-object LOD fix**: static field objects — trees, staircases, railings, piles of rubble and similar props — keep their full detail instead of dropping to tiny low-poly proxies, popping in/out, or disappearing close to the camera. It applies at **any graphics preset** (Low / Medium / High) and survives resetting graphics settings. Ray-tracing and culling modules are planned for later releases.

> **v0.2 supersedes v0.1.** v0.1 modified the wrong hidden graphics field (`RLRSampleScale`, +0x68) and only worked when the game already had High/Medium model quality saved. v0.2 raises the verified control: **`CGameHardwareDependentGraphicsConfig.modelQualityID`** (+0x28) to at least **3**.
>
> **Status:** experimental test build, verified on **WILD HEARTS 1.0.3.3 (Steam)** at 1080p on an RTX 4060 Ti 8 GB at High and lowest presets.
> Use at your own risk. Not affiliated with Koei Tecmo or EA.

## What it fixes

- Trees, staircases, railings, piles of rubble and other static field meshes keep their full detail at near/mid distances instead of collapsing into 1–6 index proxy LODs, popping in/out, or disappearing.
- Works on all graphics presets, including the hardware-default / Low rows where the game ships `modelQualityID = 2`.
- The floor is re-applied every time the game loads its graphics config, so it survives changing graphics settings in-game and in-game "restore defaults".

## How it works

- `dxgi.dll` is a drop-in proxy placed next to `WILD HEARTS.exe`. It forwards all 20 DXGI exports to the system `dxgi.dll`.
- At startup it hooks the game's graphics-config loader (`0x1438cf3c0` in WILD HEARTS 1.0.3.3) and raises
  `CGameHardwareDependentGraphicsConfig.modelQualityID` (struct offset `+0x28`) to at least the configured floor (default **3**, the High-preset model quality).
  The hardware-default row loads `modelQualityID = 2`, which makes static field objects switch to tiny proxy LODs close to the camera.
- Confirmed by controlled in-game A/B runs (field-named config overrides in our test builds):
  - forcing `RLRSampleScale` (+0x68) back to 1.0 → **still fixed** (not the cause);
  - forcing `modelQualityID` (+0x28) from 3 → 2 with every other High-preset field intact → **vanilla regression**;
  - raising `fieldObjectLODDistScale` (+0x74) to 4.0 while `modelQualityID = 2` → **still broken** (does not substitute).
- The hook is **prologue-validated**: if `WILD HEARTS.exe` does not match the supported build, the hook is skipped (fail-closed) and nothing changes.
- No game installation files are modified. No anti-cheat / DRM bypass. The game saves its own graphics settings in user data; it has been observed to persist the raised value after RTWH runs, so after removing the mod the effect may stay until graphics settings are reset to defaults.

## Installation

1. Open the game folder: **Steam → WILD HEARTS → Manage → Browse local files → `00_game\target_origin\ex\`**
   (the folder that contains `WILD HEARTS.exe`).
2. If a `dxgi.dll` already exists in that folder (for example from OptiScaler, ReShade, or another DLSS/upscaler mod), back it up and remove it — only one `dxgi.dll` can be loaded.
3. Copy **`dxgi.dll`** and **`rtwh.ini`** into that folder (overwrite the old v0.1 files if present).
4. Launch the game normally.

No other files or external runtimes are needed.

## Verifying the fix is active

Check `%LOCALAPPDATA%\RTWH\logs\m1_trace.log`. On a working install it starts with lines like:

```text
config: ...\rtwh.ini ... model_quality_floor=3 ...
probe: init base=0x140000000 lodfix=1/1 probe_hooks=0/9 probe=off
probe: cfgfix idx=3 modelQualityID(+0x28) 2 -> 3
probe: cfgnamed idx=3 preset=2 model=3 ... [override]
probe: cfgnamed idx=0 preset=3 model=3 ... [override]
```

- `lodfix=1/1` means the fix hook was installed.
- `probe: cfgfix idx=3 modelQualityID(+0x28) 2 -> 3` is the hardware-default row being raised from 2 to 3.
- If the saved user row has `modelQualityID < 3`, an extra `probe: cfgfix idx=0 modelQualityID(+0x28) N -> 3` line appears. If your saved row already has 3 (High preset), `idx=0` loads with `model=3` and no floor line is needed.
- If the log shows `probe: skip gfx_cfg ... prologue mismatch`, the game version is not the one this build supports.

## Configuration (`rtwh.ini`)

Config lookup order (first existing file wins):

1. `%RTWH_CONFIG%` — optional explicit full path
2. `<game folder>\rtwh.ini` — next to `dxgi.dll`
3. `%LOCALAPPDATA%\RTWH\rtwh.ini` — per-user fallback

Active setting:

- `model_quality_floor=3` — minimum value for `modelQualityID` (+0x28) applied when the game loads each graphics-config row
  (default `3` even if the key is omitted; values clamp to 0..3; `0` disables the fix). `3` is the High-preset model quality and was verified at ~60 fps on an RTX 4060 Ti 8 GB.
- A leftover `field_lod_dist_scale` line from v0.1 is harmless and ignored by v0.2.

The default `rtwh.ini` also documents all optional diagnostic / developer keys as comments (`engine_probe`, `engine_lod_*`, `cfg_*` sweep overrides, `lod_*`, `diag*`, `wmesh*`, `trace_*`, `inject*`, `dump_shaders`). They are **off by default**; leave them commented for normal play.

### Config sweep overrides (`cfg_*`, developer diagnostics)

Applied in memory to every graphics-config row at load, **after** `model_quality_floor` — so `cfg_model_quality_id=2` deliberately disables the fix for A/B testing. `-1` (int) / `0` (float) leaves a field unchanged. Values with `[brackets]` are the range observed in game rows; floats are positive multipliers with `1.0` = row default.
Status: **[verified]** measured by A/B run · **[observed]** value seen in game rows, effect inferred from the field name · **[untested]** not yet A/B tested.

| Key | Offset | Type | Values | Controls | Status |
|---|---:|---|---|---|---|
| `cfg_preset_id` | +0x24 | int | 0 = lowest preset, 2 = hardware-default row, 3 = High preset, 4 = old low/custom row `[0..4]` | graphics preset identifier | observed |
| `cfg_model_quality_id` | +0x28 | int | 1 = lowest row, 2 = hardware-default row, 3 = High/default `[1..3]` | model / field-object LOD distance; `<=2` collapses trees/stairs/rubble to tiny proxy LODs, 3 fixes it | **verified** (runs 47, 50) |
| `cfg_texture_filtering_id` | +0x2c | int | 0 = lowest, 1 = hardware/low, 2 = High `[0..2]` | texture filtering quality tier | observed |
| `cfg_shadow_quality_id` | +0x30 | int | 0 = lowest, 1 = hardware/low, 2 = High `[0..2]` | shadow quality tier | observed |
| `cfg_reflection_quality_id` | +0x34 | int | 0 = lowest, 1 = hardware/low, 2 = High `[0..3 valid]` | reflection quality tier; loader resets values >3 to 1 | observed |
| `cfg_gi_id` | +0x38 | int | 0 = lowest, 1 = hardware/low, 2 = High `[0..2]` | global illumination quality tier | observed |
| `cfg_cloud_quality_id` | +0x3c | int | 0 = lowest, 1 = hardware/low, 2 = High `[0..2]` | cloud quality tier | observed |
| `cfg_particle_visible_id` | +0x48 | int | 0 = lowest, 1 = hardware/low, 2 = High `[0..2]` | particle density in-game | observed |
| `cfg_procedural_density_id` | +0x4c | int | 0 = lowest, 1 = hardware/low, 2 = High `[0..2]` | procedural placement density for procedurally generated elements such as low vegetation | observed |
| `cfg_enable_hdr` | +0x59 | 0/1 | 0 = off, 1 = on (0 in all sampled rows) | HDR toggle | observed |
| `cfg_enable_motion_blur` | +0x5a | 0/1 | 0 = off, 1 = on (hardware/High = 1; lowest/old low = 0) | motion blur toggle | observed |
| `cfg_enable_ao` | +0x5b | 0/1 | 0 = off, 1 = on (hardware/High/old low = 1; lowest = 0) | ambient occlusion toggle | observed |
| `cfg_enable_dof` | +0x5c | 0/1 | 0 = off, 1 = on (hardware/High = 1; lowest/old low = 0) | depth of field toggle | observed |
| `cfg_rlr_sample_scale` | +0x68 | float | 1.0 default; 1.0 and 4.0 tested | `RLRSampleScale`; exact meaning unresolved (RLR sampling scale); no effect on the LOD bug | **verified for LOD** |
| `cfg_shadow_clip_scale` | +0x6c | float | 1.0 default | scales shadow clip / draw distance | untested |
| `cfg_field_clip_scale` | +0x70 | float | 1.0 default | scales field-object clip / draw distance | untested |
| `cfg_field_lod_scale` | +0x74 | float | 1.0 default; 4.0 tested at model=2 | `fieldObjectLODDistScale`; 4.0 did **not** fix proxy LODs at `modelQualityID=2`; standalone effect untested | **verified negative** |

Field offsets were verified from the graphics-config loader (`0x1438cf3c0`, WILD HEARTS 1.0.3.3); the values above summarize the development test runs 46–50.

Logs are written to `%LOCALAPPDATA%\RTWH\logs\` (`m1_trace.log`, `proxy.log`). Shader dumps (only if `dump_shaders=1`) go to `%LOCALAPPDATA%\RTWH\shaders`.

## Uninstall

Delete `dxgi.dll` and `rtwh.ini` from the game folder. Logs and optional saved shader dumps can be removed from `%LOCALAPPDATA%\RTWH`.

## Compatibility and limitations

- Built and tested for **WILD HEARTS 1.0.3.3 (Steam)**, `WILD HEARTS.exe` SHA-256
  `0BF9351077D04F1D94F23D66D378629BC8213E54FDE2C6C19C0A22B75C238C53`.
  Other game versions or storefronts are untested; the hook fails closed if the executable does not match.
- 64-bit Windows 10/11, Direct3D 12 GPU.
- Conflicts with other `dxgi.dll` mods (OptiScaler, ReShade-as-dxgi, etc.).
- Tested in single-player only.
- The floor uses the High-preset model quality (`modelQualityID = 3`); the fix re-applies at game startup. If you lower the preset in-game during a session, restart the game to re-apply the floor.

## Build from source

Requirements: Visual Studio C++ build tools (x64), Windows SDK with `dxc.exe`, Python 3.

```powershell
powershell -ExecutionPolicy Bypass -File RTWH\src\proxy\build_proxy.ps1
```

Outputs `build\proxy\dxgi.dll` and the smoke harness `build\proxy\proxy_smoke.exe`.
Run the smoke test with:

```powershell
build\proxy\proxy_smoke.exe build\proxy\dxgi.dll
```

The release binary was built from the included source.

## Reporting issues

Please open a GitHub issue with:

- GPU and driver version, in-game graphics settings
- Game version / storefront and where it happened
- `%LOCALAPPDATA%\RTWH\logs\m1_trace.log` and `proxy.log`

## License

RTWH — Ray Tracing for Wild Hearts is released under the **MIT License** (see [`LICENSE`](LICENSE)).

Third-party components:

- [MinHook](https://github.com/TsudaKageyu/minhook) — BSD 2-Clause, see `RTWH/third_party/minhook/LICENSE.txt`
- [meshoptimizer](https://github.com/zeux/meshoptimizer) — MIT, see `RTWH/third_party/meshoptimizer/LICENSE.md`
- KTGL type database reference from the open-source RDBExplorer project (MrIkso) — MIT, see `RTWH/tools/assets/ref/RDBExplorer_LICENSE.txt`

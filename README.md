# Ray Tracing for Wild Hearts (RTWH)

**Ray Tracing for Wild Hearts (RTWH)** is a rendering enhancement project for **WILD HEARTS**, shipped as a single `dxgi.dll`.

This release (**v0.2.1**) contains the **field-object LOD fix** plus a **minimal, compatible release build** for use alongside OptiScaler, ReShade and other D3D12 mods. Static field objects — trees, staircases, railings, piles of rubble and similar props — keep their full detail instead of dropping to tiny low-poly proxies, popping in/out, or disappearing close to the camera. It applies at **any graphics preset** (Low / Medium / High) and survives resetting graphics settings. Ray-tracing and culling modules are planned for later releases.

> **v0.2.1 (compatibility / performance):** v0.2 installed a full D3D12 observer hook layer (38 MinHook detours) even with diagnostics off. Stacked with OptiScaler/ReShade that caused measurable framerate drops. v0.2.1's default build installs **only the in-engine graphics-config hook** and no D3D12 hooks at all (diagnostic D3D12 hooks load only when developer keys such as `engine_probe=1` are enabled). It also works as OptiScaler's original DXGI plugin: put the same `dxgi.dll` in `<game folder>\plugins\dxgi.dll` (OptiScaler stable 0.9.5) or `<game folder>\OptiScaler\plugins\dxgi.dll` (nightly builds), with OptiScaler itself running as `dxgi.dll`. Tested with OptiScaler stable 0.9.5 + chain layout; note that OptiScaler nightly build 20261228 had its own framerate regression (switch to stable 0.9.5).
>
> **v0.2 supersedes v0.1.** v0.1 modified the wrong hidden graphics field (`RLRSampleScale`, +0x68) and only worked when the game already had High/Medium model quality saved. The verified control is **`CGameHardwareDependentGraphicsConfig.modelQualityID`** (+0x28), raised to at least **3**.
>
> **Status:** experimental test build, the fix verified on **WILD HEARTS 1.0.3.3 (Steam)** at 1080p on an RTX 4060 Ti 8 GB at High and lowest presets. v0.2.1 keeps the same fix with the minimal hook footprint.
> Use at your own risk. Not affiliated with Koei Tecmo or EA.

## What it fixes

- Trees, staircases, railings, piles of rubble and other static field meshes keep their full detail at near/mid distances instead of collapsing into 1–6 index proxy LODs, popping in/out, or disappearing.
- Works on all graphics presets, including the hardware-default / Low rows where the game ships `modelQualityID = 2`.
- The floor is re-applied every time the game loads its graphics config, so it survives changing graphics settings in-game and in-game "restore defaults".

## How it works

- At startup RTWH hooks the game's graphics-config loader (`0x1438cf3c0` in WILD HEARTS 1.0.3.3) and raises `CGameHardwareDependentGraphicsConfig.modelQualityID` (struct offset `+0x28`) to at least the configured floor (default **3**, the High-preset model quality). The hardware-default row loads `modelQualityID = 2`, which makes static field objects switch to tiny proxy LODs close to the camera.
- **Minimal default:** the release build installs only that one in-engine hook (`MinHook` on `WILD HEARTS.exe`). It does not hook D3D12, `CreateDXGIFactory`, presentation, or shaders. The full D3D12 observer layer (`rtwh_d3d12_hooks.cpp`) is used only when developer diagnostics are enabled (`engine_probe`, `diag`, `wmesh`, `lod_mode`, `inject`, `dump_shaders`, exec logging). That keeps RTWH out of the way of OptiScaler, ReShade, DLSS/FSR and Special K.
- `dxgi.dll` (standalone mode) is a drop-in proxy next to `WILD HEARTS.exe`: it forwards all 20 DXGI exports to the system `dxgi.dll`.
- The same DLL also exports `InitializeASI`. If you rename it to `RTWH.asi` and put it in OptiScaler's ASI `plugins` folder (`LoadAsiPlugins = true`), OptiScaler loads it as a pure in-process plugin without DXGI forwarding. No separate `.asi` file is shipped; the chained `plugins\dxgi.dll` layout above is the validated path.
- Confirmed by controlled in-game A/B runs (field-named config overrides in our test builds):
  - forcing `RLRSampleScale` (+0x68) back to 1.0 → **still fixed** (not the cause);
  - forcing `modelQualityID` (+0x28) from 3 → 2 with every other High-preset field intact → **vanilla regression**;
  - raising `fieldObjectLODDistScale` (+0x74) to 4.0 while `modelQualityID = 2` → **still broken** (does not substitute).
- The hook is **prologue-validated**: if `WILD HEARTS.exe` does not match the supported build, the hook is skipped (fail-closed) and nothing changes.
- No game installation files are modified. No anti-cheat / DRM bypass. The game saves its own graphics settings in user data; it has been observed to persist the raised value after RTWH runs, so after removing the mod the effect may stay until graphics settings are reset to defaults.

## Using with OptiScaler, ReShade and other mods

Only one file named `dxgi.dll` can be loaded from the game folder. RTWH v0.2.1 supports these layouts:

| Setup | How to install RTWH | Notes |
|---|---|---|
| **Standalone** (no OptiScaler) | `dxgi.dll` + `rtwh.ini` in the game folder | Replaces any other `dxgi.dll` in that folder. |
| **OptiScaler as `d3d12.dll`** (current RHI default) | Keep RTWH `dxgi.dll` + `rtwh.ini` in the game folder | ReShade can be loaded by OptiScaler: put `ReShade64.dll` (or `d3d12-ReShade64.dll`) in the game folder and set `LoadReshade = true` in `OptiScaler.ini`. |
| **OptiScaler as `dxgi.dll`** (chained; **validated with stable 0.9.5**) | Put RTWH `dxgi.dll` in OptiScaler's plugin folder: `<game folder>\plugins\dxgi.dll` (stable 0.9.5) or `<game folder>\OptiScaler\plugins\dxgi.dll` (some nightly builds). Put `rtwh.ini` next to it or in the game folder | OptiScaler loads that `dxgi.dll` as its original DXGI module and forwards DXGI calls to RTWH, which forwards to system DXGI and installs the engine hook. `rtwh.ini` is found in the plugin folder first, then the game folder. ReShade via OptiScaler `LoadReshade = true`. |
| **OptiScaler plugin (`RTWH.asi`, optional)** | Rename RTWH `dxgi.dll` to `RTWH.asi`, put it in OptiScaler's plugin folder, set `LoadAsiPlugins = true`, remove RTWH's `dxgi.dll` from the game folder | Same binary; skips DXGI forwarding and initializes via its `InitializeASI` export. Useful if you want OptiScaler/ReShade to own `dxgi.dll`. |
| **ReShade standalone (ReShade is `dxgi.dll`)** | Rename RTWH `dxgi.dll` to `RTWH.asi` and load it through an ASI loader, or try ReShade as `d3d12.dll` next to RTWH `dxgi.dll` | Two separate `dxgi.dll` files cannot both be loaded from the game folder. The OptiScaler `LoadReshade` route is the validated one. |

- **Use only one RTWH mode at a time** (game-folder `dxgi.dll`, chained plugin `dxgi.dll`, or renamed `RTWH.asi`).
- v0.1/v0.2 builds must **not** be used as an OptiScaler plugin/chained DLL: they install the heavy D3D12 observer layer and stack hooks on top of OptiScaler/ReShade (framerate drop). Use v0.2.1.
- Enabling any developer diagnostic key in `rtwh.ini` (for example `engine_probe=1`) turns the D3D12 observer hooks back on and should not be combined with OptiScaler/ReShade for normal play.

## Installation (standalone)

1. Open the game folder: **Steam → WILD HEARTS → Manage → Browse local files → `00_game\target_origin\ex\`**
   (the folder that contains `WILD HEARTS.exe`).
2. If a `dxgi.dll` already exists in that folder (for example from OptiScaler, ReShade, or another DLSS/upscaler mod), back it up and remove it — only one `dxgi.dll` can be loaded in that folder.
3. Copy **`dxgi.dll`** and **`rtwh.ini`** into that folder (overwrite old v0.1/v0.2 files if present).
4. Launch the game normally.

For OptiScaler/ReShade, follow the table above instead of replacing `dxgi.dll` (use the chained `plugins\dxgi.dll` / `OptiScaler\plugins\dxgi.dll`, or rename RTWH to `RTWH.asi` for OptiScaler's ASI loader).

No other files or external runtimes are needed.

## Verifying the fix is active

Check `%LOCALAPPDATA%\RTWH\logs\m1_trace.log`. On a working install it starts with lines like:

```text
config: ...\rtwh.ini ... model_quality_floor=3 ...
probe: init base=0x140000000 lodfix=1/1 probe_hooks=0/9 probe=off
rtwh: minimal mode: DXGI forward + engine config hook only (no D3D12 hooks)
probe: cfgfix idx=3 modelQualityID(+0x28) 2 -> 3
probe: cfgnamed idx=3 preset=2 model=3 ... [override]
probe: cfgnamed idx=0 preset=3 model=3 ... [override]
```

- `lodfix=1/1` means the fix hook was installed.
- `rtwh: minimal mode ...` confirms the release build is not installing D3D12 hooks (there should be **no** `install ID3D12Device::...` / `object hooks installed` lines).
- `probe: cfgfix idx=3 modelQualityID(+0x28) 2 -> 3` is the hardware-default row being raised from 2 to 3.
- If the saved user row has `modelQualityID < 3`, an extra `probe: cfgfix idx=0 modelQualityID(+0x28) N -> 3` line appears. If your saved row already has 3 (High preset), `idx=0` loads with `model=3` and no floor line is needed.
- In OptiScaler chain mode (RTWH `dxgi.dll` inside `plugins`), `proxy.log` shows the proxy module path ending in `\plugins\dxgi.dll` and `resolved=20/20`. In renamed `RTWH.asi` mode, `proxy.log` contains `RTWH plugin mode: InitializeASI -> engine config hook`.
- If the log shows `probe: skip gfx_cfg ... prologue mismatch`, the game version is not the one this build supports.

## Configuration (`rtwh.ini`)

Config lookup order (first existing file wins):

1. `%RTWH_CONFIG%` — optional explicit full path
2. `<folder of dxgi.dll>\rtwh.ini` (game folder, `plugins`, or `OptiScaler\plugins`)
3. `<WILD HEARTS.exe folder>\rtwh.ini`
4. `%LOCALAPPDATA%\RTWH\rtwh.ini` — per-user fallback

Active setting:

- `model_quality_floor=3` — minimum value for `modelQualityID` (+0x28) applied when the game loads each graphics-config row
  (default `3` even if the key is omitted; values clamp to 0..3; `0` disables the fix). `3` is the High-preset model quality and was verified at ~60 fps on an RTX 4060 Ti 8 GB.
- A leftover `field_lod_dist_scale` line from v0.1 is harmless and ignored by v0.2/v0.2.1.

The default `rtwh.ini` also documents all optional diagnostic / developer keys as comments (`engine_probe`, `engine_lod_*`, `cfg_*` sweep overrides, `lod_*`, `diag*`, `wmesh*`, `trace_*`, `inject*`, `dump_shaders`). They are **off by default**; leave them commented for normal play. Enabling diagnostics switches RTWH into observer mode and installs the D3D12 hooks again.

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

Delete `dxgi.dll` (and optional `RTWH.asi`) and `rtwh.ini` from wherever you installed them (game folder / `plugins` / `OptiScaler\plugins`). Logs and optional saved shader dumps can be removed from `%LOCALAPPDATA%\RTWH`.

## Compatibility and limitations

- Built and tested for **WILD HEARTS 1.0.3.3 (Steam)**, `WILD HEARTS.exe` SHA-256
  `0BF9351077D04F1D94F23D66D378629BC8213E54FDE2C6C19C0A22B75C238C53`.
  Other game versions or storefronts are untested; the hook fails closed if the executable does not match.
- 64-bit Windows 10/11, Direct3D 12 GPU.
- Tested in single-player only.
- The floor uses the High-preset model quality (`modelQualityID = 3`); the fix re-applies at game startup. If you lower the preset in-game during a session, restart the game to re-apply the floor.
- OptiScaler/ReShade layouts in the table above remove the v0.2 hook-stacking overhead; the exact combination depends on OptiScaler's own version/config.

## Build from source

Requirements: Visual Studio C++ build tools (x64), Windows SDK with `dxc.exe`, Python 3.

```powershell
powershell -ExecutionPolicy Bypass -File RTWH\src\proxy\build_proxy.ps1
```

Outputs `build\proxy\dxgi.dll` and the smoke harness `build\proxy\proxy_smoke.exe`. The same DLL can be renamed `RTWH.asi` for ASI loaders.
Run the smoke test with:

```powershell
build\proxy\proxy_smoke.exe build\proxy\dxgi.dll
```

The release binary was built from the included source.

## Reporting issues

Please open a GitHub issue with:

- GPU and driver version, in-game graphics settings
- Game version / storefront and where it happened
- Other mods in use (OptiScaler install name/config, ReShade, etc.)
- `%LOCALAPPDATA%\RTWH\logs\m1_trace.log` and `proxy.log`

## License

RTWH — Ray Tracing for Wild Hearts is released under the **MIT License** (see [`LICENSE`](LICENSE)).

Third-party components:

- [MinHook](https://github.com/TsudaKageyu/minhook) — BSD 2-Clause, see `RTWH/third_party/minhook/LICENSE.txt`
- [meshoptimizer](https://github.com/zeux/meshoptimizer) — MIT, see `RTWH/third_party/meshoptimizer/LICENSE.md`
- KTGL type database reference from the open-source RDBExplorer project (MrIkso) — MIT, see `RTWH/tools/assets/ref/RDBExplorer_LICENSE.txt`

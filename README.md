# SWAT 4 Smooth Interpolation Client Plugin (`Swat4Smooth`)

[English](README.md) | [简体中文](README.zh-CN.md)

> Created and released by **SWAT 4 Chinese Community** — Official Website: https://swat4.cn

A lightweight, **client-side-only** visual prediction-error smoothing plugin (`ddraw.dll` + `Swat4Smooth.ini`, comparable to CS2 `cl_smooth` / UE4 `NetworkSmoothLocation`) for **SWAT 4**. It eliminates jarring first-person camera teleports, rubber-banding snaps, and stair/crouch jitter caused by multiplayer server position corrections (`ClientAdjustPosition` / `ClientUpdatePosition`) and latency spikes.

It **never modifies any `.u`, `.utx`, or map files** and requires **zero server-side changes**, so it works **100% seamlessly on every LAN and Internet server** (zero package mismatch, zero MD5 kick).

## Supported Game Versions & Mods
- **SWAT 4** (1.0 / 1.1)
- **SWAT 4: The Stetchkov Syndicate** (TSS / `Swat4X.exe`)
- **SEF** and its derivative mods, **SSF**, **SAS**, and other multiplayer mods
- **100% compatible with other community plugins (order-independent chained hooking)**: uses `ddraw.dll` with lock-free atomic chained `0xE9` JMP detouring, coexisting cleanly alongside Swat4CnChat (`dinput8.dll`), Swat4ReplayRec (`msimg32.dll`), and Swat4MapScan (`winmm.dll`) in any load order.
- **100% compatible with graphics wrappers**: works directly alongside **ReShade**, **DXVK**, and **dgVoodoo2** (`d3d9.dll`) with zero renaming or chaining required.

## Supported Operating Systems
- **Windows 10 / Windows 11** (32-bit, 64-bit, ARM64): **Works out of the box** (no extra runtime required).
- **Windows 7 SP1 / Windows 8 / Windows 8.1** (32-bit, 64-bit): **Fully supported** (zero Win8+ Win32 kernel API dependencies).
  - *Note: On an unpatched original 2011 Windows 7 SP1 installation, if a missing `api-ms-win-crt-*.dll` dialog appears, install the official Microsoft **Visual C++ 2015–2022 Redistributable (x86)** or Windows Update **KB2999226**.*
- Windows XP / Vista are not supported.

## Key Features
- **Native Ping-Adaptive Smoothing (`100 – 200 ms`)**: Reads live `PlayerController.ExactPing` via UE2 reflection and smoothly adapts the horizontal time constant using a slow 1.5 s EMA with `clamp(55 + 0.45 × PingMs, AutoMinMs, AutoMaxMs)` — smooth and balanced for low-ping players, with extended buffering for cross-region high-ping play:
  | Live Latency (`ExactPing`) | Adaptive Horizontal Time | ~95% Settle Time |
  | :---: | :---: | :---: |
  | `≤ 100 ms` (Local / Low Ping) | **`100 ms`** (floor) | ~0.20 s |
  | `140 ms` | **`118 ms`** | ~0.23 s |
  | `180 ms` | **`136 ms`** | ~0.27 s |
  | `240 ms` | **`163 ms`** | ~0.32 s |
  | `≥ 322 ms` (Cross-Region High Ping) | **`200 ms`** (cap) | ~0.40 s |
- **Automatic Multiplayer-Only Activation**: Checks native `Pawn.Role == ROLE_AutonomousProxy`; **Singleplayer campaigns, Listen-Server hosts (`ROLE_Authority`), and dedicated server binaries (`DedicatedServer.exe` / `UCC.exe`) stay 100% dormant**.
- **Analytic Critically Damped Spring + High-Frequency `C¹` Anti-Tremor Mode**: Standard corrections use strict monotonic non-overshoot clamping (zero rebound); when high-frequency 180° opposing flips occur (such as moving with WASD while rapidly crouching), the horizontal spring seamlessly engages a `C¹` velocity-continuous low-pass turbulence mode paired with a post-tick `PlayerCalcView` uncaptured-jump safety net, eliminating irregular screen tremor.
- **Decoupled Vertical Guard (`100 ms` Lock + Heavy Rapid-Crouch Softening)**: Vertical Z-axis decay is independently locked to `100 ms` to match UE2's native `Pawn.UpdateEyeHeight` curve (`10 * dt`). Single crouch taps stay crisp with zero dip, while continuous rapid-crouch bursts smoothly soften into a 2nd-order low-pass spring without interfering with jumping or falling.
- **100% First-Person Arms, Weapon (`Hands`) & FRTE Scope/ADS Reticle Sync**: Synchronizes the main camera, first-person viewmodel (with visual-aligned `ViewInertia` so server snaps never trigger false weapon-housing drift), FRTE's separate 3D scene ADS reticle layer (`FRTEADSReticle` / `SceneReticle`), and PIP scope portals (`ScopeScreen` / `PIPScreen`) in exact per-frame lockstep — eliminating floating or desynced optic reticles in FRTE.
- **Static-World Anti-Wall-Clip Sliding + Per-Frame Cache**: Traces strictly against static level geometry (`0x0084`, ignoring door collision cylinders and dynamic actors) with wall-plane tangent sliding and never hard-wipes the smoothing buffer; per-frame caching eliminates redundant `SingleLineCheck` raycasts when UE2 invokes `PlayerCalcView` multiple times on the same tick.
- **Alt+Tab / Hitch Safety & Live Hotkeys**: Frames longer than `250 ms` safely flush residual offsets; press **`F9`** in-game to toggle ON/OFF live and **`F10`** to hot-reload `Swat4Smooth.ini` with colored status hints in the native chat panel (`HUDPage.ChatPanel.AddChat`). Ships with `DebugLog=0` for zero disk I/O.

## Installation
Copy **`ddraw.dll`** and **`Swat4Smooth.ini`** into the folder containing **`Swat4X.exe`** or **`Swat4.exe`**:

1. **SWAT 4X (TSS) / SEF & derivative mods / SSF / SAS & other TSS mods**:
   Place both files into **`SWAT4\ContentExpansion\System\`** (next to `Swat4X.exe` — *note: mod launchers execute `ContentExpansion\System\Swat4X.exe`, so do not put them inside `SEF\System\`*).
2. **SWAT 4 Base Game (1.0 / 1.1)**:
   Place both files into **`SWAT4\Content\System\`** (next to `Swat4.exe`).

Launch the game normally and join any multiplayer server — smoothing activates automatically.

## Uninstallation
Simply delete `ddraw.dll` and `Swat4Smooth.ini` (plus `Swat4Smooth.log` if debug logging was enabled) from the `System` folder.

## In-Game Controls
- **`F9` (Live Toggle)**: Toggle smoothing ON / OFF anytime in multiplayer for instant A/B comparison. A colored confirmation prints in the lower-left chat box:
  - `[Swat4Smooth] ON (Auto 118ms | Ping 140ms)`
  - `[Swat4Smooth] OFF`
- **`F10` (INI Hot-Reload)**: Edit and save `Swat4Smooth.ini`, then press **`F10`** in-game to apply new settings immediately without restarting SWAT 4.

## Configuration (`Swat4Smooth.ini`)
- `Enabled=1`: Master switch (`1` = enabled, `0` = disabled).
- `AutoSmooth=1`: Automatically scale horizontal smoothing from live `ExactPing` (`1` = adaptive, `0` = fixed `SmoothTimeMs`).
- `AutoMinMs=100`: Adaptive smoothing lower bound in milliseconds (`20`–`200`, default `100`).
- `AutoMaxMs=200`: Adaptive smoothing upper bound in milliseconds (`AutoMinMs`–`250`, default `200`).
- `SmoothTimeMs=100`: Fixed horizontal time constant in milliseconds (`10`–`300`; used when `AutoSmooth=0` or before first ping sample).
- `MaxSmoothDist=128`: Maximum correction distance to smooth in Unreal Units (~2.5 m); larger jumps (spawns, teleports, spectate) snap cleanly.
- `MinSmoothDist=0.25`: Ignore micro-jitter smaller than this threshold in Unreal Units (~0.5 cm).
- `AntiWallClip=1`: Static-world camera wall-clip protection with tangent sliding (recommended `1`).
- `WallClipExtent=0.0`: Trace extent in Unreal Units (default `0.0` to avoid doorframe/wall-skin grazing hits).
- `SmoothVertical=1`: Smooth Z-axis stair/crouch snaps (`1` = on, `0` = horizontal XY only).
- `ToggleKey=F9`: Live toggle hotkey (`F1`–`F12`, or `0` to disable).
- `ReloadKey=F10`: Live INI reload hotkey (`F1`–`F12`, or `0` to disable).
- `ShowToggleHint=1`: Show colored chat-box confirmation on toggle/reload (`1` = on, `0` = silent).
- `DebugLog=0`: Default `0` (zero disk writes); set to `1` to write `Swat4Smooth.log` next to `ddraw.dll` for troubleshooting.
- `VerboseLog=0`: Log every single correction event (only use with `DebugLog=1` for deep debugging; keep `0` normally).

## Building from Source
Complete C++ source code is included under `src/`. With [Zig](https://ziglang.org/) installed, run from the plugin root folder:
```powershell
.\src\build.ps1
```

## Prebuilt Binaries
Download the ready-to-use `ddraw.dll` package from [GitHub Releases](https://github.com/Jaylin-P/SWAT-4-Smooth-Interpolation-Plugin/releases).

## Feedback & Support
If you encounter any issues or bugs, please send feedback to [support@swat4.cn](mailto:support@swat4.cn) — and please attach any supporting files (such as screenshots, clips, `Swat4Smooth.log`, or reproduction steps) if available.

## License
Released under the [MIT License](LICENSE).

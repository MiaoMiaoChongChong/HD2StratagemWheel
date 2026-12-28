# HD2StratagemWheel — Real-Time Stratagem Wheel for HELLDIVERS™ 2

<p align="center">
  <a href="README.md">简体中文</a> · <strong>English</strong>
</p>

A lightweight, native C++20 external stratagem wheel, gamepad helper, and Hellpod auto-equip assistant for **HELLDIVERS™ 2**. Built around **zero-GPU-interference Safe GDI capture + optional native Win10/11 WGC FP16 HDR capture + real-time HUD arrow recognition + live Wiki database cross-checking** — **zero memory reading, zero game injection**, self-maintaining stratagem database, and uninterrupted sprinting while calling stratagems.

- **Ultra-Lightweight**: Single native executable (~1.1 MB with embedded multi-resolution icon) using a system tray icon + Windows 11 built-in WebView2 dark settings UI — no 200 MB Electron runtime.
- **Full Bilingual UI (EN / ZH)**: Supports instant one-click switching between **English** and **Simplified Chinese** from the bottom-left sidebar or the **Wheel & Controls** page — live-updating the settings panel, Direct2D wheel overlay (with English wrapping & truncation), system tray menu, status banner, and logs.
- **Zero Memory Reading / Zero Injection**: Pure external transparent layered overlay (software Direct2D + `UpdateLayeredWindow`) + standard Windows hardware scan-code input (`SendInput` with `KEYEVENTF_SCANCODE`).

---

## Preview

<p align="center">
  <img src="docs/images/wheel-preview.png" alt="Stratagem Wheel Overlay Preview" width="560" />
</p>
<p align="center"><sub>Wheel overlay preview rendered directly by the software Direct2D surface using locally cached in-game icons (composited transparently over the live game).</sub></p>

| Overview & Live Status | Wheel & Controls |
| :---: | :---: |
| ![Overview & Live Status](docs/images/settings-overview.png) | ![Wheel & Controls](docs/images/settings-wheel.png) |

| 4 Loadout + 6 Custom Slots | Self-Maintaining Stratagem DB & Wiki Sync |
| :---: | :---: |
| ![4 Loadout + 6 Custom Slots](docs/images/settings-slots.png) | ![Stratagem DB & Wiki Sync](docs/images/settings-wiki.png) |

---

## Key Features

### 1. Dual Wheel Modes & Pinned Sector Muscle Memory
- **Live HUD Scan Mode (Default)**: Hold/tap your stratagem menu key (default `Left Ctrl`) to scan the top-left HUD in real time and populate a dynamic N-sector wheel with **all currently available stratagems** (your 4 loadout slots + free global/event stratagems + contextual mission stratagems like Hellbomb / SEAF / Drills). Cooling-down or unavailable entries are filtered automatically, and each sector displays a crisp live-cropped in-game icon. Includes **peripheral-vision live sync feedback**: opens at 0 ms with a dimmed cached preview + rotating cyan inner-ring radar arc (preserving instant muscle memory), snaps to 100% brightness with a 260 ms lock-on confirmation pulse the moment live verification completes (emerald for normal, electric violet for Cognitive Disruptor), switches to an amber unverified warning with calm recovery polling under Stratagem Jammers / Ion Storms, refreshes cooldowns in-place when aiming early on an unchanged layout, and prompts "Center to Refresh" if the loadout changed.
- **Pinned Sector Angles + Live Cooldown Countdown Calibration & Progress Arcs (Optional, Off by Default)**: Anchors core loadout stratagems to fixed radial angles for muscle memory while showing cooling-down items dimmed and non-selectable (**Reinforce** has no cooldown timer and stays callable). Uses a **two-phase async HUD cooldown reader** (+0 ms added call/open latency) that reads real `MM:SS` timers from the top-left HUD, distinguishes **Cooldown**, **Inbound/Active** (ball drop & barrage duration), and **Depleted** states across languages, and renders lightweight outer-rim countdown progress arcs with exact timers (falling back to `~M:SS` library estimates when uncalibrated, automatically adapting to ship-upgrade cooldown reductions and orbital modifiers, and resetting instantly on ready). Also supports **verified-on-sight silent preloading** of your 4 loadout slots + Resupply (zero ghost sectors). One-shot/contextual yellow mission stratagems (Hellbomb, Drills, SEAF, Eagle Rearm, etc.) are automatically exempted, and `F8` Hellpod loadout scans / `F9` auto-equip automatically clear previous-mission caches and pinned sectors.
- **Enemy anti-air fire (Simplified Chinese game HUD)**. In Live HUD Recognition mode, enable **Pin Mission Sector Angles** under **Wheel & Controls**. When the game reports an anti-air block, affected Eagle and Buzzard sectors dim and show an orange **AA** badge. Overview also shows the reason. The wheel restores each call when its input arrows reappear on the HUD.
- **4 Loadout + 6 Custom Fixed Slots Mode**: Switchable fixed-layout mode with `F8` Hellpod loadout scanning, one-click sync from your last mission, or manual assignment. **All 6 custom slots can also be bound to standalone keyboard or mouse side-button direct hotkeys in any mode.**
- **Multi-Profile Management**: Create, switch, rename, and delete full configuration profiles (mode, 4+6 slots, hotkeys, wheel feel, and crosshair) — also switchable directly from the system tray menu.

### 2. Real-Time HUD Arrow Recognition & Cognitive Disruptor Adaptation
- **4K HDR & Pure-White Overexposed Sky Ready**: Defaults to a **3-mode Auto HDR capture policy + pure-software Direct2D overlay** (persistent foreground `WS_VISIBLE` with `SourceConstantAlpha=0` standby to preserve 160 Hz FreeSync/VRR/DirectFlip without DWM/MPO plane switching). In **Auto** mode (default), a single persistent **Windows Graphics Capture (`R16G16B16A16Float`)** session with wide-headroom scRGB tone mapping activates only when both in-game `hdr_enabled = true` and Windows HDR are enabled — otherwise staying on pure zero-GPU GDI (with optional manual Force GDI / Force WGC HDR overrides), plus one-click icon-cache reset and opt-in debug capture / file logging (`app.log`) switches.
- **Zero-Block Async Pipeline & High-Precision Macro Timing**: Screen capture, HUD recognition, and debug PNG saving run on dedicated background worker threads so the UI and low-level hooks never stall. 4K single-frame recognition takes **~3.5 ms** (~7 ms on pure-white overexposed sky fallback), and macro playback uses high-resolution waitable timers exempt from Win11 background timer throttling.
- **Multi-Channel Recognition**: Combines `cmin = min(R,G,B)` integral-image local contrast, continuous grayscale NCC, 2D regular-grid rescanning, and dark-shadow recovery for clipped 255/255 HDR skies — resolution- and language-independent, with Day-0 passthrough for brand-new game stratagems not yet listed on the Wiki.
- **Full Illuminate Cognitive Disruptor Adaptation**: Detects Cognitive Disruptors via dark-red HUD header detection, crisp unknown codes, border-color mismatches, and **icon-vs-code conflicts**, recovering true stratagem names & pinned-sector bindings through **16×16 curtain-invariant icon identity matching**. Tracks the exact **2.004 s scramble period & ~200 ms wipe window** with anti-wipe double-frame verification, an inner-ring countdown arc with coral-red wipe warnings, **optional zero-close `Ctrl` hold-extend auto-defer** (exploiting HD2's Arrow-#1 freeze mechanic with 0 ms menu reopen animation and instant RMB / `Esc` / Open-Key cancel), live-only direct hotkey protection, and self-healing cross-Wiki icon cache purging.

### 3. Hellpod One-Click Auto-Equip (Works in All Wheel Modes)
- Dedicated **Hellpod Auto-Equip** sidebar tab that works seamlessly in **both Live HUD Scan and 4+6 modes**.
- **Multi-Preset Loadouts + Multi-Select Batch Actions + Visual Icon Picker + Share Codes (`HD2L1:...`)**: Create, switch, rename, delete, or **multi-select batch delete / batch share** Hellpod loadout presets with crisp local stratagem icons rendered across the Settings UI via WebView2 virtual host mapping (preset thumbnails, 4-slot cards, searchable picker grid, Overview HUD chips, 4+6 slots, and library table). Copy or import single or multi-line batch `HD2L1:...` loadout share codes in one click (automatically extracts codes from chat messages and filters out invalid/mission stratagems).
- **In-Game Hellpod Quick-Pick Overlay (Unified Default `F9`, Zero Alt-Tab)**: Press `F9` on the Hellpod screen to open a pure-software Direct2D preset picker overlay displaying each preset's 4 stratagem icons (`WS_EX_NOACTIVATE`, `WDA_EXCLUDEFROMCAPTURE`). Scroll smoothly through large preset lists with the mouse wheel (decoupled from hover so it never flickers), or press **`1–9`**, arrow/`PageUp·PageDown` + `Enter`, or click a preset card to immediately switch and start auto-equip; press `Esc`, right-click, or `F9` again to close.
- **Pure-Visual Auto-Scrolling & 4K HDR Shape Verification**: Dynamically detects and locks the local player's column across P1–P4 (immune to 4-player squad teammates and wide tooltip popups); uses dense coarse scanning + **30×30 Sobel luminance-gradient `#1` full-library edge matching** (immune to 4K HDR overexposure and in-game vs. Wiki RGB bias) with verified mouse-wheel/arrow-key scrolling.
- **Smart Slot-by-Slot Replacement (e.g., `ABCD → EBGF`)**: Reads all 4 loadout slots using exact 16:9 geometry + Sobel edge verification, skips already-equipped targets, and automatically clicks open the next unwanted slot whenever replacing filled slots closes the picker. Press `F9` either on the closed Hellpod screen or with the stratagem list already open.
- **In-Game Tactical Status Banner & Accidental-Bump-Proof Abort**: Displays a pure-software Direct2D click-through banner at the top-center of the game (`WDA_EXCLUDEFROMCAPTURE`, invisible to screen capture, never steals focus) showing live progress. Moving the mouse alone will not accidentally cancel auto-equip; press **any keyboard key (`Esc` / `F9`), right-click, or Alt-Tab out** at any time to abort immediately.

### 4. Native XInput Gamepad Support (Off by Default, Toggleable)
- Works with Xbox controllers and XInput-mapped pads (Steam Input / DS4Windows) via a dedicated **Gamepad (XInput)** tab.
- Bind **LB / RB / Back / Start / L3 / R3 / D-Pad** to open the wheel (Hold or Toggle), aim sectors with Left/Right Stick featuring **180 ms flick-release grace** (prevents accidental cancels if your thumb relaxes right before releasing LB), optional dedicated confirm & repeat-last buttons, and **LT aim integration with the tactical crosshair overlay**.
- Adaptive low-CPU idle sleep when inactive or tabbed out; simultaneous stick movement + hardware scan-code stratagem input keeps running uninterrupted.

### 5. Self-Maintaining Stratagem Database & One-Click Wiki Icon Fetch
- Ships with an up-to-date local stratagem database (`data/stratagems.json`).
- Native WinHTTP client incrementally syncs new stratagems and code updates directly from `https://helldivers.wiki.gg/api.php` Cargo API while preserving localized names and custom entries.
- **One-Click Missing Wiki Icons**: Downloads official `.svg` icons from `helldivers.wiki.gg` independently of `icon_cache/` and rasterizes them offline via pure-software Direct2D 1.3 (`D3D_DRIVER_TYPE_WARP`, zero hardware GPU contact) into `data/wiki_icons/`. The Settings UI, 4+6 wheel, and in-game loadout quick-pick overlay prioritize clean, badge-free Wiki icons first, falling back to local in-game captures (`data/icon_cache/`) when a Wiki icon is unavailable.

### 6. Optional Tactical Crosshair Overlay (Off by Default)
- Designed for weapons without a 3rd-person reticle (such as the APW-1 Anti-Materiel Rifle).
- Independent 128×128 pure-software Direct2D layered surface with persistent `WS_VISIBLE` + `SourceConstantAlpha=0` standby (zero GPU impact, preserves VRR/FreeSync), observing RMB aim and MMB scope toggles via **Raw Input** (compatible with nProtect GameGuard without Administrator privileges), plus XInput LT aim support.
- 4 styles (Dot / Cross / Circle+Dot / T-Post), customizable color/size/thickness/gap/opacity/HDR outline/pixel offsets, Aim-Only or Always-In-Game modes, auto-hide while scoped, and a clearable global toggle hotkey.

### 7. Full Control Customization, Game Diagnostics & Reliability Hardening
- **Strict `helldivers2.exe` Foreground Guard**: Event-driven foreground tracking (`SetWinEventHook`) ensures hotkeys and overlays never trigger in your desktop or browser.
- **Auto-Match Game Keybinds & HDR + Diagnostics**: Read-only parser for `%APPDATA%\Arrowhead\Helldivers2\user_settings.config`, local `saves\`, and Steam Cloud `userdata\<AccountID>\553850\remote\input_settings.config` automatically detects resolution, HUD scale, display mode (warning upfront on **Exclusive Fullscreen**), HDR status, and stratagem keybinds (open key, Hold/Toggle, and `WASD` / Arrow / custom 4-key directions, including delta-omitted defaults and multi-binds). **New installs auto-match on first launch** so default-`WASD` players never run into "wheel opens but calls don't register"; existing configs are never silently overwritten and instead show live mismatch warnings with **One-Click Sync**.
- **Core Reliability & Stability**: Atomic `config.json` writes with automatic `.corrupt.bak` recovery, dynamic multi-monitor DPI handling with live HD2 config hot-reload, crash diagnostics, high-resolution settle-timer capture scheduling (default `130 ms`, eliminating `16 ms` `WM_TIMER` jitter), a built-in **515+ assertion regression test suite (`HD2RegressionTests`, 574 with local 4K HDR captures)**, and GitHub Actions CI + automated SHA-256 release packaging.
- **Built-in GitHub Releases Auto-Updater**: Automatically checks GitHub Releases on startup (also triggerable from Overview or the tray menu, with automatic redirect fallback on API rate limits), verifies **SHA-256** checksums via Windows CNG, safely replaces binaries and restarts with automatic rollback on error — preserving `config.json`, custom stratagems, and all icon caches.
- **Flexible Input Mapping**: Customizable open key (keyboard or **mouse side buttons X1/X2 & middle button**, Hold/Toggle), confirm trigger (Release / LMB / RMB / MMB / Side Buttons X1·X2 / Custom Key — also supporting mouse side/middle buttons), in-game arrow mapping (`Arrow Keys ↑↓←→` recommended, `WASD`, or custom 4 keys), optional clearable Repeat-Last hotkey, independent wheel mouse sensitivity (`0.20x – 2.00x`), deadzone, scale, and opacity.

---

## Quick Start

1. Download the latest `HD2StratagemWheel-v*-win64.zip` from [Releases](https://github.com/MiaoMiaoChongChong/HD2StratagemWheel/releases) and extract it to any folder.
2. Run `HD2StratagemWheel.exe` (closing the settings window minimizes it to the system tray; right-click the tray icon to switch modes/profiles, sync the Wiki DB, or exit).
3. **Out-of-the-Box Auto-Match & Recommended Settings**:
   - On first launch, the app automatically reads your Helldivers 2 config to match your **open key, Hold/Toggle mode, direction keys (`WASD`, Arrows, or custom), and HDR mode**. If you rebind keys in-game later, click **Sync Keybinds & HDR** from Overview or **Wheel & Controls** anytime.
   - **Recommended In-Game Settings**: Use **Borderless Windowed** display mode (overlays cannot render over Exclusive Fullscreen). For uninterrupted `WASD + Shift` sprinting while calling stratagems, rebind Stratagem directions to **Arrow Keys (`↑ ↓ ← →`)** in-game and hit one-click sync.
4. *(Optional, for Hellpod Auto-Equip)* Open the **Hellpod Auto-Equip** tab and click **Fetch Missing Wiki Icons** once so all stratagem icon templates are cached locally.

### Troubleshooting (AMD GPU / Win11 HDR `DXGI_ERROR_DEVICE_RESET` Crashes)
- If Helldivers 2 crashes under Win11 + 4K HDR Borderless with `%APPDATA%\Arrowhead\Helldivers2\dumps\*.dred.txt` reporting **`DXGI_ERROR_DEVICE_RESET (887a0007)`** (or Windows Event Viewer `amdkmdag.sys` `LiveKernelEvent 117` TDR):
  1. Check Device Manager for mismatched AMD iGPU/dGPU driver versions or leftover over-installs; perform a clean offline WHQL reinstall using **AMD Cleanup Utility** or **DDU** in Safe Mode (and optionally disable unused iGPU in BIOS).
  2. You can temporarily enable **Write Runtime Log (`app.log`)** in Settings while diagnosing; leave it off during normal play for zero disk I/O.

---

## Building from Source

### Requirements
- Windows 10 / 11 (x64)
- Visual Studio 2022 (*Desktop development with C++* + Windows 10/11 SDK)
- Microsoft Edge WebView2 Runtime (pre-installed on Windows 11)

### Pinned Dependencies (auto-fetched by `build.ps1`)
- `Microsoft.Web.WebView2` `1.0.2903.40` (statically linked `WebView2LoaderStatic.lib`)
- `nlohmann/json` `3.11.3` (single header)

### One-Command Build
```powershell
powershell -ExecutionPolicy Bypass -File .\build.ps1 -Config Release
```
The compiled executable is placed at `build\HD2StratagemWheel.exe` (with `ui\` and `data\` copied alongside), together with the regression suite (`build\HD2RegressionTests.exe`) and the standalone HUD settle-latency benchmark probe (`build\HD2HudSettleProbe.exe`, source in `tools/`, supporting Burst Timeline and zero-load Single-Shot verification for benchmarking HUD expansion timing across resolutions, frame rates, and HDR/GDI backends).

---

## License

[MIT](LICENSE)

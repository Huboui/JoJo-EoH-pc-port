<!--
SPDX-FileCopyrightText: 2026 JoJo: Eyes of Heaven PC Port Contributors & shadPS4 Project
SPDX-License-Identifier: GPL-2.0-or-later
-->

<div align="center">

# 🌟 JoJo's Bizarre Adventure: Eyes of Heaven — Standalone PC Port (`v1.3.1`)
### Windows x64 • Windows on ARM • Linux / Steam Deck • Steamworks P2P • RecompLauncher

[![Release](https://img.shields.io/badge/Release-v1.3.1-D4AF37.svg?logo=github)](https://github.com/Huboui/JoJo-EoH-pc-port/releases/latest)
[![Platforms](https://img.shields.io/badge/Platforms-Windows%20x64%20%7C%20ARM64%20%7C%20Linux%20%7C%20Steam%20Deck-blue.svg)](https://huboui.github.io/JoJo-EoH-pc-port/)
[![Graphics](https://img.shields.io/badge/Vulkan-1.3+-red.svg?logo=vulkan)](https://www.vulkan.org/)
[![Multiplayer](https://img.shields.io/badge/Online-Steamworks%20P2P%20(1v1%20%26%202v2)-black.svg?logo=steam)](https://store.steampowered.com/)
[![License](https://img.shields.io/badge/License-GPL%20v2.0-green.svg)](LICENSE)
[![Made with AI](https://img.shields.io/badge/Engineered%20With-AI%20%2F%20Antigravity-8A2BE2.svg)](#-ai-development-disclosure)

**[🌐 Official Project Website (GitHub Pages)](https://huboui.github.io/JoJo-EoH-pc-port/)** • **[⬇️ Download Latest Release](https://github.com/Huboui/JoJo-EoH-pc-port/releases/latest)** • **[🧩 RecompLauncher Guide](docs/recomp-launcher.md)**

**A high-performance, cross-platform standalone PC port and enhancement fork for *JoJo's Bizarre Adventure: Eyes of Heaven* (Multi-Region: `CUSA04909` EU, `CUSA03027` US, `CUSA02631` JP, `CUSA04897` Asia/HK, plus automatic `CUSA*` detection), powered by a specialized build of shadPS4.**

</div>

---

> [!NOTE]
> ### 🤖 AI Development Disclosure
> This project, including its native Steamworks P2P translation layer, Vulkan low-end performance optimizations, cross-platform Rust pre-game launcher, AOB 60 FPS & Ultrawide patches, dynamic button prompt injection, ATRAC9 audio fixes, and Sony WebAPI defensive assembly hooks, was **designed and engineered using Artificial Intelligence (Google DeepMind Antigravity / AI Agent reverse-engineering & systems architecture)** in collaboration with human direction and testing.

---

## ⚡ Key Features (`v1.3.1`)

* **🌐 100% Pure PC Peer-to-Peer (P2P) Multiplayer (1v1 & Full 2v2 Mesh):**
  * PlayStation Network calls (`libSceNpMatching2`, `libSceNpSignaling`, `libSceNpManager`, `libSceNpWebApi`) are re-architected into native Steamworks APIs (`ISteamMatchmaking`, `ISteamNetworkingMessages`, `ISteamFriends`).
  * **Full 4-Player 2v2 P2P Mesh:** All 4 players establish direct full-mesh Steam Datagram Relay (SDR) sessions (`10.0.0.1`–`10.0.0.4`) with synchronized member lists and events.
  * **Lobby Search Nicknames & Ping Bars:** Public lobby searches display each host's Steam persona nickname alongside live connection quality and ping bars.
  * **Seamless Room Switching & Steam Invites:** Invite friends via the **Steam Overlay (`Shift+Tab`)**, leave Room A and join Room B without restarting, and connect reliably with resolved `response=4` / invite handshake errors.

* **⚡ Optional 60 FPS Mode & Ultrawide AOB Patches:**
  * Built-in AOB (Array-of-Bytes) runtime patches supporting **Optional 60 FPS Mode** (unlocking the default 30 FPS cap with smooth frame pacing) and **Ultrawide (21:9 / 16:10)** aspect ratios without corrupting HUD scaling.
  * Toggleable directly in `EoH_Launcher` under Display & Graphics.

* **🎨 Custom Texture Packs & HD Replacements:**
  * Native runtime texture replacer supporting drop-in HD texture packs, custom character skins, and UI overrides inside `textures/<CUSA*>/`.
  * Works alongside dynamic button prompt replacement so custom keycaps and controller icons stay crisp.

* **🔊 ATRAC9 & Audio Queue Stability Fixes:**
  * Hardened `libSceAjm` / ATRAC9 decoding and low-latency audio queue draining eliminate voice cut-outs, audio backlog drift, and crackles during extended story chapters and 2v2 online matches.

* **🏆 Encrypted Trophies & Native Recomp Achievements:**
  * Full support for PS4 encrypted trophy files (`trophy00.trp`) across all regions (`NPWR09694_00`, `NPWR09261_00`, `NPWR10359_00`, or any `NPWR*` cache) with built-in launcher Trophy Viewer.
  * Native **RecompLauncher** achievement bridge (`trophy_1`..`trophy_45`) for seamless achievement popups and tracking.

* **🚀 Cross-Platform Native Rust Launcher (`EoH_Launcher`):**
  * Ultra-fast lightweight native Rust GUI (`eframe`/`egui`) for **Windows x64**, **Windows on ARM64**, and **Linux / SteamOS / Steam Deck** with zero Steam checks at startup (<0.3s launch).
  * **Play Mode Selector:** Switch cleanly between **Offline Mode (No Steam Needed)** and **Online Mode (Steam P2P)**.
  * **Game Language Selector:** Pick your preferred in-game language directly from the launcher (`System Default`, `English`, `French`, `Spanish`, `Italian`, or `Japanese`).
  * **OptiScaler & Scaling:** Built-in Render Resolution presets (`720p` to `4K`), AMD FSR 1.0 + RCAS, and isolated **OptiScaler** (`FSR 3.1` / `Intel XeSS` / `NVIDIA DLSS`).
  * **Full Keyboard, Mouse & NumPad Support:** Rebind any action to keyboard keys, **NumPad (`kp0`–`kp9` with NumLock ON or OFF)**, mouse buttons (`LMB`/`RMB`/`MMB`/`M4`/`M5`), **scroll wheel**, and **Mouse Camera → Right Stick** with adjustable sensitivity.
  * **Discord Rich Presence (RPC)**, **GitHub Update Checker**, and **Update Log** built in.

* **🌍 Multi-Region Game, DLC & Trophy Auto-Detection:**
  * Automatically detects and boots `CUSA04909` (EU), `CUSA03027` (US), `CUSA02631` (JP), `CUSA04897` (Asia/HK), or any other Eyes of Heaven `game_data/CUSA*` dump.
  * Auto-mounts extracted DLC folders from the active game directory.

* **🎮 Dynamic In-Game Button Prompts:**
  * Real-time HUD prompt replacement displays exact Steam Input PNG glyphs (PlayStation 4/5, Xbox, Nintendo Switch, Steam Deck), SDL3 offline controller glyphs, or custom PC Keyboard & Mouse keycaps matching your bindings (`[J]`, `[K]`, `[LMB]`, `[RMB]`, `[ENT]`, `[SPC]`).

---

## 💻 Platform & Device Setup Guides

Choose your operating system or launcher environment below.

### 🪟 Windows (x64 PC & Gaming Laptops)

**Requirements:**
* **OS:** Windows 10 or Windows 11 (64-bit x64).
* **GPU:** Vulkan 1.3+ capable GPU (NVIDIA GTX 900+, AMD RX 400+, Intel Iris Xe / Arc, or modern Ryzen/Core iGPU) with up-to-date drivers.
* **Steam:** Optional — required only for **Online Mode (Steam P2P)**; not needed for **Offline Mode**.

**Setup Steps:**
1. Download and extract `JoJo_EoH_PC_Release_Portable.zip` from [Releases](https://github.com/Huboui/JoJo-EoH-pc-port/releases/latest) to a non-protected folder (e.g., `D:\Games\JoJo EoH\`; avoid `C:\Program Files\`).
2. Place your legally dumped Eyes of Heaven files into `game_data/<CUSA*>/` (e.g. `game_data/CUSA04909/eboot.bin`) or drag-and-drop your `.pkg` onto `pkg_extractor.exe`.
3. Run **`EoH_Launcher.exe`**:
   * **Offline vs. Online P2P:** Pick **Offline Mode (No Steam Needed)** for Story, Free Battle, and Local play, or open Steam and select **Online Mode (Steam P2P)** for 1v1/2v2 lobbies and Steam invites.
   * **60 FPS Mode & Ultrawide:** Enable **60 FPS Patch** and/or **Ultrawide (21:9 / 16:10)** in the Display & Graphics tab.
   * **OptiScaler (`FSR 3.1` / `XeSS` / `DLSS`):** Select your preferred upscaler backend and quality preset; OptiScaler DLLs remain isolated in `optiscaler/` so they never interfere with Steam Overlay.
   * **Custom Texture Packs:** Enable Custom Textures in the launcher and place replacement textures in `textures/<CUSA*>/`.
   * **Game Language:** Choose your preferred PS4 system language in the launcher to switch supported multi-language regions.
   * **Controllers (Xbox / PS4 / PS5):** Plug-and-play via XInput/SDL3 and Steam Input. Spacewar (AppID 480) Steam Input hijacking is automatically disabled and all XInput/SDL3 slots are scanned so Xbox One/Series USB controllers work reliably.
   * **Mouse Camera & NumPad:** Switch Active Input Device to **Keyboard & Mouse** to enable **Mouse Camera → Right Stick**, adjust sensitivity, and bind any key including **NumPad (`kp0`–`kp9`, NumLock ON or OFF)**, mouse buttons, and scroll wheel.

---

### 📱 Windows on ARM (Snapdragon X Elite / Plus / X2)

Eyes of Heaven PC Port includes dedicated first-class optimizations for Qualcomm Snapdragon X laptops running Windows 11 on ARM64.

**Requirements:**
* **OS:** **Windows 11 24H2 or 25H2** with Microsoft's **Prism AVX/AVX2 emulation update** (required so the PS4 x86_64 guest `eboot.bin` executes smoothly under Prism).
* **GPU Drivers:** Latest **Qualcomm Adreno Vulkan 1.3+ drivers** installed via Windows Update or Qualcomm Adreno Control Panel.

**Automatic ARM64 & Adreno Optimizations:**
* **SSE4.2 Host Wrapper:** `EoH_Game.exe` remains x86_64 (required to share address space with the PS4 guest `eboot.bin`), while the host C++ wrapper code is compiled targeting **SSE4.2** instead of AVX2 so Microsoft Prism translates it with dramatically lower overhead.
* **Automatic ARM / Adreno Safe Preset:** On first launch on an ARM64 Prism host or Qualcomm Adreno GPU (vendor ID `0x5143`), both `EoH_Launcher.exe` and `EoH_Game.exe` automatically apply the Safe Preset:
  * Defaults internal render resolution to **720p** (or `900p` selectable in the launcher) paired with **FSR 3.1** upscaling (DLSS and XeSS are automatically hidden as unsupported on Adreno).
  * **D16S8 Depth-Stencil Fallback:** Automatically falls back from `D16_UNORM_S8_UINT` to `D24_UNORM_S8_UINT` / `D32_SFLOAT_S8_UINT` when unsupported by Adreno drivers.
  * **TBDR / UBWC Optimization:** Disables costly linear render-target readbacks and gracefully skips optional unsupported Vulkan extensions to preserve Qualcomm Adreno Tile-Based Deferred Rendering (TBDR) and Universal Bandwidth Compression (UBWC) efficiency.

---

### 🐧 Linux / SteamOS / Steam Deck

Eyes of Heaven PC Port ships with a **native Linux build** (`EoH_Launcher` + `EoH_Game`) alongside full Steam Deck support.

**Requirements:**
* **OS:** 64-bit Linux distribution (Ubuntu/Debian, Arch, Fedora, Bazzite) or **SteamOS 3.5+ (Steam Deck)**.
* **Vulkan 1.3+ Drivers:**
  * **AMD / Steam Deck:** Mesa **RADV** (`vulkan-radeon`, Mesa 24.0+ recommended).
  * **Intel:** Mesa **ANV** (`vulkan-intel`).
  * **NVIDIA:** Official proprietary driver (`550+`) or Mesa **NVK** (`nouveau` with Vulkan 1.3).
* **Steam (Online Mode Only):** Native Linux Steam client (or SteamOS Gaming Mode) running in the background for Steamworks P2P.

**Native vs. Proton Notes:**
* **Native Linux Build (Recommended):** Run `./EoH_Launcher` directly (ensure executable permissions via `chmod +x EoH_Launcher EoH_Game`). Native execution avoids Wine/Proton translation overhead, integrates directly with native Mesa Vulkan drivers, and pairs cleanly with native `libsteam_api.so`.
* **Proton / Windows Build Alternative:** If you prefer running the Windows `.exe` package through Steam Proton (e.g., for Windows-only OptiScaler DLLs), add `EoH_Launcher.exe` as a Non-Steam Game and force **Proton Experimental** or **GE-Proton**.

**Linux & Steam Deck Paths:**
* **User Data, Saves, Shader Cache & Trophies:** `~/.local/share/shadPS4/`
  * Input profiles: `~/.local/share/shadPS4/input_config/`
  * Trophy caches: `~/.local/share/shadPS4/trophy/<NPWR*>/`
* **Game Files:** `./game_data/<CUSA*>/` next to `EoH_Launcher` and `EoH_Game`.
* **Custom Texture Packs:** `./textures/<CUSA*>/` next to `EoH_Game`.

**Steam Deck Tips:**
* Add `EoH_Launcher` as a Non-Steam Game in Gaming Mode (or launch from Desktop Mode).
* Set Render Resolution to **720p (50%)** with **AMD FSR** enabled for locked performance and long battery life.
* **Steam Deck Controller Glyphs:** Automatically detected via Steam Input (`ISteamInput`) and SDL3, displaying native Steam Deck button prompts in-game!

---

### 🧩 RecompLauncher Integration

Eyes of Heaven PC Port supports **[RecompLauncher](docs/recomp-launcher.md)** for streamlined one-click setup, managed directories, and native achievement tracking:

* **Easy Setup:** Automatically detects and configures your `EoH_Game` binary and `game_data/<CUSA*>/` directory without manual path editing.
* **Managed Data Folders:** Keeps saves, shader caches, config files, and custom texture packs cleanly organized inside RecompLauncher's managed profile layout.
* **Native Recomp Achievements (`trophy_1`..`trophy_45`):** Maps all 45 PS4 Eyes of Heaven trophies directly to RecompLauncher's native achievement system so unlocks trigger real-time overlays and persistent progress tracking.

👉 **Read the full setup and profile guide in [`docs/recomp-launcher.md`](docs/recomp-launcher.md).**

---

## 🌐 GitHub Pages Site

This repository includes a self-contained, zero-dependency documentation & download landing page at **`docs/index.html`**:

* **Live URL:** **[https://huboui.github.io/JoJo-EoH-pc-port/](https://huboui.github.io/JoJo-EoH-pc-port/)**

**How to enable GitHub Pages on your fork or repository:**
1. Open your repository on GitHub and go to **Settings** → **Pages**.
2. Under **Build and deployment → Source**, select **Deploy from a branch**.
3. Under **Branch**, select **`main`** and folder **`/docs`**, then click **Save**.
4. GitHub will publish `docs/index.html` automatically within ~60 seconds.

---

## 📂 Directory Layout

Place your legally dumped game files for **any supported region** (`CUSA04909` EU, `CUSA03027` US, `CUSA02631` JP, `CUSA04897` Asia/HK, or any other EoH `CUSA*` Title ID) inside `game_data/`:

```text
JoJo EoH/
├── EoH_Launcher.exe (or EoH_Launcher)  <-- Cross-Platform Native Rust Launcher
├── EoH_Game.exe     (or EoH_Game)      <-- Specialized shadPS4 Runtime Core
├── pkg_extractor.exe                   <-- Optional Drag-and-Drop PKG Extractor (Windows)
├── steam_api64.dll  (or libsteam_api.so) <-- Steamworks P2P Library
├── steam_appid.txt                     <-- Steam AppID Configuration (480)
├── launcher_config.toml                <-- Launcher, Graphics, Language & Patch Settings
├── optiscaler/                         <-- Isolated OptiScaler (FSR 3.1 / XeSS / DLSS)
├── textures/
│   └── <CUSA*>/                        <-- Optional Custom Texture Packs
├── user/                               <-- Local Save Data, Shaders, and Logs
└── game_data/
    └── <CUSA*>/                        <-- e.g. CUSA04909, CUSA03027, CUSA02631, CUSA04897
        ├── eboot.bin                   <-- Game Executable
        ├── sce_sys/                    <-- Param, icon, and encrypted trophy00.trp
        └── ...                         <-- Game CPK, DLC, and data files
```

> [!TIP]
> Keep `steam_appid.txt` and `steam_api64.dll` (or `libsteam_api.so` on Linux) in the same folder as `EoH_Game`. Any extracted DLC folders inside your active `game_data/<CUSA*>/` directory are mounted automatically at boot.

---

## 🌐 Online Multiplayer Guide (1v1 & 2v2)

This mod replaces Sony PSN matchmaking with **Steamworks P2P**:

1. **Hosting a Match:**
   * Open Steam, launch via `EoH_Launcher` → **Online Mode (Steam P2P)**.
   * Navigate to `Online Battle` ➔ `Player Match` ➔ `Create Session` (supports both **1v1** and **4-player 2v2** full-mesh P2P).
2. **Inviting Friends:**
   * Press `Shift + Tab` to open the **Steam Overlay**, right-click a friend, and choose **`Invite to Game`** (or let them click **`Join Game`** on your Steam profile).
3. **Searching Lobbies & Rejoining:**
   * Navigate to `Online Battle` ➔ `Player Match` ➔ `Search Session` to see hosts' **Steam nicknames** and live **ping bars**.
   * Leave any room and immediately host or join another without restarting the game.

---

## 🛠️ Troubleshooting & FAQ

<details>
<summary><b>Error: "Steam must be running in the background..."</b></summary>
<br>
Steam is only required for <b>Online Mode (Steam P2P)</b>. Either start Steam and log in first, or switch Play Mode to <b>Offline Mode (No Steam Needed)</b> in <code>EoH_Launcher</code> to play Story, Free Battle, and Local modes without Steam.
</details>

<details>
<summary><b>Micro-stuttering during the first few battles</b></summary>
<br>
The first time a Dual Heat Attack or new stage loads, the Vulkan driver compiles shaders. They are permanently saved to disk in your pipeline cache so subsequent battles run smoothly at 30 or 60 FPS.
</details>

<details>
<summary><b>Controller not responding (Xbox One/Series USB under Steam)</b></summary>
<br>
Open <code>EoH_Launcher</code> → <b>Controls</b> and confirm <b>Gamepad</b> is selected. Spacewar (AppID 480) Steam Input hijacking is automatically disabled and all XInput/SDL3 slots are scanned. On Linux/Steam Deck, Steam Input and SDL3 automatically map Xbox, DualShock 4, DualSense, and Steam Deck controls.
</details>

<details>
<summary><b>Audio stuttering, voice cut-outs, or delayed sound</b></summary>
<br>
<code>v1.3.0</code> includes ATRAC9 (<code>libSceAjm</code>) decoding stability improvements alongside the low-latency audio queue fix so audio stays synchronized even during long story chapters and 2v2 matches.
</details>

<details>
<summary><b>Custom Texture Packs not showing up in-game</b></summary>
<br>
Ensure <b>Custom Texture Packs</b> is enabled in <code>EoH_Launcher</code> and that your replacement texture files are placed in <code>textures/&lt;CUSA*&gt;/</code> matching your active game Title ID (e.g., <code>textures/CUSA04909/</code>).
</details>

---

## 🔨 Building From Source

### Windows (x64 / ARM64 Prism SSE4.2)
* **Prerequisites:** Visual Studio 2022 (C++ Desktop), CMake 3.28+, Ninja, Vulkan SDK 1.3+, LLVM/Clang-cl, Rust toolchain (`cargo`) for `launcher_rs/`.
```powershell
git clone --recursive https://github.com/Huboui/JoJo-EoH-pc-port.git
cd JoJo-EoH-pc-port

# Build EoH_Game (shadPS4 core)
cmake -B build -G "Ninja" -DCMAKE_BUILD_TYPE=Release -DENABLE_CLANG=ON -DSHADPS4_ENABLE_UPDATER=OFF
cmake --build build --config Release

# Build EoH_Launcher (Rust GUI)
cargo build --manifest-path launcher_rs/Cargo.toml --release
```

### Linux / SteamOS
* **Prerequisites:** Clang 18+ or GCC 13+, CMake 3.28+, Ninja, Vulkan headers/loader, SDL3, OpenAL/ALSA/PulseAudio dev packages, Rust toolchain (`cargo`).
```bash
git clone --recursive https://github.com/Huboui/JoJo-EoH-pc-port.git
cd JoJo-EoH-pc-port

# Build EoH_Game (native Linux)
cmake -B build -G "Ninja" -DCMAKE_BUILD_TYPE=Release -DSHADPS4_ENABLE_UPDATER=OFF
cmake --build build -j$(nproc)

# Build EoH_Launcher (native Linux Rust GUI)
cargo build --manifest-path launcher_rs/Cargo.toml --release
```

---

## 📜 Legal Disclaimer

* *JoJo's Bizarre Adventure: Eyes of Heaven* is copyright © **Bandai Namco Entertainment Inc.** and **CyberConnect2 Co., Ltd.**
* *JoJo's Bizarre Adventure* is created by **Hirohiko Araki / SHUEISHA Inc.**
* This project is an independent open-source enhancement and compatibility mod developed strictly for educational and preservation purposes.
* **No proprietary Sony PlayStation firmware files, encrypted keys, or copyrighted game assets (`.pkg`, `.cpk`, `.xfbin`, `eboot.bin`) are distributed in this repository.** Users must dump their own legally acquired game files.

---

## 🤝 Credits & Acknowledgments

* Based on the [**shadPS4 Emulator Project**](https://github.com/shadps4-emu/shadPS4) and its contributors.
* **Valve Corporation** for Steamworks and the Steam networking API.
* **RecompLauncher** contributors for launcher integration and achievement standards.
* Developed and enhanced using **Google DeepMind Antigravity** autonomous engineering systems.

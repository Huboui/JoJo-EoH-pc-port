# RecompLauncher & Recomp Achievements Guide

JoJo's Bizarre Adventure: Eyes of Heaven PC Port (`v1.3.0`) supports **RecompLauncher** out of the box on both **Windows** and **Linux**, while keeping standalone installations using their normal folder.

## Easy Setup (RecompLauncher)

1. Import or select the profile at [`recomp_profile/jojo_eoh_recomp_profile.json`](../recomp_profile/jojo_eoh_recomp_profile.json) in RecompLauncher.
2. When prompted for your game folder, select your **already-decrypted** PS4 dump folder containing `eboot.bin` and `sce_sys/param.sfo`.
   - Supported Title IDs:
     - `CUSA04909` (Europe — recommended)
     - `CUSA03027` (North America)
     - `CUSA02631` (Japan)
     - `CUSA04897` (Asia / HK)
   - Encrypted `.pkg` archives are not supported as setup inputs; extract/decrypt your own PS4 copy first.
3. Launch the game directly from RecompLauncher. The executable (`EoH_Game.exe` on Windows, `EoH_Game` on Linux) automatically detects the RecompLauncher environment and stores its configuration, saves, trophy progress, shader cache, and logs inside RecompLauncher's managed data directory.

## Startup Flags & Environment Variables

Standalone launches (`EoH_Launcher` or running `EoH_Game` directly) continue to use the standard user directory (`%APPDATA%\shadPS4` on Windows, `~/.local/share/shadPS4` on Linux, or portable `user/`).

When launched from RecompLauncher, the following flags and environment variables are honored:

- `--recomp-data-dir <path>` / `RECOMPLAUNCHER_DATA` / `RECOMP_DATA_DIR`: Redirects all emulator user data (configs, saves, trophies, logs, shader cache, patches, mods) to the managed data directory.
- `--override-root <path>`: Overrides the guest `/app0` game root directory.
- `RECOMPLAUNCHER=1`: Enables RecompLauncher mode (uses global `config.json` in the managed data directory, disables background joystick polling while unfocused, and avoids touching standalone directories).
- `RECOMPLAUNCHER_MODE=bigpicture`: Defaults first-time launches to Borderless Fullscreen.
- `RL_SESSION`: Named pipe (Windows) or Unix domain socket (Linux) used to report Recomp Achievements events to RecompLauncher.
- `RL_ACH_TEST=1` and optional `RL_ACH_TEST_LOG=<path>`: Local diagnostics mode that logs achievement events to a file when no RecompLauncher session is running.

## Encrypted Trophies & Recomp Achievements

The PS4 `trophy00.trp` XML metadata is encrypted with a per-console key. When the decrypted XML cannot be read, `EoH_Game` automatically falls back to an embedded **46-trophy English metadata table** (while still using the unencrypted `TROP000.PNG`..`TROP045.PNG` icons from your game dump). Unreadable trophy XML files left behind by older versions are automatically repaired on startup so trophies reliably unlock, save, and display in both in-game notifications and the Launcher Trophy Viewer.

### Event Reporting & Notification Behavior

- Each trophy unlock is reported to RecompLauncher as an event named `trophy_<id>` (for example, `trophy_19`), matching [`docs/recomp-achievements-list.json`](recomp-achievements-list.json).
- Previously unlocked trophies are reported on context registration with `"earlier": true`.
- The Platinum trophy (`id 0`) and the three online-only trophies (`id 40`, `41`, `42`) are omitted from the Recomp Achievements list so the set can be mastered offline.
- **Smart Notification Fallback**: RecompLauncher asks games to silence native toasts even when no public achievement list is loaded for the game yet. `EoH_Game` checks RecompLauncher's local `achievements/lists` folder for a loaded `jojo*.json` containing that trophy event; if no matching list is present (or for Platinum/online trophies), the game's own trophy notification is always shown.

## Notes

- No copyrighted game files, firmware, or keys are distributed with this project.
- Steam must be running for Online P2P Multiplayer mode; Offline mode works without Steam.
- Windows requires Vulkan 1.3+ (x64 or Windows on ARM via Prism). Linux requires Vulkan 1.3+ and glibc 2.39+ (Ubuntu 24.04 / SteamOS).

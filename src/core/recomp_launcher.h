// SPDX-FileCopyrightText: Copyright 2026 JoJo EoH PC Port Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "common/types.h"

namespace Core::RecompLauncher {

// Returns true when launched via RecompLauncher (via --recomp-data-dir, RECOMPLAUNCHER=1,
// RECOMPLAUNCHER_DATA, RECOMP_DATA_DIR, or RL_SESSION).
[[nodiscard]] bool IsActive();

// Returns the managed data directory if configured by RecompLauncher.
[[nodiscard]] std::optional<std::filesystem::path> GetManagedDataDir();

// Returns optional gamepad prompt hint from RECOMPLAUNCHER_PAD ("xbox" / "playstation").
[[nodiscard]] std::string GetPadHint();

// Initializes RecompLauncher detection and redirects Common::FS user paths to the managed
// data directory when active. Safe to call before logging and EmulatorSettings.Load().
// Standalone installations are untouched when not launched from RecompLauncher.
bool Initialize(const std::optional<std::filesystem::path>& cli_data_dir = std::nullopt);

// Applies RecompLauncher startup settings (Global config mode, managed home/sys/fonts/addcont
// paths, big-picture fullscreen default, optional settings JSON overrides) after
// EmulatorSettings.Load().
void ApplyStartupSettings(bool has_existing_config);

// ---- Recomp Achievements (event-based: trophy_1 .. trophy_45) ----

// Returns true if trophy_id is included on the RecompLauncher achievement list
// (omits platinum 0 and online-only trophies 40..42 so the game can be mastered offline).
[[nodiscard]] bool IsListedAchievement(s32 trophy_id);

// Returns the event name ("trophy_<id>") expected by docs/recomp-achievements-list.json.
[[nodiscard]] std::string TrophyEventName(s32 trophy_id);

// Connects to the RecompLauncher achievement session (RL_SESSION or RL_ACH_TEST) and reports
// any previously unlocked trophies with earlier=true.
void RegisterTrophies(const std::string& np_comm_id, u32 user_id,
                      const std::vector<std::pair<s32, u64>>& already_unlocked);

// Reports a newly unlocked trophy to RecompLauncher by event name ("trophy_<id>").
void ReportTrophyUnlock(const std::string& np_comm_id, u32 user_id, s32 trophy_id);

// Returns true ONLY when RecompLauncher is active, requested quiet toasts, AND actually has a
// loaded achievement list containing trophy_<id>. Otherwise returns false so the game's own
// trophy notification is shown.
[[nodiscard]] bool ShouldSuppressNativeToast(s32 trophy_id);

// Flushes queued achievement events and closes the RecompLauncher IPC connection.
void Shutdown();

// ---- Encrypted Trophy 46-Trophy English Fallback ----

// Returns true if the XML file at `path` parses cleanly and contains at least one <trophy> node.
[[nodiscard]] bool IsReadableTrophyFile(const std::filesystem::path& path);

// Ensures `trophy_dir/Xml/TROP.XML` and `TROPCONF.XML` are readable. If the game's encrypted
// trophy00.trp could not be decrypted with a console key, writes the embedded 46-trophy English
// metadata list in place and removes unreadable language XMLs. Leaves valid XMLs untouched.
bool EnsureReadableTrophies(const std::filesystem::path& trophy_dir, const std::string& np_comm_id);

} // namespace Core::RecompLauncher

// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>
#include <string>
#include "common/types.h"

namespace JoJoPatches {

struct PatchSettings {
    // 60 FPS mode is OFF (30 FPS) by default for full offline/online compatibility.
    u32 target_fps = 30;
    u32 render_width = 1920;
    u32 render_height = 1080;
    std::string aspect_ratio = "16:9";
};

void Configure(const PatchSettings& settings);
const PatchSettings& GetConfig();

/// Enable or disable 60 FPS mode (updates live state if game module is already patched).
void Set60FpsEnabled(bool enabled);
bool Is60FpsEnabled();

u32 GetEffectiveFps();
bool Is60FpsActive();

/// Temporarily override simulation FPS for an online lobby (e.g. 30 FPS fallback to prevent desync).
void EnforceSessionFpsMode(u32 host_fps);
void ClearSessionFpsOverride();

/// Apply all region-independent AOB patches (NP JSON guard, 30/60 FPS, resolution, aspect ratio).
void ApplyModulePatches(VAddr module_base, size_t module_size);

/// Convenience alias for ApplyModulePatches.
inline void ApplyPatches(VAddr module_base, size_t module_size) {
    ApplyModulePatches(module_base, module_size);
}

} // namespace JoJoPatches

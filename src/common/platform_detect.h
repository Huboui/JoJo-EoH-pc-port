// SPDX-FileCopyrightText: Copyright 2026 JoJo EoH Standalone Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <cctype>
#include <string_view>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace Common {

inline bool ContainsAsciiCaseInsensitive(std::string_view haystack,
                                         std::string_view needle) noexcept {
    if (needle.empty()) {
        return true;
    }
    if (needle.size() > haystack.size()) {
        return false;
    }
    const auto it = std::search(
        haystack.begin(), haystack.end(), needle.begin(), needle.end(),
        [](unsigned char a, unsigned char b) {
            return std::tolower(a) == std::tolower(b);
        });
    return it != haystack.end();
}

/// Detects whether this x86_64 process is running on a Windows on ARM64 host
/// under Microsoft Prism emulation (e.g., Snapdragon X Elite / Plus / X2).
inline bool IsRunningOnArm64Host() noexcept {
#ifdef _WIN32
    static const bool is_arm64 = []() noexcept -> bool {
        using IsWow64Process2Fn = BOOL(WINAPI*)(HANDLE, USHORT*, USHORT*);
        HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
        if (!kernel32) {
            return false;
        }
        auto fn = reinterpret_cast<IsWow64Process2Fn>(
            GetProcAddress(kernel32, "IsWow64Process2"));
        if (!fn) {
            return false;
        }
        USHORT process_machine = 0;
        USHORT native_machine = 0;
        if (!fn(GetCurrentProcess(), &process_machine, &native_machine)) {
            return false;
        }
        constexpr USHORT kImageFileMachineArm64 = 0xAA64;
        return native_machine == kImageFileMachineArm64;
    }();
    return is_arm64;
#else
    return false;
#endif
}

} // namespace Common

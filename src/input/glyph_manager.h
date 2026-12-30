// SPDX-FileCopyrightText: Copyright 2026 JoJo EoH Standalone Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include <SDL3/SDL_gamepad.h>

#include "common/types.h"

namespace Input {

enum class PlayMode {
    Offline,
    Online,
};

enum class ActivePromptDevice {
    Controller,
    KeyboardMouse,
};

enum class ControllerGlyphKind {
    Unknown,
    PlayStation4,
    PlayStation5,
    Xbox,
    Switch,
    SteamDeck,
};

enum class PromptButton : size_t {
    Circle = 0,
    Cross,
    Triangle,
    Square,
    L1,
    R1,
    L2,
    R2,
    L3,
    R3,
    Options,
    Share,
    TouchPad,
    DPadNeutral,
    DPadUp,
    DPadRight,
    DPadDown,
    DPadLeft,
    DPadUpDown,
    DPadLeftRight,
    Count,
};

struct LauncherConfigData {
    PlayMode play_mode = PlayMode::Offline;
    bool close_launcher_on_launch = true;
    bool enable_discord_rpc = true;
    std::string game_language = "System Default";

    std::string display_mode = "Borderless Windowed";
    std::string aspect_ratio = "16:9";
    std::string render_resolution = "1080p (Native)";
    bool fsr_enabled = false;
    bool rcas_enabled = false;
    bool disk_pipeline_cache = true;
    bool high_cpu_priority = true;
    bool enable_60fps = false;
    bool enable_custom_textures = true;

    std::string optiscaler_backend = "FSR 3.1 / FSR 4";
    std::string optiscaler_quality = "Quality (1.5x)";

    std::string active_input_device = "Gamepad";
    std::string prompt_style = "Auto";
    bool enable_mouse_camera = false;
    float mouse_sensitivity = 1.0f;
    std::map<std::string, std::string> keybindings;
};

struct BlockMultisetHash {
    uint64_t sum = 0;
    uint64_t xorsum = 0;

    bool operator==(const BlockMultisetHash& o) const noexcept {
        return sum == o.sum && xorsum == o.xorsum;
    }
    bool IsZero() const noexcept {
        return sum == 0 && xorsum == 0;
    }
};

struct GlyphImage {
    int width = 0;
    int height = 0;
    std::vector<uint8_t> rgba; // width * height * 4
};

class GlyphManager {
public:
    static GlyphManager& Instance();

    // Load launcher_config.toml (fallback: launcher_config.json) and write CUSA04909.ini if requested
    bool LoadLauncherConfig(const std::filesystem::path& exe_dir, bool sync_input_ini = true);
    const LauncherConfigData& GetConfig() const noexcept { return m_config; }

    // Steam Input lifecycle (call InitializeSteamInput ONLY when Online mode & Steam active)
    void InitializeSteamInput();
    void ShutdownSteamInput();

    // Called once per frame on the main loop
    void Update();

    // Event hooks from SDL window (with anti-flicker hysteresis)
    void NotifyGamepadConnected(SDL_Gamepad* pad);
    void NotifyGamepadDisconnected();
    void NotifyControllerInput(bool is_strong_input);
    void NotifyKeyboardMouseInput();

    // Texture matching / replacement API called by VideoCore::TextureCache
    bool IsAtlasMatchingEnabled() const noexcept;
    int MatchButtonAtlas(u32 width, u32 height, u32 guest_size, const u8* backing_bytes);
    int MatchButtonAtlasFromPages(u32 width, u32 height, u32 guest_size, u64 virtual_addr);
    uint64_t GetGeneration() const noexcept { return m_generation.load(std::memory_order_acquire); }
    bool GetAtlasBC3(int atlas_id, std::vector<u8>& out_bc3, u32& out_w, u32& out_h);

    // Helper for keycap labels ("leftbutton" -> "LMB", "return" -> "ENT", etc.)
    static std::string NormalizeBindingKeyName(const std::string& raw);
    static std::string FormatKeycapLabel(const std::string& normalized_key);

    // Returns currently active prompt device / controller kind for diagnostics
    ActivePromptDevice GetActiveDevice() const noexcept {
        return m_active_device.load(std::memory_order_acquire);
    }
    ControllerGlyphKind GetControllerKind() const noexcept {
        return m_controller_kind.load(std::memory_order_acquire);
    }

private:
    GlyphManager();
    ~GlyphManager();

    GlyphManager(const GlyphManager&) = delete;
    GlyphManager& operator=(const GlyphManager&) = delete;

    void LoadOriginalAtlasSignatures(const std::filesystem::path& game_dir);
    void PollSteamInputLocked();
    void UpdateControllerKindFromSDLLocked(SDL_Gamepad* pad);
    void RebuildGlyphsAndAtlasesIfNeeded(bool force = false);

    // Glyph generation helpers
    std::optional<GlyphImage> FetchSteamInputGlyphLocked(PromptButton btn);
    GlyphImage RenderControllerFallbackGlyph(ControllerGlyphKind kind, PromptButton btn);
    GlyphImage RenderKeycapGlyph(const std::string& key_name, bool accent_gold = false,
                                 int canvas_w = 128, int canvas_h = 128);
    GlyphImage RenderDPadKeycapGlyph(const std::string& up_k, const std::string& down_k,
                                     const std::string& left_k, const std::string& right_k,
                                     int highlight_dir); // -1 neutral, 0 U, 1 R, 2 D, 3 L, 4 UD, 5 LR
    void EnsureFreeTypeLoadedLocked();

    // Compositing & BC3 encoding
    static void ClearRect(GlyphImage& dst, int rx, int ry, int rw, int rh);
    static void BlitCentered(GlyphImage& dst, const GlyphImage& src, int rx, int ry, int rw, int rh);
    static void EncodeBC3(const GlyphImage& src, std::vector<u8>& out_bc3);
    static GlyphImage DecodeBC3(const u8* bc3, int w, int h);
    static BlockMultisetHash ComputeBlockMultisetHash(const u8* data, size_t size);
    static void SyncInputConfigFiles(const LauncherConfigData& cfg,
                                     const std::filesystem::path& exe_dir);
    static std::map<std::string, std::string> DefaultKeybindings();

    LauncherConfigData m_config{};
    std::filesystem::path m_exe_dir{};

    std::atomic<bool> m_steam_input_initialized{false};
    std::atomic<bool> m_atlases_loaded{false};
    std::atomic<bool> m_atlases_attempted{false};
    std::atomic<uint64_t> m_generation{1};

    std::atomic<ActivePromptDevice> m_active_device{ActivePromptDevice::Controller};
    std::atomic<ControllerGlyphKind> m_controller_kind{ControllerGlyphKind::PlayStation4};
    bool m_prompt_style_locked{false};
    std::chrono::steady_clock::time_point m_last_device_switch{};
    std::chrono::steady_clock::time_point m_last_steam_poll{};

    mutable std::mutex m_mutex;
    uint64_t m_active_steam_handle = 0;
    ControllerGlyphKind m_last_built_controller = ControllerGlyphKind::Unknown;
    ActivePromptDevice m_last_built_device = ActivePromptDevice::Controller;
    bool m_last_built_used_steam_input = false;
    std::map<std::string, std::string> m_last_built_bindings{};
    std::array<GlyphImage, static_cast<size_t>(PromptButton::Count)> m_steam_glyph_cache{};
    std::array<bool, static_cast<size_t>(PromptButton::Count)> m_steam_glyph_valid{};

    // Original CPK button atlases (strictly in RAM; never written to disk)
    struct AtlasData {
        int width = 0;
        int height = 0;
        u32 data_size = 0;
        BlockMultisetHash hash{};
        GlyphImage original_rgba{};
        std::vector<u8> current_bc3;
        bool has_replacement = false;
    };
    std::array<AtlasData, 3> m_atlases{};

    // FreeType handles (opaque void* to keep header lightweight)
    void* m_ft_library = nullptr;
    void* m_ft_face = nullptr;
    bool m_ft_attempted = false;
};

} // namespace Input

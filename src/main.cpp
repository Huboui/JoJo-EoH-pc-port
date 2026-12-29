// SPDX-FileCopyrightText: Copyright 2025-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <span>
#include <vector>
#include <CLI/CLI.hpp>
#include <SDL3/SDL_hints.h>
#include <SDL3/SDL_messagebox.h>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include "steam/steam_api.h"

#include "common/arch.h"
#include "common/key_manager.h"
#include "common/logging/log.h"
#include "common/memory_patcher.h"
#include "common/path_util.h"
#include "common/platform_detect.h"
#include "core/debugger.h"
#include "core/emulator_settings.h"
#include "core/emulator_state.h"
#include "core/file_sys/fs.h"
#include "core/ipc/ipc.h"
#include "core/libraries/network/steamworks_hle.h"
#include "core/user_settings.h"
#include "emulator.h"
#include "imgui/big_picture/big_picture.h"
#include "input/glyph_manager.h"

#ifdef _WIN32
#include <windows.h>
#elif defined(__APPLE__)
#include <sys/sysctl.h>
#endif

static void ApplyLauncherConfigToEmulator(const Input::LauncherConfigData& cfg,
                                          bool has_launcher_config) {
    const bool is_arm64_host = Common::IsRunningOnArm64Host();
    const bool arm_first_launch_preset = is_arm64_host && !has_launcher_config;

    if (cfg.display_mode == "Windowed") {
        EmulatorSettings.SetFullScreen(false);
        EmulatorSettings.SetFullScreenMode("Windowed");
    } else if (cfg.display_mode == "Borderless Windowed") {
        EmulatorSettings.SetFullScreen(true);
        EmulatorSettings.SetFullScreenMode("Borderless");
    } else if (cfg.display_mode == "Exclusive Fullscreen") {
        EmulatorSettings.SetFullScreen(true);
        EmulatorSettings.SetFullScreenMode("Fullscreen");
    }

    if (cfg.aspect_ratio.find("21:9") != std::string::npos) {
        EmulatorSettings.SetAspectRatio("21:9");
    } else if (cfg.aspect_ratio.find("16:10") != std::string::npos) {
        EmulatorSettings.SetAspectRatio("16:10");
    } else if (cfg.aspect_ratio.find("4:3") != std::string::npos) {
        EmulatorSettings.SetAspectRatio("4:3");
    } else {
        EmulatorSettings.SetAspectRatio("16:9");
    }

    if (arm_first_launch_preset) {
        EmulatorSettings.SetInternalScreenWidth(1280);
        EmulatorSettings.SetInternalScreenHeight(720);
        EmulatorSettings.SetWindowWidth(1280);
        EmulatorSettings.SetWindowHeight(720);
        EmulatorSettings.SetFsrEnabled(true);
        EmulatorSettings.SetRcasEnabled(true);
        LOG_INFO(Config,
                 "[ARM/Prism] First launch on ARM64 host: applying Safe Preset (720p + FSR + RCAS)");
    } else {
        if (cfg.render_resolution.find("720p") != std::string::npos) {
            EmulatorSettings.SetInternalScreenWidth(1280);
            EmulatorSettings.SetInternalScreenHeight(720);
            EmulatorSettings.SetWindowWidth(1280);
            EmulatorSettings.SetWindowHeight(720);
        } else if (cfg.render_resolution.find("900p") != std::string::npos) {
            EmulatorSettings.SetInternalScreenWidth(1600);
            EmulatorSettings.SetInternalScreenHeight(900);
            EmulatorSettings.SetWindowWidth(1600);
            EmulatorSettings.SetWindowHeight(900);
        } else if (cfg.render_resolution.find("1440p") != std::string::npos) {
            EmulatorSettings.SetInternalScreenWidth(2560);
            EmulatorSettings.SetInternalScreenHeight(1440);
            EmulatorSettings.SetWindowWidth(2560);
            EmulatorSettings.SetWindowHeight(1440);
        } else if (cfg.render_resolution.find("4K") != std::string::npos ||
                   cfg.render_resolution.find("2160p") != std::string::npos) {
            EmulatorSettings.SetInternalScreenWidth(3840);
            EmulatorSettings.SetInternalScreenHeight(2160);
            EmulatorSettings.SetWindowWidth(3840);
            EmulatorSettings.SetWindowHeight(2160);
        } else {
            EmulatorSettings.SetInternalScreenWidth(1920);
            EmulatorSettings.SetInternalScreenHeight(1080);
            EmulatorSettings.SetWindowWidth(1920);
            EmulatorSettings.SetWindowHeight(1080);
        }

        const bool force_builtin_fsr_fallback =
            is_arm64_host && (cfg.optiscaler_backend.find("DLSS") != std::string::npos ||
                              cfg.optiscaler_backend.find("XeSS") != std::string::npos);
        if (force_builtin_fsr_fallback) {
            LOG_WARNING(Config,
                        "[ARM/Prism] OptiScaler backend '{}' is unsupported on ARM/Adreno; "
                        "enabling built-in Vulkan FSR fallback.",
                        cfg.optiscaler_backend);
        }
        EmulatorSettings.SetFsrEnabled(cfg.fsr_enabled || force_builtin_fsr_fallback);
        EmulatorSettings.SetRcasEnabled(cfg.rcas_enabled || force_builtin_fsr_fallback);
    }

    if (is_arm64_host) {
        // Keep readbacks off under Prism/Adreno so TBDR + UBWC stay fast.
        EmulatorSettings.SetReadbackLinearImagesEnabled(false);
        EmulatorSettings.SetReadbacksMode(GpuReadbacksMode::Disabled);
    }

    EmulatorSettings.SetPipelineCacheEnabled(cfg.disk_pipeline_cache);
    EmulatorSettings.SetDiscordRPCEnabled(cfg.enable_discord_rpc);

#ifdef _WIN32
    if (cfg.high_cpu_priority) {
        SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
    }
#endif
}

int main(int argc, char* argv[]) {
#ifdef _WIN32
    SetConsoleOutputCP(CP_UTF8);

    _putenv("SDL_GAMECONTROLLER_ALLOW_STEAM_VIRTUAL_GAMEPAD=1");
    _putenv("SDL_GAMECONTROLLER_IGNORE_DEVICES=");
    _putenv("SDL_GAMECONTROLLER_IGNORE_DEVICES_EXCEPT=");
#endif
    SDL_SetHint("SDL_GAMECONTROLLER_ALLOW_STEAM_VIRTUAL_GAMEPAD", "1");
    SDL_SetHint("SDL_JOYSTICK_ALLOW_BACKGROUND_EVENTS", "1");
    SDL_SetHint("SDL_XINPUT_ENABLED", "1");

#if defined(__APPLE__) && defined(ARCH_X86_64)
    // KosmicKrisp only supports Apple Silicon. Check that we are not running on an Intel Mac.
    int sysctl_ret = 0;
    size_t sysctl_size = sizeof(sysctl_ret);
    sysctlbyname("sysctl.proc_translated", &sysctl_ret, &sysctl_size, nullptr, 0);
    if (sysctl_ret != 1) {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_INFORMATION, "shadPS4",
                                 "shadPS4 only supports Apple Silicon Macs.", nullptr);
        std::cout << "shadPS4 only supports Apple Silicon Macs." << std::endl;
        return -1;
    }
#endif

    CLI::App app{"shadPS4 Emulator CLI"};

    // ---- CLI state ----
    std::optional<std::string> gamePath;
    std::vector<std::string> gameArgs;
    std::optional<std::filesystem::path> overrideRoot;
    std::optional<int> waitPid;
    bool waitForDebugger = false;
    bool userfaultfd = false;

    std::optional<std::string> fullscreenStr;
    bool ignoreGamePatch = false;
    bool showFps = false;
    bool configClean = false;
    bool configGlobal = false;
    bool bigPicture = false;
    bool noLauncher = false;
    bool offlineMode = false;
    bool onlineMode = false;
    bool sameProcess = false;
    bool append_log{};

    std::optional<std::filesystem::path> addGameFolder;
    std::optional<std::filesystem::path> setAddonFolder;
    std::optional<std::string> patchFile;

    std::vector<std::pair<std::filesystem::path, std::string>> mounts;
    static std::vector<std::string> env_vars;

    // ---- Options ----
    app.add_option("guest_arg", gamePath, "Game path or ID"); // positional
    app.add_option("-g,--game", gamePath, "Game path or ID");
    app.add_option("-p,--patch", patchFile, "Patch file to apply");
    app.add_flag("-i,--ignore-game-patch", ignoreGamePatch,
                 "Disable automatic loading of game patches");

    app.add_flag("-b,--big-picture", bigPicture, "Start in Big Picture Mode");
    app.add_flag("--no-launcher", noLauncher, "Skip pre-game launcher");
    app.add_flag("--direct-launch", noLauncher, "Skip pre-game launcher");
    app.add_flag("--boot-direct", noLauncher, "Boot game directly (used by EoH_Launcher.exe)");
    app.add_flag("--offline", offlineMode, "Launch in Offline Mode (skip Steamworks & P2P hooks)");
    app.add_flag("--online", onlineMode, "Launch in Online Mode (Steamworks P2P multiplayer)");
    app.add_flag("--same-process", sameProcess,
                 "Launch the game in the same process when using Big Picture Mode");

    app.add_option("-f,--fullscreen", fullscreenStr, "Fullscreen mode (true|false)");

    app.add_option("--override-root", overrideRoot)->check(CLI::ExistingDirectory);

    app.add_flag("--wait-for-debugger", waitForDebugger);
    app.add_option("--wait-for-pid", waitPid);
#ifdef __linux__
    app.add_flag("--userfaultfd", userfaultfd,
                 "Enable userfaultfd for tracking memory (Linux only)");
#endif

    app.add_flag("--show-fps", showFps);
    app.add_flag("--config-clean", configClean);
    app.add_flag("--config-global", configGlobal);
    app.add_flag("--log-append", append_log);

    app.add_option("--add-game-folder", addGameFolder)->check(CLI::ExistingDirectory);
    app.add_option("--set-addon-folder", setAddonFolder)->check(CLI::ExistingDirectory);
    app.add_option("--mount", mounts, "Mount source to destination");
    app.add_option("-e,--env", env_vars, "Environment variables to pass to the guest");

    // ---- Capture args after `--` verbatim ----
    app.allow_extras();

    // ---- Extract +connect_lobby / --connect_lobby before CLI11 parsing ----
    uint64_t connectLobbyId = 0;
    std::vector<char*> filteredArgv;
    filteredArgv.reserve(static_cast<size_t>(argc));
    for (int i = 0; i < argc; i++) {
        const std::string arg = argv[i] ? std::string(argv[i]) : std::string();
        if ((arg == "+connect_lobby" || arg == "--connect_lobby") && i + 1 < argc && argv[i + 1]) {
            connectLobbyId = std::strtoull(argv[i + 1], nullptr, 10);
            ++i;
            continue;
        }
        if (arg.rfind("+connect_lobby=", 0) == 0 || arg.rfind("--connect_lobby=", 0) == 0) {
            const size_t eq = arg.find('=');
            connectLobbyId = std::strtoull(arg.c_str() + eq + 1, nullptr, 10);
            continue;
        }
        filteredArgv.push_back(argv[i]);
    }
    const int filteredArgc = static_cast<int>(filteredArgv.size());
    char** filteredArgvPtr = filteredArgv.data();

    // ---- No-args behavior: boot directly into game ----
    // Skip emulator UI/game list completely

    try {
        bool double_dash_found = false;
        int double_dash_index = 0;
        for (int i = 0; i < filteredArgc; i++) {
            if (double_dash_found) {
                gameArgs.emplace_back(filteredArgvPtr[i]);
            }
            if (!double_dash_found && std::string(filteredArgvPtr[i]) == "--") {
                double_dash_found = true;
                double_dash_index = i;
            }
        }

        // If the -- arg is present, only parse args before it
        if (double_dash_found) {
            app.parse(double_dash_index, filteredArgvPtr);
        } else {
            app.parse(filteredArgc, filteredArgvPtr);
        }
    } catch (const CLI::ParseError& e) {
        return app.exit(e);
    }

    if (waitPid)
        Core::Debugger::WaitForPid(*waitPid);

    // Initialize main log with default config
    Common::Log::Setup("shadps4.log");

    LOG_INFO(Debug, "Run: {}", fmt::join(std::span(argv, argc), " "));

    // Load launcher_config.toml (fallback: launcher_config.json) and sync input bindings
    const std::filesystem::path exeDir = std::filesystem::path(argv[0]).parent_path();
    const std::filesystem::path effectiveExeDir =
        exeDir.empty() ? std::filesystem::current_path() : exeDir;
    const bool hasLauncherConfig =
        std::filesystem::exists(effectiveExeDir / "launcher_config.toml") ||
        std::filesystem::exists(std::filesystem::current_path() / "launcher_config.toml") ||
        std::filesystem::exists(effectiveExeDir / "launcher_config.json") ||
        std::filesystem::exists(std::filesystem::current_path() / "launcher_config.json");
    if (Common::IsRunningOnArm64Host()) {
        LOG_INFO(Debug, "[ARM/Prism] Windows on ARM64 host detected via IsWow64Process2");
    }
    Input::GlyphManager::Instance().LoadLauncherConfig(effectiveExeDir, true);
    const auto& launcherCfg = Input::GlyphManager::Instance().GetConfig();

    // Determine effective Play Mode: CLI flags override launcher_config.toml
    const bool useOnlineMode = (connectLobbyId != 0) ||
                               (onlineMode && !offlineMode) ||
                               (!offlineMode && !onlineMode &&
                                launcherCfg.play_mode == Input::PlayMode::Online);

    if (useOnlineMode) {
        Libraries::Network::SteamworksHLE::Instance().SetOfflineMode(false);
#ifdef _WIN32
        if (!std::filesystem::exists("steam_appid.txt")) {
            std::ofstream f("steam_appid.txt");
            if (f.is_open()) {
                f << "480\n";
            }
        }
        if (!SteamAPI_IsSteamRunning() || !Libraries::Network::SteamworksHLE::Instance().Initialize()) {
            MessageBoxA(nullptr,
                "Steam must be running in the background to launch in Online Mode. Please open Steam or switch to Offline Mode.",
                "JoJo EoH - Steam Required", MB_ICONERROR | MB_OK);
            return 1;
        }
#else
        if (!SteamAPI_IsSteamRunning() || !Libraries::Network::SteamworksHLE::Instance().Initialize()) {
            SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "JoJo EoH - Steam Required",
                "Steam must be running in the background to launch in Online Mode. Please open Steam or switch to Offline Mode.",
                nullptr);
            return 1;
        }
#endif
        Input::GlyphManager::Instance().InitializeSteamInput();
        if (connectLobbyId != 0) {
            LOG_INFO(Lib_NpMatching2, "Detected Steam launch +connect_lobby {}", connectLobbyId);
            Libraries::Network::SteamworksHLE::Instance().SetLaunchConnectLobby(connectLobbyId);
            Libraries::Network::SteamworksHLE::Instance().JoinLobby(connectLobbyId);
            noLauncher = true;
        }
    } else {
        LOG_INFO(Debug, "[OFFLINE] Launching in Offline Mode (SteamAPI_Init skipped; network/lobby hooks disabled)");
        Libraries::Network::SteamworksHLE::Instance().SetOfflineMode(true);
    }

    IPC::Instance().Init();

    // Initialize key manager
    KeyManager::GetInstance()->LoadFromFile();

    // Load configurations
    EmulatorSettings.Load();
    UserSettings.Load();
    ApplyLauncherConfigToEmulator(launcherCfg, hasLauncherConfig);
    // Sync emulated network link strictly with Play Mode
    EmulatorSettings.SetConnectedToNetwork(useOnlineMode);

    if (bigPicture) {
        LOG_INFO(Debug, "Big picture mode bypassed: directly booting game.");
    }

    // ---- Utility commands ----
    if (addGameFolder) {
        EmulatorSettings.AddGameInstallDir(*addGameFolder);
        EmulatorSettings.Save();
        LOG_INFO(Config, "Game folder successfully saved.");
        return 0;
    }

    if (setAddonFolder) {
        EmulatorSettings.SetAddonInstallDir(*setAddonFolder);
        EmulatorSettings.Save();
        LOG_INFO(Config, "Addon folder successfully saved.");
        return 0;
    }

    const std::filesystem::path defaultGamePath = std::filesystem::current_path() / "game_data/CUSA04909/eboot.bin";
    if (!gamePath.has_value()) {
        if (!gameArgs.empty()) {
            gamePath = gameArgs.front();
            gameArgs.erase(gameArgs.begin());
        } else if (std::filesystem::exists(defaultGamePath)) {
            gamePath = defaultGamePath.string();
        } else {
            auto rel_path = std::filesystem::current_path() / "game_data/CUSA04909/eboot.bin";
            auto exe_rel_path = std::filesystem::path(argv[0]).parent_path() / "game_data/CUSA04909/eboot.bin";
            if (std::filesystem::exists(rel_path)) {
                gamePath = rel_path.string();
            } else if (std::filesystem::exists(exe_rel_path)) {
                gamePath = exe_rel_path.string();
            } else {
                gamePath = defaultGamePath.string();
            }
        }
    }

    // Auto-detect and mount extracted DLC folders from game_data/CUSA04909
    const std::filesystem::path dlcSearchDir = std::filesystem::current_path() / "game_data/CUSA04909";
    if (std::filesystem::exists(dlcSearchDir)) {
        int dlcIndex = 0;
        std::error_code ec;
        for (const auto& entry : std::filesystem::directory_iterator(dlcSearchDir, ec)) {
            if (!entry.is_directory()) continue;
            auto sfoPath = entry.path() / "sce_sys" / "param.sfo";
            if (std::filesystem::exists(sfoPath)) {
                std::string folderName = entry.path().filename().string();
                std::string guestMountIdx = fmt::format("/addcont{}", dlcIndex++);
                std::string guestMountName = fmt::format("/addcont/{}", folderName);
                mounts.push_back({entry.path(), guestMountIdx});
                mounts.push_back({entry.path(), guestMountName});
                LOG_INFO(Debug, "Auto-mounting DLC folder '{}' to {} and {}", folderName, guestMountIdx, guestMountName);
            }
        }
    }

    // ---- Apply flags ----
    if (patchFile)
        MemoryPatcher::patch_file = *patchFile;

    if (ignoreGamePatch)
        Core::FileSys::MntPoints::ignore_game_patches = true;

    if (fullscreenStr) {
        if (*fullscreenStr == "true") {
            EmulatorSettings.SetFullScreen(true);
        } else if (*fullscreenStr == "false") {
            EmulatorSettings.SetFullScreen(false);
        } else {
            LOG_ERROR(Debug, "Invalid argument for --fullscreen (use true|false)");
            return 1;
        }
    }

    if (showFps)
        EmulatorSettings.SetShowFpsCounter(true);

    if (configClean)
        EmulatorSettings.SetConfigMode(ConfigMode::Clean);

    if (configGlobal)
        EmulatorSettings.SetConfigMode(ConfigMode::Global);

    if (userfaultfd) {
        EmulatorSettings.SetUserfaultfdTracking(true);
    }

    // ---- Resolve game path or ID ----
    std::filesystem::path ebootPath(*gamePath);
    const auto archive_component_exists = [](const std::filesystem::path& p) -> bool {
        std::filesystem::path accum;
        for (const auto& comp : p) {
            accum /= comp;
            if (comp.extension() == ".zar") {
                return std::filesystem::is_regular_file(accum);
            }
        }
        return false;
    };
    if (!std::filesystem::exists(ebootPath) && !archive_component_exists(ebootPath)) {
        bool found = false;
        for (const auto& installDir : EmulatorSettings.GetGameInstallDirs()) {
            if (auto foundPath = Common::FS::FindGameByID(installDir, *gamePath, 0)) {
                ebootPath = *foundPath;
                found = true;
                break;
            }
        }
        if (!found) {
            for (const auto& installDir : EmulatorSettings.GetGameInstallDirs()) {
                if (auto foundPath = Common::FS::FindGameByID(installDir, *gamePath, 5)) {
                    ebootPath = *foundPath;
                    found = true;
                    break;
                }
            }
        }
        if (!found) {
            LOG_ERROR(Debug, "Game ID or file path not found: {}", *gamePath);
            return 1;
        }
    }

    auto* emulator = Common::Singleton<Core::Emulator>::Instance();
    emulator->executableName = argv[0];
    emulator->waitForDebuggerBeforeRun = waitForDebugger;
    emulator->Run(ebootPath, gameArgs, overrideRoot, mounts, env_vars, append_log);

    return 0;
}

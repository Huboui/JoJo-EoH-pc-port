// SPDX-FileCopyrightText: Copyright 2026 JoJo EoH PC Port Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/recomp_launcher.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string_view>
#include <system_error>
#include <unordered_set>

#include <fmt/format.h>
#include <nlohmann/json.hpp>
#include <pugixml.hpp>

#include "common/logging/log.h"
#include "common/path_util.h"
#include "core/emulator_settings.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <errno.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace Core::RecompLauncher {

namespace {

constexpr const char* kPortVersion = "1.3.1";

std::mutex g_mutex;
std::atomic<bool> g_is_active{false};
std::optional<std::filesystem::path> g_managed_data_dir;
std::string g_mode_hint;
std::string g_pad_hint;

// ---- Recomp Achievements IPC state ----
#ifdef _WIN32
using ConnHandle = HANDLE;
const ConnHandle kNoConn = INVALID_HANDLE_VALUE;
#else
using ConnHandle = int;
constexpr ConnHandle kNoConn = -1;
#endif

std::atomic<bool> g_ach_active{false};
std::atomic<bool> g_quiet_toasts{false};
ConnHandle g_conn = kNoConn;
std::string g_inbuf;
std::string g_session_addr;
std::string g_current_collection;
u32 g_current_user = 0;
bool g_test_mode = false;
std::ofstream g_test_log;

std::optional<std::filesystem::path> GetEnvPath(const char* name_utf8,
                                                [[maybe_unused]] const wchar_t* name_wide) {
#ifdef _WIN32
    if (const wchar_t* val = _wgetenv(name_wide); val && *val) {
        return std::filesystem::path(val);
    }
    return std::nullopt;
#else
    if (const char* val = std::getenv(name_utf8); val && *val) {
        return std::filesystem::path(val);
    }
    return std::nullopt;
#endif
}

std::string GetEnvString(const char* name) {
    if (const char* val = std::getenv(name); val && *val) {
        return std::string(val);
    }
    return {};
}

bool EndsWithCaseInsensitive(std::string_view value, std::string_view suffix) {
    if (value.size() < suffix.size()) {
        return false;
    }
    const size_t offset = value.size() - suffix.size();
    for (size_t i = 0; i < suffix.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(value[offset + i])) !=
            std::tolower(static_cast<unsigned char>(suffix[i]))) {
            return false;
        }
    }
    return true;
}

bool StartsWithCaseInsensitive(std::string_view value, std::string_view prefix) {
    if (value.size() < prefix.size()) {
        return false;
    }
    for (size_t i = 0; i < prefix.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(value[i])) !=
            std::tolower(static_cast<unsigned char>(prefix[i]))) {
            return false;
        }
    }
    return true;
}

ConnHandle OpenConnLocked(const std::string& addr) {
    if (addr.empty()) {
        return kNoConn;
    }
#ifdef _WIN32
    std::string pipe_path = addr;
    if (pipe_path.rfind("\\\\.\\pipe\\", 0) != 0) {
        pipe_path = "\\\\.\\pipe\\" + pipe_path;
    }
    HANDLE h = INVALID_HANDLE_VALUE;
    for (int tries = 0; tries < 4; ++tries) {
        h = CreateFileA(pipe_path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                        0, nullptr);
        if (h != INVALID_HANDLE_VALUE || GetLastError() != ERROR_PIPE_BUSY) {
            break;
        }
        if (!WaitNamedPipeA(pipe_path.c_str(), 1000)) {
            break;
        }
    }
    if (h != INVALID_HANDLE_VALUE) {
        DWORD mode = PIPE_READMODE_BYTE | PIPE_NOWAIT;
        SetNamedPipeHandleState(h, &mode, nullptr, nullptr);
    }
    return h;
#else
    struct sockaddr_un sa{};
    if (addr.size() >= sizeof(sa.sun_path)) {
        return kNoConn;
    }
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        return kNoConn;
    }
    sa.sun_family = AF_UNIX;
    std::memcpy(sa.sun_path, addr.c_str(), addr.size() + 1);
    if (connect(fd, reinterpret_cast<struct sockaddr*>(&sa), sizeof(sa)) != 0) {
        close(fd);
        return kNoConn;
    }
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
    return fd;
#endif
}

void CloseConnLocked() {
    if (g_conn == kNoConn) {
        return;
    }
#ifdef _WIN32
    CloseHandle(g_conn);
#else
    close(g_conn);
#endif
    g_conn = kNoConn;
    g_inbuf.clear();
}

void HandleIncomingLineLocked(const std::string& line) {
    if (line.empty()) {
        return;
    }
    const auto msg = nlohmann::json::parse(line, nullptr, false);
    if (!msg.is_object()) {
        return;
    }
    const auto t_it = msg.find("t");
    if (t_it == msg.end() || !t_it->is_string()) {
        return;
    }
    const std::string& type = t_it->get_ref<const std::string&>();
    if (type == "quiet") {
        g_quiet_toasts.store(true, std::memory_order_release);
    }
}

void PumpIncomingLocked() {
    if (g_conn == kNoConn) {
        return;
    }
    char chunk[4096];
    for (;;) {
        int bytes_read = 0;
#ifdef _WIN32
        DWORD avail = 0;
        if (!PeekNamedPipe(g_conn, nullptr, 0, nullptr, &avail, nullptr)) {
            const DWORD err = GetLastError();
            if (err == ERROR_BROKEN_PIPE || err == ERROR_PIPE_NOT_CONNECTED) {
                CloseConnLocked();
            }
            return;
        }
        if (avail == 0) {
            return;
        }
        DWORD got = 0;
        if (!ReadFile(g_conn, chunk, static_cast<DWORD>(std::min<DWORD>(avail, sizeof(chunk))),
                      &got, nullptr)) {
            const DWORD err = GetLastError();
            if (err != ERROR_NO_DATA && err != ERROR_MORE_DATA) {
                CloseConnLocked();
            }
            return;
        }
        bytes_read = static_cast<int>(got);
#else
        const ssize_t r = recv(g_conn, chunk, sizeof(chunk), 0);
        if (r > 0) {
            bytes_read = static_cast<int>(r);
        } else if (r == 0) {
            CloseConnLocked();
            return;
        } else {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                return;
            }
            CloseConnLocked();
            return;
        }
#endif
        if (bytes_read <= 0) {
            return;
        }
        if (g_inbuf.size() + static_cast<size_t>(bytes_read) > 256 * 1024) {
            g_inbuf.clear();
            continue;
        }
        g_inbuf.append(chunk, static_cast<size_t>(bytes_read));
        for (;;) {
            const size_t nl = g_inbuf.find('\n');
            if (nl == std::string::npos) {
                break;
            }
            std::string line = g_inbuf.substr(0, nl);
            g_inbuf.erase(0, nl + 1);
            HandleIncomingLineLocked(line);
        }
    }
}

void SendJsonLocked(const nlohmann::json& obj) {
    const std::string line = obj.dump() + "\n";

    if (g_test_mode && g_test_log.is_open()) {
        g_test_log << line;
        g_test_log.flush();
    }

    if (g_conn == kNoConn && !g_session_addr.empty()) {
        g_conn = OpenConnLocked(g_session_addr);
    }
    if (g_conn == kNoConn) {
        return;
    }

#ifdef _WIN32
    DWORD written = 0;
    if (!WriteFile(g_conn, line.data(), static_cast<DWORD>(line.size()), &written, nullptr)) {
        const DWORD err = GetLastError();
        if (err != ERROR_NO_DATA && err != ERROR_PIPE_BUSY) {
            CloseConnLocked();
        }
    }
#else
    size_t offset = 0;
    while (offset < line.size()) {
#ifdef MSG_NOSIGNAL
        constexpr int send_flags = MSG_NOSIGNAL;
#else
        constexpr int send_flags = 0;
#endif
        const ssize_t w = send(g_conn, line.data() + offset, line.size() - offset, send_flags);
        if (w > 0) {
            offset += static_cast<size_t>(w);
            continue;
        }
        if (w < 0 && errno == EINTR) {
            continue;
        }
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            break;
        }
        CloseConnLocked();
        break;
    }
#endif
}

std::filesystem::path GetLauncherAchievementListsFolder() {
    std::filesystem::path base;
#ifdef _WIN32
    if (const auto roaming = GetEnvPath("APPDATA", L"APPDATA")) {
        base = *roaming;
    }
#else
    if (const auto xdg = GetEnvPath("XDG_DATA_HOME", L"XDG_DATA_HOME")) {
        base = *xdg;
    } else if (const auto home = GetEnvPath("HOME", L"HOME")) {
        base = *home / ".local" / "share";
    }
#endif
    if (base.empty()) {
        return {};
    }
    return base / "com.recomplauncher.app" / "achievements" / "lists";
}

bool LauncherHasLoadedListWithEvent(const std::string& event_name) {
    const auto folder = GetLauncherAchievementListsFolder();
    if (folder.empty()) {
        return false;
    }
    std::error_code ec;
    if (!std::filesystem::is_directory(folder, ec)) {
        return false;
    }
    for (std::filesystem::directory_iterator it{folder, ec}, end; !ec && it != end;
         it.increment(ec)) {
        if (!it->is_regular_file(ec)) {
            ec.clear();
            continue;
        }
        const std::string fname = Common::FS::PathToUTF8String(it->path().filename());
        if (!StartsWithCaseInsensitive(fname, "jojo") ||
            !EndsWithCaseInsensitive(fname, ".json")) {
            continue;
        }
        std::ifstream file(it->path(), std::ios::binary);
        if (!file.is_open()) {
            continue;
        }
        const auto list = nlohmann::json::parse(file, nullptr, false);
        if (!list.is_object()) {
            continue;
        }
        const auto ach_it = list.find("achievements");
        if (ach_it == list.end() || !ach_it->is_array()) {
            continue;
        }
        for (const auto& item : *ach_it) {
            if (!item.is_object()) {
                continue;
            }
            const auto ev_it = item.find("event");
            if (ev_it != item.end() && ev_it->is_string() &&
                ev_it->get_ref<const std::string&>() == event_name) {
                return true;
            }
        }
    }
    return false;
}

// ---- Embedded 46-trophy English fallback list for JoJo's Bizarre Adventure: Eyes of Heaven ----
struct BuiltinTrophy {
    char grade;
    const char* name;
    const char* detail;
};

constexpr std::array<BuiltinTrophy, 46> kEoHBuiltinTrophies{{
    {'P', "JoJo's Bizarre Adventure", "Get every other trophy."},
    {'S', "You're an experienced fighter...", "Get an S Rank in 5 Story Mode battles."},
    {'G', "Battle Genius", "Get an S Rank in every Story Mode battle."},
    {'B', "Gimme a break. That sounds absolutely insane...", "Finish Chapter 1 of Story Mode."},
    {'B', "You're Jean Pierre the turtle guy, right?", "Finish Chapter 2 of Story Mode."},
    {'B', "T-Terrifying! The young Jotaro's terrifying!", "Finish Chapter 3 of Story Mode."},
    {'B', "I'm Jonathan Joestar!", "Finish Chapter 4 of Story Mode."},
    {'B', "Who's this mangy old fart?", "Finish Chapter 5 of Story Mode."},
    {'B', "This man is my father!", "Finish Chapter 6 of Story Mode."},
    {'B', "My friends...the Corpse...I've lost everything...", "Finish Chapter 7 of Story Mode."},
    {'B', "I may be able to find a clue as to who I am!", "Finish Chapter 8 of Story Mode."},
    {'B', "Bow before my reality!", "Finish Chapter 9 of Story Mode."},
    {'B', "That's all I have to say...", "Finish Chapter 10 of Story Mode."},
    {'B', "He will bring salvation to the human race!", "Finish Chapter 11 of Story Mode."},
    {'G', "Sorry for not paying attention...", "Finish Story Mode."},
    {'S', "It's been a difficult road. We couldn't have come this far without some luck...",
     "Finish 5 missions."},
    {'B', "I can get anything I want!", "Collect 50 Kameyu Stickers."},
    {'B', "Heh heh heh...no need to hold back!", "Win 10 Revenge battles."},
    {'B', "I-I can't speak...or breathe...!", "Win a game of Cheating Poker."},
    {'B', "I'm gonna pound you into shape!", "Play your first Free Battle."},
    {'S', "Fight club!", "Finish 5 Free Battles."},
    {'B', "Let's go, JoJo!", "Use a Dual Combo 10 times."},
    {'S', "You must be eliminated!", "Use a Dual Combo Finish 5 times."},
    {'B', "You and me. Two Hamons!", "Use a Dual Heat Attack 10 times."},
    {'B', "Time to get desperate!", "Use a Flash Burst 10 times."},
    {'B', "Now you've got some fire in your eyes!", "Use a Flash Cancel 5 times."},
    {'S', "Weak, WEAK!", "Use a Guard Break 5 times."},
    {'B', "I believe you just shivered.", "Use a Style Action 25 times in battle."},
    {'B', "You can attack that quickly, from so far away...?", "Use an EX Skill 10 times."},
    {'B', "A Goddess was born in this world!", "Recover health in the Dimensional Wall 5 times."},
    {'B', "Time to find out who this guy really is!", "Throw 10 stage objects."},
    {'B', "Let's put the final nail in the coffin.", "Defeat 5 opponents with a Dual Heat Attack."},
    {'S', "The winner is...me! By a mile!",
     "Defeat every opponent in one battle with a Dual Heat Attack."},
    {'B', "Just who am I...?", "Earn your first JoJolity."},
    {'B', "I happen to be very familiar with video games...", "Meet 50 JoJolity conditions."},
    {'S', "You've played this game a ton, haven't you?!", "Meet 100 JoJolity conditions."},
    {'B', "I'll just share this terrible omen with you...", "Trigger your first Dramatic Finish."},
    {'S', "Tacos", "Trigger every Dramatic Finish."},
    {'B', "Di Molto! Great!", "Land a combo of 40 hits or more."},
    {'B', "That's good! That's the BEST!", "Land a combo of 60 hits or more."},
    {'B', "Only adventurers exist here!", "Play your first online battle."},
    {'B', "You came prepared for this, right?", "Play your first online battle with 4 players."},
    {'S', "Hmm...so piercing... You look much fiercer now...", "Play 5 online battles."},
    {'B', "Drink some tea...and let's have a little chat...", "Buy 50 shop items."},
    {'S', "Th-there are so many in this age...", "Buy 150 shop items."},
    {'B', "Your memories are mine!", "Complete the JoJo Glossary."},
}};

constexpr std::array<std::string_view, 3> kKnownEoHNpCommIds = {
    "NPWR09694_00",
    "NPWR09261_00",
    "NPWR10359_00",
};

bool IsKnownEoHNpCommId(std::string_view np_comm_id) {
    for (const auto id : kKnownEoHNpCommIds) {
        if (np_comm_id == id) {
            return true;
        }
    }
    return false;
}

} // namespace

bool IsActive() {
    return g_is_active.load(std::memory_order_acquire);
}

std::optional<std::filesystem::path> GetManagedDataDir() {
    std::scoped_lock lock{g_mutex};
    return g_managed_data_dir;
}

std::string GetPadHint() {
    std::scoped_lock lock{g_mutex};
    return g_pad_hint;
}

bool Initialize(const std::optional<std::filesystem::path>& cli_data_dir) {
    std::scoped_lock lock{g_mutex};

    const bool env_flag = (GetEnvString("RECOMPLAUNCHER") == "1");
    const bool has_session = !GetEnvString("RL_SESSION").empty();
    g_mode_hint = GetEnvString("RECOMPLAUNCHER_MODE");
    g_pad_hint = GetEnvString("RECOMPLAUNCHER_PAD");

    std::optional<std::filesystem::path> data_dir = cli_data_dir;
    if (!data_dir.has_value()) {
        data_dir = GetEnvPath("RECOMPLAUNCHER_DATA", L"RECOMPLAUNCHER_DATA");
    }
    if (!data_dir.has_value()) {
        data_dir = GetEnvPath("RECOMP_DATA_DIR", L"RECOMP_DATA_DIR");
    }

    if (!env_flag && !has_session && !data_dir.has_value()) {
        g_is_active.store(false, std::memory_order_release);
        return false;
    }

    g_is_active.store(true, std::memory_order_release);

    if (data_dir.has_value() && !data_dir->empty()) {
        std::error_code ec;
        std::filesystem::create_directories(*data_dir, ec);
        g_managed_data_dir = *data_dir;

        const auto set_managed = [&](Common::FS::PathType type, const std::filesystem::path& p) {
            std::error_code dir_ec;
            std::filesystem::create_directories(p, dir_ec);
            Common::FS::SetUserPath(type, p);
        };

        const auto& root = *data_dir;
        set_managed(Common::FS::PathType::UserDir, root);
        set_managed(Common::FS::PathType::LogDir, root / "logs");
        set_managed(Common::FS::PathType::ScreenshotsDir, root / Common::FS::SCREENSHOTS_DIR);
        set_managed(Common::FS::PathType::ShaderDir,
                    root / Common::FS::CACHE_DIR / Common::FS::SHADER_DIR);
        set_managed(Common::FS::PathType::GameDataDir, root / Common::FS::GAMEDATA_DIR);
        set_managed(Common::FS::PathType::TempDataDir, root / Common::FS::TEMPDATA_DIR);
        set_managed(Common::FS::PathType::SysModuleDir, root / Common::FS::SYSMODULES_DIR);
        set_managed(Common::FS::PathType::DownloadDir, root / Common::FS::DOWNLOAD_DIR);
        set_managed(Common::FS::PathType::CapturesDir, root / Common::FS::CAPTURES_DIR);
        set_managed(Common::FS::PathType::CheatsDir, root / Common::FS::CHEATS_DIR);
        set_managed(Common::FS::PathType::PatchesDir, root / Common::FS::PATCHES_DIR);
        set_managed(Common::FS::PathType::MetaDataDir, root / Common::FS::METADATA_DIR);
        set_managed(Common::FS::PathType::CustomTrophy, root / Common::FS::CUSTOM_TROPHY);
        set_managed(Common::FS::PathType::CustomConfigs, root / Common::FS::CUSTOM_CONFIGS);
        set_managed(Common::FS::PathType::CacheDir, root / Common::FS::CACHE_DIR);
        set_managed(Common::FS::PathType::FontsDir, root / Common::FS::FONTS_DIR);
        set_managed(Common::FS::PathType::TrophyDir, root / Common::FS::TROPHY_DIR);
        set_managed(Common::FS::PathType::HomeDir, root / Common::FS::HOME_DIR);
        set_managed(Common::FS::PathType::CustomModulesDir, root / Common::FS::CUSTOM_MODULES_DIR);
        set_managed(Common::FS::PathType::LicensesDir, root / Common::FS::LICENSES_DIR);
    }

    return true;
}

void ApplyStartupSettings(bool has_existing_config) {
    if (!IsActive()) {
        return;
    }

    EmulatorSettings.SetConfigMode(ConfigMode::Global);

    // Keep all managed paths anchored inside RecompLauncher's data folder.
    EmulatorSettings.SetHomeDir(Common::FS::GetUserPath(Common::FS::PathType::HomeDir));
    EmulatorSettings.SetSysModulesDir(Common::FS::GetUserPath(Common::FS::PathType::SysModuleDir));
    EmulatorSettings.SetFontsDir(Common::FS::GetUserPath(Common::FS::PathType::FontsDir));
    EmulatorSettings.SetAddonInstallDir(Common::FS::GetUserPath(Common::FS::PathType::UserDir) /
                                        "addcont");

    std::string mode_hint;
    std::optional<std::filesystem::path> data_dir;
    {
        std::scoped_lock lock{g_mutex};
        mode_hint = g_mode_hint;
        data_dir = g_managed_data_dir;
    }

    if (!has_existing_config && mode_hint == "bigpicture") {
        EmulatorSettings.SetFullScreen(true);
        EmulatorSettings.SetFullScreenMode("Borderless");
    }

    // Optional RecompLauncher settings JSON override if present in the managed data folder.
    if (data_dir.has_value()) {
        const auto settings_json = *data_dir / "recomp_settings.json";
        std::error_code ec;
        if (std::filesystem::is_regular_file(settings_json, ec)) {
            std::ifstream in(settings_json, std::ios::binary);
            const auto j = nlohmann::json::parse(in, nullptr, false);
            if (j.is_object()) {
                if (auto it = j.find("full_screen"); it != j.end() && it->is_boolean()) {
                    EmulatorSettings.SetFullScreen(it->get<bool>());
                }
                if (auto it = j.find("full_screen_mode"); it != j.end() && it->is_string()) {
                    EmulatorSettings.SetFullScreenMode(it->get<std::string>());
                }
                if (auto it = j.find("aspect_ratio"); it != j.end() && it->is_string()) {
                    EmulatorSettings.SetAspectRatio(it->get<std::string>());
                }
                if (auto it = j.find("fsr_enabled"); it != j.end() && it->is_boolean()) {
                    EmulatorSettings.SetFsrEnabled(it->get<bool>());
                }
                if (auto it = j.find("show_fps_counter"); it != j.end() && it->is_boolean()) {
                    EmulatorSettings.SetShowFpsCounter(it->get<bool>());
                }
                if (auto it = j.find("console_language");
                    it != j.end() && it->is_number_integer()) {
                    EmulatorSettings.SetConsoleLanguage(it->get<int>());
                }
                if (auto it = j.find("enable_60fps"); it != j.end() && it->is_boolean()) {
                    EmulatorSettings.Set60FpsEnabled(it->get<bool>());
                }
                if (auto it = j.find("enable_custom_textures"); it != j.end() && it->is_boolean()) {
                    EmulatorSettings.SetCustomTexturesEnabled(it->get<bool>());
                }
            }
        }
    }

    LOG_INFO(Config, "[RecompLauncher] Managed session active (data_dir={})",
             data_dir.has_value() ? Common::FS::PathToUTF8String(*data_dir) : "<default>");
}

bool IsListedAchievement(s32 trophy_id) {
    // Matches docs/recomp-achievements-list.json:
    // Platinum (0) and online-only trophies (40, 41, 42) are omitted.
    return trophy_id >= 1 && trophy_id <= 45 && (trophy_id < 40 || trophy_id > 42);
}

std::string TrophyEventName(s32 trophy_id) {
    return "trophy_" + std::to_string(trophy_id);
}

void RegisterTrophies(const std::string& np_comm_id, u32 user_id,
                      const std::vector<std::pair<s32, u64>>& already_unlocked) {
    std::scoped_lock lock{g_mutex};

    const std::string session = GetEnvString("RL_SESSION");
    const std::string test_env = GetEnvString("RL_ACH_TEST");
    const bool enable_test = !test_env.empty() && test_env != "0";

    if (session.empty() && !enable_test) {
        return;
    }

    g_current_collection = np_comm_id;
    g_current_user = user_id;

    if (!g_ach_active.load(std::memory_order_acquire)) {
        g_session_addr = session;
        if (!session.empty()) {
            g_conn = OpenConnLocked(session);
        } else if (enable_test) {
            g_test_mode = true;
            const std::string log_path = GetEnvString("RL_ACH_TEST_LOG");
            g_test_log.open(log_path.empty() ? "rl_achievements_test.log" : log_path,
                            std::ios::out | std::ios::trunc);
        }

        nlohmann::json hello = {
            {"t", "hello"},
            {"sdk", 1},
            {"console", ""},
            {"memory", false},
            {"version", kPortVersion},
        };
        SendJsonLocked(hello);
        PumpIncomingLocked();
        g_ach_active.store(true, std::memory_order_release);
    }

    for (const auto& [id, timestamp] : already_unlocked) {
        (void)timestamp;
        if (!IsListedAchievement(id)) {
            continue;
        }
        nlohmann::json ev = {
            {"t", "event"},
            {"name", TrophyEventName(id)},
            {"earlier", true},
            {"frame", 0},
        };
        SendJsonLocked(ev);
    }

    LOG_INFO(Lib_NpTrophy,
             "[RecompLauncher] Registered trophy set {} for user {} ({} prior unlocks)",
             np_comm_id, user_id, already_unlocked.size());
}

void ReportTrophyUnlock(const std::string& np_comm_id, u32 user_id, s32 trophy_id) {
    if (!g_ach_active.load(std::memory_order_acquire)) {
        return;
    }
    std::scoped_lock lock{g_mutex};
    if (!g_ach_active.load(std::memory_order_relaxed)) {
        return;
    }
    if (np_comm_id != g_current_collection || user_id != g_current_user) {
        return;
    }
    PumpIncomingLocked();
    if (!IsListedAchievement(trophy_id)) {
        return;
    }

    const std::string event_name = TrophyEventName(trophy_id);
    nlohmann::json ev = {
        {"t", "event"},
        {"name", event_name},
        {"frame", 0},
    };
    SendJsonLocked(ev);
    LOG_INFO(Lib_NpTrophy, "[RecompLauncher] Reported achievement event '{}'", event_name);
}

bool ShouldSuppressNativeToast(s32 trophy_id) {
    if (!g_ach_active.load(std::memory_order_acquire)) {
        return false;
    }
    std::scoped_lock lock{g_mutex};
    PumpIncomingLocked();

    const bool listed = IsListedAchievement(trophy_id);
    const bool quiet = g_quiet_toasts.load(std::memory_order_acquire);
    const bool has_list = listed && quiet && LauncherHasLoadedListWithEvent(TrophyEventName(trophy_id));
    LOG_INFO(Lib_NpTrophy, "Trophy {}: notification shown by {}", trophy_id,
             has_list ? "RecompLauncher" : "the game");
    return has_list;
}

void Shutdown() {
    std::scoped_lock lock{g_mutex};
    g_ach_active.store(false, std::memory_order_release);
    g_quiet_toasts.store(false, std::memory_order_release);
    CloseConnLocked();
    if (g_test_log.is_open()) {
        g_test_log.flush();
        g_test_log.close();
    }
    g_test_mode = false;
}

bool IsReadableTrophyFile(const std::filesystem::path& path) {
    pugi::xml_document doc;
    return doc.load_file(path.native().c_str()) &&
           static_cast<bool>(doc.child("trophyconf").child("trophy"));
}

bool EnsureReadableTrophies(const std::filesystem::path& trophy_dir, const std::string& np_comm_id) {
    const auto xml_dir = trophy_dir / "Xml";
    const auto conf_path = xml_dir / "TROPCONF.XML";
    const auto main_path = xml_dir / "TROP.XML";
    if (IsReadableTrophyFile(conf_path) && IsReadableTrophyFile(main_path)) {
        return true;
    }

    // Verify this is JoJo EoH's 46-trophy set: either unencrypted icons TROP045.PNG exist (and
    // TROP046.PNG does not), or np_comm_id matches a known EoH NPCommID.
    std::error_code ec;
    const auto icon_path = [&](std::size_t id) {
        return trophy_dir / "Icons" / fmt::format("TROP{:03d}.PNG", id);
    };
    const bool icon_count_matches =
        std::filesystem::exists(icon_path(kEoHBuiltinTrophies.size() - 1), ec) &&
        !std::filesystem::exists(icon_path(kEoHBuiltinTrophies.size()), ec);
    if (!icon_count_matches && !IsKnownEoHNpCommId(np_comm_id)) {
        LOG_ERROR(Common_Filesystem,
                  "Trophy XML for {} is unreadable and does not match the 46-trophy EoH set",
                  np_comm_id);
        return false;
    }

    pugi::xml_document doc;
    auto root = doc.append_child("trophyconf");
    root.append_attribute("version") = "1.1";
    root.append_child("npcommid").text() = np_comm_id.c_str();
    root.append_child("title-name").text() = "JoJo's Bizarre Adventure: Eyes of Heaven";
    root.append_child("title-detail").text() = "JoJo's Bizarre Adventure: Eyes of Heaven trophies";

    for (std::size_t id = 0; id < kEoHBuiltinTrophies.size(); ++id) {
        const auto& trophy = kEoHBuiltinTrophies[id];
        const char grade[2] = {trophy.grade, '\0'};
        auto node = root.append_child("trophy");
        node.append_attribute("id") = fmt::format("{:03d}", id).c_str();
        node.append_attribute("hidden") = "no";
        node.append_attribute("ttype") = grade;
        node.append_attribute("pid") = (trophy.grade == 'P') ? "-1" : "000";
        node.append_child("name").text() = trophy.name;
        node.append_child("detail").text() = trophy.detail;
    }

    // Remove unreadable localized TROP_XX.XML files so GetTrophyXmlPath falls back to TROP.XML.
    std::vector<std::filesystem::path> unreadable;
    if (std::filesystem::is_directory(xml_dir, ec)) {
        for (const auto& entry : std::filesystem::directory_iterator(xml_dir, ec)) {
            if (!entry.is_regular_file(ec)) {
                ec.clear();
                continue;
            }
            const std::string ext = Common::FS::PathToUTF8String(entry.path().extension());
            if (EndsWithCaseInsensitive(ext, ".xml") && !IsReadableTrophyFile(entry.path())) {
                unreadable.push_back(entry.path());
            }
        }
    }
    for (const auto& path : unreadable) {
        std::filesystem::remove(path, ec);
    }

    std::filesystem::create_directories(xml_dir, ec);
    if (!doc.save_file(main_path.native().c_str()) ||
        !doc.save_file(conf_path.native().c_str())) {
        LOG_ERROR(Common_Filesystem, "Failed to write built-in 46-trophy XML list to {}",
                  Common::FS::PathToUTF8String(xml_dir));
        return false;
    }

    LOG_INFO(Common_Filesystem, "Installed built-in 46-trophy English metadata list for {}",
             np_comm_id);
    return true;
}

} // namespace Core::RecompLauncher

// SPDX-FileCopyrightText: Copyright 2026 JoJo EoH PC P2P Multiplayer Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/libraries/network/steamworks_hle.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <sstream>

#include <nlohmann/json.hpp>

#include "common/logging/log.h"

namespace Libraries::Network {

namespace {

constexpr int kGameDataChannel = 0;   // UnreliableNoDelay game UDP/P2P packets
constexpr int kRoomControlChannel = 1; // Reliable ordered Matching2 room messages & sync
constexpr size_t kMaxSafePacketSize = 65535;
constexpr uint8_t kControlMsgRoomChat = 0x01;
constexpr uint8_t kControlMsgHello = 0x02;

inline uint32_t MakeVirtualIpNbo(uint8_t hostOctet) {
    // 10.0.0.<hostOctet> in network byte order on little-endian x86_64
    return (10u) | (0u << 8) | (0u << 16) | (static_cast<uint32_t>(hostOctet) << 24);
}

inline uint64_t NowEpochSeconds() {
    return static_cast<uint64_t>(std::time(nullptr));
}

std::filesystem::path GetOnlineProfilePath() {
    std::filesystem::path dir = std::filesystem::current_path() / "user_save";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return dir / "online_profile.json";
}

} // namespace

SteamworksHLE& SteamworksHLE::Instance() {
    static SteamworksHLE instance;
    return instance;
}

SteamworksHLE::SteamworksHLE() {
    m_localVirtualIp = MakeVirtualIpNbo(1); // Default Host 10.0.0.1
}

SteamworksHLE::~SteamworksHLE() {
    Shutdown();
}

bool SteamworksHLE::Initialize() {
    if (m_offlineMode.load(std::memory_order_acquire)) {
        LOG_INFO(Lib_Net, "[SteamworksHLE] Offline Mode active; skipping SteamAPI_Init().");
        return false;
    }
    if (m_initialized.load(std::memory_order_acquire)) {
        return true;
    }

    LOG_INFO(Lib_Net, "[SteamworksHLE] Initializing Pure PC P2P Steamworks SDK (AppID 480)...");

    if (!SteamAPI_Init()) {
        LOG_ERROR(Lib_Net, "[SteamworksHLE] SteamAPI_Init() failed! Ensure Steam is running.");
        return false;
    }

    m_initialized.store(true, std::memory_order_release);

    // Warm up Valve Steam Datagram Relay (SDR) immediately
    if (SteamNetworkingUtils()) {
        SteamNetworkingUtils()->InitRelayNetworkAccess();
    }

    LoadOnlineProfile();

    const uint64_t myId = GetMySteamId();
    const std::string myName = GetMyPersonaName();
    LOG_INFO(Lib_Net, "[SteamworksHLE] Initialized! Persona='{}' SteamID={}", myName, myId);

    SetRichPresenceStatus("Playing JoJo's Bizarre Adventure: Eyes of Heaven", 0);

    // If launched with +connect_lobby <id>, immediately join the Steam Lobby
    const uint64_t launchLobby = m_launchConnectLobbyId.load(std::memory_order_acquire);
    if (launchLobby != 0 && !m_launchConnectProcessed) {
        m_launchConnectProcessed = true;
        m_invitedLobbyId.store(launchLobby, std::memory_order_release);
        LOG_INFO(Lib_NpMatching2, "[SteamworksHLE] Auto-joining +connect_lobby {}", launchLobby);
        JoinLobby(launchLobby);
    }

    return true;
}

void SteamworksHLE::Shutdown() {
    if (!m_initialized.exchange(false, std::memory_order_acq_rel)) {
        return;
    }

    LeaveLobby();
    SaveOnlineProfile();
    ClearRichPresenceConnect();

    if (SteamFriends()) {
        SteamFriends()->ClearRichPresence();
    }

    SteamAPI_Shutdown();
    LOG_INFO(Lib_Net, "[SteamworksHLE] Shutdown complete.");
}

void SteamworksHLE::RunCallbacks() {
    if (m_offlineMode.load(std::memory_order_acquire) ||
        !m_initialized.load(std::memory_order_acquire)) {
        return;
    }

    // Non-blocking try_lock so nested callbacks or concurrent calls never deadlock
    std::unique_lock pump_lock(m_callbackPumpMutex, std::try_to_lock);
    if (!pump_lock.owns_lock()) {
        return;
    }

    SteamAPI_RunCallbacks();
    ProcessPendingDeadlines();
    DrainControlChannel();
}

void SteamworksHLE::ProcessPendingDeadlines() {
    const auto now = std::chrono::steady_clock::now();

    CreateLobbyCallback timedOutCreateCb;
    SteamRoomMetadata fallbackRoom;
    bool triggerCreateFallback = false;

    SearchLobbiesCallback timedOutSearchCb;
    std::vector<SteamRoomMetadata> fallbackSearchRooms;
    bool triggerSearchFallback = false;

    JoinLobbyCallback timedOutJoinCb;
    SteamRoomMetadata fallbackJoinRoom;
    bool triggerJoinFallback = false;

    {
        std::lock_guard lock(m_roomMutex);
        if (m_hasPendingCreate && now >= m_pendingCreateDeadline) {
            LOG_WARNING(Lib_NpMatching2,
                        "[SteamworksHLE] Steam CreateLobby timed out; activating local PC host room fallback");
            m_hasPendingCreate = false;
            if (m_currentRoom.lobby_id == 0) {
                m_currentRoom.lobby_id = 0x1000100010001ULL;
                m_currentRoom.session_id = std::to_string(m_currentRoom.lobby_id);
            }
            m_currentLobbyId.store(m_currentRoom.lobby_id, std::memory_order_release);
            fallbackRoom = m_currentRoom;
            timedOutCreateCb = std::move(m_pendingCreateCb);
            triggerCreateFallback = true;
        }
        if (m_hasPendingSearch && now >= m_pendingSearchDeadline) {
            LOG_WARNING(Lib_NpMatching2, "[SteamworksHLE] Steam RequestLobbyList timed out; returning cached/invited rooms");
            m_hasPendingSearch = false;
            timedOutSearchCb = std::move(m_pendingSearchCb);
            triggerSearchFallback = true;
        }
        if (m_hasPendingJoin && now >= m_pendingJoinDeadline) {
            LOG_WARNING(Lib_NpMatching2, "[SteamworksHLE] Steam JoinLobby timed out; completing with local snapshot");
            m_hasPendingJoin = false;
            fallbackJoinRoom = m_currentRoom;
            timedOutJoinCb = std::move(m_pendingJoinCb);
            triggerJoinFallback = true;
        }
    }

    if (triggerCreateFallback && timedOutCreateCb) {
        timedOutCreateCb(true, fallbackRoom);
    }
    if (triggerSearchFallback && timedOutSearchCb) {
        const uint64_t invId = m_invitedLobbyId.load(std::memory_order_acquire);
        if (invId != 0) {
            if (auto snap = GetLobbyMetadataSnapshot(invId)) {
                fallbackSearchRooms.push_back(*snap);
            }
        }
        timedOutSearchCb(fallbackSearchRooms);
    }
    if (triggerJoinFallback && timedOutJoinCb) {
        timedOutJoinCb(true, fallbackJoinRoom);
    }
}

uint64_t SteamworksHLE::GetMySteamId() const {
    if (!m_initialized.load(std::memory_order_acquire) || !SteamUser()) {
        return 0x1000000000000001ULL;
    }
    return SteamUser()->GetSteamID().ConvertToUint64();
}

std::string SteamworksHLE::SanitizeOnlineId(const char* raw) {
    if (!raw || raw[0] == '\0') {
        return "Player_1000";
    }
    std::string sanitized;
    sanitized.reserve(16);
    for (const char* p = raw; *p != '\0' && sanitized.size() < 16; ++p) {
        const unsigned char uc = static_cast<unsigned char>(*p);
        if ((uc >= 'a' && uc <= 'z') || (uc >= 'A' && uc <= 'Z') || (uc >= '0' && uc <= '9') ||
            uc == '_' || uc == '-') {
            sanitized.push_back(static_cast<char>(uc));
        } else if (uc == ' ') {
            sanitized.push_back('_');
        }
    }
    if (sanitized.empty()) {
        sanitized = "Player_1000";
    }
    return sanitized;
}

std::string SteamworksHLE::GetMyPersonaName() const {
    if (!m_initialized.load(std::memory_order_acquire) || !SteamFriends()) {
        return "Player_1000";
    }
    return SanitizeOnlineId(SteamFriends()->GetPersonaName());
}

std::string SteamworksHLE::GetPersonaNameForSteamId(uint64_t steamId) const {
    if (steamId == 0) {
        return "Player_Peer";
    }
    if (steamId == GetMySteamId()) {
        return GetMyPersonaName();
    }
    if (m_initialized.load(std::memory_order_acquire) && SteamFriends()) {
        const char* name = SteamFriends()->GetFriendPersonaName(CSteamID(steamId));
        if (name && name[0] != '\0' && std::strcmp(name, "[unknown]") != 0) {
            return SanitizeOnlineId(name);
        }
    }
    char buf[32];
    std::snprintf(buf, sizeof(buf), "Player_%04X", static_cast<unsigned>(steamId & 0xFFFF));
    return std::string(buf);
}

void SteamworksHLE::FillOnlineId(char* outOnlineId, size_t maxLen) const {
    if (!outOnlineId || maxLen == 0) {
        return;
    }
    const std::string name = GetMyPersonaName();
    std::memset(outOnlineId, 0, maxLen);
    std::strncpy(outOnlineId, name.c_str(), maxLen - 1);
    outOnlineId[maxLen - 1] = '\0';
}

void SteamworksHLE::FillNpId(uint8_t* outHandleData, size_t len) const {
    if (!outHandleData || len == 0) {
        return;
    }
    const std::string name = GetMyPersonaName();
    std::memset(outHandleData, 0, len);
    std::strncpy(reinterpret_cast<char*>(outHandleData), name.c_str(), len - 1);
}

void SteamworksHLE::SetLaunchConnectLobby(uint64_t lobbyId) {
    m_launchConnectLobbyId.store(lobbyId, std::memory_order_release);
    if (lobbyId != 0) {
        m_invitedLobbyId.store(lobbyId, std::memory_order_release);
    }
}

uint64_t SteamworksHLE::GetInvitedLobbyId() const {
    return m_invitedLobbyId.load(std::memory_order_acquire);
}

void SteamworksHLE::ClearInvitedLobbyId() {
    m_invitedLobbyId.store(0, std::memory_order_release);
}

void SteamworksHLE::SetRichPresenceStatus(const std::string& status, uint64_t lobbyId) {
    if (!m_initialized.load(std::memory_order_acquire) || !SteamFriends()) {
        return;
    }
    SteamFriends()->SetRichPresence("status", status.c_str());
    if (lobbyId != 0) {
        const std::string connectStr = "+connect_lobby " + std::to_string(lobbyId);
        SteamFriends()->SetRichPresence("connect", connectStr.c_str());
        SteamFriends()->SetRichPresence("steam_player_group", std::to_string(lobbyId).c_str());
    }
}

void SteamworksHLE::ClearRichPresenceConnect() {
    if (!m_initialized.load(std::memory_order_acquire) || !SteamFriends()) {
        return;
    }
    SteamFriends()->SetRichPresence("connect", "");
    SteamFriends()->SetRichPresence("steam_player_group", "");
}

void SteamworksHLE::OpenInviteOverlay() {
    if (!m_initialized.load(std::memory_order_acquire) || !SteamFriends()) {
        return;
    }
    const uint64_t lobbyId = m_currentLobbyId.load(std::memory_order_acquire);
    if (lobbyId != 0 && lobbyId != 0x1000100010001ULL) {
        LOG_INFO(Lib_NpMatching2, "[SteamworksHLE] Opening Steam Overlay Invite Dialog for lobby {}", lobbyId);
        SteamFriends()->ActivateGameOverlayInviteDialog(CSteamID(lobbyId));
    } else {
        SteamFriends()->ActivateGameOverlay("Friends");
    }
}

// -----------------------------------------------------------------------------
// Serialization Helpers for Steam Lobby Data
// -----------------------------------------------------------------------------

std::string SteamworksHLE::EncodeHex(const std::vector<uint8_t>& bytes) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (uint8_t b : bytes) {
        out.push_back(kHex[(b >> 4) & 0xF]);
        out.push_back(kHex[b & 0xF]);
    }
    return out;
}

std::vector<uint8_t> SteamworksHLE::DecodeHex(const std::string& hex) {
    std::vector<uint8_t> out;
    if (hex.size() < 2 || (hex.size() % 2) != 0) {
        return out;
    }
    out.reserve(hex.size() / 2);
    auto nib = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (size_t i = 0; i < hex.size(); i += 2) {
        int hi = nib(hex[i]);
        int lo = nib(hex[i + 1]);
        if (hi < 0 || lo < 0) break;
        out.push_back(static_cast<uint8_t>((hi << 4) | lo));
    }
    return out;
}

std::string SteamworksHLE::EncodeIntAttrs(const std::vector<SteamRoomIntAttr>& attrs) {
    std::ostringstream oss;
    for (size_t i = 0; i < attrs.size(); ++i) {
        if (i > 0) oss << ';';
        oss << attrs[i].id << ':' << attrs[i].value;
    }
    return oss.str();
}

std::vector<SteamRoomIntAttr> SteamworksHLE::DecodeIntAttrs(const std::string& str) {
    std::vector<SteamRoomIntAttr> out;
    if (str.empty()) return out;
    std::istringstream iss(str);
    std::string item;
    while (std::getline(iss, item, ';')) {
        const size_t colon = item.find(':');
        if (colon == std::string::npos) continue;
        SteamRoomIntAttr a{};
        a.id = static_cast<uint32_t>(std::strtoul(item.substr(0, colon).c_str(), nullptr, 10));
        a.value = static_cast<int32_t>(std::strtol(item.substr(colon + 1).c_str(), nullptr, 10));
        out.push_back(a);
    }
    return out;
}

std::string SteamworksHLE::EncodeBinAttrs(const std::vector<SteamRoomBinAttr>& attrs) {
    std::ostringstream oss;
    for (size_t i = 0; i < attrs.size(); ++i) {
        if (i > 0) oss << ';';
        oss << attrs[i].id << ':' << EncodeHex(attrs[i].data);
    }
    return oss.str();
}

std::vector<SteamRoomBinAttr> SteamworksHLE::DecodeBinAttrs(const std::string& str) {
    std::vector<SteamRoomBinAttr> out;
    if (str.empty()) return out;
    std::istringstream iss(str);
    std::string item;
    while (std::getline(iss, item, ';')) {
        const size_t colon = item.find(':');
        if (colon == std::string::npos) continue;
        SteamRoomBinAttr a{};
        a.id = static_cast<uint32_t>(std::strtoul(item.substr(0, colon).c_str(), nullptr, 10));
        a.data = DecodeHex(item.substr(colon + 1));
        out.push_back(std::move(a));
    }
    return out;
}

void SteamworksHLE::PublishRoomMetadataToSteamLocked() {
    if (!m_initialized.load(std::memory_order_acquire) || !SteamMatchmaking()) {
        return;
    }
    const uint64_t lid = m_currentRoom.lobby_id;
    if (lid == 0 || lid == 0x1000100010001ULL) {
        return;
    }
    const CSteamID steamLobby(lid);
    if (SteamMatchmaking()->GetLobbyOwner(steamLobby) != SteamUser()->GetSteamID()) {
        return;
    }

    SteamMatchmaking()->SetLobbyData(steamLobby, "game", "JoJo_EoH");
    SteamMatchmaking()->SetLobbyData(steamLobby, "title", "Eyes of Heaven");
    SteamMatchmaking()->SetLobbyData(steamLobby, "host_name", m_currentRoom.owner_online_id.c_str());
    SteamMatchmaking()->SetLobbyData(steamLobby, "host_sid", std::to_string(m_currentRoom.owner_steam_id).c_str());
    SteamMatchmaking()->SetLobbyData(steamLobby, "world_id", std::to_string(m_currentRoom.world_id).c_str());
    SteamMatchmaking()->SetLobbyData(steamLobby, "ps4_lobby_id", std::to_string(m_currentRoom.ps4_lobby_id).c_str());
    SteamMatchmaking()->SetLobbyData(steamLobby, "max_slots", std::to_string(m_currentRoom.max_slots).c_str());
    SteamMatchmaking()->SetLobbyData(steamLobby, "flags", std::to_string(m_currentRoom.flags).c_str());
    SteamMatchmaking()->SetLobbyData(steamLobby, "passwd_mask", std::to_string(m_currentRoom.passwd_slot_mask).c_str());
    SteamMatchmaking()->SetLobbyData(steamLobby, "session_id", m_currentRoom.session_id.c_str());
    SteamMatchmaking()->SetLobbyData(steamLobby, "ext_ints", EncodeIntAttrs(m_currentRoom.ext_search_ints).c_str());
    SteamMatchmaking()->SetLobbyData(steamLobby, "ext_sbins", EncodeBinAttrs(m_currentRoom.ext_search_bins).c_str());
    SteamMatchmaking()->SetLobbyData(steamLobby, "ext_bins", EncodeBinAttrs(m_currentRoom.ext_bins).c_str());
    SteamMatchmaking()->SetLobbyData(steamLobby, "int_bins", EncodeBinAttrs(m_currentRoom.int_bins).c_str());
}

SteamRoomMetadata SteamworksHLE::ReadLobbyMetadataFromSteam(CSteamID lobbyId) const {
    SteamRoomMetadata meta{};
    meta.lobby_id = lobbyId.ConvertToUint64();
    meta.server_id = 1;
    meta.world_id = 65537;
    meta.max_slots = 2;
    meta.public_slots = 2;
    meta.session_id = std::to_string(meta.lobby_id);

    if (!m_initialized.load(std::memory_order_acquire) || !SteamMatchmaking()) {
        return meta;
    }

    auto getStr = [&](const char* key) -> std::string {
        const char* val = SteamMatchmaking()->GetLobbyData(lobbyId, key);
        return val ? std::string(val) : std::string{};
    };

    const std::string hostName = getStr("host_name");
    const std::string hostSid = getStr("host_sid");
    const std::string worldId = getStr("world_id");
    const std::string ps4Lobby = getStr("ps4_lobby_id");
    const std::string maxSlots = getStr("max_slots");
    const std::string flags = getStr("flags");
    const std::string passwdMask = getStr("passwd_mask");
    const std::string sessId = getStr("session_id");

    const CSteamID owner = SteamMatchmaking()->GetLobbyOwner(lobbyId);
    meta.owner_steam_id = !hostSid.empty() ? std::strtoull(hostSid.c_str(), nullptr, 10)
                                           : (owner.IsValid() ? owner.ConvertToUint64() : 0);
    meta.owner_online_id = !hostName.empty() ? SanitizeOnlineId(hostName.c_str())
                                             : GetPersonaNameForSteamId(meta.owner_steam_id);
    if (!worldId.empty()) meta.world_id = static_cast<uint32_t>(std::strtoul(worldId.c_str(), nullptr, 10));
    if (!ps4Lobby.empty()) meta.ps4_lobby_id = static_cast<uint32_t>(std::strtoul(ps4Lobby.c_str(), nullptr, 10));
    if (!maxSlots.empty()) {
        meta.max_slots = static_cast<uint16_t>(std::clamp<unsigned long>(
            std::strtoul(maxSlots.c_str(), nullptr, 10), 2UL, 4UL));
    } else {
        const int limit = SteamMatchmaking()->GetLobbyMemberLimit(lobbyId);
        meta.max_slots = static_cast<uint16_t>(limit >= 2 && limit <= 4 ? limit : 2);
    }
    meta.public_slots = meta.max_slots;
    if (!flags.empty()) meta.flags = static_cast<uint32_t>(std::strtoul(flags.c_str(), nullptr, 10));
    if (!passwdMask.empty()) meta.passwd_slot_mask = std::strtoull(passwdMask.c_str(), nullptr, 10);
    if (!sessId.empty()) meta.session_id = sessId;

    meta.ext_search_ints = DecodeIntAttrs(getStr("ext_ints"));
    meta.ext_search_bins = DecodeBinAttrs(getStr("ext_sbins"));
    meta.ext_bins = DecodeBinAttrs(getStr("ext_bins"));
    meta.int_bins = DecodeBinAttrs(getStr("int_bins"));

    // Populate members from live Steam lobby membership
    const int memberCount = SteamMatchmaking()->GetNumLobbyMembers(lobbyId);
    const uint64_t mySid = GetMySteamId();
    uint16_t nextClientId = 2;
    for (int i = 0; i < memberCount; ++i) {
        const CSteamID mSid = SteamMatchmaking()->GetLobbyMemberByIndex(lobbyId, i);
        if (!mSid.IsValid()) continue;
        const uint64_t sid64 = mSid.ConvertToUint64();
        const bool isOwner = (sid64 == meta.owner_steam_id) || (mSid == owner);

        SteamRoomMember mem{};
        mem.steam_id = sid64;
        mem.is_owner = isOwner;
        mem.member_id = isOwner ? 1 : nextClientId++;
        mem.online_id = (sid64 == mySid) ? GetMyPersonaName() : GetPersonaNameForSteamId(sid64);
        mem.virtual_ip_nbo = MakeVirtualIpNbo(static_cast<uint8_t>(isOwner ? 1 : mem.member_id));
        mem.team_id = 1;
        mem.flags = isOwner ? 0x1u : 0u;
        mem.join_date = NowEpochSeconds();
        meta.members.push_back(std::move(mem));
    }

    if (meta.members.empty() && meta.owner_steam_id != 0) {
        SteamRoomMember hostMem{};
        hostMem.member_id = 1;
        hostMem.steam_id = meta.owner_steam_id;
        hostMem.online_id = meta.owner_online_id;
        hostMem.virtual_ip_nbo = MakeVirtualIpNbo(1);
        hostMem.team_id = 1;
        hostMem.flags = 0x1u;
        hostMem.is_owner = true;
        hostMem.join_date = NowEpochSeconds();
        meta.members.push_back(std::move(hostMem));
    }

    return meta;
}

void SteamworksHLE::RefreshMembersFromSteamLobbyLocked(CSteamID lobbyId) {
    if (!m_initialized.load(std::memory_order_acquire) || !SteamMatchmaking()) {
        return;
    }
    const CSteamID owner = SteamMatchmaking()->GetLobbyOwner(lobbyId);
    const uint64_t ownerSid = owner.IsValid() ? owner.ConvertToUint64() : m_currentRoom.owner_steam_id;
    const uint64_t mySid = GetMySteamId();

    m_currentRoom.owner_steam_id = ownerSid;
    m_currentRoom.owner_online_id = GetPersonaNameForSteamId(ownerSid);

    // Preserve existing member IDs & attributes
    std::unordered_map<uint64_t, SteamRoomMember> prevMembers;
    uint16_t maxExistingId = 1;
    for (const auto& m : m_currentRoom.members) {
        prevMembers[m.steam_id] = m;
        if (m.member_id > maxExistingId) {
            maxExistingId = m.member_id;
        }
    }

    std::vector<SteamRoomMember> updated;
    const int count = SteamMatchmaking()->GetNumLobbyMembers(lobbyId);
    for (int i = 0; i < count; ++i) {
        const CSteamID mSid = SteamMatchmaking()->GetLobbyMemberByIndex(lobbyId, i);
        if (!mSid.IsValid()) continue;
        const uint64_t sid64 = mSid.ConvertToUint64();
        const bool isOwner = (sid64 == ownerSid);

        SteamRoomMember mem{};
        if (auto it = prevMembers.find(sid64); it != prevMembers.end()) {
            mem = it->second;
            mem.is_owner = isOwner;
            if (isOwner) mem.member_id = 1;
        } else {
            mem.steam_id = sid64;
            mem.is_owner = isOwner;
            mem.member_id = isOwner ? 1 : ++maxExistingId;
            mem.team_id = 1;
            mem.flags = isOwner ? 0x1u : 0u;
            mem.join_date = NowEpochSeconds();
        }
        mem.online_id = (sid64 == mySid) ? GetMyPersonaName() : GetPersonaNameForSteamId(sid64);
        const uint8_t octet = static_cast<uint8_t>(isOwner ? 1 : std::clamp<uint16_t>(mem.member_id, 2, 254));
        mem.virtual_ip_nbo = MakeVirtualIpNbo(octet);

        if (sid64 == mySid) {
            std::lock_guard plock(m_peerMutex);
            m_localVirtualIp = mem.virtual_ip_nbo;
        } else {
            RegisterPeer(sid64, octet);
        }
        updated.push_back(std::move(mem));
    }

    if (!updated.empty()) {
        m_currentRoom.members = std::move(updated);
    }
}

void SteamworksHLE::AcceptPeerP2PSession(uint64_t steamId) {
    if (!m_initialized.load(std::memory_order_acquire) || !SteamNetworkingMessages() ||
        steamId == 0 || steamId == GetMySteamId()) {
        return;
    }
    SteamNetworkingIdentity identity;
    identity.SetSteamID64(steamId);
    SteamNetworkingMessages()->AcceptSessionWithUser(identity);

    // Send a tiny control-channel hello to immediately establish the SDR relay route
    uint8_t hello[2] = {kControlMsgHello, 0};
    SteamNetworkingMessages()->SendMessageToUser(
        identity, hello, sizeof(hello),
        k_nSteamNetworkingSend_Reliable | k_nSteamNetworkingSend_AutoRestartBrokenSession,
        kRoomControlChannel);
}

// -----------------------------------------------------------------------------
// Matchmaking Operations
// -----------------------------------------------------------------------------

void SteamworksHLE::CreateLobbyAsync(const SteamRoomMetadata& initialMeta, bool openInviteOverlay,
                                     CreateLobbyCallback onComplete) {
    // Cleanly leave any previous lobby first
    if (m_currentLobbyId.load(std::memory_order_acquire) != 0) {
        LeaveLobby();
    }

    {
        std::lock_guard lock(m_roomMutex);
        m_currentRoom = initialMeta;
        m_currentRoom.owner_steam_id = GetMySteamId();
        m_currentRoom.owner_online_id = GetMyPersonaName();
        m_currentRoom.max_slots = std::clamp<uint16_t>(m_currentRoom.max_slots, 2, 4);
        m_currentRoom.public_slots = m_currentRoom.max_slots;
        m_currentRoom.members.clear();

        SteamRoomMember selfMem{};
        selfMem.member_id = 1;
        selfMem.steam_id = m_currentRoom.owner_steam_id;
        selfMem.online_id = m_currentRoom.owner_online_id;
        selfMem.virtual_ip_nbo = MakeVirtualIpNbo(1);
        selfMem.team_id = 1;
        selfMem.flags = 0x1u; // OWNER
        selfMem.is_owner = true;
        selfMem.join_date = NowEpochSeconds();
        m_currentRoom.members.push_back(std::move(selfMem));

        {
            std::lock_guard plock(m_peerMutex);
            m_localVirtualIp = MakeVirtualIpNbo(1);
            m_ipToSteamId.clear();
            m_steamIdToIp.clear();
            m_lastPeerSteamId = 0;
            m_nextPeerIpIndex = 2;
        }

        m_openOverlayOnCreate = openInviteOverlay;
        m_pendingCreateCb = std::move(onComplete);
        m_hasPendingCreate = true;
        m_pendingCreateDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
    }

    if (!m_initialized.load(std::memory_order_acquire) || !SteamMatchmaking()) {
        LOG_WARNING(Lib_NpMatching2, "[SteamworksHLE] Steam inactive; completing local PC host room immediately");
        CreateLobbyCallback cb;
        SteamRoomMetadata snap;
        {
            std::lock_guard lock(m_roomMutex);
            m_currentRoom.lobby_id = 0x1000100010001ULL;
            m_currentRoom.session_id = std::to_string(m_currentRoom.lobby_id);
            m_currentLobbyId.store(m_currentRoom.lobby_id, std::memory_order_release);
            m_hasPendingCreate = false;
            snap = m_currentRoom;
            cb = std::move(m_pendingCreateCb);
        }
        if (cb) cb(true, snap);
        return;
    }

    const int maxMembers = std::clamp<int>(initialMeta.max_slots > 0 ? initialMeta.max_slots : 4, 2, 4);
    LOG_INFO(Lib_NpMatching2, "[SteamworksHLE] Calling SteamMatchmaking()->CreateLobby(Public, maxMembers={})",
             maxMembers);
    SteamAPICall_t hCall = SteamMatchmaking()->CreateLobby(k_ELobbyTypePublic, maxMembers);
    m_lobbyCreatedCallResult.Set(hCall, this, &SteamworksHLE::OnLobbyCreated);
}

bool SteamworksHLE::CreateLobby(int maxMembers, bool openInviteOverlay) {
    SteamRoomMetadata meta{};
    meta.max_slots = static_cast<uint16_t>(std::clamp(maxMembers, 2, 4));
    CreateLobbyAsync(meta, openInviteOverlay, nullptr);
    return m_initialized.load(std::memory_order_acquire);
}

void SteamworksHLE::SearchLobbiesAsync(SearchLobbiesCallback onComplete) {
    if (!m_initialized.load(std::memory_order_acquire) || !SteamMatchmaking()) {
        if (onComplete) onComplete({});
        return;
    }

    {
        std::lock_guard lock(m_roomMutex);
        m_pendingSearchCb = std::move(onComplete);
        m_hasPendingSearch = true;
        m_pendingSearchDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
    }

    LOG_INFO(Lib_NpMatching2, "[SteamworksHLE] Requesting Steam lobby list (game=JoJo_EoH)...");
    SteamMatchmaking()->AddRequestLobbyListDistanceFilter(k_ELobbyDistanceFilterWorldwide);
    SteamMatchmaking()->AddRequestLobbyListStringFilter("game", "JoJo_EoH", k_ELobbyComparisonEqual);
    SteamAPICall_t hCall = SteamMatchmaking()->RequestLobbyList();
    m_lobbyMatchListCallResult.Set(hCall, this, &SteamworksHLE::OnLobbyMatchList);
}

void SteamworksHLE::SearchLobbies() {
    SearchLobbiesAsync(nullptr);
}

void SteamworksHLE::JoinLobbyAsync(uint64_t steamIdLobby, JoinLobbyCallback onComplete) {
    if (steamIdLobby == 0) {
        if (onComplete) onComplete(false, SteamRoomMetadata{});
        return;
    }

    // If we are ALREADY inside this Steam Lobby (e.g., joined via Steam Overlay invite or +connect_lobby),
    // complete immediately with the live Steam lobby snapshot!
    if (m_currentLobbyId.load(std::memory_order_acquire) == steamIdLobby &&
        m_initialized.load(std::memory_order_acquire) && SteamMatchmaking()) {
        SteamRoomMetadata snap;
        {
            std::lock_guard lock(m_roomMutex);
            m_currentRoom = ReadLobbyMetadataFromSteam(CSteamID(steamIdLobby));
            RefreshMembersFromSteamLobbyLocked(CSteamID(steamIdLobby));
            snap = m_currentRoom;
        }
        if (snap.owner_steam_id != 0 && snap.owner_steam_id != GetMySteamId()) {
            AcceptPeerP2PSession(snap.owner_steam_id);
        }
        SetRichPresenceStatus("In an Online Lobby", steamIdLobby);
        if (onComplete) onComplete(true, snap);
        return;
    }

    if (!m_initialized.load(std::memory_order_acquire) || !SteamMatchmaking()) {
        if (onComplete) onComplete(false, SteamRoomMetadata{});
        return;
    }

    {
        std::lock_guard lock(m_roomMutex);
        m_pendingJoinLobbyId = steamIdLobby;
        m_pendingJoinCb = std::move(onComplete);
        m_hasPendingJoin = true;
        m_pendingJoinDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    }

    LOG_INFO(Lib_NpMatching2, "[SteamworksHLE] Calling SteamMatchmaking()->JoinLobby({})...", steamIdLobby);
    SteamAPICall_t hCall = SteamMatchmaking()->JoinLobby(CSteamID(steamIdLobby));
    m_lobbyEnterCallResult.Set(hCall, this, &SteamworksHLE::OnLobbyEntered);
}

bool SteamworksHLE::JoinLobby(uint64_t steamIdLobby) {
    JoinLobbyAsync(steamIdLobby, nullptr);
    return m_initialized.load(std::memory_order_acquire);
}

void SteamworksHLE::LeaveLobby() {
    const uint64_t lid = m_currentLobbyId.exchange(0, std::memory_order_acq_rel);
    if (m_initialized.load(std::memory_order_acquire) && SteamMatchmaking() && lid != 0 &&
        lid != 0x1000100010001ULL) {
        LOG_INFO(Lib_NpMatching2, "[SteamworksHLE] Leaving Steam lobby {}", lid);
        SteamMatchmaking()->LeaveLobby(CSteamID(lid));
    }

    ClearRichPresenceConnect();
    SetRichPresenceStatus("In Menus", 0);

    // Close P2P sessions with old peers cleanly
    if (m_initialized.load(std::memory_order_acquire) && SteamNetworkingMessages()) {
        std::lock_guard plock(m_peerMutex);
        for (const auto& [sid, ip] : m_steamIdToIp) {
            SteamNetworkingIdentity id;
            id.SetSteamID64(sid);
            SteamNetworkingMessages()->CloseSessionWithUser(id);
        }
        m_ipToSteamId.clear();
        m_steamIdToIp.clear();
        m_lastPeerSteamId = 0;
        m_nextPeerIpIndex = 2;
        m_localVirtualIp = MakeVirtualIpNbo(1);
    }

    std::lock_guard lock(m_roomMutex);
    m_currentRoom = SteamRoomMetadata{};
}

void SteamworksHLE::SetLobbyData(const std::string& key, const std::string& value) {
    const uint64_t lid = m_currentLobbyId.load(std::memory_order_acquire);
    if (m_initialized.load(std::memory_order_acquire) && lid != 0 && lid != 0x1000100010001ULL &&
        SteamMatchmaking()) {
        SteamMatchmaking()->SetLobbyData(CSteamID(lid), key.c_str(), value.c_str());
    }
}

std::string SteamworksHLE::GetLobbyData(const std::string& key) const {
    const uint64_t lid = m_currentLobbyId.load(std::memory_order_acquire);
    if (m_initialized.load(std::memory_order_acquire) && lid != 0 && lid != 0x1000100010001ULL &&
        SteamMatchmaking()) {
        const char* val = SteamMatchmaking()->GetLobbyData(CSteamID(lid), key.c_str());
        return val ? std::string(val) : std::string{};
    }
    return {};
}

std::string SteamworksHLE::GetCurrentSessionId() const {
    std::lock_guard lock(m_roomMutex);
    if (!m_currentRoom.session_id.empty()) {
        return m_currentRoom.session_id;
    }
    const uint64_t lid = m_currentLobbyId.load(std::memory_order_acquire);
    return lid != 0 ? std::to_string(lid) : "1000100010001";
}

std::optional<SteamRoomMetadata> SteamworksHLE::GetCurrentRoomSnapshot() const {
    std::lock_guard lock(m_roomMutex);
    if (m_currentRoom.lobby_id == 0) {
        return std::nullopt;
    }
    return m_currentRoom;
}

std::optional<SteamRoomMetadata> SteamworksHLE::GetLobbyMetadataSnapshot(uint64_t lobbyId) const {
    if (lobbyId == 0) {
        return std::nullopt;
    }
    {
        std::lock_guard lock(m_roomMutex);
        if (m_currentRoom.lobby_id == lobbyId) {
            return m_currentRoom;
        }
    }
    if (m_initialized.load(std::memory_order_acquire) && SteamMatchmaking()) {
        return ReadLobbyMetadataFromSteam(CSteamID(lobbyId));
    }
    return std::nullopt;
}

void SteamworksHLE::UpdateRoomExternalAttributes(const std::vector<SteamRoomIntAttr>& searchInts,
                                                 const std::vector<SteamRoomBinAttr>& searchBins,
                                                 const std::vector<SteamRoomBinAttr>& extBins) {
    std::lock_guard lock(m_roomMutex);
    for (const auto& a : searchInts) {
        auto it = std::find_if(m_currentRoom.ext_search_ints.begin(), m_currentRoom.ext_search_ints.end(),
                               [&](const auto& x) { return x.id == a.id; });
        if (it != m_currentRoom.ext_search_ints.end()) *it = a;
        else m_currentRoom.ext_search_ints.push_back(a);
    }
    for (const auto& a : searchBins) {
        auto it = std::find_if(m_currentRoom.ext_search_bins.begin(), m_currentRoom.ext_search_bins.end(),
                               [&](const auto& x) { return x.id == a.id; });
        if (it != m_currentRoom.ext_search_bins.end()) *it = a;
        else m_currentRoom.ext_search_bins.push_back(a);
    }
    for (const auto& a : extBins) {
        auto it = std::find_if(m_currentRoom.ext_bins.begin(), m_currentRoom.ext_bins.end(),
                               [&](const auto& x) { return x.id == a.id; });
        if (it != m_currentRoom.ext_bins.end()) *it = a;
        else m_currentRoom.ext_bins.push_back(a);
    }
    PublishRoomMetadataToSteamLocked();
}

void SteamworksHLE::UpdateRoomInternalAttributes(uint32_t flagFilter, uint32_t flagAttr,
                                                 const std::vector<SteamRoomBinAttr>& intBins,
                                                 std::optional<uint64_t> passwdMask) {
    std::lock_guard lock(m_roomMutex);
    m_currentRoom.flags = (m_currentRoom.flags & ~flagFilter) | (flagAttr & flagFilter);
    if (passwdMask.has_value()) {
        m_currentRoom.passwd_slot_mask = *passwdMask;
    }
    for (const auto& a : intBins) {
        auto it = std::find_if(m_currentRoom.int_bins.begin(), m_currentRoom.int_bins.end(),
                               [&](const auto& x) { return x.id == a.id; });
        if (it != m_currentRoom.int_bins.end()) *it = a;
        else m_currentRoom.int_bins.push_back(a);
    }
    PublishRoomMetadataToSteamLocked();
}

void SteamworksHLE::UpdateMyMemberAttributes(uint16_t teamId, uint32_t flagFilter, uint32_t flagAttr,
                                             const std::vector<SteamRoomBinAttr>& binAttrs) {
    const uint64_t mySid = GetMySteamId();
    std::lock_guard lock(m_roomMutex);
    for (auto& m : m_currentRoom.members) {
        if (m.steam_id == mySid) {
            if (teamId != 0) m.team_id = teamId;
            m.flags = (m.flags & ~flagFilter) | (flagAttr & flagFilter);
            for (const auto& a : binAttrs) {
                auto it = std::find_if(m.bin_attrs.begin(), m.bin_attrs.end(),
                                       [&](const auto& x) { return x.id == a.id; });
                if (it != m.bin_attrs.end()) *it = a;
                else m.bin_attrs.push_back(a);
            }
            break;
        }
    }
}

bool SteamworksHLE::SendRoomMessage(uint64_t /*roomId*/, uint16_t castType,
                                    const std::vector<uint16_t>& dstMembers, const void* msg,
                                    size_t len) {
    if (!m_initialized.load(std::memory_order_acquire) || !SteamNetworkingMessages() ||
        !msg || len == 0 || len > kMaxSafePacketSize - 16) {
        return false;
    }

    uint16_t myMemberId = 1;
    std::vector<uint64_t> targetSteamIds;
    const uint64_t mySid = GetMySteamId();

    {
        std::lock_guard lock(m_roomMutex);
        for (const auto& m : m_currentRoom.members) {
            if (m.steam_id == mySid) {
                myMemberId = m.member_id;
            }
        }
        for (const auto& m : m_currentRoom.members) {
            if (m.steam_id == mySid) continue;
            if (dstMembers.empty() ||
                std::find(dstMembers.begin(), dstMembers.end(), m.member_id) != dstMembers.end()) {
                targetSteamIds.push_back(m.steam_id);
            }
        }
    }

    // Packet layout: [u8 kind=0x01][u16 srcMemberId][u16 castType][u32 len][payload...]
    std::vector<uint8_t> pkt(9 + len);
    pkt[0] = kControlMsgRoomChat;
    std::memcpy(&pkt[1], &myMemberId, 2);
    std::memcpy(&pkt[3], &castType, 2);
    const uint32_t payloadLen = static_cast<uint32_t>(len);
    std::memcpy(&pkt[5], &payloadLen, 4);
    std::memcpy(&pkt[9], msg, len);

    for (uint64_t sid : targetSteamIds) {
        SteamNetworkingIdentity id;
        id.SetSteamID64(sid);
        SteamNetworkingMessages()->SendMessageToUser(
            id, pkt.data(), static_cast<uint32>(pkt.size()),
            k_nSteamNetworkingSend_Reliable | k_nSteamNetworkingSend_AutoRestartBrokenSession,
            kRoomControlChannel);
    }
    return true;
}

void SteamworksHLE::DrainControlChannel() {
    if (!m_initialized.load(std::memory_order_acquire) || !SteamNetworkingMessages()) {
        return;
    }
    SteamNetworkingMessage_t* msgs[16];
    const int count = SteamNetworkingMessages()->ReceiveMessagesOnChannel(kRoomControlChannel, msgs, 16);
    for (int i = 0; i < count; ++i) {
        SteamNetworkingMessage_t* pMsg = msgs[i];
        if (!pMsg) continue;
        if (pMsg->m_pData && pMsg->m_cbSize >= 2 && pMsg->m_cbSize <= kMaxSafePacketSize) {
            const auto* bytes = static_cast<const uint8_t*>(pMsg->m_pData);
            const uint64_t senderSid = pMsg->m_identityPeer.GetSteamID64();
            if (senderSid != 0) {
                RegisterPeer(senderSid);
            }
            if (bytes[0] == kControlMsgRoomChat && pMsg->m_cbSize >= 9) {
                uint16_t srcMemberId = 0;
                uint16_t castType = 0;
                uint32_t payloadLen = 0;
                std::memcpy(&srcMemberId, &bytes[1], 2);
                std::memcpy(&castType, &bytes[3], 2);
                std::memcpy(&payloadLen, &bytes[5], 4);
                if (9 + payloadLen <= static_cast<uint32_t>(pMsg->m_cbSize)) {
                    std::vector<uint8_t> payload(bytes + 9, bytes + 9 + payloadLen);
                    RoomMessageHook hook;
                    {
                        std::lock_guard hlock(m_hooksMutex);
                        hook = m_onRoomMessage;
                    }
                    if (hook) {
                        hook(m_currentLobbyId.load(std::memory_order_acquire), srcMemberId,
                             GetPersonaNameForSteamId(senderSid), senderSid, castType, payload);
                    }
                }
            }
        }
        pMsg->Release();
    }
}

void SteamworksHLE::SetMatching2Hooks(MemberEventHook onMemberJoined, MemberEventHook onMemberLeft,
                                      RoomMessageHook onRoomMessage, InviteHook onInviteAccepted) {
    std::lock_guard lock(m_hooksMutex);
    m_onMemberJoined = std::move(onMemberJoined);
    m_onMemberLeft = std::move(onMemberLeft);
    m_onRoomMessage = std::move(onRoomMessage);
    m_onInviteAccepted = std::move(onInviteAccepted);
}

// -----------------------------------------------------------------------------
// Virtual Peer IPv4 (10.0.0.0/24) & Valve SDR P2P Transport (Channel 0)
// -----------------------------------------------------------------------------

bool SteamworksHLE::IsVirtualPeerIp(uint32_t ipNbo) const {
    return (ipNbo & 0x00FFFFFFu) == ((10u) | (0u << 8) | (0u << 16)); // 10.0.0.x
}

bool SteamworksHLE::HasActivePeer() const {
    std::lock_guard lock(m_peerMutex);
    return m_lastPeerSteamId != 0;
}

uint32_t SteamworksHLE::GetLocalVirtualIp() const {
    std::lock_guard lock(m_peerMutex);
    return m_localVirtualIp;
}

std::string SteamworksHLE::GetLocalVirtualIpString() const {
    const uint32_t ip = GetLocalVirtualIp();
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%u.%u.%u.%u", ip & 0xFFu, (ip >> 8) & 0xFFu,
                  (ip >> 16) & 0xFFu, (ip >> 24) & 0xFFu);
    return std::string(buf);
}

uint32_t SteamworksHLE::GetActivePeerIp() const {
    std::lock_guard lock(m_peerMutex);
    if (m_lastPeerSteamId != 0) {
        if (auto it = m_steamIdToIp.find(m_lastPeerSteamId); it != m_steamIdToIp.end()) {
            return it->second;
        }
    }
    return MakeVirtualIpNbo(2); // 10.0.0.2
}

uint32_t SteamworksHLE::RegisterPeer(uint64_t steamId, uint8_t preferredHostOctet) {
    if (steamId == 0 || steamId == GetMySteamId()) {
        return GetLocalVirtualIp();
    }

    std::lock_guard lock(m_peerMutex);
    if (auto it = m_steamIdToIp.find(steamId); it != m_steamIdToIp.end()) {
        m_lastPeerSteamId = steamId;
        return it->second;
    }

    uint8_t octet = preferredHostOctet;
    if (octet == 0 || MakeVirtualIpNbo(octet) == m_localVirtualIp ||
        m_ipToSteamId.contains(MakeVirtualIpNbo(octet))) {
        uint32_t idx = m_nextPeerIpIndex++;
        if (idx > 254) idx = 2;
        if (MakeVirtualIpNbo(static_cast<uint8_t>(idx)) == m_localVirtualIp) {
            idx = (idx % 253) + 2;
        }
        octet = static_cast<uint8_t>(idx);
    }

    const uint32_t ip = MakeVirtualIpNbo(octet);
    m_steamIdToIp[steamId] = ip;
    m_ipToSteamId[ip] = steamId;
    m_lastPeerSteamId = steamId;
    LOG_INFO(Lib_Net, "[SteamworksHLE] Assigned virtual SDR IP {}.{}.{}.{} -> SteamID={}",
             ip & 0xFFu, (ip >> 8) & 0xFFu, (ip >> 16) & 0xFFu, (ip >> 24) & 0xFFu, steamId);
    return ip;
}

uint64_t SteamworksHLE::GetSteamIdFromIp(uint32_t ipNbo) const {
    std::lock_guard lock(m_peerMutex);
    auto it = m_ipToSteamId.find(ipNbo);
    return it != m_ipToSteamId.end() ? it->second : 0;
}

uint32_t SteamworksHLE::GetIpFromSteamId(uint64_t steamId) const {
    if (steamId == 0) return 0;
    if (steamId == GetMySteamId()) return GetLocalVirtualIp();
    std::lock_guard lock(m_peerMutex);
    auto it = m_steamIdToIp.find(steamId);
    return it != m_steamIdToIp.end() ? it->second : 0;
}

uint32_t SteamworksHLE::GetPeerPingUs(uint64_t steamId) const {
    if (!m_initialized.load(std::memory_order_acquire) || steamId == 0 || steamId == GetMySteamId()) {
        return 10000; // 10ms local/default
    }
    if (SteamNetworkingMessages()) {
        SteamNetworkingIdentity id;
        id.SetSteamID64(steamId);
        SteamNetConnectionRealTimeStatus_t rtStatus{};
        const auto state = SteamNetworkingMessages()->GetSessionConnectionInfo(id, nullptr, &rtStatus);
        if (state == k_ESteamNetworkingConnectionState_Connected && rtStatus.m_nPing > 0) {
            return static_cast<uint32_t>(rtStatus.m_nPing) * 1000u;
        }
    }
    return 25000; // Clean 25ms default while SDR route warms up (full 4-5 signal bars)
}

uint32_t SteamworksHLE::GetPeerPingUsByIp(uint32_t ipNbo) const {
    return GetPeerPingUs(GetSteamIdFromIp(ipNbo));
}

int SteamworksHLE::SendTo(const void* buf, size_t len, uint32_t destIpNbo, uint16_t /*destPortHost*/) {
    if (!m_initialized.load(std::memory_order_acquire) || !SteamNetworkingMessages() ||
        buf == nullptr || len == 0 || len > kMaxSafePacketSize) {
        return -1;
    }

    uint64_t targetSteamId = GetSteamIdFromIp(destIpNbo);
    if (targetSteamId == 0) {
        std::lock_guard lock(m_peerMutex);
        targetSteamId = m_lastPeerSteamId;
    }
    if (targetSteamId == 0) {
        return -1;
    }

    SteamNetworkingIdentity identity;
    identity.SetSteamID64(targetSteamId);

    const EResult res = SteamNetworkingMessages()->SendMessageToUser(
        identity, buf, static_cast<uint32>(len),
        k_nSteamNetworkingSend_UnreliableNoDelay | k_nSteamNetworkingSend_AutoRestartBrokenSession,
        kGameDataChannel);

    return (res == k_EResultOK) ? static_cast<int>(len) : -1;
}

int SteamworksHLE::RecvFrom(void* buf, size_t len, uint32_t* srcIpNbo, uint16_t* srcPortHost) {
    if (!m_initialized.load(std::memory_order_acquire) || !SteamNetworkingMessages() ||
        buf == nullptr || len == 0) {
        return 0;
    }

    SteamNetworkingMessage_t* pMsg = nullptr;
    const int count = SteamNetworkingMessages()->ReceiveMessagesOnChannel(kGameDataChannel, &pMsg, 1);
    if (count > 0 && pMsg != nullptr) {
        if (pMsg->m_cbSize <= 0 || static_cast<size_t>(pMsg->m_cbSize) > kMaxSafePacketSize ||
            pMsg->m_pData == nullptr) {
            LOG_WARNING(Lib_Net, "[SteamworksHLE] Dropping invalid/oversized SDR packet (size={})",
                        pMsg->m_cbSize);
            pMsg->Release();
            return 0;
        }

        const size_t copySize = std::min(len, static_cast<size_t>(pMsg->m_cbSize));
        std::memcpy(buf, pMsg->m_pData, copySize);

        const uint64_t senderSid = pMsg->m_identityPeer.GetSteamID64();
        const uint32_t peerIp = (senderSid != 0) ? RegisterPeer(senderSid) : MakeVirtualIpNbo(2);

        if (srcIpNbo) *srcIpNbo = peerIp;
        if (srcPortHost) *srcPortHost = 3658;

        pMsg->Release();
        return static_cast<int>(copySize);
    }
    return 0;
}

// -----------------------------------------------------------------------------
// Steamworks Callbacks
// -----------------------------------------------------------------------------

void SteamworksHLE::OnLobbyCreated(LobbyCreated_t* pResult, bool bIOFailure) {
    CreateLobbyCallback cb;
    SteamRoomMetadata snap;
    bool openOverlay = false;

    const bool ok = !bIOFailure && pResult && pResult->m_eResult == k_EResultOK;
    if (!ok) {
        LOG_ERROR(Lib_NpMatching2, "[SteamworksHLE] Steam CreateLobby failed (io={} result={}); using local PC room",
                  bIOFailure, pResult ? static_cast<int>(pResult->m_eResult) : -1);
    }

    {
        std::lock_guard lock(m_roomMutex);
        const uint64_t lid = ok ? pResult->m_ulSteamIDLobby : 0x1000100010001ULL;
        m_currentRoom.lobby_id = lid;
        m_currentRoom.session_id = std::to_string(lid);
        m_currentLobbyId.store(lid, std::memory_order_release);

        if (ok) {
            PublishRoomMetadataToSteamLocked();
            RefreshMembersFromSteamLobbyLocked(CSteamID(lid));
        }

        openOverlay = m_openOverlayOnCreate;
        m_openOverlayOnCreate = false;
        m_hasPendingCreate = false;
        snap = m_currentRoom;
        cb = std::move(m_pendingCreateCb);
    }

    if (ok) {
        LOG_INFO(Lib_NpMatching2, "[SteamworksHLE] Steam Lobby CREATED! lobbyId={} host='{}'",
                 snap.lobby_id, snap.owner_online_id);
        SetRichPresenceStatus("In an Online Lobby", snap.lobby_id);
        if (openOverlay) {
            OpenInviteOverlay();
        }
    }

    if (cb) {
        cb(true, snap);
    }
}

void SteamworksHLE::OnLobbyEntered(LobbyEnter_t* pResult, bool bIOFailure) {
    JoinLobbyCallback cb;
    SteamRoomMetadata snap;
    const bool ok = !bIOFailure && pResult &&
                    pResult->m_EChatRoomEnterResponse == k_EChatRoomEnterResponseSuccess;

    if (!ok) {
        LOG_ERROR(Lib_NpMatching2, "[SteamworksHLE] Steam JoinLobby failed (io={} resp={})",
                  bIOFailure, pResult ? pResult->m_EChatRoomEnterResponse : 0);
        {
            std::lock_guard lock(m_roomMutex);
            m_hasPendingJoin = false;
            cb = std::move(m_pendingJoinCb);
        }
        if (cb) cb(false, SteamRoomMetadata{});
        return;
    }

    const uint64_t lid = pResult->m_ulSteamIDLobby;
    m_currentLobbyId.store(lid, std::memory_order_release);

    {
        std::lock_guard lock(m_roomMutex);
        m_currentRoom = ReadLobbyMetadataFromSteam(CSteamID(lid));
        RefreshMembersFromSteamLobbyLocked(CSteamID(lid));
        m_hasPendingJoin = false;
        snap = m_currentRoom;
        cb = std::move(m_pendingJoinCb);
    }

    LOG_INFO(Lib_NpMatching2, "[SteamworksHLE] Joined Steam Lobby {} (owner='{}' members={})",
             lid, snap.owner_online_id, snap.members.size());

    // Immediately establish P2P SDR sessions with host and all peers in lobby
    for (const auto& m : snap.members) {
        if (m.steam_id != 0 && m.steam_id != GetMySteamId()) {
            AcceptPeerP2PSession(m.steam_id);
        }
    }

    SetRichPresenceStatus("In an Online Lobby", lid);

    if (cb) {
        cb(true, snap);
    } else if (m_invitedLobbyId.load(std::memory_order_acquire) == lid) {
        // Trigger invite hook into SystemService/Matching2 so EoH can see the invite!
        InviteHook invHook;
        {
            std::lock_guard hlock(m_hooksMutex);
            invHook = m_onInviteAccepted;
        }
        if (invHook) {
            invHook(lid, snap.session_id, snap.owner_online_id, snap.owner_steam_id);
        }
    }
}

void SteamworksHLE::OnLobbyMatchList(LobbyMatchList_t* pResult, bool bIOFailure) {
    SearchLobbiesCallback cb;
    {
        std::lock_guard lock(m_roomMutex);
        m_hasPendingSearch = false;
        cb = std::move(m_pendingSearchCb);
    }

    std::vector<SteamRoomMetadata> rooms;

    // 1. Always inject an invited/pre-joined host lobby at the very top (index 0)!
    const uint64_t invitedId = m_invitedLobbyId.load(std::memory_order_acquire);
    if (invitedId != 0 && SteamMatchmaking()) {
        auto invMeta = ReadLobbyMetadataFromSteam(CSteamID(invitedId));
        if (invMeta.owner_steam_id != GetMySteamId()) {
            rooms.push_back(std::move(invMeta));
        }
    }

    // 2. Append all matching Steam lobbies discovered via RequestLobbyList
    if (!bIOFailure && pResult && SteamMatchmaking()) {
        const uint32 count = pResult->m_nLobbiesMatching;
        LOG_INFO(Lib_NpMatching2, "[SteamworksHLE] Steam found {} EoH lobby(s)", count);
        for (uint32 i = 0; i < count; ++i) {
            const CSteamID lid = SteamMatchmaking()->GetLobbyByIndex(static_cast<int>(i));
            if (!lid.IsValid()) continue;
            const uint64_t id64 = lid.ConvertToUint64();
            if (id64 == invitedId) continue; // Already injected at top
            auto meta = ReadLobbyMetadataFromSteam(lid);
            if (meta.owner_steam_id == GetMySteamId()) continue; // Don't list our own room
            rooms.push_back(std::move(meta));
        }
    }

    if (cb) {
        cb(rooms);
    }
}

void SteamworksHLE::OnGameLobbyJoinRequested(GameLobbyJoinRequested_t* pCallback) {
    if (!pCallback) return;
    const uint64_t lid = pCallback->m_steamIDLobby.ConvertToUint64();
    const uint64_t friendSid = pCallback->m_steamIDFriend.ConvertToUint64();
    LOG_INFO(Lib_NpMatching2,
             "[SteamworksHLE] Steam Overlay Invite Accepted! lobbyId={} friendSteamId={}",
             lid, friendSid);

    m_invitedLobbyId.store(lid, std::memory_order_release);
    if (friendSid != 0) {
        AcceptPeerP2PSession(friendSid);
    }
    JoinLobby(lid);
}

void SteamworksHLE::OnLobbyChatUpdate(LobbyChatUpdate_t* pCallback) {
    if (!pCallback) return;
    const uint64_t lid = pCallback->m_ulSteamIDLobby;
    const uint64_t userSid = pCallback->m_ulSteamIDUserChanged;
    const uint32 stateChange = pCallback->m_rgfChatMemberStateChange;

    LOG_INFO(Lib_NpMatching2, "[SteamworksHLE] LobbyChatUpdate lobby={} user={} change={:#x}",
             lid, userSid, stateChange);

    if (userSid == GetMySteamId()) {
        return;
    }

    if (stateChange & k_EChatMemberStateChangeEntered) {
        SteamRoomMember joinedMember{};
        bool found = false;
        {
            std::lock_guard lock(m_roomMutex);
            RefreshMembersFromSteamLobbyLocked(CSteamID(lid));
            for (const auto& m : m_currentRoom.members) {
                if (m.steam_id == userSid) {
                    joinedMember = m;
                    found = true;
                    break;
                }
            }
        }
        AcceptPeerP2PSession(userSid);

        if (found) {
            MemberEventHook hook;
            {
                std::lock_guard hlock(m_hooksMutex);
                hook = m_onMemberJoined;
            }
            if (hook) {
                hook(lid, joinedMember);
            }
        }
    } else if (stateChange & (k_EChatMemberStateChangeLeft | k_EChatMemberStateChangeDisconnected |
                              k_EChatMemberStateChangeKicked | k_EChatMemberStateChangeBanned)) {
        SteamRoomMember leftMember{};
        bool found = false;
        {
            std::lock_guard lock(m_roomMutex);
            for (const auto& m : m_currentRoom.members) {
                if (m.steam_id == userSid) {
                    leftMember = m;
                    found = true;
                    break;
                }
            }
            RefreshMembersFromSteamLobbyLocked(CSteamID(lid));
        }

        if (found) {
            MemberEventHook hook;
            {
                std::lock_guard hlock(m_hooksMutex);
                hook = m_onMemberLeft;
            }
            if (hook) {
                hook(lid, leftMember);
            }
        }
    }
}

void SteamworksHLE::OnLobbyDataUpdate(LobbyDataUpdate_t* pCallback) {
    if (!pCallback || !pCallback->m_bSuccess) return;
    const uint64_t lid = pCallback->m_ulSteamIDLobby;
    if (lid == m_currentLobbyId.load(std::memory_order_acquire)) {
        std::lock_guard lock(m_roomMutex);
        auto updated = ReadLobbyMetadataFromSteam(CSteamID(lid));
        m_currentRoom.ext_search_ints = std::move(updated.ext_search_ints);
        m_currentRoom.ext_search_bins = std::move(updated.ext_search_bins);
        m_currentRoom.ext_bins = std::move(updated.ext_bins);
        m_currentRoom.int_bins = std::move(updated.int_bins);
        m_currentRoom.flags = updated.flags;
        m_currentRoom.passwd_slot_mask = updated.passwd_slot_mask;
    }
}

void SteamworksHLE::OnSessionRequest(SteamNetworkingMessagesSessionRequest_t* pCallback) {
    if (!pCallback || !SteamNetworkingMessages()) return;
    const uint64_t sid = pCallback->m_identityRemote.GetSteamID64();
    LOG_INFO(Lib_Net, "[SteamworksHLE] Auto-accepting SDR P2P session from SteamID={}", sid);
    SteamNetworkingMessages()->AcceptSessionWithUser(pCallback->m_identityRemote);
    if (sid != 0) {
        RegisterPeer(sid);
    }
}

void SteamworksHLE::OnSessionFailed(SteamNetworkingMessagesSessionFailed_t* pCallback) {
    if (!pCallback) return;
    LOG_WARNING(Lib_Net, "[SteamworksHLE] SDR P2P session warning: reason={} '{}'",
                pCallback->m_info.m_eEndReason, pCallback->m_info.m_szEndDebug);
}

// -----------------------------------------------------------------------------
// Online Profile Persistence (ISteamUserStats + ISteamRemoteStorage + JSON)
// -----------------------------------------------------------------------------

void SteamworksHLE::LoadOnlineProfile() {
    std::lock_guard lock(m_profileMutex);
    if (m_profileLoaded) return;
    m_profileLoaded = true;

    std::string jsonText;

    // Prefer Steam Cloud file if available
    if (m_initialized.load(std::memory_order_acquire) && SteamRemoteStorage() &&
        SteamRemoteStorage()->FileExists("online_profile.json")) {
        const int32 size = SteamRemoteStorage()->GetFileSize("online_profile.json");
        if (size > 0 && size < 4 * 1024 * 1024) {
            jsonText.resize(static_cast<size_t>(size));
            const int32 read = SteamRemoteStorage()->FileRead("online_profile.json", jsonText.data(), size);
            if (read != size) {
                jsonText.clear();
            } else {
                LOG_INFO(Lib_NpScore, "[SteamworksHLE] Loaded online_profile.json from Steam Cloud ({} bytes)", size);
            }
        }
    }

    // Fallback to local user_save/online_profile.json
    if (jsonText.empty()) {
        const auto path = GetOnlineProfilePath();
        std::ifstream ifs(path);
        if (ifs.is_open()) {
            std::ostringstream oss;
            oss << ifs.rdbuf();
            jsonText = oss.str();
        }
    }

    if (jsonText.empty()) {
        return;
    }

    try {
        auto root = nlohmann::json::parse(jsonText);
        if (root.contains("scores") && root["scores"].is_object()) {
            for (auto& [k, v] : root["scores"].items()) {
                OnlineScoreRecord r{};
                r.board_id = static_cast<uint32_t>(std::strtoul(k.c_str(), nullptr, 10));
                r.pc_id = v.value("pc_id", 0);
                r.score = v.value("score", static_cast<int64_t>(0));
                r.timestamp = v.value("timestamp", static_cast<uint64_t>(0));
                r.comment = v.value("comment", std::string{});
                r.game_info = DecodeHex(v.value("game_info", std::string{}));
                r.game_data = DecodeHex(v.value("game_data", std::string{}));
                m_scores[r.board_id] = std::move(r);
            }
        }
        if (root.contains("tus_vars") && root["tus_vars"].is_object()) {
            for (auto& [k, v] : root["tus_vars"].items()) {
                const int32_t slot = static_cast<int32_t>(std::strtol(k.c_str(), nullptr, 10));
                m_tusVars[slot] = v.get<int64_t>();
            }
        }
        if (root.contains("tus_data") && root["tus_data"].is_object()) {
            for (auto& [k, v] : root["tus_data"].items()) {
                OnlineTusDataRecord rec{};
                rec.slot_id = static_cast<int32_t>(std::strtol(k.c_str(), nullptr, 10));
                rec.last_changed = v.value("last_changed", static_cast<uint64_t>(0));
                rec.info = DecodeHex(v.value("info", std::string{}));
                rec.data = DecodeHex(v.value("data", std::string{}));
                m_tusData[rec.slot_id] = std::move(rec);
            }
        }
    } catch (const std::exception& e) {
        LOG_WARNING(Lib_NpScore, "[SteamworksHLE] Failed to parse online_profile.json: {}", e.what());
    }
}

void SteamworksHLE::SaveOnlineProfile() {
    std::string serialized;
    {
        std::lock_guard lock(m_profileMutex);
        nlohmann::json root;
        root["persona"] = GetMyPersonaName();
        root["scores"] = nlohmann::json::object();
        for (const auto& [bid, r] : m_scores) {
            root["scores"][std::to_string(bid)] = {
                {"pc_id", r.pc_id},
                {"score", r.score},
                {"timestamp", r.timestamp},
                {"comment", r.comment},
                {"game_info", EncodeHex(r.game_info)},
                {"game_data", EncodeHex(r.game_data)},
            };
        }
        root["tus_vars"] = nlohmann::json::object();
        for (const auto& [slot, val] : m_tusVars) {
            root["tus_vars"][std::to_string(slot)] = val;
        }
        root["tus_data"] = nlohmann::json::object();
        for (const auto& [slot, rec] : m_tusData) {
            root["tus_data"][std::to_string(slot)] = {
                {"last_changed", rec.last_changed},
                {"info", EncodeHex(rec.info)},
                {"data", EncodeHex(rec.data)},
            };
        }
        serialized = root.dump(2);
    }

    // Write local user_save/online_profile.json
    const auto path = GetOnlineProfilePath();
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    if (ofs.is_open()) {
        ofs.write(serialized.data(), static_cast<std::streamsize>(serialized.size()));
    }

    // Mirror to Steam Cloud (ISteamRemoteStorage)
    if (m_initialized.load(std::memory_order_acquire) && SteamRemoteStorage() &&
        serialized.size() < 4 * 1024 * 1024) {
        SteamRemoteStorage()->FileWrite("online_profile.json", serialized.data(),
                                        static_cast<int32>(serialized.size()));
    }
}

void SteamworksHLE::ProfileRecordScore(uint32_t boardId, int32_t pcId, int64_t score,
                                       const std::string& comment,
                                       const std::vector<uint8_t>& gameInfo) {
    LoadOnlineProfile();
    {
        std::lock_guard lock(m_profileMutex);
        auto& rec = m_scores[boardId];
        rec.board_id = boardId;
        rec.pc_id = pcId;
        rec.score = score;
        rec.timestamp = NowEpochSeconds();
        rec.comment = comment;
        rec.game_info = gameInfo;
    }

    // Also report stat to ISteamUserStats (safe no-op if stat not defined on Spacewar AppID 480)
    if (m_initialized.load(std::memory_order_acquire) && SteamUserStats()) {
        const std::string statName = "eoh_board_" + std::to_string(boardId);
        SteamUserStats()->SetStat(statName.c_str(), static_cast<int32>(std::clamp<int64_t>(score, 0, INT32_MAX)));
        SteamUserStats()->StoreStats();
    }
    SaveOnlineProfile();
}

void SteamworksHLE::ProfileRecordScoreGameData(uint32_t boardId, int32_t pcId, int64_t score,
                                               const std::vector<uint8_t>& data) {
    LoadOnlineProfile();
    {
        std::lock_guard lock(m_profileMutex);
        auto& rec = m_scores[boardId];
        rec.board_id = boardId;
        rec.pc_id = pcId;
        rec.score = score;
        rec.timestamp = NowEpochSeconds();
        rec.game_data = data;
    }
    SaveOnlineProfile();
}

std::optional<OnlineScoreRecord> SteamworksHLE::ProfileGetScore(uint32_t boardId) const {
    std::lock_guard lock(m_profileMutex);
    if (auto it = m_scores.find(boardId); it != m_scores.end()) {
        return it->second;
    }
    return std::nullopt;
}

void SteamworksHLE::ProfileSetTusVariable(int32_t slotId, int64_t value) {
    LoadOnlineProfile();
    {
        std::lock_guard lock(m_profileMutex);
        m_tusVars[slotId] = value;
    }
    SaveOnlineProfile();
}

int64_t SteamworksHLE::ProfileGetTusVariable(int32_t slotId, bool* hasValue) const {
    std::lock_guard lock(m_profileMutex);
    if (auto it = m_tusVars.find(slotId); it != m_tusVars.end()) {
        if (hasValue) *hasValue = true;
        return it->second;
    }
    if (hasValue) *hasValue = false;
    return 0;
}

int64_t SteamworksHLE::ProfileAddAndGetTusVariable(int32_t slotId, int64_t addValue) {
    LoadOnlineProfile();
    int64_t newVal = 0;
    {
        std::lock_guard lock(m_profileMutex);
        newVal = m_tusVars[slotId] + addValue;
        m_tusVars[slotId] = newVal;
    }
    SaveOnlineProfile();
    return newVal;
}

void SteamworksHLE::ProfileSetTusData(int32_t slotId, const std::vector<uint8_t>& info,
                                      const std::vector<uint8_t>& data) {
    LoadOnlineProfile();
    {
        std::lock_guard lock(m_profileMutex);
        auto& rec = m_tusData[slotId];
        rec.slot_id = slotId;
        rec.last_changed = NowEpochSeconds();
        rec.info = info;
        rec.data = data;
    }
    SaveOnlineProfile();
}

std::optional<OnlineTusDataRecord> SteamworksHLE::ProfileGetTusData(int32_t slotId) const {
    std::lock_guard lock(m_profileMutex);
    if (auto it = m_tusData.find(slotId); it != m_tusData.end()) {
        return it->second;
    }
    return std::nullopt;
}

void SteamworksHLE::ProfileDeleteTusData(int32_t slotId) {
    LoadOnlineProfile();
    {
        std::lock_guard lock(m_profileMutex);
        m_tusData.erase(slotId);
    }
    SaveOnlineProfile();
}

} // namespace Libraries::Network

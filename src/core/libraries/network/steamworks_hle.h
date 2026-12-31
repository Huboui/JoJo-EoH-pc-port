// SPDX-FileCopyrightText: Copyright 2026 JoJo EoH PC P2P Multiplayer Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#ifndef EOH_NO_STEAMWORKS_SDK
#include "steam/isteamnetworkingmessages.h"
#include "steam/isteamnetworkingutils.h"
#include "steam/steam_api.h"
#endif

namespace Libraries::Network {

struct SteamRoomIntAttr {
    uint32_t id = 0;
    int32_t value = 0;
};

struct SteamRoomBinAttr {
    uint32_t id = 0;
    std::vector<uint8_t> data;
};

struct SteamRoomMember {
    uint16_t member_id = 0;
    uint64_t steam_id = 0;
    std::string online_id;
    uint32_t virtual_ip_nbo = 0; // Network byte order (10.0.0.1 .. 10.0.0.4)
    uint16_t team_id = 1;
    uint32_t flags = 0;
    bool is_owner = false;
    uint64_t join_date = 0;
    std::vector<SteamRoomBinAttr> bin_attrs;
};

struct SteamRoomMetadata {
    uint64_t lobby_id = 0; // Real Steam Lobby ID (used as PS4 roomId)
    uint32_t server_id = 1;
    uint32_t world_id = 65537; // 0x10001 default EoH world
    uint32_t ps4_lobby_id = 0;
    uint16_t max_slots = 4;
    uint16_t public_slots = 4;
    uint16_t private_slots = 0;
    uint32_t flags = 0;
    uint64_t passwd_slot_mask = 0;
    uint64_t owner_steam_id = 0;
    std::string owner_online_id;
    std::string session_id;
    uint32_t ping_ms = 25;
    std::vector<SteamRoomIntAttr> ext_search_ints;
    std::vector<SteamRoomBinAttr> ext_search_bins;
    std::vector<SteamRoomBinAttr> ext_bins;
    std::vector<SteamRoomBinAttr> int_bins;
    std::vector<SteamRoomMember> members;
};

struct OnlineScoreRecord {
    uint32_t board_id = 0;
    int32_t pc_id = 0;
    int64_t score = 0;
    uint64_t timestamp = 0;
    std::string comment;
    std::vector<uint8_t> game_info;
    std::vector<uint8_t> game_data;
};

struct OnlineTusDataRecord {
    int32_t slot_id = 0;
    uint64_t last_changed = 0;
    std::vector<uint8_t> info;
    std::vector<uint8_t> data;
};

class SteamworksHLE {
public:
    static SteamworksHLE& Instance();

    // Lifecycle & per-frame callback pump (must run on main loop; also safe from sceNpCheckCallback)
    void SetOfflineMode(bool offline) { m_offlineMode.store(offline, std::memory_order_release); }
    bool IsOfflineMode() const { return m_offlineMode.load(std::memory_order_acquire); }
    bool Initialize();
    void Shutdown();
    void RunCallbacks();

    bool IsActive() const { return m_initialized.load(std::memory_order_acquire); }
    uint64_t GetMySteamId() const;
    std::string GetMyPersonaName() const;
    std::string GetPersonaNameForSteamId(uint64_t steamId) const;
    static std::string SanitizeOnlineId(const char* raw);

    // PSN / Online ID helpers
    void FillOnlineId(char* outOnlineId, size_t maxLen) const;
    void FillNpId(uint8_t* outHandleData, size_t len) const;

    // Launch argument +connect_lobby <id> support
    void SetLaunchConnectLobby(uint64_t lobbyId);
    uint64_t GetInvitedLobbyId() const;
    void ClearInvitedLobbyId();

    // Rich Presence & Steam Overlay
    void SetRichPresenceStatus(const std::string& status, uint64_t lobbyId = 0);
    void ClearRichPresenceConnect();
    void OpenInviteOverlay();

    // Local PC Host + Steam Matchmaking API
    using CreateLobbyCallback = std::function<void(bool ok, const SteamRoomMetadata& room)>;
    using SearchLobbiesCallback = std::function<void(const std::vector<SteamRoomMetadata>& rooms)>;
    using JoinLobbyCallback = std::function<void(bool ok, const SteamRoomMetadata& room)>;

    void CreateLobbyAsync(const SteamRoomMetadata& initialMeta, bool openInviteOverlay,
                          CreateLobbyCallback onComplete);
    void SearchLobbiesAsync(SearchLobbiesCallback onComplete);
    void JoinLobbyAsync(uint64_t steamIdLobby, JoinLobbyCallback onComplete);
    void LeaveLobby();

    // Legacy synchronous convenience wrappers (still supported cleanly)
    bool CreateLobby(int maxMembers, bool openInviteOverlay = false);
    void SetLobbyData(const std::string& key, const std::string& value);
    std::string GetLobbyData(const std::string& key) const;
    void SearchLobbies();
    bool JoinLobby(uint64_t steamIdLobby);

    uint64_t GetCurrentLobbyId() const { return m_currentLobbyId.load(std::memory_order_acquire); }
    uint64_t GetLobbyOwnerSteamId() const;
    bool IsLobbyOwner() const;
    std::vector<std::pair<uint64_t, std::string>> GetLobbyMembers() const;
    std::string GetCurrentSessionId() const;
    void SetCurrentSessionId(const std::string& sessionId);
    std::optional<SteamRoomMetadata> GetCurrentRoomSnapshot() const;
    std::optional<SteamRoomMetadata> GetLobbyMetadataSnapshot(uint64_t lobbyId) const;

    void UpdateRoomExternalAttributes(const std::vector<SteamRoomIntAttr>& searchInts,
                                      const std::vector<SteamRoomBinAttr>& searchBins,
                                      const std::vector<SteamRoomBinAttr>& extBins);
    void UpdateRoomInternalAttributes(uint32_t flagFilter, uint32_t flagAttr,
                                      const std::vector<SteamRoomBinAttr>& intBins,
                                      std::optional<uint64_t> passwdMask);
    void UpdateMyMemberAttributes(uint16_t teamId, uint32_t flagFilter, uint32_t flagAttr,
                                  const std::vector<SteamRoomBinAttr>& binAttrs);
    bool SendRoomMessage(uint64_t roomId, uint16_t castType,
                         const std::vector<uint16_t>& dstMembers, const void* msg, size_t len);
    bool KickRoomMember(uint64_t roomId, uint16_t targetMemberId, bool blockRejoin);
    bool GrantRoomOwner(uint64_t roomId, uint16_t newOwnerMemberId);

    // Event hooks into libSceNpMatching2 / libSceNpSignaling / SystemService
    using MemberEventHook = std::function<void(uint64_t roomId, const SteamRoomMember& member)>;
    using RoomMessageHook = std::function<void(uint64_t roomId, uint16_t srcMemberId,
                                               const std::string& srcOnlineId, uint64_t srcSteamId,
                                               uint16_t castType, const std::vector<uint8_t>& msg)>;
    using InviteHook = std::function<void(uint64_t lobbyId, const std::string& sessionId,
                                          const std::string& inviterOnlineId, uint64_t inviterSteamId)>;
    using OwnerChangedHook = std::function<void(uint64_t roomId, uint64_t prevOwnerSid,
                                                uint64_t newOwnerSid, uint16_t newOwnerMemberId)>;
    using SelfKickedHook = std::function<void(uint64_t roomId)>;

    void SetMatching2Hooks(MemberEventHook onMemberJoined, MemberEventHook onMemberLeft,
                           RoomMessageHook onRoomMessage, InviteHook onInviteAccepted,
                           OwnerChangedHook onOwnerChanged = nullptr,
                           SelfKickedHook onSelfKicked = nullptr);

    // Virtual Peer IPv4 Mapping (10.0.0.0/24: 10.0.0.1 = Host, 10.0.0.2..4 = Clients)
    bool IsVirtualPeerIp(uint32_t ipNbo) const;
    bool HasActivePeer() const;
    uint32_t GetLocalVirtualIp() const;
    std::string GetLocalVirtualIpString() const;
    uint32_t GetActivePeerIp() const;
    uint32_t RegisterPeer(uint64_t steamId, uint8_t preferredHostOctet = 0);
    void UnregisterPeer(uint64_t steamId);
    uint64_t GetSteamIdFromIp(uint32_t ipNbo) const;
    uint32_t GetIpFromSteamId(uint64_t steamId) const;
    uint32_t GetPeerIpByName(const std::string& onlineId) const;
    uint32_t GetPeerPingUs(uint64_t steamId) const;
    uint32_t GetPeerPingUsByIp(uint32_t ipNbo) const;

    // Valve Steam Datagram Relay (SDR) P2P Transport — Channel 0 (UnreliableNoDelay game packets)
    int SendTo(const void* buf, size_t len, uint32_t destIpNbo, uint16_t destPortHost, int channel = 0);
    int RecvFrom(void* buf, size_t len, uint32_t* srcIpNbo, uint16_t* srcPortHost, int channel = 0);

    // Online Profile (ISteamUserStats + ISteamRemoteStorage + local user_save/online_profile.json)
    void LoadOnlineProfile();
    void SaveOnlineProfile();
    void ProfileRecordScore(uint32_t boardId, int32_t pcId, int64_t score,
                            const std::string& comment, const std::vector<uint8_t>& gameInfo);
    void ProfileRecordScoreGameData(uint32_t boardId, int32_t pcId, int64_t score,
                                    const std::vector<uint8_t>& data);
    std::optional<OnlineScoreRecord> ProfileGetScore(uint32_t boardId) const;
    void ProfileSetTusVariable(int32_t slotId, int64_t value);
    int64_t ProfileGetTusVariable(int32_t slotId, bool* hasValue = nullptr) const;
    int64_t ProfileAddAndGetTusVariable(int32_t slotId, int64_t addValue);
    void ProfileSetTusData(int32_t slotId, const std::vector<uint8_t>& info,
                           const std::vector<uint8_t>& data);
    std::optional<OnlineTusDataRecord> ProfileGetTusData(int32_t slotId) const;
    void ProfileDeleteTusData(int32_t slotId);

private:
    SteamworksHLE();
    ~SteamworksHLE();

    SteamworksHLE(const SteamworksHLE&) = delete;
    SteamworksHLE& operator=(const SteamworksHLE&) = delete;

    void ProcessPendingDeadlines();
    void DrainControlChannel();
    void PublishRoomMetadataToSteamLocked();
    void PublishMyMemberDataToSteamLocked();
#ifndef EOH_NO_STEAMWORKS_SDK
    SteamRoomMetadata ReadLobbyMetadataFromSteam(CSteamID lobbyId) const;
    void RefreshMembersFromSteamLobbyLocked(CSteamID lobbyId, uint64_t excludeSteamId = 0);
#endif
    void AcceptPeerP2PSession(uint64_t steamId);
    void EstablishMeshSessions(const std::vector<SteamRoomMember>& members);

    // Serialization helpers for Steam Lobby Data
    static std::string EncodeHex(const std::vector<uint8_t>& bytes);
    static std::vector<uint8_t> DecodeHex(const std::string& hex);
    static std::string EncodeIntAttrs(const std::vector<SteamRoomIntAttr>& attrs);
    static std::vector<SteamRoomIntAttr> DecodeIntAttrs(const std::string& str);
    static std::string EncodeBinAttrs(const std::vector<SteamRoomBinAttr>& attrs);
    static std::vector<SteamRoomBinAttr> DecodeBinAttrs(const std::string& str);

#ifndef EOH_NO_STEAMWORKS_SDK
    // Steamworks CallResults
    CCallResult<SteamworksHLE, LobbyCreated_t> m_lobbyCreatedCallResult;
    CCallResult<SteamworksHLE, LobbyEnter_t> m_lobbyEnterCallResult;
    CCallResult<SteamworksHLE, LobbyMatchList_t> m_lobbyMatchListCallResult;

    void OnLobbyCreated(LobbyCreated_t* pResult, bool bIOFailure);
    void OnLobbyEntered(LobbyEnter_t* pResult, bool bIOFailure);
    void OnLobbyMatchList(LobbyMatchList_t* pResult, bool bIOFailure);

    // Steamworks Callbacks
    STEAM_CALLBACK(SteamworksHLE, OnGameLobbyJoinRequested, GameLobbyJoinRequested_t);
    STEAM_CALLBACK(SteamworksHLE, OnLobbyChatUpdate, LobbyChatUpdate_t);
    STEAM_CALLBACK(SteamworksHLE, OnLobbyDataUpdate, LobbyDataUpdate_t);
    STEAM_CALLBACK(SteamworksHLE, OnSessionRequest, SteamNetworkingMessagesSessionRequest_t);
    STEAM_CALLBACK(SteamworksHLE, OnSessionFailed, SteamNetworkingMessagesSessionFailed_t);
#endif

    std::atomic<bool> m_offlineMode{false};
    std::atomic<bool> m_initialized{false};
    std::mutex m_callbackPumpMutex;

    std::atomic<uint64_t> m_currentLobbyId{0};
    std::atomic<uint64_t> m_invitedLobbyId{0};
    std::atomic<uint64_t> m_launchConnectLobbyId{0};
    bool m_launchConnectProcessed{false};

    mutable std::mutex m_roomMutex;
    SteamRoomMetadata m_currentRoom{};
    uint64_t m_logicalOwnerSteamId{0};
    std::unordered_set<uint64_t> m_kickedBlockedSteamIds;
    bool m_hasPendingCreate{false};
    bool m_openOverlayOnCreate{false};
    std::chrono::steady_clock::time_point m_pendingCreateDeadline{};
    CreateLobbyCallback m_pendingCreateCb;

    bool m_hasPendingSearch{false};
    std::chrono::steady_clock::time_point m_pendingSearchDeadline{};
    SearchLobbiesCallback m_pendingSearchCb;

    bool m_hasPendingJoin{false};
    uint64_t m_pendingJoinLobbyId{0};
    std::chrono::steady_clock::time_point m_pendingJoinDeadline{};
    JoinLobbyCallback m_pendingJoinCb;

    std::mutex m_hooksMutex;
    MemberEventHook m_onMemberJoined;
    MemberEventHook m_onMemberLeft;
    RoomMessageHook m_onRoomMessage;
    InviteHook m_onInviteAccepted;
    OwnerChangedHook m_onOwnerChanged;
    SelfKickedHook m_onSelfKicked;
    bool m_hasPendingInviteDelivery{false};
    uint64_t m_pendingInviteLobbyId{0};
    std::string m_pendingInviteSessionId;
    std::string m_pendingInviteOwnerName;
    uint64_t m_pendingInviteOwnerSid{0};

    mutable std::mutex m_peerMutex;
    uint32_t m_localVirtualIp{0};
    uint32_t m_nextPeerIpIndex{2};
    std::unordered_map<uint32_t, uint64_t> m_ipToSteamId;
    std::unordered_map<uint64_t, uint32_t> m_steamIdToIp;
    std::unordered_map<std::string, uint64_t> m_nameToSteamId;
    uint64_t m_lastPeerSteamId{0};

    mutable std::mutex m_profileMutex;
    bool m_profileLoaded{false};
    std::unordered_map<uint32_t, OnlineScoreRecord> m_scores;
    std::unordered_map<int32_t, int64_t> m_tusVars;
    std::unordered_map<int32_t, OnlineTusDataRecord> m_tusData;
};

} // namespace Libraries::Network

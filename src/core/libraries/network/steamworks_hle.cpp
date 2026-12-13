// shadPS4 Steamworks HLE Integration for JoJo's Bizarre Adventure: Eyes of Heaven
#include "core/libraries/network/steamworks_hle.h"
#include "common/logging/log.h"
#include "core/libraries/np/np_handler/np_handler.h"
#include "core/libraries/system/userservice.h"

#include <algorithm>
#include <chrono>

namespace Libraries::Network {

SteamworksHLE& SteamworksHLE::Instance() {
    static SteamworksHLE instance;
    return instance;
}

SteamworksHLE::SteamworksHLE() {
    // 10.0.0.1 in network byte order (on little-endian host)
    m_localVirtualIp = (10) | (0 << 8) | (0 << 16) | (1 << 24);
}

SteamworksHLE::~SteamworksHLE() {
    Shutdown();
}

bool SteamworksHLE::Initialize() {
    if (m_initialized) {
        return true;
    }

    LOG_INFO(Lib_Net, "Initializing Steamworks SDK HLE (AppID: 480 / Spacewar)...");

    if (!SteamAPI_Init()) {
        LOG_WARNING(Lib_Net, "SteamAPI_Init() failed! Is Steam running? Falling back to local offline mode.");
        return false;
    }

    m_initialized = true;
    m_running = true;

    if (SteamNetworkingUtils()) {
        SteamNetworkingUtils()->InitRelayNetworkAccess();
    }

    uint64_t myId = GetMySteamId();
    std::string myName = GetMyPersonaName();
    LOG_INFO(Lib_Net, "Steamworks initialized successfully! PersonaName='{}', SteamID={}", myName, myId);

    m_callbackThread = std::thread(&SteamworksHLE::CallbackThread, this);
    return true;
}

void SteamworksHLE::Shutdown() {
    if (!m_initialized) {
        return;
    }
    m_running = false;
    if (m_callbackThread.joinable()) {
        m_callbackThread.join();
    }

    LeaveLobby();
    SteamAPI_Shutdown();
    m_initialized = false;
    LOG_INFO(Lib_Net, "Steamworks shutdown completed.");
}

void SteamworksHLE::CallbackThread() {
    while (m_running) {
        SteamAPI_RunCallbacks();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

uint64_t SteamworksHLE::GetMySteamId() const {
    if (!m_initialized || !SteamUser()) {
        return 0x1000000000000001ULL;
    }
    return SteamUser()->GetSteamID().ConvertToUint64();
}

std::string SteamworksHLE::SanitizePersonaName(const char* persona, uint64_t fallbackSeed) {
    if (!persona || persona[0] == '\0' || std::strcmp(persona, "[unknown]") == 0) {
        return "Player_" + std::to_string(fallbackSeed % 10000ULL);
    }

    std::string sanitized;
    sanitized.reserve(16);
    for (const char* p = persona; *p != '\0' && sanitized.size() < 16; ++p) {
        char c = *p;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            c == '_' || c == '-') {
            sanitized.push_back(c);
        } else if (c == ' ') {
            sanitized.push_back('_');
        }
    }
    if (sanitized.empty()) {
        sanitized = "Player_" + std::to_string(fallbackSeed % 10000ULL);
    }
    return sanitized;
}

std::string SteamworksHLE::GetMyPersonaName() const {
    if (!m_initialized || !SteamFriends()) {
        return "Player_1000";
    }
    return SanitizePersonaName(SteamFriends()->GetPersonaName(), GetMySteamId());
}

std::string SteamworksHLE::GetPeerPersonaName(uint64_t steamId) const {
    if (steamId == 0) {
        return "Player_1000";
    }
    if (steamId == GetMySteamId()) {
        return GetMyPersonaName();
    }
    if (m_initialized && SteamFriends()) {
        const char* raw = SteamFriends()->GetFriendPersonaName(CSteamID(steamId));
        if (raw && raw[0] != '\0' && std::strcmp(raw, "[unknown]") != 0) {
            return SanitizePersonaName(raw, steamId);
        }
    }
    const uint64_t lobbyId = m_currentLobbyId.load();
    if (m_initialized && lobbyId != 0 && SteamMatchmaking()) {
        CSteamID owner = SteamMatchmaking()->GetLobbyOwner(CSteamID(lobbyId));
        if (owner.IsValid() && owner.ConvertToUint64() == steamId) {
            const char* hostName = SteamMatchmaking()->GetLobbyData(CSteamID(lobbyId), "host");
            if (hostName && hostName[0] != '\0') {
                return SanitizePersonaName(hostName, steamId);
            }
        }
    }
    return "Player_" + std::to_string(steamId % 10000ULL);
}

void SteamworksHLE::FillOnlineId(char* outOnlineId, size_t maxLen) {
    if (!outOnlineId || maxLen == 0) return;
    std::string name = GetMyPersonaName();
    std::strncpy(outOnlineId, name.c_str(), maxLen - 1);
    outOnlineId[maxLen - 1] = '\0';
}

void SteamworksHLE::FillNpId(uint8_t* outHandleData, size_t len) {
    if (!outHandleData || len == 0) return;
    std::string name = GetMyPersonaName();
    std::memset(outHandleData, 0, len);
    std::strncpy(reinterpret_cast<char*>(outHandleData), name.c_str(), len - 1);
}

bool SteamworksHLE::CreateLobby(int maxMembers, bool openInviteOverlay) {
    if (!m_initialized || !SteamMatchmaking()) {
        LOG_WARNING(Lib_NpMatching2, "CreateLobby called but Steam is not active.");
        return false;
    }

    {
        std::lock_guard lock(m_lobbyMutex);
        if (m_currentLobbyId.load() != 0) {
            LOG_INFO(Lib_NpMatching2, "Reusing active Steam lobby {}", m_currentLobbyId.load());
            if (openInviteOverlay) {
                OpenInviteOverlay();
            }
            return true;
        }
        if (m_lobbyCreationPending) {
            LOG_INFO(Lib_NpMatching2, "Steam lobby creation already in flight; avoiding duplicate.");
            m_openOverlayOnCreate = m_openOverlayOnCreate || openInviteOverlay;
            return true;
        }
        m_lobbyCreationPending = true;
        m_openOverlayOnCreate = openInviteOverlay;
    }

    LOG_INFO(Lib_NpMatching2, "Creating Steam public lobby (maxMembers={})...", maxMembers);
    SteamAPICall_t hSteamAPICall =
        SteamMatchmaking()->CreateLobby(k_ELobbyTypePublic, maxMembers > 0 ? maxMembers : 4);
    m_lobbyCreatedCallResult.Set(hSteamAPICall, this, &SteamworksHLE::OnLobbyCreated);
    return true;
}

uint64_t SteamworksHLE::EnsureLobbyCreated(int maxMembers, int timeoutMs) {
    if (!m_initialized || !SteamMatchmaking()) {
        return 0;
    }
    if (m_currentLobbyId.load() != 0) {
        return m_currentLobbyId.load();
    }
    CreateLobby(maxMembers, false);
    std::unique_lock lock(m_lobbyMutex);
    m_lobbyCv.wait_for(lock, std::chrono::milliseconds(timeoutMs), [this] {
        return m_currentLobbyId.load() != 0 || !m_lobbyCreationPending || !m_running.load();
    });
    return m_currentLobbyId.load();
}

void SteamworksHLE::SetLobbyData(const std::string& key, const std::string& value) {
    if (!m_initialized || !SteamMatchmaking()) {
        return;
    }
    uint64_t lobbyId = 0;
    {
        std::lock_guard lock(m_lobbyMutex);
        lobbyId = m_currentLobbyId.load();
        if (lobbyId == 0) {
            m_pendingLobbyData[key] = value;
            return;
        }
    }
    SteamMatchmaking()->SetLobbyData(CSteamID(lobbyId), key.c_str(), value.c_str());
}

std::string SteamworksHLE::GetLobbyData(const std::string& key) {
    const uint64_t lobbyId = m_currentLobbyId.load();
    if (m_initialized && lobbyId != 0 && SteamMatchmaking()) {
        const char* val = SteamMatchmaking()->GetLobbyData(CSteamID(lobbyId), key.c_str());
        return val ? std::string(val) : std::string{};
    }
    std::lock_guard lock(m_lobbyMutex);
    auto it = m_pendingLobbyData.find(key);
    return it != m_pendingLobbyData.end() ? it->second : std::string{};
}

bool SteamworksHLE::SendLobbyChatMsg(const void* data, size_t len) {
    const uint64_t lobbyId = m_currentLobbyId.load();
    if (!m_initialized || lobbyId == 0 || !SteamMatchmaking() || !data || len == 0 || len > 4096) {
        return false;
    }
    return SteamMatchmaking()->SendLobbyChatMsg(CSteamID(lobbyId), data, static_cast<int>(len));
}

uint64_t SteamworksHLE::GetLobbyOwnerSteamId() const {
    const uint64_t lobbyId = m_currentLobbyId.load();
    if (!m_initialized || lobbyId == 0 || !SteamMatchmaking()) {
        return 0;
    }
    CSteamID owner = SteamMatchmaking()->GetLobbyOwner(CSteamID(lobbyId));
    return owner.IsValid() ? owner.ConvertToUint64() : 0;
}

bool SteamworksHLE::IsLobbyOwner() const {
    const uint64_t owner = GetLobbyOwnerSteamId();
    return owner != 0 && owner == GetMySteamId();
}

std::vector<std::pair<uint64_t, std::string>> SteamworksHLE::GetLobbyMembers() const {
    std::vector<std::pair<uint64_t, std::string>> result;
    const uint64_t lobbyId = m_currentLobbyId.load();
    if (!m_initialized || lobbyId == 0 || !SteamMatchmaking()) {
        result.emplace_back(GetMySteamId(), GetMyPersonaName());
        return result;
    }
    const int count = SteamMatchmaking()->GetNumLobbyMembers(CSteamID(lobbyId));
    result.reserve(std::max(count, 1));
    for (int i = 0; i < count; ++i) {
        CSteamID member = SteamMatchmaking()->GetLobbyMemberByIndex(CSteamID(lobbyId), i);
        if (member.IsValid()) {
            const uint64_t sid = member.ConvertToUint64();
            result.emplace_back(sid, GetPeerPersonaName(sid));
        }
    }
    if (result.empty()) {
        result.emplace_back(GetMySteamId(), GetMyPersonaName());
    }
    return result;
}

void SteamworksHLE::SearchLobbies() {
    if (!m_initialized || !SteamMatchmaking()) {
        return;
    }
    LOG_INFO(Lib_NpMatching2, "Searching Steam lobbies for JoJo_EoH...");
    SteamMatchmaking()->AddRequestLobbyListStringFilter("game", "JoJo_EoH", k_ELobbyComparisonEqual);
    SteamAPICall_t hCall = SteamMatchmaking()->RequestLobbyList();
    m_lobbyMatchListCallResult.Set(hCall, this, &SteamworksHLE::OnLobbyMatchList);
}

bool SteamworksHLE::JoinLobby(uint64_t steamIdLobby) {
    if (!m_initialized || !SteamMatchmaking()) {
        return false;
    }
    LOG_INFO(Lib_NpMatching2, "Joining Steam lobby {}...", steamIdLobby);
    SteamAPICall_t hCall = SteamMatchmaking()->JoinLobby(CSteamID(steamIdLobby));
    m_lobbyEnterCallResult.Set(hCall, this, &SteamworksHLE::OnLobbyEntered);
    return true;
}

void SteamworksHLE::LeaveLobby() {
    uint64_t lobbyId = 0;
    {
        std::lock_guard lock(m_lobbyMutex);
        lobbyId = m_currentLobbyId.exchange(0);
        m_lobbyCreationPending = false;
        m_pendingLobbyData.clear();
    }
    if (m_initialized && lobbyId != 0 && SteamMatchmaking()) {
        LOG_INFO(Lib_NpMatching2, "Leaving Steam lobby {}", lobbyId);
        SteamMatchmaking()->LeaveLobby(CSteamID(lobbyId));
    }
    m_lobbyCv.notify_all();
}

void SteamworksHLE::OpenInviteOverlay() {
    if (!m_initialized || !SteamFriends()) {
        return;
    }
    const uint64_t lobbyId = m_currentLobbyId.load();
    if (lobbyId != 0) {
        LOG_INFO(Lib_NpMatching2, "Activating Steam Game Overlay Invite Dialog for lobby={}", lobbyId);
        SteamFriends()->ActivateGameOverlayInviteDialog(CSteamID(lobbyId));
    } else {
        SteamFriends()->ActivateGameOverlay("Friends");
    }
}

void SteamworksHLE::SetLobbyChatMsgCallback(LobbyChatMsgCallback cb) {
    std::lock_guard lock(m_cbMutex);
    m_lobbyChatMsgCb = std::move(cb);
}

void SteamworksHLE::SetLobbyMemberChangedCallback(LobbyMemberChangedCallback cb) {
    std::lock_guard lock(m_cbMutex);
    m_lobbyMemberChangedCb = std::move(cb);
}

bool SteamworksHLE::IsVirtualPeerIp(uint32_t ip) const {
    return (ip & 0x00FFFFFF) == ((10) | (0 << 8) | (0 << 16)); // 10.0.0.0/24
}

bool SteamworksHLE::HasActivePeer() const {
    std::lock_guard lock(m_peerMutex);
    return m_lastPeerSteamId != 0;
}

uint32_t SteamworksHLE::GetActivePeerIp() const {
    std::lock_guard lock(m_peerMutex);
    if (m_lastPeerSteamId != 0) {
        auto it = m_steamIdToIp.find(m_lastPeerSteamId);
        if (it != m_steamIdToIp.end()) {
            return it->second;
        }
    }
    return (10) | (0 << 8) | (0 << 16) | (2 << 24); // 10.0.0.2
}

uint32_t SteamworksHLE::RegisterPeer(uint64_t steamId) {
    if (steamId == 0) {
        return 0;
    }
    if (steamId == GetMySteamId()) {
        return m_localVirtualIp;
    }

    const std::string peerName = GetPeerPersonaName(steamId);
    std::lock_guard lock(m_peerMutex);
    if (!peerName.empty()) {
        m_nameToSteamId[peerName] = steamId;
    }

    auto it = m_steamIdToIp.find(steamId);
    if (it != m_steamIdToIp.end()) {
        m_lastPeerSteamId = steamId;
        return it->second;
    }

    uint32_t idx = m_nextPeerIpIndex++;
    if (idx > 254) {
        idx = 2;
    }
    uint32_t ip = (10) | (0 << 8) | (0 << 16) | ((idx & 0xFF) << 24);
    m_steamIdToIp[steamId] = ip;
    m_ipToSteamId[ip] = steamId;
    m_lastPeerSteamId = steamId;
    LOG_INFO(Lib_Net, "Registered virtual peer IP {}.{}.{}.{} for SteamID={} ('{}')",
             ip & 0xFF, (ip >> 8) & 0xFF, (ip >> 16) & 0xFF, (ip >> 24) & 0xFF, steamId, peerName);
    return ip;
}

uint64_t SteamworksHLE::GetSteamIdFromIp(uint32_t ip) const {
    std::lock_guard lock(m_peerMutex);
    auto it = m_ipToSteamId.find(ip);
    return it != m_ipToSteamId.end() ? it->second : 0;
}

uint32_t SteamworksHLE::GetIpFromSteamId(uint64_t steamId) const {
    if (steamId == 0) {
        return 0;
    }
    if (steamId == GetMySteamId()) {
        return m_localVirtualIp;
    }
    std::lock_guard lock(m_peerMutex);
    auto it = m_steamIdToIp.find(steamId);
    return it != m_steamIdToIp.end() ? it->second : 0;
}

uint32_t SteamworksHLE::GetPeerIpByName(const std::string& onlineId) const {
    std::lock_guard lock(m_peerMutex);
    auto nameIt = m_nameToSteamId.find(onlineId);
    if (nameIt != m_nameToSteamId.end()) {
        auto ipIt = m_steamIdToIp.find(nameIt->second);
        if (ipIt != m_steamIdToIp.end()) {
            return ipIt->second;
        }
    }
    if (m_lastPeerSteamId != 0) {
        auto ipIt = m_steamIdToIp.find(m_lastPeerSteamId);
        if (ipIt != m_steamIdToIp.end()) {
            return ipIt->second;
        }
    }
    return 0;
}

int SteamworksHLE::SendTo(const void* buf, size_t len, uint32_t destIp, uint16_t /*destPort*/,
                          int channel) {
    constexpr size_t MAX_SAFE_PACKET_SIZE = 65535;
    if (!m_initialized || !SteamNetworkingMessages() || buf == nullptr || len == 0 ||
        len > MAX_SAFE_PACKET_SIZE) {
        return -1;
    }

    uint64_t targetSteamId = GetSteamIdFromIp(destIp);
    if (targetSteamId == 0 && IsVirtualPeerIp(destIp)) {
        std::lock_guard lock(m_peerMutex);
        targetSteamId = m_lastPeerSteamId;
    }
    if (targetSteamId == 0) {
        return -1;
    }

    SteamNetworkingIdentity identity;
    identity.SetSteamID64(targetSteamId);

    EResult res = SteamNetworkingMessages()->SendMessageToUser(
        identity, buf, static_cast<uint32>(len),
        k_nSteamNetworkingSend_UnreliableNoDelay | k_nSteamNetworkingSend_AutoRestartBrokenSession,
        channel);

    return res == k_EResultOK ? static_cast<int>(len) : -1;
}

int SteamworksHLE::RecvFrom(void* buf, size_t len, uint32_t* srcIp, uint16_t* srcPort,
                            int channel) {
    constexpr size_t MAX_SAFE_PACKET_SIZE = 65535;
    if (!m_initialized || !SteamNetworkingMessages() || buf == nullptr || len == 0) {
        return 0;
    }

    SteamNetworkingMessage_t* pMsg = nullptr;
    int count = SteamNetworkingMessages()->ReceiveMessagesOnChannel(channel, &pMsg, 1);
    if (count > 0 && pMsg != nullptr) {
        if (pMsg->m_cbSize > MAX_SAFE_PACKET_SIZE || pMsg->m_pData == nullptr) {
            LOG_WARNING(Lib_Net, "SteamworksHLE: Dropping oversized or corrupt packet (size={})",
                        pMsg->m_cbSize);
            pMsg->Release();
            return 0;
        }

        size_t copySize = std::min(len, static_cast<size_t>(pMsg->m_cbSize));
        std::memcpy(buf, pMsg->m_pData, copySize);

        uint64_t senderSteamId = pMsg->m_identityPeer.GetSteamID64();
        uint32_t peerIp = 0;
        if (senderSteamId != 0) {
            peerIp = RegisterPeer(senderSteamId);
        }

        if (srcIp) *srcIp = peerIp;
        if (srcPort) *srcPort = 3658;

        pMsg->Release();
        return static_cast<int>(copySize);
    }
    return 0;
}

void SteamworksHLE::OnLobbyCreated(LobbyCreated_t* pResult, bool bIOFailure) {
    if (bIOFailure || pResult->m_eResult != k_EResultOK) {
        LOG_ERROR(Lib_NpMatching2, "Steam lobby creation failed, result={}",
                  static_cast<int>(pResult->m_eResult));
        {
            std::lock_guard lock(m_lobbyMutex);
            m_lobbyCreationPending = false;
        }
        m_lobbyCv.notify_all();
        return;
    }

    std::unordered_map<std::string, std::string> pendingData;
    bool openOverlay = false;
    {
        std::lock_guard lock(m_lobbyMutex);
        m_currentLobbyId.store(pResult->m_ulSteamIDLobby);
        m_lobbyCreationPending = false;
        pendingData.swap(m_pendingLobbyData);
        openOverlay = m_openOverlayOnCreate;
        m_openOverlayOnCreate = false;
    }

    const uint64_t lobbyId = m_currentLobbyId.load();
    LOG_INFO(Lib_NpMatching2, "Steam lobby created! lobbyId={}", lobbyId);

    SteamMatchmaking()->SetLobbyData(CSteamID(lobbyId), "game", "JoJo_EoH");
    SteamMatchmaking()->SetLobbyData(CSteamID(lobbyId), "title", "Eyes of Heaven");
    SteamMatchmaking()->SetLobbyData(CSteamID(lobbyId), "host", GetMyPersonaName().c_str());
    for (const auto& [k, v] : pendingData) {
        SteamMatchmaking()->SetLobbyData(CSteamID(lobbyId), k.c_str(), v.c_str());
    }

    m_lobbyCv.notify_all();

    if (openOverlay) {
        OpenInviteOverlay();
    }
}

void SteamworksHLE::OnLobbyEntered(LobbyEnter_t* pResult, bool bIOFailure) {
    if (bIOFailure || pResult->m_EChatRoomEnterResponse != k_EChatRoomEnterResponseSuccess) {
        LOG_ERROR(Lib_NpMatching2, "Steam lobby join failed, response={}",
                  pResult->m_EChatRoomEnterResponse);
        return;
    }

    const uint64_t lobbyId = pResult->m_ulSteamIDLobby;
    {
        std::lock_guard lock(m_lobbyMutex);
        m_currentLobbyId.store(lobbyId);
        m_lobbyCreationPending = false;
    }
    m_lobbyCv.notify_all();
    LOG_INFO(Lib_NpMatching2, "Steam lobby entered: lobbyId={}", lobbyId);

    CSteamID owner = SteamMatchmaking()->GetLobbyOwner(CSteamID(lobbyId));
    if (owner.IsValid() && owner != SteamUser()->GetSteamID()) {
        const uint64_t ownerSteamId = owner.ConvertToUint64();
        RegisterPeer(ownerSteamId);

        const std::string ownerName = GetPeerPersonaName(ownerSteamId);
        const std::string myName = GetMyPersonaName();
        Libraries::UserService::OrbisUserServiceUserId user_id = 1000;
        Libraries::UserService::sceUserServiceGetInitialUser(&user_id);

        LOG_INFO(Lib_NpMatching2,
                 "Forwarding Steam lobby invite into PS4 SessionInvitation event: lobby={} host='{}' ({})",
                 lobbyId, ownerName, ownerSteamId);
        Libraries::Np::NpHandler::GetInstance().PostSessionInvitationEvent(
            user_id, std::to_string(lobbyId), "1", myName, ownerName, ownerSteamId);
    }
}

void SteamworksHLE::OnLobbyMatchList(LobbyMatchList_t* pResult, bool bIOFailure) {
    if (bIOFailure) return;
    LOG_INFO(Lib_NpMatching2, "Steam found {} lobbies for JoJo_EoH", pResult->m_nLobbiesMatching);
}

void SteamworksHLE::OnGameLobbyJoinRequested(GameLobbyJoinRequested_t* pCallback) {
    const uint64_t targetLobby = pCallback->m_steamIDLobby.ConvertToUint64();
    LOG_INFO(Lib_NpMatching2, "Steam game lobby join requested from friend! Joining lobbyId={}",
             targetLobby);
    if (m_currentLobbyId.load() != 0 && m_currentLobbyId.load() != targetLobby) {
        LeaveLobby();
    }
    JoinLobby(targetLobby);
}

void SteamworksHLE::OnLobbyChatUpdate(LobbyChatUpdate_t* pCallback) {
    LOG_INFO(Lib_NpMatching2, "Steam lobby chat update: user={} stateChange={:#x}",
             pCallback->m_ulSteamIDUserChanged, pCallback->m_rgfChatMemberStateChange);
    if (pCallback->m_rgfChatMemberStateChange & k_EChatMemberStateChangeEntered) {
        RegisterPeer(pCallback->m_ulSteamIDUserChanged);
    }

    LobbyMemberChangedCallback cb;
    {
        std::lock_guard lock(m_cbMutex);
        cb = m_lobbyMemberChangedCb;
    }
    if (cb) {
        cb(pCallback->m_ulSteamIDLobby, pCallback->m_ulSteamIDUserChanged,
           pCallback->m_rgfChatMemberStateChange);
    }
}

void SteamworksHLE::OnLobbyChatMsg(LobbyChatMsg_t* pCallback) {
    if (!m_initialized || !SteamMatchmaking()) {
        return;
    }
    uint8_t buf[4096];
    CSteamID sender;
    EChatEntryType entryType = k_EChatEntryTypeInvalid;
    const int len = SteamMatchmaking()->GetLobbyChatEntry(
        CSteamID(pCallback->m_ulSteamIDLobby), pCallback->m_iChatID, &sender, buf, sizeof(buf),
        &entryType);
    if (len <= 0 || !sender.IsValid()) {
        return;
    }

    LobbyChatMsgCallback cb;
    {
        std::lock_guard lock(m_cbMutex);
        cb = m_lobbyChatMsgCb;
    }
    if (cb) {
        cb(pCallback->m_ulSteamIDLobby, sender.ConvertToUint64(), buf, static_cast<size_t>(len));
    }
}

void SteamworksHLE::OnSessionRequest(SteamNetworkingMessagesSessionRequest_t* pCallback) {
    LOG_INFO(Lib_Net, "Incoming Steam Networking session request from SteamID={}",
             pCallback->m_identityRemote.GetSteamID64());
    if (SteamNetworkingMessages()) {
        SteamNetworkingMessages()->AcceptSessionWithUser(pCallback->m_identityRemote);
        RegisterPeer(pCallback->m_identityRemote.GetSteamID64());
    }
}

} // namespace Libraries::Network

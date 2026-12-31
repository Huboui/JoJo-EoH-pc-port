// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>
#include <fmt/format.h>

#include "common/logging/log.h"
#include "common/thread.h"
#include "core/libraries/kernel/memory.h"
#include "core/libraries/net/net.h"
#include "core/libraries/network/steamworks_hle.h"
#include "core/libraries/np/np_common.h"
#include "core/libraries/np/np_error.h"
#include "core/libraries/np/np_handler/np_handler.h"
#include "core/libraries/np/np_manager.h"
#include "core/libraries/np/np_matching2/np_matching2_internal.h"
#include "shadnet.pb.h"

namespace Libraries::Np::NpMatching2 {

void* GuestMemoryPool::Allocate(size_t size, size_t alignment) {
    static std::mutex s_mutex;
    std::lock_guard lock(s_mutex);
    static void* s_base = nullptr;
    static size_t s_offset = 0;
    constexpr size_t TOTAL_POOL_SIZE = 8 * 1024 * 1024; // 8MB

    if (!s_base) {
        void* mapped = nullptr;
        s32 res = Libraries::Kernel::sceKernelMapFlexibleMemory(&mapped, TOTAL_POOL_SIZE,
                                                               Libraries::Kernel::ORBIS_KERNEL_PROT_CPU_RW, 0);
        if (res >= 0 && mapped != nullptr) {
            s_base = mapped;
            LOG_INFO(Lib_NpMatching2, "[GuestMemoryPool] Mapped {} MB guest flexible memory at {}",
                     TOTAL_POOL_SIZE / (1024 * 1024), fmt::ptr(s_base));
        } else {
            LOG_ERROR(Lib_NpMatching2, "[GuestMemoryPool] sceKernelMapFlexibleMemory failed: {:#x}", res);
        }
    }

    if (!s_base) {
        static struct alignas(16) FallbackBuf {
            uint8_t data[1024 * 1024];
        } s_fallback;
        s_base = s_fallback.data;
    }

    size_t aligned_offset = (s_offset + alignment - 1) & ~(alignment - 1);
    if (aligned_offset + size > TOTAL_POOL_SIZE) {
        aligned_offset = 0;
    }
    void* ptr = static_cast<char*>(s_base) + aligned_offset;
    s_offset = aligned_offset + size;
    std::memset(ptr, 0, size);
    return ptr;
}

namespace {

u32 IpStringToAddr(std::string_view ip) {
    u32 a, b, c, d;
    if (std::sscanf(std::string(ip).c_str(), "%u.%u.%u.%u", &a, &b, &c, &d) != 4) {
        return 0;
    }
    return a | (b << 8) | (c << 16) | (d << 24);
}

std::string HexPreview(const void* data, size_t size, size_t max_bytes = 32) {
    if (!data || size == 0) {
        return {};
    }

    const auto* bytes = static_cast<const u8*>(data);
    const size_t count = std::min(size, max_bytes);
    std::string out;
    out.reserve(count * 3 + 4);
    for (size_t i = 0; i < count; ++i) {
        char buf[4]{};
        std::snprintf(buf, sizeof(buf), "%02x", bytes[i]);
        if (i != 0) {
            out.push_back(' ');
        }
        out.append(buf);
    }
    if (size > count) {
        out.append(" ...");
    }
    return out;
}

std::string HexPreview(std::string_view data, size_t max_bytes = 32) {
    return HexPreview(data.data(), data.size(), max_bytes);
}

template <typename Reply>
void ReserveExternalRoomPayloadStorage(CallbackPayload& p, const Reply& resp) {
    size_t groups = 0;
    size_t int_attrs = 0;
    size_t bin_attrs = 0;
    size_t bin_buffers = 0;
    size_t owners = 0;

    for (int i = 0; i < resp.rooms_size(); ++i) {
        const auto& r = resp.rooms(i);
        groups += static_cast<size_t>(r.groups_size());
        int_attrs += static_cast<size_t>(r.external_search_int_attrs_size());
        const size_t room_bin_attrs = static_cast<size_t>(r.external_search_bin_attrs_size()) +
                                      static_cast<size_t>(r.external_bin_attrs_size());
        bin_attrs += room_bin_attrs;
        bin_buffers += room_bin_attrs;
        if (!r.owner_npid().empty()) {
            ++owners;
        }
    }

    p.ext_room_groups.reserve(groups);
    p.ext_int_attrs.reserve(int_attrs);
    p.ext_bin_attrs.reserve(bin_attrs);
    p.bin_buffers.reserve(bin_buffers);
    p.ext_owner_npids.reserve(owners);
}

} // namespace

void BuildCreateJoinRoomPayloadCommon(ContextObject& ctx, CallbackPayload& p,
                                      const shadnet::CreateJoinRoomResponse& resp) {
    const auto& rd = resp.room_data();
    auto cache = NpHandler::GetInstance().LockMatching2Cache(ctx.ctx_id);

    LOG_DEBUG(Lib_NpMatching2,
              "Room payload: room={} me={} owner={} max={} public/open={}/{} "
              "private/open={}/{} flags={:#x} passwdMask={:#x} joinedMask={:#x} groups={} "
              "internalBinAttrs={} members={}",
              rd.room_id(), resp.me_member_id(), resp.owner_member_id(), rd.max_slot(),
              rd.public_slots(), rd.open_public_slots(), rd.private_slots(),
              rd.open_private_slots(), rd.flags(), rd.passwd_slot_mask(), rd.joined_slot_mask(),
              rd.groups_size(), rd.bin_attrs_internal_size(), resp.members_size());

    p.room_groups.resize(rd.groups_size());
    for (int i = 0; i < rd.groups_size(); ++i) {
        const auto& g = rd.groups(i);
        LOG_DEBUG(Lib_NpMatching2,
                  "  roomGroup[{}] id={} slots={} members={} hasPasswd={} hasLabel={} labelSize={}",
                  i, g.group_id(), g.slot_count(), g.num_members(), g.has_passwd(), g.has_label(),
                  g.label().size());
        auto& dst = p.room_groups[i];
        dst.id = static_cast<OrbisNpMatching2RoomGroupId>(g.group_id());
        dst.hasPasswd = g.has_passwd();
        dst.hasLabel = g.has_label();
        std::memset(dst.label.data, 0, sizeof(dst.label.data));
        std::memcpy(dst.label.data, g.label().data(),
                    std::min(g.label().size(), sizeof(dst.label.data)));
        dst.slots = g.slot_count();
        dst.groupMembers = g.num_members();
    }

    p.room_bin_attrs.resize(rd.bin_attrs_internal_size());
    for (int i = 0; i < rd.bin_attrs_internal_size(); ++i) {
        const auto& a = rd.bin_attrs_internal(i);
        LOG_DEBUG(Lib_NpMatching2,
                  "  roomInternalBin[{}] id={:#x} updateMember={} updateDate={} size={} data={}", i,
                  a.attr_id(), a.update_member_id(), a.update_date(), a.data().size(),
                  HexPreview(a.data(), 128));
        p.bin_buffers.emplace_back(a.data().begin(), a.data().end());
        auto& buf = p.bin_buffers.back();
        auto& dst = p.room_bin_attrs[i];
        dst = {};
        dst.lastUpdate.tick = a.update_date();
        dst.memberId = static_cast<OrbisNpMatching2RoomMemberId>(a.update_member_id());
        dst.binAttr.id = static_cast<OrbisNpMatching2AttributeId>(a.attr_id());
        dst.binAttr.data = buf.empty() ? nullptr : buf.data();
        dst.binAttr.dataSize = buf.size();
    }
    p.room_data = std::make_unique<OrbisNpMatching2RoomDataInternal>();
    auto& room = *p.room_data;
    room = {};
    room.publicSlots = static_cast<u16>(rd.public_slots());
    room.privateSlots = static_cast<u16>(rd.private_slots());
    room.openPublicSlots = static_cast<u16>(rd.open_public_slots());
    room.openPrivateSlots = static_cast<u16>(rd.open_private_slots());
    room.maxSlot = static_cast<u16>(rd.max_slot());
    room.serverId = static_cast<OrbisNpMatching2ServerId>(rd.server_id() != 0 ? rd.server_id() : 1);
    room.worldId = rd.world_id() != 0 ? rd.world_id() : 1;
    room.lobbyId = static_cast<OrbisNpMatching2LobbyId>(rd.lobby_id());
    room.roomId = rd.room_id() != 0 ? rd.room_id() : 1;
    room.passwdSlotMask = rd.passwd_slot_mask();
    room.joinedSlotMask = rd.joined_slot_mask();
    room.flags = rd.flags();
    room.roomGroup = p.room_groups.empty() ? nullptr : p.room_groups.data();
    room.roomGroups = p.room_groups.size();
    room.internalBinAttr = p.room_bin_attrs.empty() ? nullptr : p.room_bin_attrs.data();
    room.internalBinAttrs = p.room_bin_attrs.size();

    if (ctx.room_id != 0 && ctx.room_id != room.roomId) {
        cache->rooms.erase(ctx.room_id);
    }
    cache->peers.clear();

    RoomCache& rc = cache->rooms[room.roomId];
    rc = RoomCache{};
    rc.num_slots = room.maxSlot;
    rc.mask_password = room.passwdSlotMask;
    rc.server_id = room.serverId;
    rc.world_id = room.worldId;
    rc.lobby_id = room.lobbyId;
    rc.room_id = room.roomId;
    rc.max_slot = room.maxSlot;
    rc.public_slots = room.publicSlots;
    rc.private_slots = room.privateSlots;
    rc.open_public_slots = room.openPublicSlots;
    rc.open_private_slots = room.openPrivateSlots;
    rc.passwd_slot_mask = room.passwdSlotMask;
    rc.joined_slot_mask = room.joinedSlotMask;
    rc.flags = room.flags;
    rc.owner = resp.me_member_id() == resp.owner_member_id();
    rc.signaling_type = ORBIS_NP_MATCHING2_SIGNALING_TYPE_MESH;
    rc.signaling_main_member = static_cast<OrbisNpMatching2RoomMemberId>(resp.owner_member_id());
    rc.bin_attrs_internal.resize(p.room_bin_attrs.size());
    rc.bin_buffers.clear();
    rc.bin_buffers.reserve(p.room_bin_attrs.size());
    for (size_t i = 0; i < p.room_bin_attrs.size(); ++i) {
        const auto& a = p.room_bin_attrs[i].binAttr;
        if (a.data && a.dataSize > 0) {
            rc.bin_buffers.emplace_back(a.data, a.data + a.dataSize);
        } else {
            rc.bin_buffers.emplace_back();
        }
        auto& buf = rc.bin_buffers.back();
        auto& dst = rc.bin_attrs_internal[i];
        dst = OrbisNpMatching2RoomBinAttrInternal{};
        dst.lastUpdate = p.room_bin_attrs[i].lastUpdate;
        dst.memberId = p.room_bin_attrs[i].memberId;
        dst.binAttr.id = a.id;
        dst.binAttr.data = buf.empty() ? nullptr : buf.data();
        dst.binAttr.dataSize = buf.size();
    }
    ctx.room_id = room.roomId;
    ctx.my_member_id = static_cast<OrbisNpMatching2RoomMemberId>(resp.me_member_id());
    ctx.is_room_owner = rc.owner;
    for (const auto& g : p.room_groups) {
        rc.groups[g.id] = g;
    }
    const int member_count = resp.members_size();
    for (int i = 0; i < member_count; ++i) {
        const auto& m = resp.members(i);
        LOG_DEBUG(Lib_NpMatching2,
                  "  member[{}] id={} npid='{}' owner={} team={} nat={} flags={:#x} group={} "
                  "addr={}:{} account={} platform={} bins={}",
                  i, m.member_id(), m.npid(), m.is_owner(), m.team_id(), m.nat_type(),
                  m.flag_attr(), m.group_id(), m.addr(), m.port(), m.account_id(), m.platform(),
                  m.bin_attrs_internal_size());
        MemberCache& mc = rc.members[static_cast<OrbisNpMatching2RoomMemberId>(m.member_id())];
        mc = MemberCache{};
        mc.member_id = static_cast<OrbisNpMatching2RoomMemberId>(m.member_id());
        mc.team_id = static_cast<OrbisNpMatching2TeamId>(m.team_id());
        mc.nat_type = static_cast<OrbisNpMatching2NatType>(m.nat_type());
        mc.flag_attr = m.flag_attr();
        mc.group_id = static_cast<OrbisNpMatching2RoomGroupId>(m.group_id());
        mc.join_date = m.join_date();
        mc.addr = IpStringToAddr(m.addr());
        mc.port = Libraries::Net::sceNetHtons(static_cast<u16>(m.port()));
        SetNpId(mc.np_id, m.npid());
        mc.account_id = static_cast<Libraries::Np::OrbisNpAccountId>(m.account_id());
        mc.platform = static_cast<Libraries::Np::OrbisNpPlatformType>(m.platform());
        for (const auto& a : m.bin_attrs_internal()) {
            LOG_INFO(Lib_NpMatching2, "    memberBin id={:#x} updateDate={} size={} data={}",
                     a.attr_id(), a.update_date(), a.data().size(), HexPreview(a.data(), 128));
            MemberBinCache& b = mc.bins[a.attr_id()];
            b.id = static_cast<OrbisNpMatching2AttributeId>(a.attr_id());
            b.update_date = a.update_date();
            b.data.assign(a.data().begin(), a.data().end());
        }
        if (mc.member_id != ctx.my_member_id) {
            PeerInfo peer{};
            peer.member_id = mc.member_id;
            peer.addr = mc.addr;
            peer.port = mc.port;
            SetNpOnlineId(peer.online_id, m.npid());
            cache->peers[mc.member_id] = peer;
        }
    }
}

OrbisNpMatching2RoomGroup* FindPayloadGroup(CallbackPayload& p, OrbisNpMatching2RoomGroupId id) {
    for (auto& group : p.room_groups) {
        if (group.id == id) {
            return &group;
        }
    }
    return nullptr;
}

void ReserveMemberBinAttrs(CallbackPayload& p, const shadnet::CreateJoinRoomResponse& resp) {
    size_t total = 0;
    for (const auto& member : resp.members()) {
        total += static_cast<size_t>(member.bin_attrs_internal_size());
    }
    p.member_bin_attrs.reserve(total);
}

OrbisNpMatching2RoomMemberBinAttrInternal* AppendMemberBinAttrs(
    CallbackPayload& p, const shadnet::MatchingRoomMemberData& member, u64& count) {
    const size_t first = p.member_bin_attrs.size();
    count = static_cast<u64>(member.bin_attrs_internal_size());
    for (const auto& a : member.bin_attrs_internal()) {
        p.bin_buffers.emplace_back(a.data().begin(), a.data().end());
        auto& buf = p.bin_buffers.back();
        auto& dst = p.member_bin_attrs.emplace_back();
        dst = OrbisNpMatching2RoomMemberBinAttrInternal{};
        dst.lastUpdate.tick = a.update_date();
        dst.binAttr.id = static_cast<OrbisNpMatching2AttributeId>(a.attr_id());
        dst.binAttr.data = buf.empty() ? nullptr : buf.data();
        dst.binAttr.dataSize = buf.size();
    }
    return count == 0 ? nullptr : &p.member_bin_attrs[first];
}

void* BuildCreateJoinRoomPayload(ContextObject& ctx, CallbackPayload& p,
                                 const shadnet::CreateJoinRoomResponse& resp) {
    p.Reset();
    BuildCreateJoinRoomPayloadCommon(ctx, p, resp);

    const int member_count = resp.members_size();
    p.member_data.resize(member_count);
    ReserveMemberBinAttrs(p, resp);
    for (int i = 0; i < member_count; ++i) {
        const auto& m = resp.members(i);
        auto& dst = p.member_data[i];
        dst = OrbisNpMatching2RoomMemberDataInternal{};
        dst.next = (i + 1 < member_count) ? &p.member_data[i + 1] : nullptr;
        dst.joinDate = m.join_date();
        SetNpId(dst.npId, m.npid());
        dst.memberId = static_cast<OrbisNpMatching2RoomMemberId>(m.member_id());
        dst.teamId = static_cast<OrbisNpMatching2TeamId>(m.team_id());
        dst.natType = static_cast<OrbisNpMatching2NatType>(m.nat_type());
        dst.flagAttr = m.flag_attr();
        if (m.is_owner()) {
            dst.flagAttr |= ORBIS_NP_MATCHING2_ROOMMEMBER_FLAG_ATTR_OWNER;
        }
        dst.roomGroup = FindPayloadGroup(p, static_cast<OrbisNpMatching2RoomGroupId>(m.group_id()));
        dst.roomMemberBinAttrInternal =
            AppendMemberBinAttrs(p, m, dst.roomMemberBinAttrInternalNum);
    }

    // Allocate in PS4 Guest Memory space (< 0x800000000000)
    auto* guest_resp = GuestMemoryPool::Allocate<OrbisNpMatching2CreateJoinRoomResponse>();
    auto* guest_room = GuestMemoryPool::Allocate<OrbisNpMatching2RoomDataInternal>();
    *guest_room = *p.room_data;

    if (!p.room_groups.empty()) {
        auto* g_groups = GuestMemoryPool::Allocate<OrbisNpMatching2RoomGroup>(p.room_groups.size());
        std::memcpy(g_groups, p.room_groups.data(), sizeof(OrbisNpMatching2RoomGroup) * p.room_groups.size());
        guest_room->roomGroup = g_groups;
    } else {
        guest_room->roomGroup = nullptr;
    }

    if (!p.room_bin_attrs.empty()) {
        auto* g_attrs = GuestMemoryPool::Allocate<OrbisNpMatching2RoomBinAttrInternal>(p.room_bin_attrs.size());
        for (size_t i = 0; i < p.room_bin_attrs.size(); ++i) {
            g_attrs[i] = p.room_bin_attrs[i];
            if (p.room_bin_attrs[i].binAttr.data && p.room_bin_attrs[i].binAttr.dataSize > 0) {
                void* g_data = GuestMemoryPool::Allocate(p.room_bin_attrs[i].binAttr.dataSize);
                std::memcpy(g_data, p.room_bin_attrs[i].binAttr.data, p.room_bin_attrs[i].binAttr.dataSize);
                g_attrs[i].binAttr.data = static_cast<u8*>(g_data);
            }
        }
        guest_room->internalBinAttr = g_attrs;
    } else {
        guest_room->internalBinAttr = nullptr;
    }

    OrbisNpMatching2RoomMemberDataInternal* guest_members = nullptr;
    if (member_count > 0) {
        guest_members = GuestMemoryPool::Allocate<OrbisNpMatching2RoomMemberDataInternal>(member_count);
        for (int i = 0; i < member_count; ++i) {
            guest_members[i] = p.member_data[i];
            guest_members[i].next = (i + 1 < member_count) ? &guest_members[i + 1] : nullptr;
            if (guest_members[i].roomMemberBinAttrInternal && guest_members[i].roomMemberBinAttrInternalNum > 0) {
                auto* g_mattrs = GuestMemoryPool::Allocate<OrbisNpMatching2RoomMemberBinAttrInternal>(
                    guest_members[i].roomMemberBinAttrInternalNum);
                for (size_t k = 0; k < guest_members[i].roomMemberBinAttrInternalNum; ++k) {
                    g_mattrs[k] = guest_members[i].roomMemberBinAttrInternal[k];
                    if (g_mattrs[k].binAttr.data && g_mattrs[k].binAttr.dataSize > 0) {
                        void* g_data = GuestMemoryPool::Allocate(g_mattrs[k].binAttr.dataSize);
                        std::memcpy(g_data, g_mattrs[k].binAttr.data, g_mattrs[k].binAttr.dataSize);
                        g_mattrs[k].binAttr.data = static_cast<u8*>(g_data);
                    }
                }
                guest_members[i].roomMemberBinAttrInternal = g_mattrs;
            }
        }
    }

    guest_resp->roomData = guest_room;
    guest_resp->members.members = guest_members;
    guest_resp->members.membersNum = member_count;
    guest_resp->members.me = nullptr;
    guest_resp->members.owner = nullptr;
    for (int i = 0; i < member_count; ++i) {
        if (guest_members[i].memberId == static_cast<OrbisNpMatching2RoomMemberId>(resp.me_member_id())) {
            guest_resp->members.me = &guest_members[i];
        }
        if (guest_members[i].memberId == static_cast<OrbisNpMatching2RoomMemberId>(resp.owner_member_id())) {
            guest_resp->members.owner = &guest_members[i];
        }
    }
    if (!guest_resp->members.me && member_count > 0) {
        guest_resp->members.me = &guest_members[0];
    }
    if (!guest_resp->members.owner && member_count > 0) {
        guest_resp->members.owner = &guest_members[0];
    }

    p.request_data = guest_resp;
    return p.request_data;
}

void* BuildCreateJoinRoomPayloadA(ContextObject& ctx, CallbackPayload& p,
                                  const shadnet::CreateJoinRoomResponse& resp) {
    p.Reset();
    BuildCreateJoinRoomPayloadCommon(ctx, p, resp);

    const int member_count = resp.members_size();
    p.member_data_a.resize(member_count);
    ReserveMemberBinAttrs(p, resp);
    for (int i = 0; i < member_count; ++i) {
        const auto& m = resp.members(i);
        auto& dst = p.member_data_a[i];
        dst = OrbisNpMatching2RoomMemberDataInternalA{};
        dst.next = (i + 1 < member_count) ? &p.member_data_a[i + 1] : nullptr;
        dst.joinDateTicks.tick = m.join_date();
        dst.user.accountId = static_cast<Libraries::Np::OrbisNpAccountId>(m.account_id());
        dst.user.platform = static_cast<Libraries::Np::OrbisNpPlatformType>(m.platform());
        SetNpOnlineId(dst.onlineId, m.npid());
        dst.memberId = static_cast<OrbisNpMatching2RoomMemberId>(m.member_id());
        dst.teamId = static_cast<OrbisNpMatching2TeamId>(m.team_id());
        dst.natType = static_cast<OrbisNpMatching2NatType>(m.nat_type());
        dst.flags = m.flag_attr();
        if (m.is_owner()) {
            dst.flags |= ORBIS_NP_MATCHING2_ROOMMEMBER_FLAG_ATTR_OWNER;
        }
        dst.roomGroup = FindPayloadGroup(p, static_cast<OrbisNpMatching2RoomGroupId>(m.group_id()));
        dst.roomMemberInternalBinAttr = AppendMemberBinAttrs(p, m, dst.roomMemberInternalBinAttrs);
    }

    // Allocate in PS4 Guest Memory space (< 0x800000000000)
    auto* guest_resp = GuestMemoryPool::Allocate<OrbisNpMatching2CreateJoinRoomResponseA>();
    auto* guest_room = GuestMemoryPool::Allocate<OrbisNpMatching2RoomDataInternal>();
    *guest_room = *p.room_data;

    if (!p.room_groups.empty()) {
        auto* g_groups = GuestMemoryPool::Allocate<OrbisNpMatching2RoomGroup>(p.room_groups.size());
        std::memcpy(g_groups, p.room_groups.data(), sizeof(OrbisNpMatching2RoomGroup) * p.room_groups.size());
        guest_room->roomGroup = g_groups;
    } else {
        guest_room->roomGroup = nullptr;
    }

    if (!p.room_bin_attrs.empty()) {
        auto* g_attrs = GuestMemoryPool::Allocate<OrbisNpMatching2RoomBinAttrInternal>(p.room_bin_attrs.size());
        for (size_t i = 0; i < p.room_bin_attrs.size(); ++i) {
            g_attrs[i] = p.room_bin_attrs[i];
            if (p.room_bin_attrs[i].binAttr.data && p.room_bin_attrs[i].binAttr.dataSize > 0) {
                void* g_data = GuestMemoryPool::Allocate(p.room_bin_attrs[i].binAttr.dataSize);
                std::memcpy(g_data, p.room_bin_attrs[i].binAttr.data, p.room_bin_attrs[i].binAttr.dataSize);
                g_attrs[i].binAttr.data = static_cast<u8*>(g_data);
            }
        }
        guest_room->internalBinAttr = g_attrs;
    } else {
        guest_room->internalBinAttr = nullptr;
    }

    OrbisNpMatching2RoomMemberDataInternalA* guest_members = nullptr;
    if (member_count > 0) {
        guest_members = GuestMemoryPool::Allocate<OrbisNpMatching2RoomMemberDataInternalA>(member_count);
        for (int i = 0; i < member_count; ++i) {
            guest_members[i] = p.member_data_a[i];
            guest_members[i].next = (i + 1 < member_count) ? &guest_members[i + 1] : nullptr;
            if (guest_members[i].roomMemberInternalBinAttr && guest_members[i].roomMemberInternalBinAttrs > 0) {
                auto* g_mattrs = GuestMemoryPool::Allocate<OrbisNpMatching2RoomMemberBinAttrInternal>(
                    guest_members[i].roomMemberInternalBinAttrs);
                for (size_t k = 0; k < guest_members[i].roomMemberInternalBinAttrs; ++k) {
                    g_mattrs[k] = guest_members[i].roomMemberInternalBinAttr[k];
                    if (g_mattrs[k].binAttr.data && g_mattrs[k].binAttr.dataSize > 0) {
                        void* g_data = GuestMemoryPool::Allocate(g_mattrs[k].binAttr.dataSize);
                        std::memcpy(g_data, g_mattrs[k].binAttr.data, g_mattrs[k].binAttr.dataSize);
                        g_mattrs[k].binAttr.data = static_cast<u8*>(g_data);
                    }
                }
                guest_members[i].roomMemberInternalBinAttr = g_mattrs;
            }
        }
    }

    guest_resp->roomData = guest_room;
    guest_resp->members.members = guest_members;
    guest_resp->members.membersNum = member_count;
    guest_resp->members.me = nullptr;
    guest_resp->members.owner = nullptr;
    for (int i = 0; i < member_count; ++i) {
        if (guest_members[i].memberId == static_cast<OrbisNpMatching2RoomMemberId>(resp.me_member_id())) {
            guest_resp->members.me = &guest_members[i];
        }
        if (guest_members[i].memberId == static_cast<OrbisNpMatching2RoomMemberId>(resp.owner_member_id())) {
            guest_resp->members.owner = &guest_members[i];
        }
    }
    if (!guest_resp->members.me && member_count > 0) {
        guest_resp->members.me = &guest_members[0];
    }
    if (!guest_resp->members.owner && member_count > 0) {
        guest_resp->members.owner = &guest_members[0];
    }

    p.request_data = guest_resp;
    return p.request_data;
}

void* BuildLeaveRoomPayload(ContextObject& ctx, CallbackPayload& p,
                            const shadnet::LeaveRoomReply& resp) {
    p.Reset();

    auto* guest_resp = GuestMemoryPool::Allocate<OrbisNpMatching2LeaveRoomResponse>();
    guest_resp->roomId = static_cast<OrbisNpMatching2RoomId>(resp.room_id());

    if (ctx.room_id != 0) {
        auto cache = NpHandler::GetInstance().LockMatching2Cache(ctx.ctx_id);
        cache->rooms.erase(ctx.room_id);
        if (guest_resp->roomId != 0 && guest_resp->roomId != ctx.room_id) {
            cache->rooms.erase(guest_resp->roomId);
        }
        cache->peers.clear();
        ctx.room_id = 0;
        ctx.my_member_id = 0;
        ctx.is_room_owner = false;
    }

    p.request_data = guest_resp;
    return p.request_data;
}

void* BuildGetWorldInfoListPayload(ContextObject& ctx, CallbackPayload& p,
                                   const shadnet::GetWorldInfoListReply& resp) {
    p.Reset();

    p.world_list.resize(resp.worlds_size());
    for (int i = 0; i < resp.worlds_size(); ++i) {
        const auto& w = resp.worlds(i);
        auto& dst = p.world_list[i];
        dst = OrbisNpMatching2World{};
        dst.worldId = static_cast<OrbisNpMatching2WorldId>(w.world_id());
        dst.lobbiesNum = w.lobbies_num();
        dst.maxLobbyMembersNum = w.max_lobby_members();
        dst.lobbyMembersNum = w.lobby_members_num();
        dst.roomsNum = w.rooms_num();
        dst.roomMembersNum = w.room_members_num();
    }

    auto* guest_resp = GuestMemoryPool::Allocate<OrbisNpMatching2GetWorldInfoListResponse>();
    guest_resp->worldNum = p.world_list.size();
    if (!p.world_list.empty()) {
        auto* guest_worlds = GuestMemoryPool::Allocate<OrbisNpMatching2World>(p.world_list.size());
        for (size_t i = 0; i < p.world_list.size(); ++i) {
            guest_worlds[i] = p.world_list[i];
            guest_worlds[i].next = (i + 1 < p.world_list.size()) ? &guest_worlds[i + 1] : nullptr;
        }
        guest_resp->world = guest_worlds;
    } else {
        guest_resp->world = nullptr;
    }

    p.request_data = guest_resp;
    return p.request_data;
}

static OrbisNpMatching2RoomDataExternal* DeepCopyRoomDataExternalToGuest(
    const std::vector<OrbisNpMatching2RoomDataExternal>& rooms) {
    if (rooms.empty()) {
        return nullptr;
    }
    auto* g_rooms = GuestMemoryPool::Allocate<OrbisNpMatching2RoomDataExternal>(rooms.size());
    for (size_t i = 0; i < rooms.size(); ++i) {
        g_rooms[i] = rooms[i];
        g_rooms[i].next = (i + 1 < rooms.size()) ? &g_rooms[i + 1] : nullptr;

        if (rooms[i].ownerNpId) {
            auto* g_owner = GuestMemoryPool::Allocate<Libraries::Np::OrbisNpId>();
            *g_owner = *rooms[i].ownerNpId;
            g_rooms[i].ownerNpId = g_owner;
        }
        if (rooms[i].roomGroup && rooms[i].roomGroups > 0) {
            auto* g_groups = GuestMemoryPool::Allocate<OrbisNpMatching2RoomGroupInfo>(rooms[i].roomGroups);
            std::memcpy(g_groups, rooms[i].roomGroup,
                        sizeof(OrbisNpMatching2RoomGroupInfo) * rooms[i].roomGroups);
            g_rooms[i].roomGroup = g_groups;
        }
        if (rooms[i].externalSearchIntAttr && rooms[i].externalSearchIntAttrs > 0) {
            auto* g_ints = GuestMemoryPool::Allocate<OrbisNpMatching2IntAttr>(rooms[i].externalSearchIntAttrs);
            std::memcpy(g_ints, rooms[i].externalSearchIntAttr,
                        sizeof(OrbisNpMatching2IntAttr) * rooms[i].externalSearchIntAttrs);
            g_rooms[i].externalSearchIntAttr = g_ints;
        }
        auto copy_bins = [](const OrbisNpMatching2BinAttr* src, u64 count) -> OrbisNpMatching2BinAttr* {
            if (!src || count == 0) return nullptr;
            auto* g_bins = GuestMemoryPool::Allocate<OrbisNpMatching2BinAttr>(count);
            for (u64 k = 0; k < count; ++k) {
                g_bins[k] = src[k];
                if (src[k].data && src[k].dataSize > 0) {
                    auto* g_buf = GuestMemoryPool::Allocate<u8>(src[k].dataSize);
                    std::memcpy(g_buf, src[k].data, src[k].dataSize);
                    g_bins[k].data = g_buf;
                }
            }
            return g_bins;
        };
        g_rooms[i].externalSearchBinAttr =
            copy_bins(rooms[i].externalSearchBinAttr, rooms[i].externalSearchBinAttrs);
        g_rooms[i].externalBinAttr =
            copy_bins(rooms[i].externalBinAttr, rooms[i].externalBinAttrs);
    }
    return g_rooms;
}

static OrbisNpMatching2RoomDataExternalA* DeepCopyRoomDataExternalAToGuest(
    const std::vector<OrbisNpMatching2RoomDataExternalA>& rooms) {
    if (rooms.empty()) {
        return nullptr;
    }
    auto* g_rooms = GuestMemoryPool::Allocate<OrbisNpMatching2RoomDataExternalA>(rooms.size());
    for (size_t i = 0; i < rooms.size(); ++i) {
        g_rooms[i] = rooms[i];
        g_rooms[i].next = (i + 1 < rooms.size()) ? &g_rooms[i + 1] : nullptr;

        if (rooms[i].roomGroup && rooms[i].roomGroups > 0) {
            auto* g_groups = GuestMemoryPool::Allocate<OrbisNpMatching2RoomGroupInfo>(rooms[i].roomGroups);
            std::memcpy(g_groups, rooms[i].roomGroup,
                        sizeof(OrbisNpMatching2RoomGroupInfo) * rooms[i].roomGroups);
            g_rooms[i].roomGroup = g_groups;
        }
        if (rooms[i].externalSearchIntAttr && rooms[i].externalSearchIntAttrs > 0) {
            auto* g_ints = GuestMemoryPool::Allocate<OrbisNpMatching2IntAttr>(rooms[i].externalSearchIntAttrs);
            std::memcpy(g_ints, rooms[i].externalSearchIntAttr,
                        sizeof(OrbisNpMatching2IntAttr) * rooms[i].externalSearchIntAttrs);
            g_rooms[i].externalSearchIntAttr = g_ints;
        }
        auto copy_bins = [](const OrbisNpMatching2BinAttr* src, u64 count) -> OrbisNpMatching2BinAttr* {
            if (!src || count == 0) return nullptr;
            auto* g_bins = GuestMemoryPool::Allocate<OrbisNpMatching2BinAttr>(count);
            for (u64 k = 0; k < count; ++k) {
                g_bins[k] = src[k];
                if (src[k].data && src[k].dataSize > 0) {
                    auto* g_buf = GuestMemoryPool::Allocate<u8>(src[k].dataSize);
                    std::memcpy(g_buf, src[k].data, src[k].dataSize);
                    g_bins[k].data = g_buf;
                }
            }
            return g_bins;
        };
        g_rooms[i].externalSearchBinAttr =
            copy_bins(rooms[i].externalSearchBinAttr, rooms[i].externalSearchBinAttrs);
        g_rooms[i].externalBinAttr =
            copy_bins(rooms[i].externalBinAttr, rooms[i].externalBinAttrs);
    }
    return g_rooms;
}

void* BuildSearchRoomPayload(ContextObject& ctx, CallbackPayload& p,
                             const shadnet::SearchRoomReply& resp) {
    p.Reset();
    ReserveExternalRoomPayloadStorage(p, resp);

    const int room_count = resp.rooms_size();
    LOG_INFO(Lib_NpMatching2, "Search response rooms={}", room_count);
    p.room_data_external.resize(room_count);
    for (int i = 0; i < room_count; ++i) {
        const auto& r = resp.rooms(i);
        LOG_DEBUG(Lib_NpMatching2,
                  "  room[{}] id={} max={} cur={} public/open={}/{} private/open={}/{} "
                  "flags={:#x} groups={} searchInt={} searchBin={} extBin={}",
                  i, r.room_id(), r.max_slot(), r.cur_members(), r.public_slots(),
                  r.open_public_slots(), r.private_slots(), r.open_private_slots(), r.flags(),
                  r.groups_size(), r.external_search_int_attrs_size(),
                  r.external_search_bin_attrs_size(), r.external_bin_attrs_size());
        for (int a = 0; a < r.external_search_int_attrs_size(); ++a) {
            const auto& src = r.external_search_int_attrs(a);
            LOG_DEBUG(Lib_NpMatching2, "    searchInt[{}] id={:#x} value={}", a, src.attr_id(),
                      src.attr_value());
        }
        for (int a = 0; a < r.external_search_bin_attrs_size(); ++a) {
            const auto& src = r.external_search_bin_attrs(a);
            LOG_DEBUG(Lib_NpMatching2, "    searchBin[{}] id={:#x} size={} data={}", a,
                      src.attr_id(), src.data().size(), HexPreview(src.data(), 128));
        }
        for (int a = 0; a < r.external_bin_attrs_size(); ++a) {
            const auto& src = r.external_bin_attrs(a);
            LOG_DEBUG(Lib_NpMatching2, "    extBin[{}] id={:#x} size={} data={}", a, src.attr_id(),
                      src.data().size(), HexPreview(src.data(), 128));
        }
        auto& dst = p.room_data_external[i];
        dst = OrbisNpMatching2RoomDataExternal{};
        dst.next = (i + 1 < room_count) ? &p.room_data_external[i + 1] : nullptr;
        dst.maxSlot = static_cast<u16>(r.max_slot());
        dst.curMembers = static_cast<u16>(r.cur_members());
        dst.flags = r.flags();
        dst.serverId = static_cast<OrbisNpMatching2ServerId>(r.server_id());
        dst.worldId = static_cast<OrbisNpMatching2WorldId>(r.world_id());
        dst.lobbyId = r.lobby_id();
        dst.roomId = r.room_id();
        dst.passwdSlotMask = r.passwd_slot_mask();
        dst.joinedSlotMask = r.joined_slot_mask();
        dst.publicSlots = static_cast<u16>(r.public_slots());
        dst.privateSlots = static_cast<u16>(r.private_slots());
        dst.openPublicSlots = static_cast<u16>(r.open_public_slots());
        dst.openPrivateSlots = static_cast<u16>(r.open_private_slots());

        if (!r.owner_npid().empty()) {
            auto& npid = p.ext_owner_npids.emplace_back();
            SetNpId(npid, r.owner_npid());
            dst.ownerNpId = &npid;
        }

        if (r.groups_size() > 0) {
            OrbisNpMatching2RoomGroupInfo* first = nullptr;
            for (int g = 0; g < r.groups_size(); ++g) {
                const auto& src = r.groups(g);
                auto& gi = p.ext_room_groups.emplace_back();
                gi = OrbisNpMatching2RoomGroupInfo{};
                gi.id = static_cast<OrbisNpMatching2RoomGroupId>(src.group_id());
                gi.hasPasswd = src.has_passwd();
                gi.slots = src.slot_count();
                gi.groupMembers = src.num_members();
                if (!first) {
                    first = &gi;
                }
            }
            dst.roomGroup = first;
            dst.roomGroups = static_cast<u64>(r.groups_size());
        }

        if (r.external_search_int_attrs_size() > 0) {
            OrbisNpMatching2IntAttr* first = nullptr;
            for (int a = 0; a < r.external_search_int_attrs_size(); ++a) {
                const auto& src = r.external_search_int_attrs(a);
                auto& ia = p.ext_int_attrs.emplace_back();
                ia = OrbisNpMatching2IntAttr{};
                ia.id = static_cast<OrbisNpMatching2AttributeId>(src.attr_id());
                ia.num = src.attr_value();
                if (!first) {
                    first = &ia;
                }
            }
            dst.externalSearchIntAttr = first;
            dst.externalSearchIntAttrs = static_cast<u64>(r.external_search_int_attrs_size());
        }

        auto build_bin = [&](const auto& src_attrs, OrbisNpMatching2BinAttr*& out_ptr,
                             u64& out_num) {
            if (src_attrs.empty()) {
                return;
            }
            OrbisNpMatching2BinAttr* first = nullptr;
            for (const auto& src : src_attrs) {
                p.bin_buffers.emplace_back(src.data().begin(), src.data().end());
                auto& buf = p.bin_buffers.back();
                auto& ba = p.ext_bin_attrs.emplace_back();
                ba = OrbisNpMatching2BinAttr{};
                ba.id = static_cast<OrbisNpMatching2AttributeId>(src.attr_id());
                ba.data = buf.empty() ? nullptr : buf.data();
                ba.dataSize = buf.size();
                if (!first) {
                    first = &ba;
                }
            }
            out_ptr = first;
            out_num = static_cast<u64>(src_attrs.size());
        };
        build_bin(r.external_search_bin_attrs(), dst.externalSearchBinAttr,
                  dst.externalSearchBinAttrs);
        build_bin(r.external_bin_attrs(), dst.externalBinAttr, dst.externalBinAttrs);
    }

    auto* guest_resp = GuestMemoryPool::Allocate<OrbisNpMatching2SearchRoomResponse>();
    guest_resp->range.start = resp.range_start();
    guest_resp->range.total = resp.range_total();
    guest_resp->range.results = resp.range_result();
    guest_resp->roomDataExt = DeepCopyRoomDataExternalToGuest(p.room_data_external);

    p.request_data = guest_resp;
    return p.request_data;
}

void* BuildSearchRoomPayloadA(ContextObject& ctx, CallbackPayload& p,
                              const shadnet::SearchRoomReply& resp) {
    p.Reset();
    ReserveExternalRoomPayloadStorage(p, resp);

    const int room_count = resp.rooms_size();
    LOG_INFO(Lib_NpMatching2, "Search response rooms={} range start={} total={} results={}",
             room_count, resp.range_start(), resp.range_total(), resp.range_result());
    p.room_data_external_a.resize(room_count);
    for (int i = 0; i < room_count; ++i) {
        const auto& r = resp.rooms(i);
        LOG_DEBUG(Lib_NpMatching2,
                  "  roomA[{}] id={} max={} cur={} public/open={}/{} private/open={}/{} "
                  "flags={:#x} groups={} searchInt={} searchBin={} extBin={} owner='{}' "
                  "account={} platform={}",
                  i, r.room_id(), r.max_slot(), r.cur_members(), r.public_slots(),
                  r.open_public_slots(), r.private_slots(), r.open_private_slots(), r.flags(),
                  r.groups_size(), r.external_search_int_attrs_size(),
                  r.external_search_bin_attrs_size(), r.external_bin_attrs_size(), r.owner_npid(),
                  r.owner_account_id(), r.owner_platform());
        for (int a = 0; a < r.external_search_int_attrs_size(); ++a) {
            const auto& src = r.external_search_int_attrs(a);
            LOG_DEBUG(Lib_NpMatching2, "    searchIntA[{}] id={:#x} value={}", a, src.attr_id(),
                      src.attr_value());
        }
        for (int a = 0; a < r.external_search_bin_attrs_size(); ++a) {
            const auto& src = r.external_search_bin_attrs(a);
            LOG_DEBUG(Lib_NpMatching2, "    searchBinA[{}] id={:#x} size={} data={}", a,
                      src.attr_id(), src.data().size(), HexPreview(src.data(), 128));
        }
        for (int a = 0; a < r.external_bin_attrs_size(); ++a) {
            const auto& src = r.external_bin_attrs(a);
            LOG_DEBUG(Lib_NpMatching2, "    extBinA[{}] id={:#x} size={} data={}", a, src.attr_id(),
                      src.data().size(), HexPreview(src.data(), 128));
        }
        auto& dst = p.room_data_external_a[i];
        dst = OrbisNpMatching2RoomDataExternalA{};
        dst.next = (i + 1 < room_count) ? &p.room_data_external_a[i + 1] : nullptr;
        dst.maxSlot = static_cast<u16>(r.max_slot());
        dst.curMembers = static_cast<u16>(r.cur_members());
        dst.flags = r.flags();
        dst.serverId = static_cast<OrbisNpMatching2ServerId>(r.server_id());
        dst.worldId = static_cast<OrbisNpMatching2WorldId>(r.world_id());
        dst.lobbyId = r.lobby_id();
        dst.roomId = r.room_id();
        dst.passwdSlotMask = r.passwd_slot_mask();
        dst.joinedSlotMask = r.joined_slot_mask();
        dst.publicSlots = static_cast<u16>(r.public_slots());
        dst.privateSlots = static_cast<u16>(r.private_slots());
        dst.openPublicSlots = static_cast<u16>(r.open_public_slots());
        dst.openPrivateSlots = static_cast<u16>(r.open_private_slots());

        if (!r.owner_npid().empty()) {
            SetNpOnlineId(dst.ownerOnlineId, r.owner_npid());
        }
        dst.owner.accountId = static_cast<Libraries::Np::OrbisNpAccountId>(r.owner_account_id());
        dst.owner.platform = static_cast<Libraries::Np::OrbisNpPlatformType>(r.owner_platform());

        if (r.groups_size() > 0) {
            OrbisNpMatching2RoomGroupInfo* first = nullptr;
            for (int g = 0; g < r.groups_size(); ++g) {
                const auto& src = r.groups(g);
                auto& gi = p.ext_room_groups.emplace_back();
                gi = OrbisNpMatching2RoomGroupInfo{};
                gi.id = static_cast<OrbisNpMatching2RoomGroupId>(src.group_id());
                gi.hasPasswd = src.has_passwd();
                gi.slots = src.slot_count();
                gi.groupMembers = src.num_members();
                if (!first) {
                    first = &gi;
                }
            }
            dst.roomGroup = first;
            dst.roomGroups = static_cast<u64>(r.groups_size());
        }

        if (r.external_search_int_attrs_size() > 0) {
            OrbisNpMatching2IntAttr* first = nullptr;
            for (int a = 0; a < r.external_search_int_attrs_size(); ++a) {
                const auto& src = r.external_search_int_attrs(a);
                auto& ia = p.ext_int_attrs.emplace_back();
                ia = OrbisNpMatching2IntAttr{};
                ia.id = static_cast<OrbisNpMatching2AttributeId>(src.attr_id());
                ia.num = src.attr_value();
                if (!first) {
                    first = &ia;
                }
            }
            dst.externalSearchIntAttr = first;
            dst.externalSearchIntAttrs = static_cast<u64>(r.external_search_int_attrs_size());
        }

        auto build_bin = [&](const auto& src_attrs, OrbisNpMatching2BinAttr*& out_ptr,
                             u64& out_num) {
            if (src_attrs.empty()) {
                return;
            }
            OrbisNpMatching2BinAttr* first = nullptr;
            for (const auto& src : src_attrs) {
                p.bin_buffers.emplace_back(src.data().begin(), src.data().end());
                auto& buf = p.bin_buffers.back();
                auto& ba = p.ext_bin_attrs.emplace_back();
                ba = OrbisNpMatching2BinAttr{};
                ba.id = static_cast<OrbisNpMatching2AttributeId>(src.attr_id());
                ba.data = buf.empty() ? nullptr : buf.data();
                ba.dataSize = buf.size();
                if (!first) {
                    first = &ba;
                }
            }
            out_ptr = first;
            out_num = static_cast<u64>(src_attrs.size());
        };
        build_bin(r.external_search_bin_attrs(), dst.externalSearchBinAttr,
                  dst.externalSearchBinAttrs);
        build_bin(r.external_bin_attrs(), dst.externalBinAttr, dst.externalBinAttrs);
    }

    auto* guest_resp = GuestMemoryPool::Allocate<OrbisNpMatching2SearchRoomResponseA>();
    guest_resp->range.start = resp.range_start();
    guest_resp->range.total = resp.range_total();
    guest_resp->range.results = resp.range_result();
    guest_resp->roomDataExt = DeepCopyRoomDataExternalAToGuest(p.room_data_external_a);

    p.request_data = guest_resp;
    return p.request_data;
}

void* BuildGetRoomDataExternalListPayload(ContextObject& ctx, CallbackPayload& p,
                                          const shadnet::GetRoomDataExternalListReply& resp) {
    p.Reset();
    ReserveExternalRoomPayloadStorage(p, resp);

    const int room_count = resp.rooms_size();
    LOG_INFO(Lib_NpMatching2, "getRoomDataExternalList response rooms={}", room_count);
    p.room_data_external.resize(room_count);
    for (int i = 0; i < room_count; ++i) {
        const auto& r = resp.rooms(i);
        LOG_DEBUG(Lib_NpMatching2,
                  "  room[{}] id={} max={} cur={} public/open={}/{} private/open={}/{} "
                  "flags={:#x} groups={} searchInt={} searchBin={} extBin={}",
                  i, r.room_id(), r.max_slot(), r.cur_members(), r.public_slots(),
                  r.open_public_slots(), r.private_slots(), r.open_private_slots(), r.flags(),
                  r.groups_size(), r.external_search_int_attrs_size(),
                  r.external_search_bin_attrs_size(), r.external_bin_attrs_size());
        for (int a = 0; a < r.external_search_int_attrs_size(); ++a) {
            const auto& src = r.external_search_int_attrs(a);
            LOG_DEBUG(Lib_NpMatching2, "    searchInt[{}] id={:#x} value={}", a, src.attr_id(),
                      src.attr_value());
        }
        for (int a = 0; a < r.external_search_bin_attrs_size(); ++a) {
            const auto& src = r.external_search_bin_attrs(a);
            LOG_DEBUG(Lib_NpMatching2, "    searchBin[{}] id={:#x} size={} data={}", a,
                      src.attr_id(), src.data().size(), HexPreview(src.data(), 128));
        }
        for (int a = 0; a < r.external_bin_attrs_size(); ++a) {
            const auto& src = r.external_bin_attrs(a);
            LOG_DEBUG(Lib_NpMatching2, "    extBin[{}] id={:#x} size={} data={}", a, src.attr_id(),
                      src.data().size(), HexPreview(src.data(), 128));
        }
        auto& dst = p.room_data_external[i];
        dst = OrbisNpMatching2RoomDataExternal{};
        dst.next = (i + 1 < room_count) ? &p.room_data_external[i + 1] : nullptr;
        dst.maxSlot = static_cast<u16>(r.max_slot());
        dst.curMembers = static_cast<u16>(r.cur_members());
        dst.flags = r.flags();
        dst.serverId = static_cast<OrbisNpMatching2ServerId>(r.server_id());
        dst.worldId = static_cast<OrbisNpMatching2WorldId>(r.world_id());
        dst.lobbyId = r.lobby_id();
        dst.roomId = r.room_id();
        dst.passwdSlotMask = r.passwd_slot_mask();
        dst.joinedSlotMask = r.joined_slot_mask();
        dst.publicSlots = static_cast<u16>(r.public_slots());
        dst.privateSlots = static_cast<u16>(r.private_slots());
        dst.openPublicSlots = static_cast<u16>(r.open_public_slots());
        dst.openPrivateSlots = static_cast<u16>(r.open_private_slots());

        if (!r.owner_npid().empty()) {
            auto& npid = p.ext_owner_npids.emplace_back();
            SetNpId(npid, r.owner_npid());
            dst.ownerNpId = &npid;
        }

        if (r.groups_size() > 0) {
            OrbisNpMatching2RoomGroupInfo* first = nullptr;
            for (int g = 0; g < r.groups_size(); ++g) {
                const auto& src = r.groups(g);
                auto& gi = p.ext_room_groups.emplace_back();
                gi = OrbisNpMatching2RoomGroupInfo{};
                gi.id = static_cast<OrbisNpMatching2RoomGroupId>(src.group_id());
                gi.hasPasswd = src.has_passwd();
                gi.slots = src.slot_count();
                gi.groupMembers = src.num_members();
                if (!first) {
                    first = &gi;
                }
            }
            dst.roomGroup = first;
            dst.roomGroups = static_cast<u64>(r.groups_size());
        }

        if (r.external_search_int_attrs_size() > 0) {
            OrbisNpMatching2IntAttr* first = nullptr;
            for (int a = 0; a < r.external_search_int_attrs_size(); ++a) {
                const auto& src = r.external_search_int_attrs(a);
                auto& ia = p.ext_int_attrs.emplace_back();
                ia = OrbisNpMatching2IntAttr{};
                ia.id = static_cast<OrbisNpMatching2AttributeId>(src.attr_id());
                ia.num = src.attr_value();
                if (!first) {
                    first = &ia;
                }
            }
            dst.externalSearchIntAttr = first;
            dst.externalSearchIntAttrs = static_cast<u64>(r.external_search_int_attrs_size());
        }

        auto build_bin = [&](const auto& src_attrs, OrbisNpMatching2BinAttr*& out_ptr,
                             u64& out_num) {
            if (src_attrs.empty()) {
                return;
            }
            OrbisNpMatching2BinAttr* first = nullptr;
            for (const auto& src : src_attrs) {
                p.bin_buffers.emplace_back(src.data().begin(), src.data().end());
                auto& buf = p.bin_buffers.back();
                auto& ba = p.ext_bin_attrs.emplace_back();
                ba = OrbisNpMatching2BinAttr{};
                ba.id = static_cast<OrbisNpMatching2AttributeId>(src.attr_id());
                ba.data = buf.empty() ? nullptr : buf.data();
                ba.dataSize = buf.size();
                if (!first) {
                    first = &ba;
                }
            }
            out_ptr = first;
            out_num = static_cast<u64>(src_attrs.size());
        };
        build_bin(r.external_search_bin_attrs(), dst.externalSearchBinAttr,
                  dst.externalSearchBinAttrs);
        build_bin(r.external_bin_attrs(), dst.externalBinAttr, dst.externalBinAttrs);
    }

    auto* guest_resp = GuestMemoryPool::Allocate<OrbisNpMatching2GetRoomDataExternalListResponse>();
    guest_resp->roomDataExternal = DeepCopyRoomDataExternalToGuest(p.room_data_external);
    guest_resp->roomDataExternalNum = static_cast<u64>(p.room_data_external.size());

    p.request_data = guest_resp;
    return p.request_data;
}

void* BuildGetRoomDataExternalListPayloadA(ContextObject& ctx, CallbackPayload& p,
                                           const shadnet::GetRoomDataExternalListReply& resp) {
    p.Reset();
    ReserveExternalRoomPayloadStorage(p, resp);

    const int room_count = resp.rooms_size();
    p.room_data_external_a.resize(room_count);
    for (int i = 0; i < room_count; ++i) {
        const auto& r = resp.rooms(i);
        auto& dst = p.room_data_external_a[i];
        dst = OrbisNpMatching2RoomDataExternalA{};
        dst.next = (i + 1 < room_count) ? &p.room_data_external_a[i + 1] : nullptr;
        dst.maxSlot = static_cast<u16>(r.max_slot());
        dst.curMembers = static_cast<u16>(r.cur_members());
        dst.flags = r.flags();
        dst.serverId = static_cast<OrbisNpMatching2ServerId>(r.server_id());
        dst.worldId = static_cast<OrbisNpMatching2WorldId>(r.world_id());
        dst.lobbyId = r.lobby_id();
        dst.roomId = r.room_id();
        dst.passwdSlotMask = r.passwd_slot_mask();
        dst.joinedSlotMask = r.joined_slot_mask();
        dst.publicSlots = static_cast<u16>(r.public_slots());
        dst.privateSlots = static_cast<u16>(r.private_slots());
        dst.openPublicSlots = static_cast<u16>(r.open_public_slots());
        dst.openPrivateSlots = static_cast<u16>(r.open_private_slots());

        if (!r.owner_npid().empty()) {
            SetNpOnlineId(dst.ownerOnlineId, r.owner_npid());
        }
        dst.owner.accountId = static_cast<Libraries::Np::OrbisNpAccountId>(r.owner_account_id());
        dst.owner.platform = static_cast<Libraries::Np::OrbisNpPlatformType>(r.owner_platform());

        if (r.groups_size() > 0) {
            OrbisNpMatching2RoomGroupInfo* first = nullptr;
            for (int g = 0; g < r.groups_size(); ++g) {
                const auto& src = r.groups(g);
                auto& gi = p.ext_room_groups.emplace_back();
                gi = OrbisNpMatching2RoomGroupInfo{};
                gi.id = static_cast<OrbisNpMatching2RoomGroupId>(src.group_id());
                gi.hasPasswd = src.has_passwd();
                gi.slots = src.slot_count();
                gi.groupMembers = src.num_members();
                if (!first) {
                    first = &gi;
                }
            }
            dst.roomGroup = first;
            dst.roomGroups = static_cast<u64>(r.groups_size());
        }

        if (r.external_search_int_attrs_size() > 0) {
            OrbisNpMatching2IntAttr* first = nullptr;
            for (int a = 0; a < r.external_search_int_attrs_size(); ++a) {
                const auto& src = r.external_search_int_attrs(a);
                auto& ia = p.ext_int_attrs.emplace_back();
                ia = OrbisNpMatching2IntAttr{};
                ia.id = static_cast<OrbisNpMatching2AttributeId>(src.attr_id());
                ia.num = src.attr_value();
                if (!first) {
                    first = &ia;
                }
            }
            dst.externalSearchIntAttr = first;
            dst.externalSearchIntAttrs = static_cast<u64>(r.external_search_int_attrs_size());
        }

        auto build_bin = [&](const auto& src_attrs, OrbisNpMatching2BinAttr*& out_ptr,
                             u64& out_num) {
            if (src_attrs.empty()) {
                return;
            }
            OrbisNpMatching2BinAttr* first = nullptr;
            for (const auto& src : src_attrs) {
                p.bin_buffers.emplace_back(src.data().begin(), src.data().end());
                auto& buf = p.bin_buffers.back();
                auto& ba = p.ext_bin_attrs.emplace_back();
                ba = OrbisNpMatching2BinAttr{};
                ba.id = static_cast<OrbisNpMatching2AttributeId>(src.attr_id());
                ba.data = buf.empty() ? nullptr : buf.data();
                ba.dataSize = buf.size();
                if (!first) {
                    first = &ba;
                }
            }
            out_ptr = first;
            out_num = static_cast<u64>(src_attrs.size());
        };
        build_bin(r.external_search_bin_attrs(), dst.externalSearchBinAttr,
                  dst.externalSearchBinAttrs);
        build_bin(r.external_bin_attrs(), dst.externalBinAttr, dst.externalBinAttrs);
    }

    auto* guest_resp = GuestMemoryPool::Allocate<OrbisNpMatching2GetRoomDataExternalListResponseA>();
    guest_resp->roomDataExternal = DeepCopyRoomDataExternalAToGuest(p.room_data_external_a);
    guest_resp->roomDataExternalNum = static_cast<u64>(p.room_data_external_a.size());

    p.request_data = guest_resp;
    return p.request_data;
}

void* BuildGetRoomMemberDataExternalListPayload(
    ContextObject& ctx, CallbackPayload& p,
    const shadnet::GetRoomMemberDataExternalListReply& resp) {
    p.Reset();

    const int member_count = resp.members_size();
    p.member_data_external.resize(member_count);
    for (int i = 0; i < member_count; ++i) {
        const auto& src = resp.members(i);
        auto& dst = p.member_data_external[i];
        dst = OrbisNpMatching2RoomMemberDataExternal{};
        dst.next = (i + 1 < member_count) ? &p.member_data_external[i + 1] : nullptr;
        SetNpId(dst.npId, src.npid());
        dst.joinDate.tick = src.join_date();
        dst.role = static_cast<OrbisNpMatching2Role>(src.role());
    }

    auto* guest_resp =
        GuestMemoryPool::Allocate<OrbisNpMatching2GetRoomMemberDataExternalListResponse>();
    if (!p.member_data_external.empty()) {
        auto* g_mems = GuestMemoryPool::Allocate<OrbisNpMatching2RoomMemberDataExternal>(
            p.member_data_external.size());
        for (size_t i = 0; i < p.member_data_external.size(); ++i) {
            g_mems[i] = p.member_data_external[i];
            g_mems[i].next = (i + 1 < p.member_data_external.size()) ? &g_mems[i + 1] : nullptr;
        }
        guest_resp->roomMemberDataExternal = g_mems;
    } else {
        guest_resp->roomMemberDataExternal = nullptr;
    }
    guest_resp->roomMemberDataExternalNum = static_cast<u64>(p.member_data_external.size());

    p.request_data = guest_resp;
    return p.request_data;
}

void* BuildGetRoomMemberDataExternalListPayloadA(
    ContextObject& ctx, CallbackPayload& p,
    const shadnet::GetRoomMemberDataExternalListReply& resp) {
    p.Reset();

    const int member_count = resp.members_size();
    p.member_data_external_a.resize(member_count);
    for (int i = 0; i < member_count; ++i) {
        const auto& src = resp.members(i);
        auto& dst = p.member_data_external_a[i];
        dst = OrbisNpMatching2RoomMemberDataExternalA{};
        dst.next = (i + 1 < member_count) ? &p.member_data_external_a[i + 1] : nullptr;
        dst.user.accountId = static_cast<Libraries::Np::OrbisNpAccountId>(src.account_id());
        dst.user.platform = static_cast<Libraries::Np::OrbisNpPlatformType>(src.platform());
        SetNpOnlineId(dst.onlineId, src.npid());
        dst.joinDate.tick = src.join_date();
        dst.role = static_cast<OrbisNpMatching2Role>(src.role());
    }

    auto* guest_resp =
        GuestMemoryPool::Allocate<OrbisNpMatching2GetRoomMemberDataExternalListResponseA>();
    if (!p.member_data_external_a.empty()) {
        auto* g_mems = GuestMemoryPool::Allocate<OrbisNpMatching2RoomMemberDataExternalA>(
            p.member_data_external_a.size());
        for (size_t i = 0; i < p.member_data_external_a.size(); ++i) {
            g_mems[i] = p.member_data_external_a[i];
            g_mems[i].next = (i + 1 < p.member_data_external_a.size()) ? &g_mems[i + 1] : nullptr;
        }
        guest_resp->roomMemberDataExternal = g_mems;
    } else {
        guest_resp->roomMemberDataExternal = nullptr;
    }
    guest_resp->roomMemberDataExternalNum = static_cast<u64>(p.member_data_external_a.size());

    p.request_data = guest_resp;
    return p.request_data;
}

void* BuildGetUserInfoListPayload(ContextObject& ctx, CallbackPayload& p,
                                  const shadnet::GetUserInfoListReply& resp) {
    p.Reset();

    size_t total_bin_attrs = 0;
    for (int i = 0; i < resp.users_size(); ++i) {
        total_bin_attrs += static_cast<size_t>(resp.users(i).user_bin_attrs_size());
    }
    p.user_bin_attrs.reserve(total_bin_attrs);
    p.bin_buffers.reserve(total_bin_attrs);

    const int user_count = resp.users_size();
    p.user_info.resize(user_count);
    for (int i = 0; i < user_count; ++i) {
        const auto& u = resp.users(i);
        auto& dst = p.user_info[i];
        dst = OrbisNpMatching2UserInfo{};
        dst.next = (i + 1 < user_count) ? &p.user_info[i + 1] : nullptr;
        SetNpId(dst.npId, u.npid());

        if (u.user_bin_attrs_size() > 0) {
            OrbisNpMatching2BinAttr* first = nullptr;
            for (int a = 0; a < u.user_bin_attrs_size(); ++a) {
                const auto& src = u.user_bin_attrs(a);
                p.bin_buffers.emplace_back(src.data().begin(), src.data().end());
                auto& buf = p.bin_buffers.back();
                auto& ba = p.user_bin_attrs.emplace_back();
                ba = OrbisNpMatching2BinAttr{};
                ba.id = static_cast<OrbisNpMatching2AttributeId>(src.attr_id());
                ba.data = buf.empty() ? nullptr : buf.data();
                ba.dataSize = buf.size();
                if (!first) {
                    first = &ba;
                }
            }
            dst.userBinAttr = first;
            dst.userBinAttrNum = static_cast<u64>(u.user_bin_attrs_size());
        }
    }

    auto* guest_resp = GuestMemoryPool::Allocate<OrbisNpMatching2GetUserInfoListResponse>();
    if (!p.user_info.empty()) {
        auto* g_users = GuestMemoryPool::Allocate<OrbisNpMatching2UserInfo>(p.user_info.size());
        for (size_t i = 0; i < p.user_info.size(); ++i) {
            g_users[i] = p.user_info[i];
            g_users[i].next = (i + 1 < p.user_info.size()) ? &g_users[i + 1] : nullptr;
            if (p.user_info[i].userBinAttr && p.user_info[i].userBinAttrNum > 0) {
                auto* g_bins = GuestMemoryPool::Allocate<OrbisNpMatching2BinAttr>(
                    p.user_info[i].userBinAttrNum);
                for (u64 k = 0; k < p.user_info[i].userBinAttrNum; ++k) {
                    g_bins[k] = p.user_info[i].userBinAttr[k];
                    if (g_bins[k].data && g_bins[k].dataSize > 0) {
                        auto* g_buf = GuestMemoryPool::Allocate<u8>(g_bins[k].dataSize);
                        std::memcpy(g_buf, g_bins[k].data, g_bins[k].dataSize);
                        g_bins[k].data = g_buf;
                    }
                }
                g_users[i].userBinAttr = g_bins;
            }
        }
        guest_resp->userInfo = g_users;
    } else {
        guest_resp->userInfo = nullptr;
    }
    guest_resp->userInfoNum = static_cast<u64>(p.user_info.size());

    p.request_data = guest_resp;
    return p.request_data;
}

void* BuildGetUserInfoListPayloadA(ContextObject& ctx, CallbackPayload& p,
                                   const shadnet::GetUserInfoListReply& resp) {
    p.Reset();

    size_t total_bin_attrs = 0;
    for (int i = 0; i < resp.users_size(); ++i) {
        total_bin_attrs += static_cast<size_t>(resp.users(i).user_bin_attrs_size());
    }
    p.user_bin_attrs.reserve(total_bin_attrs);
    p.bin_buffers.reserve(total_bin_attrs);

    const int user_count = resp.users_size();
    p.user_info_a.resize(user_count);
    for (int i = 0; i < user_count; ++i) {
        const auto& u = resp.users(i);
        auto& dst = p.user_info_a[i];
        dst = OrbisNpMatching2UserInfoA{};
        dst.next = (i + 1 < user_count) ? &p.user_info_a[i + 1] : nullptr;
        SetNpOnlineId(dst.userOnlineId, u.npid());
        dst.user.accountId = static_cast<Libraries::Np::OrbisNpAccountId>(u.account_id());
        dst.user.platform = static_cast<Libraries::Np::OrbisNpPlatformType>(u.platform());

        if (u.user_bin_attrs_size() > 0) {
            OrbisNpMatching2BinAttr* first = nullptr;
            for (int a = 0; a < u.user_bin_attrs_size(); ++a) {
                const auto& src = u.user_bin_attrs(a);
                p.bin_buffers.emplace_back(src.data().begin(), src.data().end());
                auto& buf = p.bin_buffers.back();
                auto& ba = p.user_bin_attrs.emplace_back();
                ba = OrbisNpMatching2BinAttr{};
                ba.id = static_cast<OrbisNpMatching2AttributeId>(src.attr_id());
                ba.data = buf.empty() ? nullptr : buf.data();
                ba.dataSize = buf.size();
                if (!first) {
                    first = &ba;
                }
            }
            dst.userBinAttr = first;
            dst.userBinAttrNum = static_cast<u64>(u.user_bin_attrs_size());
        }
    }

    auto* guest_resp = GuestMemoryPool::Allocate<OrbisNpMatching2GetUserInfoListResponseA>();
    if (!p.user_info_a.empty()) {
        auto* g_users = GuestMemoryPool::Allocate<OrbisNpMatching2UserInfoA>(p.user_info_a.size());
        for (size_t i = 0; i < p.user_info_a.size(); ++i) {
            g_users[i] = p.user_info_a[i];
            g_users[i].next = (i + 1 < p.user_info_a.size()) ? &g_users[i + 1] : nullptr;
            if (p.user_info_a[i].userBinAttr && p.user_info_a[i].userBinAttrNum > 0) {
                auto* g_bins = GuestMemoryPool::Allocate<OrbisNpMatching2BinAttr>(
                    p.user_info_a[i].userBinAttrNum);
                for (u64 k = 0; k < p.user_info_a[i].userBinAttrNum; ++k) {
                    g_bins[k] = p.user_info_a[i].userBinAttr[k];
                    if (g_bins[k].data && g_bins[k].dataSize > 0) {
                        auto* g_buf = GuestMemoryPool::Allocate<u8>(g_bins[k].dataSize);
                        std::memcpy(g_buf, g_bins[k].data, g_bins[k].dataSize);
                        g_bins[k].data = g_buf;
                    }
                }
                g_users[i].userBinAttr = g_bins;
            }
        }
        guest_resp->userInfo = g_users;
    } else {
        guest_resp->userInfo = nullptr;
    }
    guest_resp->userInfoNum = static_cast<u64>(p.user_info_a.size());

    p.request_data = guest_resp;
    return p.request_data;
}

void* BuildGetRoomDataInternalPayload(ContextObject& ctx, CallbackPayload& p,
                                      OrbisNpMatching2RoomId room_id) {
    auto cache = NpHandler::GetInstance().LockMatching2Cache(ctx.ctx_id);
    const auto rc_it = cache->rooms.find(room_id);
    if (rc_it == cache->rooms.end()) {
        return nullptr;
    }
    const RoomCache& rc = rc_it->second;

    p.Reset();

    p.room_groups.clear();
    p.room_groups.reserve(rc.groups.size());
    for (const auto& [gid, g] : rc.groups) {
        p.room_groups.push_back(g);
    }

    p.room_bin_attrs.resize(rc.bin_attrs_internal.size());
    p.bin_buffers.clear();
    p.bin_buffers.reserve(rc.bin_attrs_internal.size());
    for (size_t i = 0; i < rc.bin_attrs_internal.size(); ++i) {
        const auto& src = rc.bin_attrs_internal[i];
        const auto* data = static_cast<const u8*>(src.binAttr.data);
        if (data && src.binAttr.dataSize > 0) {
            p.bin_buffers.emplace_back(data, data + src.binAttr.dataSize);
        } else {
            p.bin_buffers.emplace_back();
        }
        auto& buf = p.bin_buffers.back();
        auto& dst = p.room_bin_attrs[i];
        dst = OrbisNpMatching2RoomBinAttrInternal{};
        dst.lastUpdate = src.lastUpdate;
        dst.binAttr.id = src.binAttr.id;
        dst.binAttr.data = buf.empty() ? nullptr : buf.data();
        dst.binAttr.dataSize = buf.size();
    }

    p.room_data = std::make_unique<OrbisNpMatching2RoomDataInternal>();
    auto& room = *p.room_data;
    room = {};
    room.publicSlots = rc.public_slots;
    room.privateSlots = rc.private_slots;
    room.openPublicSlots = rc.open_public_slots;
    room.openPrivateSlots = rc.open_private_slots;
    room.maxSlot = rc.max_slot;
    room.serverId = rc.server_id;
    room.worldId = rc.world_id;
    room.lobbyId = rc.lobby_id;
    room.roomId = rc.room_id;
    room.passwdSlotMask = rc.passwd_slot_mask;
    room.joinedSlotMask = rc.joined_slot_mask;
    room.flags = rc.flags;
    room.roomGroup = p.room_groups.empty() ? nullptr : p.room_groups.data();
    room.roomGroups = p.room_groups.size();
    room.internalBinAttr = p.room_bin_attrs.empty() ? nullptr : p.room_bin_attrs.data();
    room.internalBinAttrs = p.room_bin_attrs.size();

    p.member_data.clear();
    p.member_data.reserve(rc.members.size());
    for (const auto& [member_id, mc] : rc.members) {
        auto& dst = p.member_data.emplace_back();
        dst = OrbisNpMatching2RoomMemberDataInternal{};
        dst.joinDate = mc.join_date;
        dst.npId = mc.np_id;
        dst.memberId = mc.member_id;
        dst.teamId = mc.team_id;
        dst.natType = mc.nat_type;
        dst.flagAttr = mc.flag_attr;
    }
    for (size_t i = 0; i < p.member_data.size(); ++i) {
        p.member_data[i].next = (i + 1 < p.member_data.size()) ? &p.member_data[i + 1] : nullptr;
    }

    auto* guest_resp = GuestMemoryPool::Allocate<OrbisNpMatching2CreateJoinRoomResponse>();
    auto* guest_room = GuestMemoryPool::Allocate<OrbisNpMatching2RoomDataInternal>();
    *guest_room = *p.room_data;

    if (!p.room_groups.empty()) {
        auto* g_groups = GuestMemoryPool::Allocate<OrbisNpMatching2RoomGroup>(p.room_groups.size());
        std::memcpy(g_groups, p.room_groups.data(), sizeof(OrbisNpMatching2RoomGroup) * p.room_groups.size());
        guest_room->roomGroup = g_groups;
    } else {
        guest_room->roomGroup = nullptr;
    }

    if (!p.room_bin_attrs.empty()) {
        auto* g_attrs = GuestMemoryPool::Allocate<OrbisNpMatching2RoomBinAttrInternal>(p.room_bin_attrs.size());
        for (size_t i = 0; i < p.room_bin_attrs.size(); ++i) {
            g_attrs[i] = p.room_bin_attrs[i];
            if (p.room_bin_attrs[i].binAttr.data && p.room_bin_attrs[i].binAttr.dataSize > 0) {
                void* g_data = GuestMemoryPool::Allocate(p.room_bin_attrs[i].binAttr.dataSize);
                std::memcpy(g_data, p.room_bin_attrs[i].binAttr.data, p.room_bin_attrs[i].binAttr.dataSize);
                g_attrs[i].binAttr.data = static_cast<u8*>(g_data);
            }
        }
        guest_room->internalBinAttr = g_attrs;
    } else {
        guest_room->internalBinAttr = nullptr;
    }

    OrbisNpMatching2RoomMemberDataInternal* guest_members = nullptr;
    if (!p.member_data.empty()) {
        guest_members = GuestMemoryPool::Allocate<OrbisNpMatching2RoomMemberDataInternal>(p.member_data.size());
        for (size_t i = 0; i < p.member_data.size(); ++i) {
            guest_members[i] = p.member_data[i];
            guest_members[i].next = (i + 1 < p.member_data.size()) ? &guest_members[i + 1] : nullptr;
        }
    }

    guest_resp->roomData = guest_room;
    guest_resp->members.members = guest_members;
    guest_resp->members.membersNum = p.member_data.size();
    guest_resp->members.me = nullptr;
    guest_resp->members.owner = nullptr;
    for (size_t i = 0; i < p.member_data.size(); ++i) {
        if (guest_members[i].memberId == ctx.my_member_id) {
            guest_resp->members.me = &guest_members[i];
        }
        if (guest_members[i].flagAttr & ORBIS_NP_MATCHING2_ROOMMEMBER_FLAG_ATTR_OWNER) {
            guest_resp->members.owner = &guest_members[i];
        }
    }
    if (!guest_resp->members.me && !p.member_data.empty()) {
        guest_resp->members.me = &guest_members[0];
    }
    if (!guest_resp->members.owner && !p.member_data.empty()) {
        guest_resp->members.owner = &guest_members[0];
    }

    p.request_data = guest_resp;
    return p.request_data;
}

void* BuildGetRoomMemberDataInternalPayload(
    ContextObject& ctx, CallbackPayload& p,
    const OrbisNpMatching2GetRoomMemberDataInternalRequest& request) {
    auto cache = NpHandler::GetInstance().LockMatching2Cache(ctx.ctx_id);
    const auto room_it = cache->rooms.find(request.roomId);
    if (room_it == cache->rooms.end()) {
        return nullptr;
    }
    const RoomCache& room = room_it->second;
    const auto member_it = room.members.find(request.memberId);
    if (member_it == room.members.end()) {
        return nullptr;
    }
    const MemberCache& member = member_it->second;

    p.Reset();
    if (member.group_id != 0) {
        const auto group_it = room.groups.find(member.group_id);
        if (group_it != room.groups.end()) {
            p.room_groups.push_back(group_it->second);
        }
    }

    std::vector<OrbisNpMatching2AttributeId> ids;
    if (request.attrIdNum == 0) {
        for (const auto& entry : member.bins) {
            ids.push_back(entry.first);
        }
    } else {
        ids.assign(request.attrId, request.attrId + request.attrIdNum);
    }
    p.member_bin_attrs.reserve(ids.size());
    p.bin_buffers.reserve(ids.size());
    for (const OrbisNpMatching2AttributeId id : ids) {
        const auto bin_it = member.bins.find(id);
        auto& dst = p.member_bin_attrs.emplace_back();
        dst = {};
        dst.binAttr.id = id;
        if (bin_it == member.bins.end()) {
            p.bin_buffers.emplace_back(64, u8{0});
            dst.binAttr.data = p.bin_buffers.back().data();
            dst.binAttr.dataSize = 0;
            continue;
        }
        p.bin_buffers.push_back(bin_it->second.data);
        auto& data = p.bin_buffers.back();
        dst.lastUpdate.tick = bin_it->second.update_date;
        dst.binAttr.data = data.empty() ? nullptr : data.data();
        dst.binAttr.dataSize = data.size();
    }

    if (ctx.a_variant) {
        p.member_data_a.resize(1);
        auto& out_member = p.member_data_a.front();
        out_member = {};
        out_member.joinDateTicks.tick = member.join_date;
        out_member.user.accountId = member.account_id;
        out_member.user.platform = member.platform;
        out_member.onlineId = member.np_id.handle;
        out_member.memberId = member.member_id;
        out_member.teamId = member.team_id;
        out_member.natType = member.nat_type;
        out_member.flags = member.flag_attr;
        out_member.roomGroup = p.room_groups.empty() ? nullptr : p.room_groups.data();
        out_member.roomMemberInternalBinAttr =
            p.member_bin_attrs.empty() ? nullptr : p.member_bin_attrs.data();
        out_member.roomMemberInternalBinAttrs = p.member_bin_attrs.size();

        p.room_member_data_internal_response_a =
            std::make_unique<OrbisNpMatching2GetRoomMemberDataInternalResponseA>();
        p.room_member_data_internal_response_a->roomMemberDataInternal = &out_member;
        p.request_data = p.room_member_data_internal_response_a.get();
        return p.request_data;
    }

    p.member_data.resize(1);
    auto& out_member = p.member_data.front();
    out_member = {};
    out_member.joinDate = member.join_date;
    out_member.npId = member.np_id;
    out_member.memberId = member.member_id;
    out_member.teamId = member.team_id;
    out_member.natType = member.nat_type;
    out_member.flagAttr = member.flag_attr;
    out_member.roomGroup = p.room_groups.empty() ? nullptr : p.room_groups.data();
    out_member.roomMemberBinAttrInternal =
        p.member_bin_attrs.empty() ? nullptr : p.member_bin_attrs.data();
    out_member.roomMemberBinAttrInternalNum = p.member_bin_attrs.size();

    p.room_member_data_internal_response =
        std::make_unique<OrbisNpMatching2GetRoomMemberDataInternalResponse>();
    p.room_member_data_internal_response->roomMemberDataInternal = &out_member;
    p.request_data = p.room_member_data_internal_response.get();
    return p.request_data;
}

void* BuildRoomMessagePayload(CallbackPayload& p, bool a_variant, OrbisNpMatching2CastType castType,
                              const std::vector<OrbisNpMatching2RoomMemberId>& dstMembers,
                              const MemberCache* srcMember, const std::vector<u8>& msg) {
    p.Reset();

    auto* g_dst = GuestMemoryPool::Allocate<OrbisNpMatching2RoomMessageDestination>();
    if (castType == ORBIS_NP_MATCHING2_CASTTYPE_UNICAST && !dstMembers.empty()) {
        g_dst->unicastTarget = dstMembers.front();
    } else if (castType == ORBIS_NP_MATCHING2_CASTTYPE_MULTICAST && !dstMembers.empty()) {
        auto* g_mems = GuestMemoryPool::Allocate<OrbisNpMatching2RoomMemberId>(dstMembers.size());
        std::memcpy(g_mems, dstMembers.data(), sizeof(OrbisNpMatching2RoomMemberId) * dstMembers.size());
        g_dst->multicastTarget.memberId = g_mems;
        g_dst->multicastTarget.memberIdNum = dstMembers.size();
    }

    void* msg_ptr = nullptr;
    if (!msg.empty()) {
        msg_ptr = GuestMemoryPool::Allocate(msg.size());
        std::memcpy(msg_ptr, msg.data(), msg.size());
    }

    if (a_variant) {
        auto* g_info = GuestMemoryPool::Allocate<OrbisNpMatching2RoomMessageInfoA>();
        g_info->filtered = false;
        g_info->castType = castType;
        if (srcMember) {
            g_info->srcMember.accountId = srcMember->account_id;
            g_info->srcMember.platform = srcMember->platform;
            g_info->srcMemberOnlineId = srcMember->np_id.handle;
        }
        g_info->dst = g_dst;
        g_info->msg = msg_ptr;
        g_info->msgLen = msg.size();
        p.room_message_callback_data = g_info;
        return p.room_message_callback_data;
    }

    auto* g_src_npid = GuestMemoryPool::Allocate<Libraries::Np::OrbisNpId>();
    if (srcMember) {
        *g_src_npid = srcMember->np_id;
    }

    auto* g_info = GuestMemoryPool::Allocate<OrbisNpMatching2RoomMessageInfo>();
    g_info->filtered = false;
    g_info->castType = castType;
    g_info->dst = g_dst;
    g_info->srcMember = g_src_npid;
    g_info->msg = msg_ptr;
    g_info->msgLen = static_cast<u32>(msg.size());
    p.room_message_callback_data = g_info;
    return p.room_message_callback_data;
}

std::shared_ptr<ContextObject> ContextManager::GetLocked(OrbisNpMatching2ContextId ctx_id) {
    if (ctx_id == 0 || ctx_id > kMaxContexts) {
        return {};
    }
    return m_contexts[ctx_id];
}

s32 ContextManager::CreateContext(const OrbisNpId* owner_np_id, OrbisNpServiceLabel service_label,
                                  OrbisNpMatching2ContextId* out_ctx_id, bool a_variant) {
    if (!out_ctx_id) {
        return ORBIS_NP_MATCHING2_ERROR_INVALID_ARGUMENT;
    }

    std::lock_guard lock(m_mutex);

    OrbisNpMatching2ContextId id = 0;
    // CyberConnect2 maintains an internal table of exactly 4 context slots (0..3).
    // Always assign the lowest available context ID (1..4) so it never overflows 4.
    for (u32 i = 1; i <= 4; ++i) {
        if (!m_contexts[i]) {
            id = static_cast<OrbisNpMatching2ContextId>(i);
            break;
        }
    }
    if (id == 0) {
        // If all 4 slots are occupied, force-reclaim slot 1 to prevent 0x80552C05 exhaustion
        id = 1;
        NpHandler::GetInstance().ResetMatching2Cache(1);
        m_contexts[1].reset();
    }
    m_next_id = static_cast<OrbisNpMatching2ContextId>((id % 4) + 1);

    auto ctx = std::make_shared<ContextObject>();
    NpHandler::GetInstance().ResetMatching2Cache(id);
    ctx->ctx_id = id;
    ctx->a_variant = a_variant;
    ctx->service_label = service_label;
    NpHandler::GetInstance().LockMatching2Cache(id)->Reset();
    if (owner_np_id) {
        ctx->owner_np_id = *owner_np_id;
        ctx->online_id = owner_np_id->handle;
    }
    ctx->context_callback = m_pending_context_callback;
    ctx->context_callback_arg = m_pending_context_callback_arg;
    m_contexts[id] = ctx;

    *out_ctx_id = id;
    LOG_INFO(Lib_NpMatching2, "context{} created: id={} online_id={} serviceLabel={:#x}",
             a_variant ? "A" : "", id, ctx->online_id.data, service_label);
    return ORBIS_OK;
}

std::shared_ptr<ContextObject> ContextManager::Get(OrbisNpMatching2ContextId ctx_id) {
    std::lock_guard lock(m_mutex);
    return GetLocked(ctx_id);
}

bool ContextManager::Destroy(OrbisNpMatching2ContextId ctx_id) {
    std::lock_guard lock(m_mutex);
    auto ctx = GetLocked(ctx_id);
    if (!ctx) {
        return false;
    }
    ctx->stop_pending = false;
    ctx->destroy_pending = false;
    NpHandler::GetInstance().ResetMatching2Cache(ctx_id);
    m_contexts[ctx_id].reset();
    LOG_INFO(Lib_NpMatching2, "context destroyed: id={}", ctx_id);
    return true;
}

void ContextManager::CompleteStop(OrbisNpMatching2ContextId ctx_id,
                                  const std::shared_ptr<ContextObject>& expected_context) {
    std::lock_guard lock(m_mutex);
    auto ctx = GetLocked(ctx_id);
    if (!ctx || ctx != expected_context) {
        return;
    }
    ctx->stop_pending = false;
    if (!ctx->destroy_pending) {
        return;
    }
    NpHandler::GetInstance().ResetMatching2Cache(ctx_id);
    m_contexts[ctx_id].reset();
    LOG_INFO(Lib_NpMatching2, "context destroyed after stop callback: id={}", ctx_id);
}

s32 ContextManager::Start(OrbisNpMatching2ContextId ctx_id) {
    std::lock_guard lock(m_mutex);
    auto ctx = GetLocked(ctx_id);
    if (!ctx) {
        return ORBIS_NP_MATCHING2_ERROR_INVALID_CONTEXT_ID;
    }
    if (ctx->started) {
        return ORBIS_NP_MATCHING2_ERROR_CONTEXT_ALREADY_STARTED;
    }
    ctx->started = true;
    ctx->stop_pending = false;
    ctx->destroy_pending = false;
    LOG_INFO(Lib_NpMatching2, "context started: id={}", ctx_id);
    return ORBIS_OK;
}

s32 ContextManager::Stop(OrbisNpMatching2ContextId ctx_id) {
    std::lock_guard lock(m_mutex);
    auto ctx = GetLocked(ctx_id);
    if (!ctx) {
        return ORBIS_NP_MATCHING2_ERROR_INVALID_CONTEXT_ID;
    }
    if (!ctx->started) {
        return ORBIS_NP_MATCHING2_ERROR_CONTEXT_NOT_STARTED;
    }
    ctx->started = false;
    ctx->stop_pending = true;
    LOG_INFO(Lib_NpMatching2, "context stopped: id={}", ctx_id);
    return ORBIS_OK;
}

void ContextManager::ApplyContextCallback(OrbisNpMatching2ContextCallback callback, void* arg) {
    std::lock_guard lock(m_mutex);
    m_pending_context_callback = callback;
    m_pending_context_callback_arg = arg;
    for (u32 id = 1; id <= kMaxContexts; ++id) {
        if (m_contexts[id]) {
            m_contexts[id]->context_callback = callback;
            m_contexts[id]->context_callback_arg = arg;
        }
    }
}

void ContextManager::Reset() {
    std::lock_guard lock(m_mutex);
    m_contexts = {};
    NpHandler::GetInstance().ResetMatching2Caches();
    m_next_id = 1;
    m_pending_context_callback = nullptr;
    m_pending_context_callback_arg = nullptr;
}

OrbisNpMatching2RequestId AllocRequestId() {
    auto& state = NpHandler::GetInstance().GetMatching2State();
    std::lock_guard lock(state.mutex);
    const OrbisNpMatching2RequestId id = state.next_request_id++;
    if (state.next_request_id == 0) {
        state.next_request_id = 1;
    }
    return id;
}

bool IsInitialized() {
    return NpHandler::GetInstance().GetMatching2State().initialized.load();
}

void SetInitialized(bool initialized) {
    NpHandler::GetInstance().GetMatching2State().initialized.store(initialized);
}

void StoreRequestCallback(const std::shared_ptr<ContextObject>& ctx,
                          const OrbisNpMatching2RequestOptParam* requestOpt) {
    ctx->per_request_callback = nullptr;
    ctx->per_request_callback_arg = nullptr;
    if (requestOpt && requestOpt->callback) {
        ctx->per_request_callback = requestOpt->callback;
        ctx->per_request_callback_arg = requestOpt->arg;
    }
}

RequestCallbackInfo ConsumeRequestCallback(const std::shared_ptr<ContextObject>& ctx) {
    RequestCallbackInfo cb{};
    if (ctx->per_request_callback) {
        cb.callback = ctx->per_request_callback;
        cb.arg = ctx->per_request_callback_arg;
        ctx->per_request_callback = nullptr;
        ctx->per_request_callback_arg = nullptr;
        return cb;
    }

    cb.callback = ctx->default_request_callback;
    cb.arg = ctx->default_request_callback_arg;
    return cb;
}

namespace {

std::string CallbackOnlineId(const Libraries::Np::OrbisNpId& npid) {
    return std::string(npid.handle.data, strnlen(npid.handle.data, ORBIS_NP_ONLINEID_MAX_LENGTH));
}

template <typename T>
void LogCallbackObject(std::string_view label, const T* object) {
    if (!object) {
        return;
    }
    LOG_INFO(Lib_NpMatching2, "Callback payload {}: ptr={} size={:#x} raw={}", label,
             fmt::ptr(object), sizeof(T), HexPreview(object, sizeof(T), sizeof(T)));
}

bool IsCreateJoinRequestEvent(OrbisNpMatching2Event event) {
    return event == ORBIS_NP_MATCHING2_REQUEST_EVENT_CREATE_JOIN_ROOM ||
           event == ORBIS_NP_MATCHING2_REQUEST_EVENT_JOIN_ROOM ||
           event == ORBIS_NP_MATCHING2_REQUEST_EVENT_CREATE_JOIN_ROOM_A ||
           event == ORBIS_NP_MATCHING2_REQUEST_EVENT_JOIN_ROOM_A;
}

bool IsMemberJoinedEvent(OrbisNpMatching2Event event) {
    return event == ORBIS_NP_MATCHING2_ROOM_EVENT_MEMBER_JOINED ||
           event == ORBIS_NP_MATCHING2_ROOM_EVENT_MEMBER_JOINED_A;
}

void LogCreateJoinCallbackPayload(const PendingEvent& ev) {
    if (!IsCreateJoinRequestEvent(ev.req_event) || !ev.payload_owner) {
        return;
    }

    const CallbackPayload& payload = *ev.payload_owner;
    LOG_DEBUG(Lib_NpMatching2,
              "Callback create/join payload begin: ctx={} reqId={} event={:#x} data={} "
              "normal_members={} a_members={}",
              ev.ctx_id, ev.req_id, static_cast<u16>(ev.req_event), fmt::ptr(ev.request_data),
              payload.member_data.size(), payload.member_data_a.size());
    LogCallbackObject("create_join_response", payload.create_join_response.get());
    LogCallbackObject("create_join_response_a", payload.create_join_response_a.get());
    LogCallbackObject("room_data", payload.room_data.get());
    for (size_t i = 0; i < payload.member_data.size(); ++i) {
        const auto& member = payload.member_data[i];
        LOG_DEBUG(Lib_NpMatching2,
                  "Callback payload member[{}]: ptr={} size={:#x} npid='{}' npid_raw={} raw={}", i,
                  fmt::ptr(&member), sizeof(member), CallbackOnlineId(member.npId),
                  HexPreview(&member.npId, sizeof(member.npId), sizeof(member.npId)),
                  HexPreview(&member, sizeof(member), sizeof(member)));
    }
    for (size_t i = 0; i < payload.member_data_a.size(); ++i) {
        const auto& member = payload.member_data_a[i];
        LOG_DEBUG(Lib_NpMatching2, "Callback payload member_a[{}]: ptr={} size={:#x} raw={}", i,
                  fmt::ptr(&member), sizeof(member),
                  HexPreview(&member, sizeof(member), sizeof(member)));
    }
    LOG_DEBUG(Lib_NpMatching2, "Callback create/join payload end: ctx={} reqId={} event={:#x}",
              ev.ctx_id, ev.req_id, static_cast<u16>(ev.req_event));
}

void LogMemberJoinedCallbackPayload(const PendingEvent& ev) {
    if (!IsMemberJoinedEvent(ev.room_event) || !ev.payload_owner) {
        return;
    }

    const CallbackPayload& payload = *ev.payload_owner;
    LOG_DEBUG(Lib_NpMatching2,
              "Callback member-joined payload begin: ctx={} room={} event={:#x} data={}", ev.ctx_id,
              ev.room_id, static_cast<u16>(ev.room_event), fmt::ptr(ev.room_event_data));
    LogCallbackObject("room_member_update", payload.room_member_update.get());
    LogCallbackObject("room_member_update_a", payload.room_member_update_a.get());
    if (payload.event_member) {
        const auto& member = *payload.event_member;
        LOG_DEBUG(Lib_NpMatching2,
                  "Callback payload joined_member: ptr={} size={:#x} npid='{}' npid_raw={} raw={}",
                  fmt::ptr(&member), sizeof(member), CallbackOnlineId(member.npId),
                  HexPreview(&member.npId, sizeof(member.npId), sizeof(member.npId)),
                  HexPreview(&member, sizeof(member), sizeof(member)));
    }
    LogCallbackObject("joined_member_a", payload.event_member_a.get());
    LOG_DEBUG(Lib_NpMatching2, "Callback member-joined payload end: ctx={} room={} event={:#x}",
              ev.ctx_id, ev.room_id, static_cast<u16>(ev.room_event));
}

void FireEvent(const PendingEvent& ev) {
    const auto& ctx = ev.context_owner;
    if (!ctx) {
        LOG_WARNING(Lib_NpMatching2, "type={} dropped: ctx={} not found", static_cast<int>(ev.type),
                    ev.ctx_id);
        return;
    }
    switch (ev.type) {
    case PendingEvent::CONTEXT_CB:
        if (ctx->context_callback) {
            LOG_INFO(Lib_NpMatching2, "callback CONTEXT ctx={} event={:#x} cause={} err={:#x}",
                     ev.ctx_id, static_cast<u16>(ev.ctx_event), static_cast<u8>(ev.ctx_event_cause),
                     ev.error_code);
            ctx->context_callback(ev.ctx_id, ev.ctx_event, ev.ctx_event_cause, ev.error_code,
                                  ctx->context_callback_arg);
        } else {
            LOG_WARNING(Lib_NpMatching2, "callback CONTEXT ctx={} event={:#x} SKIPPED: no callback",
                        ev.ctx_id, static_cast<u16>(ev.ctx_event));
        }
        if (ev.ctx_event == ORBIS_NP_MATCHING2_CONTEXT_EVENT_STOPPED) {
            NpHandler::GetInstance().GetMatching2ContextManager().CompleteStop(ev.ctx_id, ctx);
        }
        break;
    case PendingEvent::REQUEST_CB:
        if (ev.request_cb) {
            LOG_INFO(Lib_NpMatching2,
                     "callback REQUEST ctx={} reqId={} event={:#x} err={:#x} data={}", ev.ctx_id,
                     ev.req_id, static_cast<u16>(ev.req_event), ev.error_code,
                     fmt::ptr(ev.request_data));
            LogCreateJoinCallbackPayload(ev);
            ev.request_cb(ev.ctx_id, ev.req_id, ev.req_event, ev.error_code, ev.request_data,
                          ev.request_cb_arg);
        } else {
            LOG_WARNING(Lib_NpMatching2,
                        "callback REQUEST ctx={} reqId={} event={:#x} SKIPPED: no callback",
                        ev.ctx_id, ev.req_id, static_cast<u16>(ev.req_event));
        }
        break;
    case PendingEvent::SIGNALING_CB:
        if (ctx->signaling_callback) {
            LOG_INFO(Lib_NpMatching2,
                     "callback SIGNALING ctx={} room={} member={} event={:#x} err={:#x}", ev.ctx_id,
                     ev.room_id, ev.member_id, static_cast<u16>(ev.sig_event), ev.error_code);
            ctx->signaling_callback(ev.ctx_id, ev.room_id, ev.member_id, ev.sig_event,
                                    ev.error_code, ctx->signaling_callback_arg);
        } else {
            LOG_WARNING(Lib_NpMatching2,
                        "callback SIGNALING ctx={} room={} event={:#x} SKIPPED: no callback",
                        ev.ctx_id, ev.room_id, static_cast<u16>(ev.sig_event));
        }
        break;
    case PendingEvent::ROOM_EVENT_CB:
        if (ctx->room_event_callback) {
            LOG_INFO(Lib_NpMatching2, "callback ROOM_EVENT ctx={} room={} event={:#x} data={}",
                     ev.ctx_id, ev.room_id, static_cast<u16>(ev.room_event),
                     fmt::ptr(ev.room_event_data));
            LogMemberJoinedCallbackPayload(ev);
            ctx->room_event_callback(ev.ctx_id, ev.room_id, ev.room_event, ev.room_event_data,
                                     ctx->room_event_callback_arg);
        } else {
            LOG_WARNING(Lib_NpMatching2,
                        "callback ROOM_EVENT ctx={} room={} event={:#x} SKIPPED: no callback",
                        ev.ctx_id, ev.room_id, static_cast<u16>(ev.room_event));
        }
        break;
    case PendingEvent::LOBBY_EVENT_CB:
        if (ctx->lobby_event_callback) {
            LOG_INFO(Lib_NpMatching2, "callback LOBBY_EVENT ctx={} lobby={} event={:#x} data={}",
                     ev.ctx_id, ev.lobby_id, static_cast<u16>(ev.lobby_event),
                     fmt::ptr(ev.lobby_event_data));
            ctx->lobby_event_callback(ev.ctx_id, ev.lobby_id, ev.lobby_event, ev.lobby_event_data,
                                      ctx->lobby_event_callback_arg);
        } else {
            LOG_WARNING(Lib_NpMatching2,
                        "callback LOBBY_EVENT ctx={} lobby={} event={:#x} SKIPPED: no callback",
                        ev.ctx_id, ev.lobby_id, static_cast<u16>(ev.lobby_event));
        }
        break;
    case PendingEvent::LOBBY_MESSAGE_CB:
        if (ctx->lobby_message_callback) {
            LOG_INFO(Lib_NpMatching2, "callback LOBBY_MESSAGE ctx={} lobby={} src={} event={:#x}",
                     ev.ctx_id, ev.lobby_id, ev.src_member_id, static_cast<u16>(ev.msg_event));
            ctx->lobby_message_callback(ev.ctx_id, ev.lobby_id, ev.src_member_id, ev.msg_event,
                                        ev.message_data, ctx->lobby_message_callback_arg);
        } else {
            LOG_WARNING(Lib_NpMatching2,
                        "callback LOBBY_MESSAGE ctx={} lobby={} SKIPPED: no callback", ev.ctx_id,
                        ev.lobby_id);
        }
        break;
    case PendingEvent::ROOM_MESSAGE_CB:
        if (ctx->room_message_callback) {
            LOG_INFO(Lib_NpMatching2,
                     "callback ROOM_MESSAGE ctx={} room={} src={} event={:#x} cb={} data={} "
                     "userdata={} aVariant={}",
                     ev.ctx_id, ev.room_id, ev.src_member_id, static_cast<u16>(ev.msg_event),
                     fmt::ptr(ctx->room_message_callback), fmt::ptr(ev.message_data),
                     fmt::ptr(ctx->room_message_callback_arg), ctx->a_variant);
            if (ctx->a_variant && ev.message_data) {
                const auto* info =
                    static_cast<const OrbisNpMatching2RoomMessageInfoA*>(ev.message_data);
                LOG_DEBUG(Lib_NpMatching2,
                          "callback ROOM_MESSAGE_A data: filtered={} cast={} dst={} srcMember={} "
                          "msg={} msgLen={}",
                          info->filtered, info->castType, fmt::ptr(info->dst),
                          fmt::ptr(&info->srcMember), fmt::ptr(info->msg), info->msgLen);
            } else if (ev.message_data) {
                const auto* info =
                    static_cast<const OrbisNpMatching2RoomMessageInfo*>(ev.message_data);
                LOG_DEBUG(Lib_NpMatching2,
                          "callback ROOM_MESSAGE data: filtered={} cast={} dst={} srcNpId={} "
                          "msg={} msgLen={}",
                          info->filtered, info->castType, fmt::ptr(info->dst),
                          fmt::ptr(info->srcMember), fmt::ptr(info->msg), info->msgLen);
            }
            ctx->room_message_callback(ev.ctx_id, ev.room_id, ev.src_member_id, ev.msg_event,
                                       ev.message_data, ctx->room_message_callback_arg);
        } else {
            LOG_WARNING(Lib_NpMatching2,
                        "callback ROOM_MESSAGE ctx={} room={} SKIPPED: no callback", ev.ctx_id,
                        ev.room_id);
        }
        break;
    }
}

} // namespace

static std::recursive_mutex s_fire_serial_mutex;

static void FireEventSerialized(const PendingEvent& ev) {
    std::lock_guard fire_lock(s_fire_serial_mutex);
    FireEvent(ev);
}

static void InstallSteamMatching2Hooks() {
    auto findActiveCtx = []() -> std::shared_ptr<ContextObject> {
        auto& mgr = NpHandler::GetInstance().GetMatching2ContextManager();
        for (u32 id = 1; id <= 4; ++id) {
            if (auto c = mgr.Get(static_cast<OrbisNpMatching2ContextId>(id))) {
                if (c->started) return c;
            }
        }
        return nullptr;
    };

    Libraries::Network::SteamworksHLE::Instance().SetMatching2Hooks(
        // onMemberJoined
        [findActiveCtx](uint64_t roomId, const Libraries::Network::SteamRoomMember& mem) {
            auto ctx = findActiveCtx();
            if (!ctx) return;

            {
                auto cache = NpHandler::GetInstance().LockMatching2Cache(ctx->ctx_id);
                auto& rc = cache->rooms[roomId];
                auto& mc = rc.members[mem.member_id];
                mc.member_id = mem.member_id;
                mc.account_id = mem.steam_id;
                mc.platform = Libraries::Np::OrbisNpPlatformType::PS4;
                SetNpId(mc.np_id, mem.online_id);
                mc.team_id = mem.team_id;
                mc.nat_type = 1;
                mc.flag_attr = mem.flags;
                mc.join_date = mem.join_date;
                mc.addr = mem.virtual_ip_nbo;
                mc.port = Libraries::Net::sceNetHtons(3658);

                const u16 curMembers = static_cast<u16>(rc.members.size());
                rc.open_public_slots =
                    rc.public_slots > curMembers ? static_cast<u16>(rc.public_slots - curMembers) : 0;
                u64 joinedMask = 0;
                for (const auto& [mid, _] : rc.members) {
                    if (mid >= 1 && mid <= 64) {
                        joinedMask |= (1ULL << (mid - 1));
                    }
                }
                rc.joined_slot_mask = joinedMask;

                auto& pi = cache->peers[mem.member_id];
                pi.member_id = mem.member_id;
                pi.status = 2; // Active over SDR
                pi.addr = mem.virtual_ip_nbo;
                pi.port = Libraries::Net::sceNetHtons(3658);
                SetNpOnlineId(pi.online_id, mem.online_id);
                pi.ping_us = Libraries::Network::SteamworksHLE::Instance().GetPeerPingUs(mem.steam_id);
            }

            // Build MemberJoined event strictly in PS4 Guest Memory
            PendingEvent ev{};
            ev.type = PendingEvent::ROOM_EVENT_CB;
            ev.ctx_id = ctx->ctx_id;
            ev.context_owner = ctx;
            ev.fire_at = std::chrono::steady_clock::now();
            ev.room_id = roomId;

            if (ctx->a_variant) {
                auto* g_mem = GuestMemoryPool::Allocate<OrbisNpMatching2RoomMemberDataInternalA>();
                g_mem->joinDateTicks.tick = mem.join_date;
                g_mem->user.accountId = mem.steam_id;
                g_mem->user.platform = Libraries::Np::OrbisNpPlatformType::PS4;
                SetNpOnlineId(g_mem->onlineId, mem.online_id);
                g_mem->memberId = mem.member_id;
                g_mem->teamId = mem.team_id;
                g_mem->natType = 1;
                g_mem->flags = mem.flags;

                auto* g_upd = GuestMemoryPool::Allocate<OrbisNpMatching2RoomMemberUpdateA>();
                g_upd->roomMemberDataInternal = g_mem;
                ev.room_event = ORBIS_NP_MATCHING2_ROOM_EVENT_MEMBER_JOINED_A;
                ev.room_event_data = g_upd;
            } else {
                auto* g_mem = GuestMemoryPool::Allocate<OrbisNpMatching2RoomMemberDataInternal>();
                g_mem->joinDate = mem.join_date;
                SetNpId(g_mem->npId, mem.online_id);
                g_mem->memberId = mem.member_id;
                g_mem->teamId = mem.team_id;
                g_mem->natType = 1;
                g_mem->flagAttr = mem.flags;

                auto* g_upd = GuestMemoryPool::Allocate<OrbisNpMatching2RoomMemberUpdate>();
                g_upd->roomMemberDataInternal = g_mem;
                ev.room_event = ORBIS_NP_MATCHING2_ROOM_EVENT_MEMBER_JOINED;
                ev.room_event_data = g_upd;
            }
            ScheduleEvent(std::move(ev));

            // Immediately fire Signaling ESTABLISHED (CONNECTED) so EoH starts P2P match sync!
            PendingEvent sigEv{};
            sigEv.type = PendingEvent::SIGNALING_CB;
            sigEv.ctx_id = ctx->ctx_id;
            sigEv.context_owner = ctx;
            sigEv.fire_at = std::chrono::steady_clock::now();
            sigEv.room_id = roomId;
            sigEv.member_id = mem.member_id;
            sigEv.sig_event = ORBIS_NP_MATCHING2_SIGNALING_EVENT_ESTABLISHED;
            sigEv.error_code = ORBIS_OK;
            ScheduleEvent(std::move(sigEv));
        },
        // onMemberLeft
        [findActiveCtx](uint64_t roomId, const Libraries::Network::SteamRoomMember& mem) {
            auto ctx = findActiveCtx();
            if (!ctx) return;

            {
                auto cache = NpHandler::GetInstance().LockMatching2Cache(ctx->ctx_id);
                if (auto it = cache->rooms.find(roomId); it != cache->rooms.end()) {
                    it->second.members.erase(mem.member_id);
                    const u16 curMembers = static_cast<u16>(it->second.members.size());
                    it->second.open_public_slots =
                        it->second.public_slots > curMembers
                            ? static_cast<u16>(it->second.public_slots - curMembers)
                            : 0;
                    u64 joinedMask = 0;
                    for (const auto& [mid, _] : it->second.members) {
                        if (mid >= 1 && mid <= 64) {
                            joinedMask |= (1ULL << (mid - 1));
                        }
                    }
                    it->second.joined_slot_mask = joinedMask;
                }
                cache->peers.erase(mem.member_id);
            }

            PendingEvent ev{};
            ev.type = PendingEvent::ROOM_EVENT_CB;
            ev.ctx_id = ctx->ctx_id;
            ev.context_owner = ctx;
            ev.fire_at = std::chrono::steady_clock::now();
            ev.room_id = roomId;
            if (ctx->a_variant) {
                auto* g_mem = GuestMemoryPool::Allocate<OrbisNpMatching2RoomMemberDataInternalA>();
                g_mem->memberId = mem.member_id;
                g_mem->user.accountId = mem.steam_id;
                g_mem->user.platform = Libraries::Np::OrbisNpPlatformType::PS4;
                SetNpOnlineId(g_mem->onlineId, mem.online_id);
                auto* g_upd = GuestMemoryPool::Allocate<OrbisNpMatching2RoomMemberUpdateA>();
                g_upd->roomMemberDataInternal = g_mem;
                ev.room_event = ORBIS_NP_MATCHING2_ROOM_EVENT_MEMBER_LEFT_A;
                ev.room_event_data = g_upd;
            } else {
                auto* g_mem = GuestMemoryPool::Allocate<OrbisNpMatching2RoomMemberDataInternal>();
                g_mem->memberId = mem.member_id;
                SetNpId(g_mem->npId, mem.online_id);
                auto* g_upd = GuestMemoryPool::Allocate<OrbisNpMatching2RoomMemberUpdate>();
                g_upd->roomMemberDataInternal = g_mem;
                ev.room_event = ORBIS_NP_MATCHING2_ROOM_EVENT_MEMBER_LEFT;
                ev.room_event_data = g_upd;
            }
            ScheduleEvent(std::move(ev));

            PendingEvent sigEv{};
            sigEv.type = PendingEvent::SIGNALING_CB;
            sigEv.ctx_id = ctx->ctx_id;
            sigEv.context_owner = ctx;
            sigEv.fire_at = std::chrono::steady_clock::now();
            sigEv.room_id = roomId;
            sigEv.member_id = mem.member_id;
            sigEv.sig_event = ORBIS_NP_MATCHING2_SIGNALING_EVENT_DEAD;
            sigEv.error_code = ORBIS_NP_MATCHING2_SIGNALING_ERROR_TERMINATED_BY_PEER;
            ScheduleEvent(std::move(sigEv));
        },
        // onRoomMessage
        [findActiveCtx](uint64_t roomId, uint16_t srcMemberId, const std::string& srcOnlineId,
                        uint64_t srcSteamId, uint16_t castType, const std::vector<uint8_t>& msg) {
            auto ctx = findActiveCtx();
            if (!ctx) return;

            MemberCache src{};
            src.member_id = srcMemberId;
            src.account_id = srcSteamId;
            src.platform = Libraries::Np::OrbisNpPlatformType::PS4;
            SetNpId(src.np_id, srcOnlineId);

            auto payload_owner = std::make_shared<CallbackPayload>();
            void* data = BuildRoomMessagePayload(*payload_owner, ctx->a_variant,
                                                 static_cast<OrbisNpMatching2CastType>(castType), {},
                                                 &src, msg);
            PendingEvent ev{};
            ev.type = PendingEvent::ROOM_MESSAGE_CB;
            ev.ctx_id = ctx->ctx_id;
            ev.context_owner = ctx;
            ev.fire_at = std::chrono::steady_clock::now();
            ev.room_id = roomId;
            ev.src_member_id = srcMemberId;
            ev.msg_event = ctx->a_variant ? ORBIS_NP_MATCHING2_ROOM_MSG_EVENT_MESSAGE_A
                                          : ORBIS_NP_MATCHING2_ROOM_MSG_EVENT_MESSAGE;
            ev.message_data = data;
            ev.payload_owner = std::move(payload_owner);
            ScheduleEvent(std::move(ev));
        },
        // onInviteAccepted
        [](uint64_t lobbyId, const std::string& sessionId, const std::string& inviterOnlineId,
           uint64_t inviterSteamId) {
            const std::string myId = Libraries::Network::SteamworksHLE::Instance().GetMyPersonaName();
            const std::string resolvedSessionId =
                sessionId.empty() ? std::to_string(lobbyId) : sessionId;
            LOG_INFO(Lib_NpMatching2,
                     "[PC-P2P Invite] Posting SessionInvitation lobby={} session='{}' from='{}'",
                     lobbyId, resolvedSessionId, inviterOnlineId);
            NpHandler::GetInstance().PostSessionInvitationEvent(
                1000, resolvedSessionId, "1", myId, inviterOnlineId,
                static_cast<OrbisNpAccountId>(inviterSteamId));
        },
        // onOwnerChanged (host migration or explicit GrantRoomOwner)
        [findActiveCtx](uint64_t roomId, uint64_t prevOwnerSid, uint64_t newOwnerSid,
                        uint16_t newOwnerMemberId) {
            auto ctx = findActiveCtx();
            if (!ctx) return;

            const uint64_t mySid = Libraries::Network::SteamworksHLE::Instance().GetMySteamId();
            u16 prevOwnerMid = 0;
            {
                auto cache = NpHandler::GetInstance().LockMatching2Cache(ctx->ctx_id);
                if (auto it = cache->rooms.find(roomId); it != cache->rooms.end()) {
                    auto& rc = it->second;
                    for (auto& [mid, mc] : rc.members) {
                        if ((mc.flag_attr & 0x1u) != 0 || mc.account_id == prevOwnerSid) {
                            prevOwnerMid = mid;
                        }
                        const bool isNewOwner = (mid == newOwnerMemberId) ||
                                                (newOwnerSid != 0 && mc.account_id == newOwnerSid);
                        mc.flag_attr = isNewOwner ? (mc.flag_attr | 0x1u) : (mc.flag_attr & ~0x1u);
                    }
                    rc.owner = (newOwnerSid != 0 && newOwnerSid == mySid);
                    if (newOwnerMemberId != 0) {
                        rc.signaling_main_member = newOwnerMemberId;
                    }
                }
            }

            auto* g_owner = GuestMemoryPool::Allocate<OrbisNpMatching2RoomOwnerUpdateInfo>();
            g_owner->prevOwner = prevOwnerMid;
            g_owner->newOwner = newOwnerMemberId;
            g_owner->eventCause = ORBIS_NP_MATCHING2_EVENT_CAUSE_GRANT_OWNER_ACTION;

            PendingEvent ev{};
            ev.type = PendingEvent::ROOM_EVENT_CB;
            ev.ctx_id = ctx->ctx_id;
            ev.context_owner = ctx;
            ev.fire_at = std::chrono::steady_clock::now();
            ev.room_id = roomId;
            ev.room_event = ORBIS_NP_MATCHING2_ROOM_EVENT_ROOM_OWNER_CHANGED;
            ev.room_event_data = g_owner;
            ScheduleEvent(std::move(ev));
        },
        // onSelfKicked (authorized host kicked local player)
        [findActiveCtx](uint64_t roomId) {
            auto ctx = findActiveCtx();
            if (!ctx) return;

            {
                auto cache = NpHandler::GetInstance().LockMatching2Cache(ctx->ctx_id);
                cache->rooms.erase(roomId);
                cache->peers.clear();
            }
            if (ctx->room_id == roomId) {
                ctx->room_id = 0;
            }

            auto* g_upd = GuestMemoryPool::Allocate<OrbisNpMatching2RoomUpdate>();
            g_upd->eventCause = ORBIS_NP_MATCHING2_EVENT_CAUSE_KICKOUT_ACTION;
            g_upd->errorCode = ORBIS_OK;

            PendingEvent ev{};
            ev.type = PendingEvent::ROOM_EVENT_CB;
            ev.ctx_id = ctx->ctx_id;
            ev.context_owner = ctx;
            ev.fire_at = std::chrono::steady_clock::now();
            ev.room_id = roomId;
            ev.room_event = ORBIS_NP_MATCHING2_ROOM_EVENT_KICKEDOUT;
            ev.room_event_data = g_upd;
            ScheduleEvent(std::move(ev));
        });
}

PS4_SYSV_ABI void* EventDispatcherThreadMain(void*) {
    Common::SetCurrentThreadName("Matching2:Dispatch");
    auto& state = NpHandler::GetInstance().GetMatching2State();
    std::unique_lock lock(state.queue_mutex);
    while (state.dispatch_running.load()) {
        const auto now = std::chrono::steady_clock::now();

        std::vector<PendingEvent> ready;
        auto nearest = std::chrono::steady_clock::time_point::max();
        for (auto it = state.pending_events.begin(); it != state.pending_events.end();) {
            if (it->fire_at <= now) {
                ready.push_back(std::move(*it));
                it = state.pending_events.erase(it);
            } else {
                nearest = std::min(nearest, it->fire_at);
                ++it;
            }
        }

        if (!ready.empty()) {
            lock.unlock();
            for (const PendingEvent& ev : ready) {
                FireEventSerialized(ev);
            }
            lock.lock();
            continue;
        }

        if (nearest == std::chrono::steady_clock::time_point::max()) {
            state.queue_cv.wait(lock);
        } else {
            state.queue_cv.wait_until(lock, nearest);
        }
    }
    return nullptr;
}

void DrainMatching2Events() {
    auto& state = NpHandler::GetInstance().GetMatching2State();
    std::vector<PendingEvent> ready;
    {
        std::unique_lock lock(state.queue_mutex);
        if (!state.dispatch_running.load() || state.pending_events.empty()) {
            return;
        }
        const auto now = std::chrono::steady_clock::now();
        for (auto it = state.pending_events.begin(); it != state.pending_events.end();) {
            if (it->fire_at <= now) {
                ready.push_back(std::move(*it));
                it = state.pending_events.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (const PendingEvent& ev : ready) {
        FireEventSerialized(ev);
    }
}

void InitEventDispatcher() {
    auto& state = NpHandler::GetInstance().GetMatching2State();
    if (state.dispatch_running.exchange(true)) {
        return;
    }
    InstallSteamMatching2Hooks();
    Libraries::Np::NpManager::RegisterNpCallback("np_matching2", DrainMatching2Events);
    const s32 rc = NpCommon::sceNpCreateThread(
        &state.dispatch_thread, EventDispatcherThreadMain, nullptr,
        Libraries::Kernel::ORBIS_KERNEL_PRIO_FIFO_DEFAULT,
        ORBIS_NP_MATCHING2_THREAD_STACK_SIZE_DEFAULT, 0, "SceNpMatching2Ex");
    if (rc < 0) {
        LOG_ERROR(Lib_NpMatching2, "failed to create event dispatcher thread: {:#x}", rc);
        state.dispatch_running.store(false);
        state.dispatch_thread = nullptr;
        return;
    }
    LOG_INFO(Lib_NpMatching2, "event dispatcher thread created");
}

void TermEventDispatcher() {
    auto& state = NpHandler::GetInstance().GetMatching2State();
    if (!state.dispatch_running.exchange(false)) {
        return;
    }
    Libraries::Network::SteamworksHLE::Instance().SetMatching2Hooks(nullptr, nullptr, nullptr, nullptr);
    Libraries::Np::NpManager::DeregisterNpCallback("np_matching2");
    state.queue_cv.notify_all();
    if (state.dispatch_thread) {
        NpCommon::sceNpJoinThread(state.dispatch_thread, nullptr);
        state.dispatch_thread = nullptr;
    }
    std::lock_guard lock(state.queue_mutex);
    state.pending_events.clear();
}

void ScheduleEvent(PendingEvent ev) {
    if (!ev.context_owner) {
        LOG_WARNING(Lib_NpMatching2, "type={} dropped: ctx={} not found", static_cast<int>(ev.type),
                    ev.ctx_id);
        return;
    }
    auto& state = NpHandler::GetInstance().GetMatching2State();
    {
        std::lock_guard lock(state.queue_mutex);
        state.pending_events.push_back(std::move(ev));
    }
    state.queue_cv.notify_all();
}

} // namespace Libraries::Np::NpMatching2

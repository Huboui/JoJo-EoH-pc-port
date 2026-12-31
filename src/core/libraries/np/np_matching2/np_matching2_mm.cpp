// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#include <fmt/format.h>

#include "common/logging/log.h"
#include "core/libraries/net/net.h"
#include "core/libraries/net/net_p2p.h"
#include "core/libraries/net/net_upnp.h"
#include "core/libraries/np/np_error.h"
#include "core/libraries/np/np_handler/np_handler.h"
#include "core/libraries/np/np_matching2/np_matching2_internal.h"
#include "core/libraries/network/steamworks_hle.h"
#include "core/libraries/np/np_matching2/np_matching2_mm.h"
#include "core/libraries/np/np_matching2/np_matching2_signaling.h"
#include "core/libraries/np/np_signaling/np_signaling_transport.h"
#include "core/libraries/np/signaling_handler.h"
#include "shadnet.pb.h"
#include "shadnet/client.h"

namespace Libraries::Np::NpMatching2 {

namespace {

struct PendingRequest {
    OrbisNpMatching2ContextId ctx_id = 0;
    OrbisNpMatching2RequestId req_id = 0;
    OrbisNpMatching2Event req_event{};
    bool a_variant = false;
    OrbisNpMatching2RequestCallback request_cb = nullptr;
    void* request_cb_arg = nullptr;
};

struct MmClientState {
    std::shared_ptr<ShadNet::ShadNetClient> client;
    std::mutex mutex;
    u32 server_addr = 0;
    u16 server_udp_port = 0;
    bool matching2_enabled = false;

    std::mutex pending_mutex;
    std::map<u64, PendingRequest> pending;

    std::mutex sig_mutex;
    std::condition_variable sig_cv;
    std::map<u64, std::pair<ShadNet::ErrorType, std::vector<u8>>> sig_replies;
};

MmClientState g_mm;

u32 IpStringToAddr(std::string_view ip) {
    u32 a, b, c, d;
    if (std::sscanf(std::string(ip).c_str(), "%u.%u.%u.%u", &a, &b, &c, &d) != 4) {
        return 0;
    }
    return a | (b << 8) | (c << 16) | (d << 24);
}

bool IsMatching2BackendDisabled() {
    std::lock_guard lock(g_mm.mutex);
    return !g_mm.matching2_enabled;
}

bool IsContextLifecycleEvent(OrbisNpMatching2Event event) {
    return event == ORBIS_NP_MATCHING2_CONTEXT_EVENT_STARTED ||
           event == ORBIS_NP_MATCHING2_CONTEXT_EVENT_STOPPED;
}

template <typename T>
std::vector<u8> MakeProtoPayload(const T& msg) {
    std::string bytes;
    (void)msg.SerializeToString(&bytes);
    const u32 len = static_cast<u32>(bytes.size());
    std::vector<u8> out;
    out.reserve(4 + bytes.size());
    out.push_back(static_cast<u8>(len));
    out.push_back(static_cast<u8>(len >> 8));
    out.push_back(static_cast<u8>(len >> 16));
    out.push_back(static_cast<u8>(len >> 24));
    out.insert(out.end(), bytes.begin(), bytes.end());
    return out;
}

std::string OnlineIdToString(const Libraries::Np::OrbisNpOnlineId& online_id) {
    char buf[ORBIS_NP_ONLINEID_MAX_LENGTH + 1]{};
    std::memcpy(buf, online_id.data, ORBIS_NP_ONLINEID_MAX_LENGTH);
    return std::string(buf);
}

std::string HexPreview(const void* data, u32 size, u32 max_bytes = 96) {
    if (!data || size == 0) {
        return {};
    }

    const auto* bytes = static_cast<const u8*>(data);
    const u32 count = std::min(size, max_bytes);
    std::string out;
    out.reserve(count * 3 + 16);
    char byte_text[4]{};
    for (u32 i = 0; i < count; ++i) {
        std::snprintf(byte_text, sizeof(byte_text), "%02x", bytes[i]);
        if (!out.empty()) {
            out.push_back(' ');
        }
        out += byte_text;
    }
    if (count < size) {
        out += " ...";
    }
    return out;
}

void LogBinAttr(std::string_view prefix, u64 index, const OrbisNpMatching2BinAttr& attr) {
    LOG_INFO(Lib_NpMatching2, "{}[{}]: id={:#x} size={} data={}", prefix, index, attr.id,
             attr.dataSize, HexPreview(attr.data, attr.dataSize));
}

void LogIntAttr(std::string_view prefix, u64 index, const OrbisNpMatching2IntAttr& attr) {
    LOG_INFO(Lib_NpMatching2, "{}[{}]: id={:#x} value={}", prefix, index, attr.id, attr.num);
}

void AppendBinAttr(shadnet::MatchingBinAttr* dst, const OrbisNpMatching2BinAttr& src) {
    dst->set_attr_id(src.id);
    if (src.data && src.dataSize > 0) {
        dst->set_data(src.data, src.dataSize);
    }
}

void AppendCreateRoomBinAttrById(shadnet::CreateRoomRequest& req,
                                 const OrbisNpMatching2BinAttr& src, std::string_view source) {
    switch (src.id) {
    case ORBIS_NP_MATCHING2_ROOM_BIN_ATTR_INTERNAL_1_ID:
    case ORBIS_NP_MATCHING2_ROOM_BIN_ATTR_INTERNAL_2_ID:
        AppendBinAttr(req.add_internal_bin_attrs(), src);
        LOG_INFO(Lib_NpMatching2,
                 "CreateJoinRoom: routed bin attr id={:#x} from {} to internal size={}", src.id,
                 source, src.dataSize);
        break;
    case ORBIS_NP_MATCHING2_ROOM_BIN_ATTR_EXTERNAL_1_ID:
    case ORBIS_NP_MATCHING2_ROOM_BIN_ATTR_EXTERNAL_2_ID:
        AppendBinAttr(req.add_external_bin_attrs(), src);
        LOG_INFO(Lib_NpMatching2,
                 "CreateJoinRoom: routed bin attr id={:#x} from {} to external size={}", src.id,
                 source, src.dataSize);
        break;
    case ORBIS_NP_MATCHING2_ROOM_SEARCHABLE_BIN_ATTR_EXTERNAL_1_ID:
        AppendBinAttr(req.add_external_search_bin_attrs(), src);
        LOG_INFO(Lib_NpMatching2,
                 "CreateJoinRoom: routed bin attr id={:#x} from {} to search external size={}",
                 src.id, source, src.dataSize);
        break;
    default:
        LOG_WARNING(Lib_NpMatching2, "CreateJoinRoom: unexpected bin attr id={:#x} from {} size={}",
                    src.id, source, src.dataSize);
        break;
    }
}

void AppendIntAttr(shadnet::MatchingIntAttr* dst, const OrbisNpMatching2IntAttr& src) {
    dst->set_attr_id(src.id);
    dst->set_attr_value(src.num);
}

void AppendRoomGroupConfig(shadnet::MatchingRoomGroupConfig* dst,
                           const OrbisNpMatching2RoomGroupConfig& src) {
    dst->set_slot_count(src.slots);
    dst->set_has_label(src.hasLabel);
    dst->set_has_passwd(src.hasPassword);
    if (src.hasLabel) {
        dst->set_label(src.label.data, sizeof(src.label.data));
    }
}

void AppendCreateJoinRoomCommon(shadnet::CreateRoomRequest& req, const void* room_passwd,
                                const OrbisNpMatching2RoomPasswordSlotMask* passwd_slot_mask,
                                const void* group_config, u64 group_configs,
                                const void* join_group_label) {
    if (room_passwd) {
        const auto* password = static_cast<const OrbisNpMatching2SessionPassword*>(room_passwd);
        req.set_room_password(password->data, sizeof(password->data));
    }
    if (passwd_slot_mask) {
        req.set_has_passwd_slot_mask(true);
        req.set_passwd_slot_mask(*passwd_slot_mask);
    }
    if (group_config) {
        const auto* groups = static_cast<const OrbisNpMatching2RoomGroupConfig*>(group_config);
        for (u64 i = 0; i < group_configs; ++i) {
            AppendRoomGroupConfig(req.add_group_configs(), groups[i]);
        }
    }
    if (join_group_label) {
        const auto* label = static_cast<const OrbisNpMatching2GroupLabel*>(join_group_label);
        req.set_join_group_label(label->data, sizeof(label->data));
    }
}

std::string ExtractProtoBytes(const std::vector<u8>& payload, size_t offset = 0) {
    if (payload.size() < offset + 4) {
        return {};
    }
    const u32 len = static_cast<u32>(payload[offset]) |
                    (static_cast<u32>(payload[offset + 1]) << 8) |
                    (static_cast<u32>(payload[offset + 2]) << 16) |
                    (static_cast<u32>(payload[offset + 3]) << 24);
    if (payload.size() < offset + 4 + len) {
        return {};
    }
    return std::string(reinterpret_cast<const char*>(payload.data() + offset + 4), len);
}

template <typename T>
bool ParseProtoPayload(const std::vector<u8>& payload, T& out) {
    if (payload.size() < 4) {
        return !payload.empty() &&
               out.ParseFromArray(payload.data(), static_cast<int>(payload.size()));
    }
    const u32 len = static_cast<u32>(payload[0]) | (static_cast<u32>(payload[1]) << 8) |
                    (static_cast<u32>(payload[2]) << 16) | (static_cast<u32>(payload[3]) << 24);
    if (payload.size() == static_cast<size_t>(4) + len) {
        return len == 0 || out.ParseFromArray(payload.data() + 4, static_cast<int>(len));
    }
    return out.ParseFromArray(payload.data(), static_cast<int>(payload.size()));
}

void DispatchRequestComplete(const PendingRequest& pr, ShadNet::ErrorType error,
                             const std::vector<u8>& body) {
    auto ctx = NpHandler::GetInstance().GetMatching2ContextManager().Get(pr.ctx_id);
    if (!ctx) {
        return;
    }

    const s32 error_code = (error == ShadNet::ErrorType::NoError) ? 0 : static_cast<s32>(error);

    if (pr.req_event == ORBIS_NP_MATCHING2_CONTEXT_EVENT_STARTED ||
        pr.req_event == ORBIS_NP_MATCHING2_CONTEXT_EVENT_STOPPED) {
        PendingEvent ev{};
        ev.type = PendingEvent::CONTEXT_CB;
        ev.ctx_id = pr.ctx_id;
        ev.context_owner = ctx;
        ev.fire_at = std::chrono::steady_clock::now();
        ev.ctx_event = pr.req_event;
        ev.ctx_event_cause = ORBIS_NP_MATCHING2_EVENT_CAUSE_CONTEXT_ACTION;
        ev.error_code = error_code;
        ScheduleEvent(std::move(ev));
        return;
    }

    void* request_data = nullptr;
    std::shared_ptr<CallbackPayload> request_payload_owner;

    if (error_code == 0) {
        request_payload_owner = std::make_shared<CallbackPayload>();
        auto& payload = *request_payload_owner;
        const std::string proto = ExtractProtoBytes(body);
        if (pr.req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_CREATE_JOIN_ROOM ||
            pr.req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_CREATE_JOIN_ROOM_A) {
            shadnet::CreateRoomReply reply;
            if (reply.ParseFromString(proto) && reply.has_details()) {
                request_data = pr.a_variant
                                   ? BuildCreateJoinRoomPayloadA(*ctx, payload, reply.details())
                                   : BuildCreateJoinRoomPayload(*ctx, payload, reply.details());
            }
        } else if (pr.req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_JOIN_ROOM ||
                   pr.req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_JOIN_ROOM_A) {
            shadnet::JoinRoomReply reply;
            if (reply.ParseFromString(proto) && reply.has_details()) {
                request_data = pr.a_variant
                                   ? BuildCreateJoinRoomPayloadA(*ctx, payload, reply.details())
                                   : BuildCreateJoinRoomPayload(*ctx, payload, reply.details());
            }
        } else if (pr.req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_LEAVE_ROOM) {
            shadnet::LeaveRoomReply reply;
            if (reply.ParseFromString(proto)) {
                QueueMatching2DeadForRoomPeers(
                    *ctx, static_cast<OrbisNpMatching2RoomId>(reply.room_id()),
                    ORBIS_NP_MATCHING2_SIGNALING_ERROR_TERMINATED_BY_MYSELF);
                request_data = BuildLeaveRoomPayload(*ctx, payload, reply);
            }
        } else if (pr.req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_GET_WORLD_INFO_LIST) {
            shadnet::GetWorldInfoListReply reply;
            if (reply.ParseFromString(proto)) {
                request_data = BuildGetWorldInfoListPayload(*ctx, payload, reply);
            }
        } else if (pr.req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_SEARCH_ROOM ||
                   pr.req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_SEARCH_ROOM_A) {
            shadnet::SearchRoomReply reply;
            if (reply.ParseFromString(proto)) {
                request_data = pr.a_variant ? BuildSearchRoomPayloadA(*ctx, payload, reply)
                                            : BuildSearchRoomPayload(*ctx, payload, reply);
            }
        } else if (pr.req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_GET_ROOM_DATA_EXTERNAL_LIST ||
                   pr.req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_GET_ROOM_DATA_EXTERNAL_LIST_A) {
            shadnet::GetRoomDataExternalListReply reply;
            if (reply.ParseFromString(proto)) {
                request_data = pr.a_variant
                                   ? BuildGetRoomDataExternalListPayloadA(*ctx, payload, reply)
                                   : BuildGetRoomDataExternalListPayload(*ctx, payload, reply);
            }
        } else if (pr.req_event ==
                       ORBIS_NP_MATCHING2_REQUEST_EVENT_GET_ROOM_MEMBER_DATA_EXTERNAL_LIST ||
                   pr.req_event ==
                       ORBIS_NP_MATCHING2_REQUEST_EVENT_GET_ROOM_MEMBER_DATA_EXTERNAL_LIST_A) {
            shadnet::GetRoomMemberDataExternalListReply reply;
            if (reply.ParseFromString(proto)) {
                request_data =
                    pr.a_variant ? BuildGetRoomMemberDataExternalListPayloadA(*ctx, payload, reply)
                                 : BuildGetRoomMemberDataExternalListPayload(*ctx, payload, reply);
            }
        } else if (pr.req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_GET_USER_INFO_LIST) {
            shadnet::GetUserInfoListReply reply;
            if (reply.ParseFromString(proto)) {
                request_data = pr.a_variant ? BuildGetUserInfoListPayloadA(*ctx, payload, reply)
                                            : BuildGetUserInfoListPayload(*ctx, payload, reply);
            }
        }
    }

    PendingEvent ev{};
    ev.type = PendingEvent::REQUEST_CB;
    ev.ctx_id = pr.ctx_id;
    ev.context_owner = ctx;
    ev.fire_at = std::chrono::steady_clock::now();
    ev.req_id = pr.req_id;
    ev.req_event = pr.req_event;
    ev.error_code = error_code;
    ev.request_cb = pr.request_cb;
    ev.request_cb_arg = pr.request_cb_arg;
    ev.request_data = request_data;
    ev.payload_owner = std::move(request_payload_owner);
    ScheduleEvent(std::move(ev));

    if (error_code == 0 && (pr.req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_JOIN_ROOM ||
                            pr.req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_JOIN_ROOM_A)) {
        SignalingHandler::StartMatching2(*ctx);
    } else if (error_code == 0 &&
               (pr.req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_CREATE_JOIN_ROOM ||
                pr.req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_CREATE_JOIN_ROOM_A)) {
        SignalingHandler::StartMatching2(*ctx);
    }
}

void AppendEventMemberBinAttrs(CallbackPayload& p, const MemberCache& mc) {
    p.member_bin_attrs.resize(mc.bins.size());
    p.bin_buffers.reserve(mc.bins.size());
    size_t i = 0;
    for (const auto& [attr_id, bin] : mc.bins) {
        p.bin_buffers.emplace_back(bin.data.begin(), bin.data.end());
        auto& buf = p.bin_buffers.back();
        auto& dst = p.member_bin_attrs[i++];
        dst = OrbisNpMatching2RoomMemberBinAttrInternal{};
        dst.lastUpdate.tick = bin.update_date;
        dst.binAttr.id = bin.id;
        dst.binAttr.data = buf.empty() ? nullptr : buf.data();
        dst.binAttr.dataSize = buf.size();
    }
}

void BuildMemberData(CallbackPayload& p, const RoomCache& rc, const MemberCache& mc,
                     bool a_variant) {
    if (mc.group_id != 0) {
        auto grp_it = rc.groups.find(mc.group_id);
        if (grp_it != rc.groups.end()) {
            p.room_groups.resize(1);
            p.room_groups[0] = grp_it->second;
        }
    }

    AppendEventMemberBinAttrs(p, mc);

    if (a_variant) {
        p.event_member_a = std::make_unique<OrbisNpMatching2RoomMemberDataInternalA>();
        OrbisNpMatching2RoomMemberDataInternalA& m = *p.event_member_a;
        m = OrbisNpMatching2RoomMemberDataInternalA{};
        m.memberId = mc.member_id;
        m.teamId = mc.team_id;
        m.natType = mc.nat_type;
        m.flags = mc.flag_attr;
        m.joinDateTicks.tick = mc.join_date;
        m.user.accountId = mc.account_id;
        m.user.platform = mc.platform;
        m.onlineId = mc.np_id.handle;
        m.roomGroup = p.room_groups.empty() ? nullptr : p.room_groups.data();
        m.roomMemberInternalBinAttr =
            p.member_bin_attrs.empty() ? nullptr : p.member_bin_attrs.data();
        m.roomMemberInternalBinAttrs = p.member_bin_attrs.size();

        return;
    }

    p.event_member = std::make_unique<OrbisNpMatching2RoomMemberDataInternal>();
    OrbisNpMatching2RoomMemberDataInternal& m = *p.event_member;
    m = OrbisNpMatching2RoomMemberDataInternal{};
    m.memberId = mc.member_id;
    m.teamId = mc.team_id;
    m.natType = mc.nat_type;
    m.flagAttr = mc.flag_attr;
    m.joinDate = mc.join_date;
    m.npId = mc.np_id;
    m.roomGroup = p.room_groups.empty() ? nullptr : p.room_groups.data();
    m.roomMemberBinAttrInternal = p.member_bin_attrs.empty() ? nullptr : p.member_bin_attrs.data();
    m.roomMemberBinAttrInternalNum = p.member_bin_attrs.size();
}

void BuildMemberUpdate(CallbackPayload& p, const RoomCache& rc, const MemberCache& mc,
                       OrbisNpMatching2EventCause cause, bool a_variant) {
    BuildMemberData(p, rc, mc, a_variant);

    if (a_variant) {
        p.room_member_update_a = std::make_unique<OrbisNpMatching2RoomMemberUpdateA>();
        auto& u = *p.room_member_update_a;
        u = {};
        u.roomMemberDataInternal = p.event_member_a.get();
        u.eventCause = cause;
        p.room_event_data = p.room_member_update_a.get();
        return;
    }

    p.room_member_update = std::make_unique<OrbisNpMatching2RoomMemberUpdate>();
    auto& u = *p.room_member_update;
    u = {};
    u.roomMemberDataInternal = p.event_member.get();
    u.eventCause = cause;
    p.room_event_data = p.room_member_update.get();
}

void BuildMemberDataInternalUpdate(CallbackPayload& p, const RoomCache& rc, const MemberCache& mc,
                                   OrbisNpMatching2FlagAttr prev_flag_attr,
                                   const std::vector<OrbisNpMatching2AttributeId>& attr_ids,
                                   bool a_variant) {
    BuildMemberData(p, rc, mc, a_variant);

    p.event_chg_flag_attr = std::make_unique<OrbisNpMatching2FlagAttr>(
        static_cast<OrbisNpMatching2FlagAttr>(mc.flag_attr));
    p.event_prev_flag_attr = std::make_unique<OrbisNpMatching2FlagAttr>(prev_flag_attr);
    p.event_chg_team_id = std::make_unique<OrbisNpMatching2TeamId>(mc.team_id);

    p.member_bin_attr_ptrs.reserve(attr_ids.size());
    for (const auto attr_id : attr_ids) {
        const auto attr =
            std::ranges::find_if(p.member_bin_attrs, [attr_id](const auto& candidate) {
                return candidate.binAttr.id == attr_id;
            });
        if (attr != p.member_bin_attrs.end()) {
            p.member_bin_attr_ptrs.push_back(&*attr);
        }
    }

    if (a_variant) {
        p.room_member_data_internal_update_a =
            std::make_unique<OrbisNpMatching2RoomMemberDataInternalUpdateA>();
        auto& u = *p.room_member_data_internal_update_a;
        u = {};
        u.chgRoomMemberDataInternal = p.event_member_a.get();
        u.chgFlagAttr = p.event_chg_flag_attr.get();
        u.prevFlagAttr = p.event_prev_flag_attr.get();
        u.chgTeamId = p.event_chg_team_id.get();
        u.chgRoomMemberBinAttrInternal =
            p.member_bin_attr_ptrs.empty() ? nullptr : p.member_bin_attr_ptrs.data();
        u.chgRoomMemberBinAttrInternalNum = p.member_bin_attr_ptrs.size();
        p.room_event_data = p.room_member_data_internal_update_a.get();
        return;
    }

    p.room_member_data_internal_update =
        std::make_unique<OrbisNpMatching2RoomMemberDataInternalUpdate>();
    auto& u = *p.room_member_data_internal_update;
    u = {};
    u.chgRoomMemberDataInternal = p.event_member.get();
    u.chgFlagAttr = p.event_chg_flag_attr.get();
    u.prevFlagAttr = p.event_prev_flag_attr.get();
    u.chgTeamId = p.event_chg_team_id.get();
    u.chgRoomMemberBinAttrInternal =
        p.member_bin_attr_ptrs.empty() ? nullptr : p.member_bin_attr_ptrs.data();
    u.chgRoomMemberBinAttrInternalNum = p.member_bin_attr_ptrs.size();
    p.room_event_data = p.room_member_data_internal_update.get();
}

void HandleRoomEvent(const ShadNet::NotifyRoomEvent& n) {
    auto ctx = NpHandler::GetInstance().GetMatching2ContextManager().Get(
        static_cast<OrbisNpMatching2ContextId>(n.ctx_id));
    if (!ctx) {
        return;
    }
    const auto event = static_cast<OrbisNpMatching2Event>(n.event);
    const auto cause = static_cast<OrbisNpMatching2EventCause>(n.event_cause);
    const auto room_id = static_cast<OrbisNpMatching2RoomId>(n.room_id);
    const auto member_id = static_cast<OrbisNpMatching2RoomMemberId>(n.member_id);

    auto payload_owner = std::make_shared<CallbackPayload>();
    CallbackPayload& p = *payload_owner;

    {
        auto cache = NpHandler::GetInstance().LockMatching2Cache(ctx->ctx_id);
        switch (event) {
        case ORBIS_NP_MATCHING2_ROOM_EVENT_MEMBER_JOINED: {
            auto room_it = cache->rooms.find(room_id);
            if (room_it == cache->rooms.end()) {
                return;
            }
            MemberCache& mc = room_it->second.members[member_id];
            mc = MemberCache{};
            mc.member_id = member_id;
            mc.team_id = static_cast<OrbisNpMatching2TeamId>(n.member_team_id);
            mc.nat_type = static_cast<OrbisNpMatching2NatType>(n.member_nat_type);
            mc.flag_attr = n.member_flag_attr;
            mc.group_id = static_cast<OrbisNpMatching2RoomGroupId>(n.member_group_id);
            mc.join_date = n.member_join_date;
            mc.addr = IpStringToAddr(n.member_addr);
            mc.port = Libraries::Net::sceNetHtons(static_cast<u16>(n.member_port));
            SetNpId(mc.np_id, n.member_npid);
            mc.account_id = static_cast<Libraries::Np::OrbisNpAccountId>(n.member_account_id);
            mc.platform = static_cast<Libraries::Np::OrbisNpPlatformType>(n.member_platform);
            for (const auto& a : n.member_bin_attrs) {
                MemberBinCache& b = mc.bins[a.attr_id];
                b.id = static_cast<OrbisNpMatching2AttributeId>(a.attr_id);
                b.data = a.data;
            }

            PeerInfo pi{};
            pi.member_id = member_id;
            pi.addr = mc.addr;
            pi.port = mc.port;
            SetNpOnlineId(pi.online_id, n.member_npid);
            cache->peers[member_id] = pi;

            BuildMemberUpdate(p, room_it->second, mc, cause, ctx->a_variant);
            break;
        }
        case ORBIS_NP_MATCHING2_ROOM_EVENT_MEMBER_LEFT: {
            auto room_it = cache->rooms.find(room_id);
            if (room_it == cache->rooms.end()) {
                return;
            }
            auto mem_it = room_it->second.members.find(member_id);
            if (mem_it == room_it->second.members.end()) {
                return;
            }
            BuildMemberUpdate(p, room_it->second, mem_it->second, cause, ctx->a_variant);
            QueueMatching2SignalingEvent(*ctx, room_id, member_id,
                                         ORBIS_NP_MATCHING2_SIGNALING_EVENT_DEAD,
                                         ORBIS_NP_MATCHING2_SIGNALING_ERROR_TERMINATED_BY_PEER);
            room_it->second.members.erase(mem_it);
            cache->peers.erase(member_id);
            break;
        }
        case ORBIS_NP_MATCHING2_ROOM_EVENT_KICKEDOUT: {
            p.room_update = std::make_unique<OrbisNpMatching2RoomUpdate>();
            OrbisNpMatching2RoomUpdate& u = *p.room_update;
            u = OrbisNpMatching2RoomUpdate{};
            u.eventCause = cause;
            u.errorCode = n.error_code;
            p.room_event_data = p.room_update.get();
            break;
        }
        case ORBIS_NP_MATCHING2_ROOM_EVENT_UPDATED_ROOM_DATA_INTERNAL: {
            auto room_it = cache->rooms.find(room_id);
            if (room_it == cache->rooms.end()) {
                return;
            }
            RoomCache& rc = room_it->second;
            const auto prev_flags = static_cast<OrbisNpMatching2FlagAttr>(rc.flags);
            const auto prev_passwd_slot_mask = rc.passwd_slot_mask;
            rc.flags = n.flags;
            if (n.has_passwd_mask) {
                rc.passwd_slot_mask = n.passwd_slot_mask;
            }

            std::vector<OrbisNpMatching2RoomBinAttrInternal> changed_attrs;
            changed_attrs.reserve(n.bin_attrs.size());
            for (const auto& a : n.bin_attrs) {
                rc.bin_buffers.emplace_back(a.data.begin(), a.data.end());
                auto& buf = rc.bin_buffers.back();

                OrbisNpMatching2RoomBinAttrInternal updated{};
                updated.binAttr.id = static_cast<OrbisNpMatching2AttributeId>(a.attr_id);
                updated.binAttr.data = buf.empty() ? nullptr : buf.data();
                updated.binAttr.dataSize = buf.size();
                updated.lastUpdate.tick = a.update_date;
                updated.memberId = static_cast<OrbisNpMatching2RoomMemberId>(a.update_member_id);

                bool replaced = false;
                for (auto& existing : rc.bin_attrs_internal) {
                    if (existing.binAttr.id == updated.binAttr.id) {
                        existing = updated;
                        replaced = true;
                        break;
                    }
                }
                if (!replaced) {
                    rc.bin_attrs_internal.push_back(updated);
                }
                changed_attrs.push_back(updated);
            }

            p.room_groups.reserve(rc.groups.size());
            for (const auto& [gid, group] : rc.groups) {
                p.room_groups.push_back(group);
            }
            p.room_group_ptrs.reserve(p.room_groups.size());
            for (auto& group : p.room_groups) {
                p.room_group_ptrs.push_back(&group);
            }

            p.room_bin_attrs.resize(changed_attrs.size());
            p.bin_buffers.clear();
            p.bin_buffers.reserve(changed_attrs.size());
            for (size_t i = 0; i < changed_attrs.size(); ++i) {
                const auto& src = changed_attrs[i];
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
                dst.memberId = src.memberId;
                dst.binAttr.id = src.binAttr.id;
                dst.binAttr.data = buf.empty() ? nullptr : buf.data();
                dst.binAttr.dataSize = buf.size();
            }
            p.room_bin_attr_ptrs.reserve(p.room_bin_attrs.size());
            for (auto& attr : p.room_bin_attrs) {
                p.room_bin_attr_ptrs.push_back(&attr);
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
            room.roomGroup = p.room_groups.empty() ? nullptr : p.room_groups.data();
            room.roomGroups = p.room_groups.size();
            room.flags = rc.flags;
            room.internalBinAttr = p.room_bin_attrs.empty() ? nullptr : p.room_bin_attrs.data();
            room.internalBinAttrs = p.room_bin_attrs.size();

            p.event_chg_flag_attr = std::make_unique<OrbisNpMatching2FlagAttr>(
                static_cast<OrbisNpMatching2FlagAttr>(rc.flags));
            p.event_prev_flag_attr = std::make_unique<OrbisNpMatching2FlagAttr>(prev_flags);
            p.event_chg_passwd_slot_mask =
                std::make_unique<OrbisNpMatching2RoomPasswordSlotMask>(rc.passwd_slot_mask);
            p.event_prev_passwd_slot_mask =
                std::make_unique<OrbisNpMatching2RoomPasswordSlotMask>(prev_passwd_slot_mask);

            p.room_data_internal_update =
                std::make_unique<OrbisNpMatching2RoomDataInternalUpdate>();
            auto& u = *p.room_data_internal_update;
            u = {};
            u.chgRoomDataInternal = p.room_data.get();
            u.chgFlagAttr = p.event_chg_flag_attr.get();
            u.prevFlagAttr = p.event_prev_flag_attr.get();
            u.chgRoomPasswordSlotMask = p.event_chg_passwd_slot_mask.get();
            u.prevRoomPasswordSlotMask = p.event_prev_passwd_slot_mask.get();
            u.chgRoomGroup = p.room_group_ptrs.empty() ? nullptr : p.room_group_ptrs.data();
            u.chgRoomGroupNum = p.room_group_ptrs.size();
            u.chgRoomBinAttrInternal =
                p.room_bin_attr_ptrs.empty() ? nullptr : p.room_bin_attr_ptrs.data();
            u.chgRoomBinAttrInternalNum = p.room_bin_attr_ptrs.size();
            p.room_event_data = p.room_data_internal_update.get();
            break;
        }
        case ORBIS_NP_MATCHING2_ROOM_EVENT_UPDATED_ROOM_MEMBER_DATA_INTERNAL: {
            auto room_it = cache->rooms.find(room_id);
            if (room_it == cache->rooms.end()) {
                return;
            }
            auto member_it = room_it->second.members.find(member_id);
            if (member_it == room_it->second.members.end()) {
                return;
            }
            MemberCache& member = member_it->second;
            const auto prev_flag_attr = static_cast<OrbisNpMatching2FlagAttr>(member.flag_attr);
            member.team_id = static_cast<OrbisNpMatching2TeamId>(n.member_team_id);
            member.flag_attr = n.member_flag_attr;
            member.group_id = static_cast<OrbisNpMatching2RoomGroupId>(n.member_group_id);
            std::vector<OrbisNpMatching2AttributeId> attr_ids;
            attr_ids.reserve(n.member_bin_attrs.size());
            for (const auto& attr : n.member_bin_attrs) {
                MemberBinCache& bin = member.bins[attr.attr_id];
                bin.id = static_cast<OrbisNpMatching2AttributeId>(attr.attr_id);
                bin.update_date = attr.update_date;
                bin.data = attr.data;
                attr_ids.push_back(bin.id);
            }
            BuildMemberDataInternalUpdate(p, room_it->second, member, prev_flag_attr, attr_ids,
                                          ctx->a_variant);
            break;
        }
        default:
            LOG_WARNING(Lib_NpMatching2, "unhandled room event {:#x}", n.event);
            return;
        }
    }

    LOG_DEBUG(Lib_NpMatching2, "RoomEvent ctx={} room={} event={:#x} cause={}", n.ctx_id, n.room_id,
              n.event, n.event_cause);

    OrbisNpMatching2Event fired_event = event;
    if (ctx->a_variant) {
        switch (event) {
        case ORBIS_NP_MATCHING2_ROOM_EVENT_MEMBER_JOINED:
            fired_event = ORBIS_NP_MATCHING2_ROOM_EVENT_MEMBER_JOINED_A;
            break;
        case ORBIS_NP_MATCHING2_ROOM_EVENT_MEMBER_LEFT:
            fired_event = ORBIS_NP_MATCHING2_ROOM_EVENT_MEMBER_LEFT_A;
            break;
        case ORBIS_NP_MATCHING2_ROOM_EVENT_UPDATED_ROOM_MEMBER_DATA_INTERNAL:
            fired_event = ORBIS_NP_MATCHING2_ROOM_EVENT_UPDATED_ROOM_MEMBER_DATA_INTERNAL_A;
            break;
        default:
            break;
        }
    }

    PendingEvent ev{};
    ev.type = PendingEvent::ROOM_EVENT_CB;
    ev.ctx_id = ctx->ctx_id;
    ev.context_owner = ctx;
    ev.fire_at = std::chrono::steady_clock::now();
    ev.room_id = room_id;
    ev.room_event = fired_event;
    ev.room_event_data = p.room_event_data;
    ev.payload_owner = std::move(payload_owner);
    ScheduleEvent(std::move(ev));

    if (event == ORBIS_NP_MATCHING2_ROOM_EVENT_MEMBER_JOINED) {
        SignalingHandler::StartMatching2(*ctx);
    }
}

void HandleRoomMessage(const ShadNet::NotifyRoomMessage& n) {
    auto ctx = NpHandler::GetInstance().GetMatching2ContextManager().Get(
        static_cast<OrbisNpMatching2ContextId>(n.ctx_id));
    if (!ctx) {
        return;
    }

    const auto room_id = static_cast<OrbisNpMatching2RoomId>(n.room_id);
    const auto src_member_id = static_cast<OrbisNpMatching2RoomMemberId>(n.src_member_id);
    MemberCache src_member_copy{};
    bool have_src_member = false;
    {
        auto cache = NpHandler::GetInstance().LockMatching2Cache(ctx->ctx_id);
        const auto room_it = cache->rooms.find(room_id);
        if (room_it != cache->rooms.end()) {
            const auto member_it = room_it->second.members.find(src_member_id);
            if (member_it != room_it->second.members.end()) {
                src_member_copy = member_it->second;
                have_src_member = true;
            }
        }
    }

    MemberCache notification_src{};
    const MemberCache* src_member = &src_member_copy;
    if (!have_src_member) {
        notification_src.member_id = src_member_id;
        SetNpId(notification_src.np_id, n.src_npid);
        notification_src.account_id =
            static_cast<Libraries::Np::OrbisNpAccountId>(n.src_account_id);
        notification_src.platform = static_cast<Libraries::Np::OrbisNpPlatformType>(n.src_platform);
        src_member = &notification_src;
    }

    std::vector<OrbisNpMatching2RoomMemberId> dst_members;
    dst_members.reserve(n.dst_member_ids.size());
    for (const u32 member_id : n.dst_member_ids) {
        dst_members.push_back(static_cast<OrbisNpMatching2RoomMemberId>(member_id));
    }

    auto payload_owner = std::make_shared<CallbackPayload>();
    void* data = BuildRoomMessagePayload(*payload_owner, ctx->a_variant,
                                         static_cast<OrbisNpMatching2CastType>(n.cast_type),
                                         dst_members, src_member, n.msg);

    PendingEvent ev{};
    ev.type = PendingEvent::ROOM_MESSAGE_CB;
    ev.ctx_id = ctx->ctx_id;
    ev.context_owner = ctx;
    ev.fire_at = std::chrono::steady_clock::now();
    ev.room_id = room_id;
    ev.src_member_id = src_member_id;
    ev.msg_event = ctx->a_variant ? ORBIS_NP_MATCHING2_ROOM_MSG_EVENT_MESSAGE_A
                                  : ORBIS_NP_MATCHING2_ROOM_MSG_EVENT_MESSAGE;
    ev.message_data = data;
    ev.payload_owner = std::move(payload_owner);
    ScheduleEvent(std::move(ev));
}

} // namespace

void OnMatchingReply(ShadNet::CommandType cmd, u64 pkt_id, ShadNet::ErrorType error,
                     const std::vector<u8>& body) {
    if (cmd == ShadNet::CommandType::RequestSignalingInfos) {
        std::lock_guard lock(g_mm.sig_mutex);
        g_mm.sig_replies[pkt_id] = {error, body};
        g_mm.sig_cv.notify_all();
        return;
    }

    PendingRequest pr;
    {
        std::lock_guard lock(g_mm.pending_mutex);
        auto it = g_mm.pending.find(pkt_id);
        if (it == g_mm.pending.end()) {
            LOG_WARNING(Lib_NpMatching2, "reply pkt_id={} cmd={} has no pending entry (have {})",
                        pkt_id, static_cast<u16>(cmd), g_mm.pending.size());
            return;
        }
        pr = it->second;
        g_mm.pending.erase(it);
    }
    LOG_DEBUG(Lib_NpMatching2, "reply pkt_id={} cmd={} -> ctx={} reqId={} event={:#x}", pkt_id,
              static_cast<u16>(cmd), pr.ctx_id, pr.req_id, static_cast<u16>(pr.req_event));
    DispatchRequestComplete(pr, error, body);
}

void SetMmShadNetClient(std::shared_ptr<ShadNet::ShadNetClient> client,
                        std::string_view server_host, u16 tcp_port) {
    u32 server_addr = 0;
    u16 server_udp_port = 0;
    bool matching2_enabled = false;
    {
        std::lock_guard lock(g_mm.mutex);
        g_mm.client = client;
        g_mm.matching2_enabled = client ? client->IsMatching2Enabled() : false;
        matching2_enabled = g_mm.matching2_enabled;
        g_mm.server_addr = client ? client->GetAddrServer() : 0;
        if (g_mm.server_addr == 0) {
            g_mm.server_addr = IpStringToAddr(server_host);
        }
        g_mm.server_udp_port =
            matching2_enabled ? Libraries::Net::sceNetHtons(static_cast<u16>(tcp_port + 1)) : 0;
        server_addr = g_mm.server_addr;
        server_udp_port = g_mm.server_udp_port;
    }
    LOG_INFO(Lib_NpMatching2, "ShadNet features: matching2_enabled={}", matching2_enabled);
    Net::UPnPClient::Instance().SetP2PFeaturesEnabled(matching2_enabled);

    if (!client) {
        NpSignaling::Transport::SetTransportHooks({});
        NpSignaling::Transport::SetPeerResolver(nullptr);
        NpSignaling::Transport::SetMatching2Enabled(false);
        NpSignaling::Transport::SetMmServerEndpoint(0, 0);
        StopMatching2SignalingRuntime();
        return;
    }

    NpSignaling::Transport::SetTransportHooks({
        .signaling_send = Net::P2PSignalingSendTo,
        .signaling_recv = Net::P2PSignalingRecvFrom,
        .control_send = Net::P2PControlSendTo,
        .control_recv = Net::P2PControlRecvFrom,
        .transport_ready = Net::P2PTransportIsReady,
        .configured_port = Net::GetP2PAdvertisedPort, // the bound port once running
        .advertised_addr = Net::GetP2PAdvertisedAddr,
        .ensure_transport = Net::EnsureP2PTransport,
    });
    NpSignaling::Transport::SetPeerResolver(matching2_enabled ? RequestSignalingInfos : nullptr);
    NpSignaling::Transport::SetMatching2Enabled(matching2_enabled);
    NpSignaling::Transport::SetMmServerEndpoint(server_addr, server_udp_port);
    if (!matching2_enabled) {
        StopMatching2SignalingRuntime();
    }
    client->onRoomEvent = [](const ShadNet::NotifyRoomEvent& n) { HandleRoomEvent(n); };
    client->onRoomMessage = [](const ShadNet::NotifyRoomMessage& n) { HandleRoomMessage(n); };
}

void ClearMmShadNetClient() {
    std::shared_ptr<ShadNet::ShadNetClient> old_client;
    {
        std::lock_guard lock(g_mm.mutex);
        old_client = std::move(g_mm.client);
        g_mm.server_addr = 0;
        g_mm.server_udp_port = 0;
        g_mm.matching2_enabled = false;
    }
    Net::UPnPClient::Instance().SetP2PFeaturesEnabled(false);
    if (old_client) {
        old_client->onRoomEvent = nullptr;
        old_client->onRoomMessage = nullptr;
    }
    NpSignaling::Transport::SetTransportHooks({});
    NpSignaling::Transport::SetPeerResolver(nullptr);
    NpSignaling::Transport::SetMatching2Enabled(false);
    NpSignaling::Transport::SetMmServerEndpoint(0, 0);
    StopMatching2SignalingRuntime();
    {
        std::lock_guard lock(g_mm.pending_mutex);
        g_mm.pending.clear();
    }
    g_mm.sig_cv.notify_all();
}

bool IsMmClientRunning() {
    std::lock_guard lock(g_mm.mutex);
    return g_mm.client && g_mm.client->IsAuthenticated();
}

void MmContextStart(OrbisNpMatching2ContextId ctx_id) {
    shadnet::ContextStartRequest req;
    req.set_ctx_id(ctx_id);
    MmSubmitRequest(ctx_id, 0, ORBIS_NP_MATCHING2_CONTEXT_EVENT_STARTED, MmCommand::ContextStart,
                    MakeProtoPayload(req));
    if (auto ctx = NpHandler::GetInstance().GetMatching2ContextManager().Get(ctx_id)) {
        SendMatching2StunPing(*ctx);
    }
}

s32 MmContextStop(OrbisNpMatching2ContextId ctx_id) {
    shadnet::ContextStopRequest req;
    req.set_ctx_id(ctx_id);
    return MmSubmitRequest(ctx_id, 0, ORBIS_NP_MATCHING2_CONTEXT_EVENT_STOPPED,
                           MmCommand::ContextStop, MakeProtoPayload(req));
}

static void FillRoomDataExternalProto(shadnet::MatchingRoomDataExternal* out,
                                      const Libraries::Network::SteamRoomMetadata& meta) {
    out->set_server_id(meta.server_id != 0 ? meta.server_id : 1);
    out->set_world_id(meta.world_id != 0 ? meta.world_id : 65537);
    out->set_lobby_id(meta.ps4_lobby_id);
    out->set_room_id(meta.lobby_id);
    const uint32_t maxSlots = meta.max_slots >= 2 ? meta.max_slots : 4;
    const uint32_t cur = static_cast<uint32_t>(std::max<size_t>(1, meta.members.size()));
    const uint32_t privSlots = std::min<uint32_t>(meta.private_slots, maxSlots);
    const uint32_t pubSlots = maxSlots > privSlots ? (maxSlots - privSlots) : maxSlots;
    out->set_max_slot(maxSlots);
    out->set_cur_members(cur);
    out->set_public_slots(pubSlots);
    out->set_open_public_slots(pubSlots > cur ? (pubSlots - cur) : 0);
    out->set_private_slots(privSlots);
    out->set_open_private_slots(privSlots);
    out->set_flags(meta.flags);
    out->set_passwd_slot_mask(meta.passwd_slot_mask);
    uint64_t joinedMask = 0;
    for (const auto& m : meta.members) {
        if (m.member_id >= 1 && m.member_id <= 64) {
            joinedMask |= (1ULL << (m.member_id - 1));
        }
    }
    if (joinedMask == 0) {
        joinedMask = (1ULL << cur) - 1ULL;
    }
    out->set_joined_slot_mask(joinedMask);
    out->set_owner_npid(meta.owner_online_id.empty() ? "Host" : meta.owner_online_id);
    out->set_owner_account_id(meta.owner_steam_id);
    out->set_owner_platform(1);

    for (const auto& ia : meta.ext_search_ints) {
        auto* dst = out->add_external_search_int_attrs();
        dst->set_attr_id(ia.id);
        dst->set_attr_value(ia.value);
    }
    for (const auto& ba : meta.ext_search_bins) {
        auto* dst = out->add_external_search_bin_attrs();
        dst->set_attr_id(ba.id);
        dst->set_data(ba.data.data(), ba.data.size());
    }
    for (const auto& ba : meta.ext_bins) {
        auto* dst = out->add_external_bin_attrs();
        dst->set_attr_id(ba.id);
        dst->set_data(ba.data.data(), ba.data.size());
    }
}

static void FillCreateJoinProtoFromSteam(shadnet::CreateJoinRoomResponse& details,
                                         const Libraries::Network::SteamRoomMetadata& meta,
                                         uint64_t mySteamId) {
    auto* rd = details.mutable_room_data();
    rd->set_server_id(meta.server_id != 0 ? meta.server_id : 1);
    rd->set_world_id(meta.world_id != 0 ? meta.world_id : 65537);
    rd->set_lobby_id(meta.ps4_lobby_id);
    rd->set_room_id(meta.lobby_id != 0 ? meta.lobby_id : 0x1000100010001ULL);
    const uint32_t maxSlots = meta.max_slots >= 2 ? meta.max_slots : 4;
    const uint32_t curMembers = static_cast<uint32_t>(std::max<size_t>(1, meta.members.size()));
    const uint32_t privSlots = std::min<uint32_t>(meta.private_slots, maxSlots);
    const uint32_t pubSlots = maxSlots > privSlots ? (maxSlots - privSlots) : maxSlots;
    rd->set_max_slot(maxSlots);
    rd->set_public_slots(pubSlots);
    rd->set_open_public_slots(pubSlots > curMembers ? (pubSlots - curMembers) : 0);
    rd->set_private_slots(privSlots);
    rd->set_open_private_slots(privSlots);
    rd->set_flags(meta.flags);
    rd->set_passwd_slot_mask(meta.passwd_slot_mask);
    uint64_t joinedMask = 0;
    for (const auto& m : meta.members) {
        if (m.member_id >= 1 && m.member_id <= 64) {
            joinedMask |= (1ULL << (m.member_id - 1));
        }
    }
    if (joinedMask == 0) {
        joinedMask = (1ULL << curMembers) - 1ULL;
    }
    rd->set_joined_slot_mask(joinedMask);

    for (const auto& ba : meta.int_bins) {
        auto* out_bin = rd->add_bin_attrs_internal();
        out_bin->set_attr_id(ba.id);
        out_bin->set_data(ba.data.data(), ba.data.size());
        out_bin->set_update_member_id(1);
        out_bin->set_update_date(1000);
    }

    uint16_t myMemberId = 1;
    uint16_t ownerMemberId = 1;
    for (const auto& m : meta.members) {
        auto* dst = details.add_members();
        dst->set_member_id(m.member_id);
        dst->set_npid(m.online_id.empty() ? "Player_1000" : m.online_id);
        dst->set_account_id(m.steam_id);
        dst->set_platform(1);
        dst->set_team_id(m.team_id != 0 ? m.team_id : 1);
        dst->set_nat_type(1); // Open NAT over Valve SDR
        dst->set_flag_attr(m.is_owner ? (m.flags | ORBIS_NP_MATCHING2_ROOMMEMBER_FLAG_ATTR_OWNER)
                                      : m.flags);
        dst->set_is_owner(m.is_owner);
        dst->set_join_date(m.join_date != 0 ? m.join_date : 1000);
        dst->set_group_id(0);

        char ipStr[32];
        const uint32_t ip = m.virtual_ip_nbo;
        std::snprintf(ipStr, sizeof(ipStr), "%u.%u.%u.%u", ip & 0xFFu, (ip >> 8) & 0xFFu,
                      (ip >> 16) & 0xFFu, (ip >> 24) & 0xFFu);
        dst->set_addr(ipStr);
        dst->set_port(3658);

        if (m.steam_id == mySteamId) {
            myMemberId = m.member_id;
        }
        if (m.is_owner) {
            ownerMemberId = m.member_id;
        }
    }

    details.set_me_member_id(myMemberId);
    details.set_owner_member_id(ownerMemberId);
}

s32 MmSubmitRequest(OrbisNpMatching2ContextId ctx_id, OrbisNpMatching2RequestId req_id,
                    OrbisNpMatching2Event req_event, MmCommand cmd, const std::vector<u8>& payload,
                    bool a_variant) {
    auto ctx = NpHandler::GetInstance().GetMatching2ContextManager().Get(ctx_id);
    if (!ctx) {
        LOG_ERROR(Lib_NpMatching2, "cmd={} invalid ctx={}", static_cast<u16>(cmd), ctx_id);
        return ORBIS_NP_MATCHING2_ERROR_INVALID_CONTEXT_ID;
    }
    const RequestCallbackInfo request_cb = ConsumeRequestCallback(ctx);
    auto& steam = Libraries::Network::SteamworksHLE::Instance();

    if (steam.IsOfflineMode()) {
        if (req_event == ORBIS_NP_MATCHING2_CONTEXT_EVENT_STOPPED) {
            PendingEvent ev{};
            ev.type = PendingEvent::CONTEXT_CB;
            ev.ctx_id = ctx_id;
            ev.context_owner = ctx;
            ev.fire_at = std::chrono::steady_clock::now();
            ev.ctx_event = req_event;
            ev.ctx_event_cause = ORBIS_NP_MATCHING2_EVENT_CAUSE_CONTEXT_ACTION;
            ev.error_code = ORBIS_OK;
            ScheduleEvent(std::move(ev));
            return ORBIS_OK;
        }
        LOG_INFO(Lib_NpMatching2, "[OFFLINE] Blocking Matching2 cmd={} req_event={:#x} -> SIGNED_OUT",
                 static_cast<u16>(cmd), static_cast<u16>(req_event));
        PendingEvent ev{};
        if (req_event == ORBIS_NP_MATCHING2_CONTEXT_EVENT_STARTED) {
            ev.type = PendingEvent::CONTEXT_CB;
            ev.ctx_event = req_event;
            ev.ctx_event_cause = ORBIS_NP_MATCHING2_EVENT_CAUSE_CONTEXT_ERROR;
        } else {
            ev.type = PendingEvent::REQUEST_CB;
            ev.req_id = req_id;
            ev.req_event = req_event;
            ev.request_cb = request_cb.callback;
            ev.request_cb_arg = request_cb.arg;
        }
        ev.ctx_id = ctx_id;
        ev.context_owner = ctx;
        ev.fire_at = std::chrono::steady_clock::now();
        ev.error_code = ORBIS_NP_ERROR_SIGNED_OUT;
        ScheduleEvent(std::move(ev));
        return ORBIS_OK;
    }

    LOG_INFO(Lib_NpMatching2,
             "[PC-P2P Matching2] cmd={} req_event={:#x} req_id={} ctx={} aVariant={}",
             static_cast<u16>(cmd), static_cast<u16>(req_event), req_id, ctx_id, a_variant);

    // 1. Context Start / Stop (zero central PSN server dependency; eliminates 0x80552C05)
    if (req_event == ORBIS_NP_MATCHING2_CONTEXT_EVENT_STARTED ||
        req_event == ORBIS_NP_MATCHING2_CONTEXT_EVENT_STOPPED) {
        PendingEvent ev{};
        ev.type = PendingEvent::CONTEXT_CB;
        ev.ctx_id = ctx_id;
        ev.context_owner = ctx;
        ev.fire_at = std::chrono::steady_clock::now();
        ev.ctx_event = req_event;
        ev.ctx_event_cause = ORBIS_NP_MATCHING2_EVENT_CAUSE_CONTEXT_ACTION;
        ev.error_code = ORBIS_OK;
        ScheduleEvent(std::move(ev));
        return ORBIS_OK;
    }

    // 2. GetWorldInfoList (instant local PC virtual worlds 1 & 65537)
    if (req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_GET_WORLD_INFO_LIST) {
        shadnet::GetWorldInfoListReply reply;
        for (uint32_t wid : {1u, 65537u}) {
            auto* world = reply.add_worlds();
            world->set_world_id(wid);
            world->set_lobbies_num(1);
            world->set_max_lobby_members(16);
            world->set_lobby_members_num(1);
            world->set_rooms_num(1);
            world->set_room_members_num(1);
        }
        auto payload_owner = std::make_shared<CallbackPayload>();
        void* req_data = BuildGetWorldInfoListPayload(*ctx, *payload_owner, reply);

        PendingEvent ev{};
        ev.type = PendingEvent::REQUEST_CB;
        ev.ctx_id = ctx_id;
        ev.context_owner = ctx;
        ev.fire_at = std::chrono::steady_clock::now();
        ev.req_id = req_id;
        ev.req_event = req_event;
        ev.error_code = ORBIS_OK;
        ev.request_cb = request_cb.callback;
        ev.request_cb_arg = request_cb.arg;
        ev.request_data = req_data;
        ev.payload_owner = std::move(payload_owner);
        ScheduleEvent(std::move(ev));
        return ORBIS_OK;
    }

    // 3. CreateJoinRoom (Local PC Host + Async SteamMatchmaking::CreateLobby)
    if (req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_CREATE_JOIN_ROOM ||
        req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_CREATE_JOIN_ROOM_A) {
        shadnet::CreateRoomRequest create_req;
        if (!ParseProtoPayload(payload, create_req)) {
            LOG_WARNING(Lib_NpMatching2, "CreateJoinRoom: failed to parse protobuf payload (size={})",
                        payload.size());
        }

        Libraries::Network::SteamRoomMetadata initMeta{};
        initMeta.server_id = 1;
        initMeta.world_id = create_req.world_id() != 0 ? create_req.world_id() : 65537;
        initMeta.ps4_lobby_id = create_req.lobby_id();
        initMeta.max_slots = static_cast<uint16_t>(
            std::clamp<uint32_t>(create_req.max_slots() >= 2 ? create_req.max_slots() : 4, 2, 4));
        initMeta.flags = create_req.flags();
        initMeta.passwd_slot_mask = create_req.passwd_slot_mask();
        uint16_t privCount = 0;
        for (int b = 0; b < initMeta.max_slots; ++b) {
            if (initMeta.passwd_slot_mask & (1ULL << b)) {
                ++privCount;
            }
        }
        initMeta.private_slots = privCount;
        initMeta.public_slots = static_cast<uint16_t>(initMeta.max_slots - privCount);
        LOG_INFO(Lib_NpMatching2,
                 "[PC-P2P CreateJoinRoom] max_slots={} public={} private={} world={} flags={:#x} "
                 "searchInt={} searchBin={} extBin={} intBin={}",
                 initMeta.max_slots, initMeta.public_slots, initMeta.private_slots,
                 initMeta.world_id, initMeta.flags, create_req.external_search_int_attrs_size(),
                 create_req.external_search_bin_attrs_size(), create_req.external_bin_attrs_size(),
                 create_req.internal_bin_attrs_size());

        for (const auto& a : create_req.external_search_int_attrs()) {
            initMeta.ext_search_ints.push_back(
                {a.attr_id(), static_cast<int32_t>(a.attr_value())});
        }
        for (const auto& a : create_req.external_search_bin_attrs()) {
            initMeta.ext_search_bins.push_back(
                {a.attr_id(), std::vector<uint8_t>(a.data().begin(), a.data().end())});
        }
        for (const auto& a : create_req.external_bin_attrs()) {
            initMeta.ext_bins.push_back(
                {a.attr_id(), std::vector<uint8_t>(a.data().begin(), a.data().end())});
        }
        for (const auto& a : create_req.internal_bin_attrs()) {
            initMeta.int_bins.push_back(
                {a.attr_id(), std::vector<uint8_t>(a.data().begin(), a.data().end())});
        }

        steam.CreateLobbyAsync(
            initMeta, false,
            [ctx, ctx_id, req_id, req_event, request_cb, a_variant, create_req](
                bool /*ok*/, const Libraries::Network::SteamRoomMetadata& room) {
                shadnet::CreateJoinRoomResponse details;
                FillCreateJoinProtoFromSteam(details, room,
                                             Libraries::Network::SteamworksHLE::Instance().GetMySteamId());

                auto* rd = details.mutable_room_data();
                for (int i = 0; i < create_req.group_configs_size(); ++i) {
                    const auto& grp = create_req.group_configs(i);
                    auto* out_grp = rd->add_groups();
                    out_grp->set_group_id(static_cast<uint32_t>(i));
                    out_grp->set_slot_count(grp.slot_count());
                    out_grp->set_has_passwd(grp.has_passwd());
                    out_grp->set_has_label(grp.has_label());
                    out_grp->set_label(grp.label());
                    out_grp->set_num_members(1);
                }

                auto payload_owner = std::make_shared<CallbackPayload>();
                void* req_data = a_variant
                                     ? BuildCreateJoinRoomPayloadA(*ctx, *payload_owner, details)
                                     : BuildCreateJoinRoomPayload(*ctx, *payload_owner, details);

                PendingEvent ev{};
                ev.type = PendingEvent::REQUEST_CB;
                ev.ctx_id = ctx_id;
                ev.context_owner = ctx;
                ev.fire_at = std::chrono::steady_clock::now();
                ev.req_id = req_id;
                ev.req_event = req_event;
                ev.error_code = ORBIS_OK;
                ev.request_cb = request_cb.callback;
                ev.request_cb_arg = request_cb.arg;
                ev.request_data = req_data;
                ev.payload_owner = std::move(payload_owner);
                ScheduleEvent(std::move(ev));
            });
        return ORBIS_OK;
    }

    // 4. JoinRoom (Async SteamMatchmaking::JoinLobby + Signaling CONNECTED)
    if (req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_JOIN_ROOM ||
        req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_JOIN_ROOM_A) {
        shadnet::JoinRoomRequest join_req;
        (void)ParseProtoPayload(payload, join_req);
        uint64_t targetLobby = join_req.room_id();
        if (targetLobby == 0 || targetLobby == 1) {
            targetLobby = steam.GetInvitedLobbyId();
            if (targetLobby == 0) {
                targetLobby = steam.GetCurrentLobbyId();
            }
        }
        LOG_INFO(Lib_NpMatching2, "[PC-P2P JoinRoom] requested_room={} resolved_lobby={}",
                 join_req.room_id(), targetLobby);

        steam.JoinLobbyAsync(
            targetLobby,
            [ctx, ctx_id, req_id, req_event, request_cb, a_variant, targetLobby](
                bool ok, const Libraries::Network::SteamRoomMetadata& room) {
                if (!ok) {
                    PendingEvent ev{};
                    ev.type = PendingEvent::REQUEST_CB;
                    ev.ctx_id = ctx_id;
                    ev.context_owner = ctx;
                    ev.fire_at = std::chrono::steady_clock::now();
                    ev.req_id = req_id;
                    ev.req_event = req_event;
                    ev.error_code = ORBIS_NP_MATCHING2_ERROR_ROOM_NOT_FOUND;
                    ev.request_cb = request_cb.callback;
                    ev.request_cb_arg = request_cb.arg;
                    ScheduleEvent(std::move(ev));
                    return;
                }

                auto& steamRef = Libraries::Network::SteamworksHLE::Instance();
                if (steamRef.GetInvitedLobbyId() == targetLobby) {
                    steamRef.ClearInvitedLobbyId();
                }

                const uint64_t mySid = steamRef.GetMySteamId();
                shadnet::CreateJoinRoomResponse details;
                FillCreateJoinProtoFromSteam(details, room, mySid);

                auto payload_owner = std::make_shared<CallbackPayload>();
                void* req_data = a_variant
                                     ? BuildCreateJoinRoomPayloadA(*ctx, *payload_owner, details)
                                     : BuildCreateJoinRoomPayload(*ctx, *payload_owner, details);

                PendingEvent ev{};
                ev.type = PendingEvent::REQUEST_CB;
                ev.ctx_id = ctx_id;
                ev.context_owner = ctx;
                ev.fire_at = std::chrono::steady_clock::now();
                ev.req_id = req_id;
                ev.req_event = req_event;
                ev.error_code = ORBIS_OK;
                ev.request_cb = request_cb.callback;
                ev.request_cb_arg = request_cb.arg;
                ev.request_data = req_data;
                ev.payload_owner = std::move(payload_owner);
                ScheduleEvent(std::move(ev));

                // Immediately fire Signaling ESTABLISHED for host & every remote peer in room!
                for (const auto& m : room.members) {
                    if (m.steam_id == mySid) continue;
                    PendingEvent sigEv{};
                    sigEv.type = PendingEvent::SIGNALING_CB;
                    sigEv.ctx_id = ctx_id;
                    sigEv.context_owner = ctx;
                    sigEv.fire_at = std::chrono::steady_clock::now();
                    sigEv.room_id = room.lobby_id;
                    sigEv.member_id = m.member_id;
                    sigEv.sig_event = ORBIS_NP_MATCHING2_SIGNALING_EVENT_ESTABLISHED;
                    sigEv.error_code = ORBIS_OK;
                    ScheduleEvent(std::move(sigEv));
                }
            });
        return ORBIS_OK;
    }

    // 5. SearchRoom (Async SteamMatchmaking::RequestLobbyList + Invited Lobby Top Injection)
    if (req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_SEARCH_ROOM ||
        req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_SEARCH_ROOM_A) {
        shadnet::SearchRoomRequest search_req;
        (void)ParseProtoPayload(payload, search_req);
        const uint32_t rangeStart = search_req.range_filter_start() > 0 ? search_req.range_filter_start() : 1;
        const uint32_t rangeMax = search_req.range_filter_max() > 0 ? search_req.range_filter_max() : 20;

        steam.SearchLobbiesAsync(
            [ctx, ctx_id, req_id, req_event, request_cb, a_variant, rangeStart, rangeMax](
                const std::vector<Libraries::Network::SteamRoomMetadata>& rooms) {
                shadnet::SearchRoomReply reply;
                const uint32_t total = static_cast<uint32_t>(rooms.size());
                const size_t startIdx = rangeStart > 0 ? static_cast<size_t>(rangeStart - 1) : 0;
                uint32_t added = 0;
                for (size_t i = startIdx; i < rooms.size() && added < rangeMax; ++i) {
                    FillRoomDataExternalProto(reply.add_rooms(), rooms[i]);
                    ++added;
                }
                reply.set_range_start(added > 0 ? rangeStart : 1);
                reply.set_range_total(total);
                reply.set_range_result(added);

                auto payload_owner = std::make_shared<CallbackPayload>();
                void* req_data = a_variant
                                     ? BuildSearchRoomPayloadA(*ctx, *payload_owner, reply)
                                     : BuildSearchRoomPayload(*ctx, *payload_owner, reply);

                PendingEvent ev{};
                ev.type = PendingEvent::REQUEST_CB;
                ev.ctx_id = ctx_id;
                ev.context_owner = ctx;
                ev.fire_at = std::chrono::steady_clock::now();
                ev.req_id = req_id;
                ev.req_event = req_event;
                ev.error_code = ORBIS_OK;
                ev.request_cb = request_cb.callback;
                ev.request_cb_arg = request_cb.arg;
                ev.request_data = req_data;
                ev.payload_owner = std::move(payload_owner);
                ScheduleEvent(std::move(ev));
            });
        return ORBIS_OK;
    }

    // 6. GetRoomDataExternalList
    if (req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_GET_ROOM_DATA_EXTERNAL_LIST ||
        req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_GET_ROOM_DATA_EXTERNAL_LIST_A) {
        shadnet::GetRoomDataExternalListRequest req;
        (void)ParseProtoPayload(payload, req);
        shadnet::GetRoomDataExternalListReply reply;
        for (int i = 0; i < req.room_ids_size(); ++i) {
            if (auto meta = steam.GetLobbyMetadataSnapshot(req.room_ids(i))) {
                FillRoomDataExternalProto(reply.add_rooms(), *meta);
            }
        }
        auto payload_owner = std::make_shared<CallbackPayload>();
        void* req_data = a_variant
                             ? BuildGetRoomDataExternalListPayloadA(*ctx, *payload_owner, reply)
                             : BuildGetRoomDataExternalListPayload(*ctx, *payload_owner, reply);

        PendingEvent ev{};
        ev.type = PendingEvent::REQUEST_CB;
        ev.ctx_id = ctx_id;
        ev.context_owner = ctx;
        ev.fire_at = std::chrono::steady_clock::now();
        ev.req_id = req_id;
        ev.req_event = req_event;
        ev.error_code = ORBIS_OK;
        ev.request_cb = request_cb.callback;
        ev.request_cb_arg = request_cb.arg;
        ev.request_data = req_data;
        ev.payload_owner = std::move(payload_owner);
        ScheduleEvent(std::move(ev));
        return ORBIS_OK;
    }

    // 6b. GetRoomMemberDataExternalList
    if (req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_GET_ROOM_MEMBER_DATA_EXTERNAL_LIST ||
        req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_GET_ROOM_MEMBER_DATA_EXTERNAL_LIST_A) {
        shadnet::GetRoomMemberDataExternalListRequest req;
        (void)ParseProtoPayload(payload, req);
        shadnet::GetRoomMemberDataExternalListReply reply;
        if (auto meta = steam.GetLobbyMetadataSnapshot(req.room_id())) {
            for (const auto& m : meta->members) {
                auto* dst = reply.add_members();
                dst->set_npid(m.online_id.empty() ? "Player" : m.online_id);
                dst->set_account_id(m.steam_id);
                dst->set_platform(1);
                dst->set_join_date(m.join_date);
                dst->set_role(m.is_owner ? 1 : 0);
            }
        }
        auto payload_owner = std::make_shared<CallbackPayload>();
        void* req_data =
            a_variant ? BuildGetRoomMemberDataExternalListPayloadA(*ctx, *payload_owner, reply)
                      : BuildGetRoomMemberDataExternalListPayload(*ctx, *payload_owner, reply);

        PendingEvent ev{};
        ev.type = PendingEvent::REQUEST_CB;
        ev.ctx_id = ctx_id;
        ev.context_owner = ctx;
        ev.fire_at = std::chrono::steady_clock::now();
        ev.req_id = req_id;
        ev.req_event = req_event;
        ev.error_code = ORBIS_OK;
        ev.request_cb = request_cb.callback;
        ev.request_cb_arg = request_cb.arg;
        ev.request_data = req_data;
        ev.payload_owner = std::move(payload_owner);
        ScheduleEvent(std::move(ev));
        return ORBIS_OK;
    }

    // 6c. GetUserInfoList
    if (req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_GET_USER_INFO_LIST) {
        shadnet::GetUserInfoListRequest req;
        (void)ParseProtoPayload(payload, req);
        shadnet::GetUserInfoListReply reply;
        for (int i = 0; i < req.npids_size(); ++i) {
            auto* u = reply.add_users();
            u->set_npid(req.npids(i));
            u->set_platform(1);
        }
        auto payload_owner = std::make_shared<CallbackPayload>();
        void* req_data = a_variant ? BuildGetUserInfoListPayloadA(*ctx, *payload_owner, reply)
                                   : BuildGetUserInfoListPayload(*ctx, *payload_owner, reply);

        PendingEvent ev{};
        ev.type = PendingEvent::REQUEST_CB;
        ev.ctx_id = ctx_id;
        ev.context_owner = ctx;
        ev.fire_at = std::chrono::steady_clock::now();
        ev.req_id = req_id;
        ev.req_event = req_event;
        ev.error_code = ORBIS_OK;
        ev.request_cb = request_cb.callback;
        ev.request_cb_arg = request_cb.arg;
        ev.request_data = req_data;
        ev.payload_owner = std::move(payload_owner);
        ScheduleEvent(std::move(ev));
        return ORBIS_OK;
    }

    // 7. SetRoomDataExternal / SetRoomDataInternal / SetRoomMemberDataInternal
    if (req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_SET_ROOM_DATA_EXTERNAL) {
        shadnet::SetRoomDataExternalRequest req;
        if (ParseProtoPayload(payload, req)) {
            std::vector<Libraries::Network::SteamRoomIntAttr> ints;
            std::vector<Libraries::Network::SteamRoomBinAttr> sbins, ebins;
            for (const auto& a : req.search_int_attrs())
                ints.push_back({a.attr_id(), static_cast<int32_t>(a.attr_value())});
            for (const auto& a : req.search_bin_attrs())
                sbins.push_back({a.attr_id(), std::vector<uint8_t>(a.data().begin(), a.data().end())});
            for (const auto& a : req.ext_bin_attrs())
                ebins.push_back({a.attr_id(), std::vector<uint8_t>(a.data().begin(), a.data().end())});
            steam.UpdateRoomExternalAttributes(ints, sbins, ebins);
        }
    } else if (req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_SET_ROOM_DATA_INTERNAL) {
        shadnet::SetRoomDataInternalRequest req;
        if (ParseProtoPayload(payload, req)) {
            std::vector<Libraries::Network::SteamRoomBinAttr> ibins;
            for (const auto& a : req.bin_attrs())
                ibins.push_back({a.attr_id(), std::vector<uint8_t>(a.data().begin(), a.data().end())});
            std::optional<uint64_t> pw =
                req.has_passwd_mask() ? std::optional<uint64_t>(req.passwd_slot_mask()) : std::nullopt;
            steam.UpdateRoomInternalAttributes(req.flag_filter(), req.flag_attr(), ibins, pw);

            // Keep local Matching2 RoomCache synchronized
            auto cache = NpHandler::GetInstance().LockMatching2Cache(ctx_id);
            const uint64_t rid = req.room_id() != 0 ? req.room_id() : ctx->room_id;
            if (auto it = cache->rooms.find(rid); it != cache->rooms.end()) {
                auto& rc = it->second;
                rc.flags = (rc.flags & ~req.flag_filter()) | (req.flag_attr() & req.flag_filter());
                if (pw.has_value()) {
                    rc.passwd_slot_mask = *pw;
                }
            }
        }
    } else if (req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_SET_ROOM_MEMBER_DATA_INTERNAL) {
        shadnet::SetRoomMemberDataInternalRequest req;
        if (ParseProtoPayload(payload, req)) {
            std::vector<Libraries::Network::SteamRoomBinAttr> mbins;
            for (const auto& a : req.bin_attrs())
                mbins.push_back({a.attr_id(), std::vector<uint8_t>(a.data().begin(), a.data().end())});
            steam.UpdateMyMemberAttributes(static_cast<uint16_t>(req.team_id()), req.flag_filter(),
                                           req.flag_attr(), mbins);
        }
    } else if (req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_SEND_ROOM_MESSAGE) {
        shadnet::SendRoomMessageRequest req;
        if (ParseProtoPayload(payload, req)) {
            std::vector<uint16_t> dsts;
            for (int i = 0; i < req.dst_member_ids_size(); ++i) {
                dsts.push_back(static_cast<uint16_t>(req.dst_member_ids(i)));
            }
            steam.SendRoomMessage(req.room_id(), static_cast<uint16_t>(req.cast_type()), dsts,
                                  req.msg().data(), req.msg().size());
        }
    } else if (req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_KICKOUT_ROOM_MEMBER) {
        shadnet::KickoutRoomMemberRequest req;
        s32 kick_err = ORBIS_OK;
        if (ParseProtoPayload(payload, req)) {
            const uint64_t rid = req.room_id() != 0 ? req.room_id() : ctx->room_id;
            const bool ok = steam.KickRoomMember(
                rid, static_cast<uint16_t>(req.target_member_id()), req.block_kick_flag() != 0);
            if (!ok) {
                kick_err = ORBIS_NP_MATCHING2_ERROR_INVALID_ARGUMENT;
            }
        }
        PendingEvent ev{};
        ev.type = PendingEvent::REQUEST_CB;
        ev.ctx_id = ctx_id;
        ev.context_owner = ctx;
        ev.fire_at = std::chrono::steady_clock::now();
        ev.req_id = req_id;
        ev.req_event = req_event;
        ev.error_code = kick_err;
        ev.request_cb = request_cb.callback;
        ev.request_cb_arg = request_cb.arg;
        ScheduleEvent(std::move(ev));
        return ORBIS_OK;
    } else if (req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_GRANT_ROOM_OWNER) {
        s32 grant_err = ORBIS_OK;
        shadnet::KickoutRoomMemberRequest req;
        if (ParseProtoPayload(payload, req)) {
            const uint64_t rid = req.room_id() != 0 ? req.room_id() : ctx->room_id;
            const bool ok =
                steam.GrantRoomOwner(rid, static_cast<uint16_t>(req.target_member_id()));
            if (!ok) {
                grant_err = ORBIS_NP_MATCHING2_ERROR_INVALID_ARGUMENT;
            }
        }
        PendingEvent ev{};
        ev.type = PendingEvent::REQUEST_CB;
        ev.ctx_id = ctx_id;
        ev.context_owner = ctx;
        ev.fire_at = std::chrono::steady_clock::now();
        ev.req_id = req_id;
        ev.req_event = req_event;
        ev.error_code = grant_err;
        ev.request_cb = request_cb.callback;
        ev.request_cb_arg = request_cb.arg;
        ScheduleEvent(std::move(ev));
        return ORBIS_OK;
    } else if (req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_LEAVE_ROOM) {
        shadnet::LeaveRoomRequest leave_req;
        (void)ParseProtoPayload(payload, leave_req);
        const uint64_t currentSteamLobby = steam.GetCurrentLobbyId();
        const uint64_t reqRoomId = leave_req.room_id();
        const uint64_t leavingId = reqRoomId != 0 ? reqRoomId
                                                  : (ctx->room_id != 0 ? ctx->room_id : currentSteamLobby);

        // Tear down signaling handles for all old room peers before clearing RoomCache
        if (leavingId != 0) {
            QueueMatching2DeadForRoomPeers(*ctx, static_cast<OrbisNpMatching2RoomId>(leavingId),
                                           ORBIS_NP_MATCHING2_SIGNALING_ERROR_TERMINATED_BY_MYSELF);
        }

        // Only leave the Steam lobby if we are actually leaving the room we joined in-game,
        // NOT when the game runs a precautionary LeaveRoom while holding a pre-joined invite lobby!
        const bool shouldLeaveSteam =
            currentSteamLobby != 0 &&
            (ctx->room_id == currentSteamLobby ||
             (reqRoomId != 0 && reqRoomId == currentSteamLobby));
        if (shouldLeaveSteam) {
            steam.LeaveLobby();
        } else if (currentSteamLobby != 0) {
            LOG_INFO(Lib_NpMatching2,
                     "[PC-P2P LeaveRoom] Preserving pre-joined Steam lobby {} (ctx.room_id={} req.room_id={})",
                     currentSteamLobby, ctx->room_id, reqRoomId);
        }

        shadnet::LeaveRoomReply reply;
        reply.set_room_id(leavingId != 0 ? leavingId : 1);
        auto payload_owner = std::make_shared<CallbackPayload>();
        void* req_data = BuildLeaveRoomPayload(*ctx, *payload_owner, reply);

        PendingEvent ev{};
        ev.type = PendingEvent::REQUEST_CB;
        ev.ctx_id = ctx_id;
        ev.context_owner = ctx;
        ev.fire_at = std::chrono::steady_clock::now();
        ev.req_id = req_id;
        ev.req_event = req_event;
        ev.error_code = ORBIS_OK;
        ev.request_cb = request_cb.callback;
        ev.request_cb_arg = request_cb.arg;
        ev.request_data = req_data;
        ev.payload_owner = std::move(payload_owner);
        ScheduleEvent(std::move(ev));
        return ORBIS_OK;
    }

    // Default immediate ORBIS_OK completion for metadata updates, room messages, kickout, etc.
    PendingEvent ev{};
    ev.type = PendingEvent::REQUEST_CB;
    ev.ctx_id = ctx_id;
    ev.context_owner = ctx;
    ev.fire_at = std::chrono::steady_clock::now();
    ev.req_id = req_id;
    ev.req_event = req_event;
    ev.error_code = ORBIS_OK;
    ev.request_cb = request_cb.callback;
    ev.request_cb_arg = request_cb.arg;
    ScheduleEvent(std::move(ev));
    return ORBIS_OK;
}

s32 MmCreateJoinRoom(OrbisNpMatching2ContextId ctx_id, OrbisNpMatching2RequestId req_id,
                     const OrbisNpMatching2CreateJoinRoomRequest& request) {
    shadnet::CreateRoomRequest req;
    req.set_req_id(req_id);
    req.set_max_slots(request.maxSlot);
    req.set_team_id(request.teamId);
    req.set_world_id(request.worldId);
    req.set_lobby_id(static_cast<u32>(request.lobbyId));
    req.set_flags(request.flags);
    req.set_group_config_count(static_cast<u32>(request.groupConfigs));
    req.set_allowed_user_count(static_cast<u32>(request.allowedUsers));
    req.set_blocked_user_count(static_cast<u32>(request.blockedUsers));
    req.set_internal_bin_attr_count(static_cast<u32>(request.internalBinAttrs));
    LOG_INFO(Lib_NpMatching2,
             "ctx={} reqId={} maxSlot={} world={} lobby={} flags={:#x} "
             "internalBin={} searchInt={} searchBin={} extBin={} memberBin={}",
             ctx_id, req_id, request.maxSlot, request.worldId, request.lobbyId, request.flags,
             request.internalBinAttrs, request.externalSearchIntAttrs,
             request.externalSearchBinAttrs, request.externalBinAttrs,
             request.memberInternalBinAttrs);
    AppendCreateJoinRoomCommon(req, request.roomPasswd, request.passwdSlotMask, request.groupConfig,
                               request.groupConfigs, request.joinGroupLabel);
    req.set_user_id_kind(shadnet::MATCHING_USER_ID_ONLINE_ID);
    if (request.allowedUser) {
        for (u64 i = 0; i < request.allowedUsers; ++i) {
            req.add_allowed_online_ids(OnlineIdToString(request.allowedUser[i]));
        }
    }
    if (request.blockedUser) {
        for (u64 i = 0; i < request.blockedUsers; ++i) {
            req.add_blocked_online_ids(OnlineIdToString(request.blockedUser[i]));
        }
    }
    for (u64 i = 0; i < request.internalBinAttrs; ++i) {
        LogBinAttr("  createInternalBin", i, request.internalBinAttr[i]);
        AppendCreateRoomBinAttrById(req, request.internalBinAttr[i], "internalBinAttr");
    }
    for (u64 i = 0; i < request.externalSearchIntAttrs; ++i) {
        LogIntAttr("  createExternalSearchInt", i, request.externalSearchIntAttr[i]);
        AppendIntAttr(req.add_external_search_int_attrs(), request.externalSearchIntAttr[i]);
    }
    for (u64 i = 0; i < request.externalSearchBinAttrs; ++i) {
        LogBinAttr("  createExternalSearchBin", i, request.externalSearchBinAttr[i]);
        AppendCreateRoomBinAttrById(req, request.externalSearchBinAttr[i], "externalSearchBinAttr");
    }
    for (u64 i = 0; i < request.externalBinAttrs; ++i) {
        LogBinAttr("  createExternalBin", i, request.externalBinAttr[i]);
        AppendCreateRoomBinAttrById(req, request.externalBinAttr[i], "externalBinAttr");
    }
    for (u64 i = 0; i < request.memberInternalBinAttrs; ++i) {
        LogBinAttr("  createMemberInternalBin", i, request.memberInternalBinAttr[i]);
        AppendBinAttr(req.add_member_bin_attrs(), request.memberInternalBinAttr[i]);
    }
    req.set_join_group_label_present(request.joinGroupLabel != nullptr);
    req.set_room_password_present(request.roomPasswd != nullptr);
    if (request.signalingParam) {
        req.set_sig_type(request.signalingParam->type);
        req.set_sig_flag(request.signalingParam->flag);
        req.set_sig_main_member(request.signalingParam->memberId);
    }
    return MmSubmitRequest(ctx_id, req_id, ORBIS_NP_MATCHING2_REQUEST_EVENT_CREATE_JOIN_ROOM,
                           MmCommand::CreateRoom, MakeProtoPayload(req));
}

s32 MmCreateJoinRoomA(OrbisNpMatching2ContextId ctx_id, OrbisNpMatching2RequestId req_id,
                      const OrbisNpMatching2CreateJoinRoomRequestA& request) {
    shadnet::CreateRoomRequest req;
    req.set_req_id(req_id);
    req.set_max_slots(request.maxSlot);
    req.set_team_id(request.teamId);
    req.set_world_id(request.worldId);
    req.set_lobby_id(static_cast<u32>(request.lobbyId));
    req.set_flags(request.flags);
    req.set_group_config_count(static_cast<u32>(request.groupConfigs));
    req.set_allowed_user_count(static_cast<u32>(request.allowedUsers));
    req.set_blocked_user_count(static_cast<u32>(request.blockedUsers));
    req.set_internal_bin_attr_count(static_cast<u32>(request.internalBinAttrs));
    LOG_INFO(Lib_NpMatching2,
             "ctx={} reqId={} maxSlot={} world={} lobby={} flags={:#x} "
             "internalBin={} searchInt={} searchBin={} extBin={} memberBin={}",
             ctx_id, req_id, request.maxSlot, request.worldId, request.lobbyId, request.flags,
             request.internalBinAttrs, request.externalSearchIntAttrs,
             request.externalSearchBinAttrs, request.externalBinAttrs,
             request.memberInternalBinAttrs);
    AppendCreateJoinRoomCommon(req, request.roomPasswd, request.passwdSlotMask, request.groupConfig,
                               request.groupConfigs, request.joinGroupLabel);
    req.set_user_id_kind(shadnet::MATCHING_USER_ID_ACCOUNT_ID);
    if (request.allowedUser) {
        for (u64 i = 0; i < request.allowedUsers; ++i) {
            req.add_allowed_account_ids(request.allowedUser[i]);
        }
    }
    if (request.blockedUser) {
        for (u64 i = 0; i < request.blockedUsers; ++i) {
            req.add_blocked_account_ids(request.blockedUser[i]);
        }
    }
    for (u64 i = 0; i < request.internalBinAttrs; ++i) {
        LogBinAttr("  createInternalBinA", i, request.internalBinAttr[i]);
        AppendCreateRoomBinAttrById(req, request.internalBinAttr[i], "internalBinAttrA");
    }
    for (u64 i = 0; i < request.externalSearchIntAttrs; ++i) {
        LogIntAttr("  createExternalSearchIntA", i, request.externalSearchIntAttr[i]);
        AppendIntAttr(req.add_external_search_int_attrs(), request.externalSearchIntAttr[i]);
    }
    for (u64 i = 0; i < request.externalSearchBinAttrs; ++i) {
        LogBinAttr("  createExternalSearchBinA", i, request.externalSearchBinAttr[i]);
        AppendCreateRoomBinAttrById(req, request.externalSearchBinAttr[i],
                                    "externalSearchBinAttrA");
    }
    for (u64 i = 0; i < request.externalBinAttrs; ++i) {
        LogBinAttr("  createExternalBinA", i, request.externalBinAttr[i]);
        AppendCreateRoomBinAttrById(req, request.externalBinAttr[i], "externalBinAttrA");
    }
    for (u64 i = 0; i < request.memberInternalBinAttrs; ++i) {
        LogBinAttr("  createMemberInternalBinA", i, request.memberInternalBinAttr[i]);
        AppendBinAttr(req.add_member_bin_attrs(), request.memberInternalBinAttr[i]);
    }
    req.set_join_group_label_present(request.joinGroupLabel != nullptr);
    req.set_room_password_present(request.roomPasswd != nullptr);
    if (request.signalingParam) {
        req.set_sig_type(request.signalingParam->type);
        req.set_sig_flag(request.signalingParam->flag);
        req.set_sig_main_member(request.signalingParam->memberId);
    }
    return MmSubmitRequest(ctx_id, req_id, ORBIS_NP_MATCHING2_REQUEST_EVENT_CREATE_JOIN_ROOM_A,
                           MmCommand::CreateRoom, MakeProtoPayload(req), true);
}

s32 MmJoinRoom(OrbisNpMatching2ContextId ctx_id, OrbisNpMatching2RequestId req_id,
               const OrbisNpMatching2JoinRoomRequest& request) {
    shadnet::JoinRoomRequest req;
    req.set_room_id(request.roomId);
    req.set_req_id(req_id);
    req.set_team_id(request.teamId);
    req.set_join_flags(request.flags);
    req.set_blocked_user_count(static_cast<u32>(request.blockedUsers));
    req.set_user_id_kind(shadnet::MATCHING_USER_ID_ONLINE_ID);
    if (request.blockedUser) {
        for (u64 i = 0; i < request.blockedUsers; ++i) {
            req.add_blocked_online_ids(OnlineIdToString(request.blockedUser[i]));
        }
    }
    for (u64 i = 0; i < request.roomMemberBinInternalAttrNum; ++i) {
        AppendBinAttr(req.add_member_bin_attrs(), request.roomMemberBinInternalAttr[i]);
    }
    req.set_room_password_present(request.roomPasswd != nullptr);
    req.set_join_group_label_present(request.joinGroupLabel != nullptr);
    return MmSubmitRequest(ctx_id, req_id, ORBIS_NP_MATCHING2_REQUEST_EVENT_JOIN_ROOM,
                           MmCommand::JoinRoom, MakeProtoPayload(req));
}

s32 MmJoinRoomA(OrbisNpMatching2ContextId ctx_id, OrbisNpMatching2RequestId req_id,
                const OrbisNpMatching2JoinRoomRequestA& request) {
    shadnet::JoinRoomRequest req;
    req.set_room_id(request.roomId);
    req.set_req_id(req_id);
    req.set_team_id(request.teamId);
    req.set_join_flags(request.flags);
    req.set_blocked_user_count(static_cast<u32>(request.blockedUsers));
    req.set_user_id_kind(shadnet::MATCHING_USER_ID_ACCOUNT_ID);
    if (request.blockedUser) {
        for (u64 i = 0; i < request.blockedUsers; ++i) {
            req.add_blocked_account_ids(request.blockedUser[i]);
        }
    }
    for (u64 i = 0; i < request.roomMemberBinInternalAttrNum; ++i) {
        AppendBinAttr(req.add_member_bin_attrs(), request.roomMemberBinInternalAttr[i]);
    }
    req.set_room_password_present(request.roomPasswd != nullptr);
    req.set_join_group_label_present(request.joinGroupLabel != nullptr);
    return MmSubmitRequest(ctx_id, req_id, ORBIS_NP_MATCHING2_REQUEST_EVENT_JOIN_ROOM_A,
                           MmCommand::JoinRoom, MakeProtoPayload(req), true);
}

s32 MmLeaveRoom(OrbisNpMatching2ContextId ctx_id, OrbisNpMatching2RequestId req_id,
                const OrbisNpMatching2LeaveRoomRequest& request) {
    shadnet::LeaveRoomRequest req;
    req.set_room_id(request.roomId);
    req.set_req_id(req_id);
    return MmSubmitRequest(ctx_id, req_id, ORBIS_NP_MATCHING2_REQUEST_EVENT_LEAVE_ROOM,
                           MmCommand::LeaveRoom, MakeProtoPayload(req));
}

s32 MmGetWorldInfoList(OrbisNpMatching2ContextId ctx_id, OrbisNpMatching2RequestId req_id,
                       const OrbisNpMatching2GetWorldInfoListRequest& request) {
    shadnet::GetWorldInfoListRequest req;
    req.set_server_id(request.serverId);
    return MmSubmitRequest(ctx_id, req_id, ORBIS_NP_MATCHING2_REQUEST_EVENT_GET_WORLD_INFO_LIST,
                           MmCommand::GetWorldInfoList, MakeProtoPayload(req));
}

s32 MmSearchRoom(OrbisNpMatching2ContextId ctx_id, OrbisNpMatching2RequestId req_id,
                 const OrbisNpMatching2SearchRoomRequest& request, bool a_variant) {
    shadnet::SearchRoomRequest req;
    req.set_world_id(request.worldId);
    req.set_lobby_id(request.lobbyId);
    req.set_range_filter_start(request.rangeFilter.start);
    req.set_range_filter_max(request.rangeFilter.max);
    req.set_flag_filter(request.flags1);
    req.set_flag_attr(request.flags2);
    LOG_DEBUG(Lib_NpMatching2,
              "search world={} lobby={} range={}+{} flags={:#x}/{:#x} intN={} binN={} attrN={}",
              request.worldId, request.lobbyId, request.rangeFilter.start, request.rangeFilter.max,
              request.flags1, request.flags2, request.intFilters, request.binFilters,
              request.attrs);
    for (u64 i = 0; i < request.intFilters; ++i) {
        const auto& f = request.intFilter[i];
        LOG_DEBUG(Lib_NpMatching2, "  intFilter[{}] op={} id={:#x} num={}", i, f.searchOperator,
                  f.attr.id, f.attr.num);
        auto* dst = req.add_int_filters();
        dst->set_op(f.searchOperator);
        dst->set_attr_id(f.attr.id);
        dst->set_attr_value(f.attr.num);
    }
    for (u64 i = 0; i < request.binFilters; ++i) {
        const auto& f = request.binFilter[i];
        auto* dst = req.add_bin_filters();
        dst->set_op(f.searchOperator);
        dst->set_attr_id(f.attr.id);
        if (f.attr.data && f.attr.dataSize > 0) {
            dst->set_data(f.attr.data, f.attr.dataSize);
        }
    }
    for (u64 i = 0; i < request.attrs; ++i) {
        req.add_attr_ids(request.attr[i]);
    }
    return MmSubmitRequest(ctx_id, req_id,
                           a_variant ? ORBIS_NP_MATCHING2_REQUEST_EVENT_SEARCH_ROOM_A
                                     : ORBIS_NP_MATCHING2_REQUEST_EVENT_SEARCH_ROOM,
                           MmCommand::SearchRoom, MakeProtoPayload(req), a_variant);
}

s32 MmGetRoomDataExternalList(OrbisNpMatching2ContextId ctx_id, OrbisNpMatching2RequestId req_id,
                              const OrbisNpMatching2GetRoomDataExternalListRequest& request,
                              bool a_variant) {
    shadnet::GetRoomDataExternalListRequest req;
    for (u64 i = 0; i < request.roomIdNum; ++i) {
        req.add_room_ids(request.roomId[i]);
    }
    for (u64 i = 0; i < request.attrIdNum; ++i) {
        req.add_attr_ids(request.attrId[i]);
    }
    LOG_INFO(Lib_NpMatching2, "getRoomDataExternalList roomN={} attrN={}", request.roomIdNum,
             request.attrIdNum);
    for (u64 i = 0; i < request.roomIdNum; ++i) {
        LOG_INFO(Lib_NpMatching2, "  getRoomDataExternalList roomId[{}]={}", i, request.roomId[i]);
    }
    for (u64 i = 0; i < request.attrIdNum; ++i) {
        LOG_INFO(Lib_NpMatching2, "  getRoomDataExternalList attrId[{}]={:#x}", i,
                 request.attrId[i]);
    }
    return MmSubmitRequest(ctx_id, req_id,
                           a_variant
                               ? ORBIS_NP_MATCHING2_REQUEST_EVENT_GET_ROOM_DATA_EXTERNAL_LIST_A
                               : ORBIS_NP_MATCHING2_REQUEST_EVENT_GET_ROOM_DATA_EXTERNAL_LIST,
                           MmCommand::GetRoomDataExternalList, MakeProtoPayload(req), a_variant);
}

s32 MmGetRoomMemberDataExternalList(
    OrbisNpMatching2ContextId ctx_id, OrbisNpMatching2RequestId req_id,
    const OrbisNpMatching2GetRoomMemberDataExternalListRequest& request, bool a_variant) {
    shadnet::GetRoomMemberDataExternalListRequest req;
    req.set_room_id(request.roomId);
    LOG_DEBUG(Lib_NpMatching2, "getRoomMemberDataExternalList room={}", request.roomId);
    return MmSubmitRequest(
        ctx_id, req_id,
        a_variant ? ORBIS_NP_MATCHING2_REQUEST_EVENT_GET_ROOM_MEMBER_DATA_EXTERNAL_LIST_A
                  : ORBIS_NP_MATCHING2_REQUEST_EVENT_GET_ROOM_MEMBER_DATA_EXTERNAL_LIST,
        MmCommand::GetRoomMemberDataExternalList, MakeProtoPayload(req), a_variant);
}

s32 MmGetUserInfoList(OrbisNpMatching2ContextId ctx_id, OrbisNpMatching2RequestId req_id,
                      const OrbisNpMatching2GetUserInfoListRequest& request, bool a_variant) {
    shadnet::GetUserInfoListRequest req;
    for (u64 i = 0; i < request.npIdNum; ++i) {
        req.add_npids(request.npId[i].handle.data);
    }
    for (u64 i = 0; i < request.attrIdNum; ++i) {
        req.add_attr_ids(request.attrId[i]);
    }
    req.set_option(request.option);
    LOG_DEBUG(Lib_NpMatching2, "getUserInfoList npN={} attrN={}", request.npIdNum,
              request.attrIdNum);
    return MmSubmitRequest(ctx_id, req_id, ORBIS_NP_MATCHING2_REQUEST_EVENT_GET_USER_INFO_LIST,
                           MmCommand::GetUserInfoList, MakeProtoPayload(req), a_variant);
}

s32 MmSetUserInfo(OrbisNpMatching2ContextId ctx_id, OrbisNpMatching2RequestId req_id,
                  const OrbisNpMatching2SetUserInfoRequest& request) {
    shadnet::SetUserInfoRequest req;
    req.set_server_id(request.serverId);
    for (u64 i = 0; request.userBinAttr && i < request.userBinAttrs; ++i) {
        AppendBinAttr(req.add_user_bin_attrs(), request.userBinAttr[i]);
    }
    LOG_DEBUG(Lib_NpMatching2, "setUserInfo server={} binAttrs={}", request.serverId,
              request.userBinAttrs);
    return MmSubmitRequest(ctx_id, req_id, ORBIS_NP_MATCHING2_REQUEST_EVENT_SET_USER_INFO,
                           MmCommand::SetUserInfo, MakeProtoPayload(req));
}

s32 MmSendRoomMessage(OrbisNpMatching2ContextId ctx_id, OrbisNpMatching2RequestId req_id,
                      const OrbisNpMatching2SendRoomMessageRequest& request) {
    shadnet::SendRoomMessageRequest req;
    req.set_room_id(request.roomId);
    req.set_cast_type(request.castType);
    req.set_option(request.option);

    if (request.castType == ORBIS_NP_MATCHING2_CASTTYPE_UNICAST) {
        req.add_dst_member_ids(request.dst.unicastTarget);
    } else if (request.castType == ORBIS_NP_MATCHING2_CASTTYPE_MULTICAST &&
               request.dst.multicastTarget.memberId) {
        for (u64 i = 0; i < request.dst.multicastTarget.memberIdNum; ++i) {
            req.add_dst_member_ids(request.dst.multicastTarget.memberId[i]);
        }
    }

    if (request.msg && request.msgLen > 0) {
        req.set_msg(request.msg, request.msgLen);
    }

    LOG_DEBUG(Lib_NpMatching2, "sendRoomMessage room={} cast={} dstN={} bytes={}", request.roomId,
              request.castType, req.dst_member_ids_size(), request.msgLen);
    return MmSubmitRequest(ctx_id, req_id, ORBIS_NP_MATCHING2_REQUEST_EVENT_SEND_ROOM_MESSAGE,
                           MmCommand::SendRoomMessage, MakeProtoPayload(req));
}

s32 MmSetRoomDataInternal(OrbisNpMatching2ContextId ctx_id, OrbisNpMatching2RequestId req_id,
                          const OrbisNpMatching2SetRoomDataInternalRequest& request) {
    shadnet::SetRoomDataInternalRequest req;
    req.set_req_id(req_id);
    req.set_room_id(request.roomId);
    req.set_flag_filter(request.flagFilter);
    req.set_flag_attr(request.flagAttr);
    LOG_INFO(Lib_NpMatching2,
             "ctx={} reqId={} room={} flags={:#x}/{:#x} binAttrs={} "
             "passwdMask={}",
             ctx_id, req_id, request.roomId, request.flagFilter, request.flagAttr,
             request.roomBinAttrInternalNum, fmt::ptr(request.passwordSlotMask));
    for (u64 i = 0; i < request.roomBinAttrInternalNum; ++i) {
        LogBinAttr("  internalBin", i, request.roomBinAttrInternal[i]);
        AppendBinAttr(req.add_bin_attrs(), request.roomBinAttrInternal[i]);
    }
    if (request.passwordSlotMask) {
        req.set_has_passwd_mask(true);
        req.set_passwd_slot_mask(*request.passwordSlotMask);
    }
    return MmSubmitRequest(ctx_id, req_id, ORBIS_NP_MATCHING2_REQUEST_EVENT_SET_ROOM_DATA_INTERNAL,
                           MmCommand::SetRoomDataInternal, MakeProtoPayload(req));
}

s32 MmSetRoomMemberDataInternal(OrbisNpMatching2ContextId ctx_id, OrbisNpMatching2RequestId req_id,
                                const OrbisNpMatching2SetRoomMemberDataInternalRequest& request) {
    shadnet::SetRoomMemberDataInternalRequest req;
    req.set_req_id(req_id);
    req.set_room_id(request.roomId);
    req.set_member_id(request.memberId);
    req.set_team_id(request.teamId);
    req.set_flag_filter(request.flagFilter);
    req.set_flag_attr(request.flagAttr);
    LOG_INFO(Lib_NpMatching2,
             "ctx={} reqId={} room={} member={} team={} "
             "flags={:#x}/{:#x} binAttrs={}",
             ctx_id, req_id, request.roomId, request.memberId, request.teamId, request.flagFilter,
             request.flagAttr, request.roomMemberBinAttrInternalNum);
    for (u64 i = 0; i < request.roomMemberBinAttrInternalNum; ++i) {
        LogBinAttr("  memberInternalBin", i, request.roomMemberBinAttrInternal[i]);
        AppendBinAttr(req.add_bin_attrs(), request.roomMemberBinAttrInternal[i]);
    }
    return MmSubmitRequest(ctx_id, req_id,
                           ORBIS_NP_MATCHING2_REQUEST_EVENT_SET_ROOM_MEMBER_DATA_INTERNAL,
                           MmCommand::SetRoomMemberDataInternal, MakeProtoPayload(req));
}

s32 MmSetRoomDataExternal(OrbisNpMatching2ContextId ctx_id, OrbisNpMatching2RequestId req_id,
                          const OrbisNpMatching2SetRoomDataExternalRequest& request) {
    shadnet::SetRoomDataExternalRequest req;
    req.set_req_id(req_id);
    req.set_room_id(request.roomId);
    LOG_INFO(Lib_NpMatching2,
             "ctx={} reqId={} room={} searchInt={} searchBin={} "
             "extBin={}",
             ctx_id, req_id, request.roomId, request.roomSearchableIntAttrExternalNum,
             request.roomSearchableBinAttrExternalNum, request.roomBinAttrExternalNum);
    for (u64 i = 0; i < request.roomSearchableIntAttrExternalNum; ++i) {
        LogIntAttr("  externalSearchInt", i, request.roomSearchableIntAttrExternal[i]);
        AppendIntAttr(req.add_search_int_attrs(), request.roomSearchableIntAttrExternal[i]);
    }
    for (u64 i = 0; i < request.roomSearchableBinAttrExternalNum; ++i) {
        LogBinAttr("  externalSearchBin", i, request.roomSearchableBinAttrExternal[i]);
        AppendBinAttr(req.add_search_bin_attrs(), request.roomSearchableBinAttrExternal[i]);
    }
    for (u64 i = 0; i < request.roomBinAttrExternalNum; ++i) {
        LogBinAttr("  externalBin", i, request.roomBinAttrExternal[i]);
        AppendBinAttr(req.add_ext_bin_attrs(), request.roomBinAttrExternal[i]);
    }
    return MmSubmitRequest(ctx_id, req_id, ORBIS_NP_MATCHING2_REQUEST_EVENT_SET_ROOM_DATA_EXTERNAL,
                           MmCommand::SetRoomDataExternal, MakeProtoPayload(req));
}

s32 MmKickoutRoomMember(OrbisNpMatching2ContextId ctx_id, OrbisNpMatching2RequestId req_id,
                        const OrbisNpMatching2KickoutRoomMemberRequest& request) {
    shadnet::KickoutRoomMemberRequest req;
    req.set_req_id(req_id);
    req.set_room_id(request.roomId);
    req.set_target_member_id(request.memberId);
    req.set_block_kick_flag(request.blockKickFlag);
    return MmSubmitRequest(ctx_id, req_id, ORBIS_NP_MATCHING2_REQUEST_EVENT_KICKOUT_ROOM_MEMBER,
                           MmCommand::KickoutRoomMember, MakeProtoPayload(req));
}

s32 MmGrantRoomOwner(OrbisNpMatching2ContextId ctx_id, OrbisNpMatching2RequestId req_id,
                     const OrbisNpMatching2GrantRoomOwnerRequest& request) {
    shadnet::KickoutRoomMemberRequest req;
    req.set_req_id(req_id);
    req.set_room_id(request.roomId);
    req.set_target_member_id(request.memberId);
    req.set_block_kick_flag(0);
    return MmSubmitRequest(ctx_id, req_id, ORBIS_NP_MATCHING2_REQUEST_EVENT_GRANT_ROOM_OWNER,
                           MmCommand::GrantRoomOwner, MakeProtoPayload(req));
}

u32 GetMmServerAddr() {
    std::lock_guard lock(g_mm.mutex);
    return g_mm.server_addr;
}

u16 GetMmServerUdpPort() {
    std::lock_guard lock(g_mm.mutex);
    return g_mm.server_udp_port;
}

bool RequestSignalingInfos(std::string_view target_online_id, u32* out_addr, u16* out_port) {
    if (!out_addr || !out_port) {
        return false;
    }
    auto& steam = Libraries::Network::SteamworksHLE::Instance();
    uint32_t peer_ip_nbo = steam.GetActivePeerIp();
    if (auto snap = steam.GetCurrentRoomSnapshot()) {
        for (const auto& m : snap->members) {
            if (m.online_id == target_online_id && m.virtual_ip_nbo != 0) {
                peer_ip_nbo = m.virtual_ip_nbo;
                break;
            }
        }
    }
    *out_addr = peer_ip_nbo; // Already network byte order (10.0.0.x)
    *out_port = Libraries::Net::sceNetHtons(3658);
    LOG_INFO(Lib_NpMatching2, "[PC-P2P Signaling] peer='{}' virtual_addr={:#x} port=3658",
             target_online_id, peer_ip_nbo);
    return true;
}

} // namespace Libraries::Np::NpMatching2
